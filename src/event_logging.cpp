
/**
 * @file event_logging.cpp
 * @brief Реализация логирования событий (RAM + SD-карта)
 * @details Функции сохранения, чтения и управления событиями
 */

// Для delay()
#include <Arduino.h>
// esp_reset_reason_t / ESP_RST_* — для расшифровки причины сброса в журнале
#include <esp_system.h>
// FreeRTOS primitives (mutex for SD access)
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
// Для lcd
#include "display.h"
#include "menu.h"
#include "event_logging.h"
#include "vqtt.h"   // for vqtt_publishSingleEvent()
#include "utils.h"  // for sdMux
#include "config.h"
#include "structures.h"
#include "encoder.h"
// Web UI assets are stored in LittleFS; logs themselves are stored on SD
// when a card is present. When no card is installed, logs stay in the RAM
// ring buffer and are published over MQTT.
#include <SD.h>

// helper to determine whether we should write/read logs from SD card
static bool logsOnSD() {
    extern bool sdPresent;
    return sdPresent;
}

// forward declarations
static const char* getLogSourceString(LogSource src);
static int formatLogLine(const EventLog& e, int seconds, char* buf, size_t n);
// Определена ниже; нужна для логирования сбоя SD из flushEventLogsToSD().
void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);

// ============ ЗАЩИТА ОЗУ-БУФЕРА ЖУРНАЛА ============
// saveEventLog() вызывается из главного цикла, задачи AsyncTCP (web) и
// MQTT-callback. Кольцевой буфер eventLogs/eventLogIndex защищаем отдельным
// рекурсивным мьютексом (SdLockGuard покрывает только доступ к SD/SPI).
static SemaphoreHandle_t s_logMux = nullptr;
// Статически размещённое хранилище мьютекса: создание через *_Static не зовёт
// malloc, поэтому безопасно под portENTER_CRITICAL (без риска взять блокировку
// кучи при выключенных прерываниях).
static StaticSemaphore_t s_logMuxStorage;

static void logMuxEnsure() {
  if (s_logMux != nullptr) return;
  // Двойная проверка под критической секцией: saveEventLog зовётся из главного
  // цикла, AsyncTCP и MQTT-задачи. Без неё две задачи могли создать два разных
  // мьютекса (один утекал) и «защита» становилась фиктивной.
  static portMUX_TYPE s_logMuxInitMux = portMUX_INITIALIZER_UNLOCKED;
  portENTER_CRITICAL(&s_logMuxInitMux);
  if (s_logMux == nullptr) {
    s_logMux = xSemaphoreCreateRecursiveMutexStatic(&s_logMuxStorage);
  }
  portEXIT_CRITICAL(&s_logMuxInitMux);
}

/// RAII-обёртка над рекурсивным мьютексом ОЗУ-буфера журнала.
struct LogLockGuard {
  bool locked;
  explicit LogLockGuard() : locked(false) {
    logMuxEnsure();
    if (s_logMux) locked = (xSemaphoreTakeRecursive(s_logMux, portMAX_DELAY) == pdTRUE);
  }
  ~LogLockGuard() { if (locked) xSemaphoreGiveRecursive(s_logMux); }
  LogLockGuard(const LogLockGuard&) = delete;
  LogLockGuard& operator=(const LogLockGuard&) = delete;
};

// ============ ФАЙЛЫ ЖУРНАЛА НА SD (числовая нумерация) ============
// Активный файл: /logs/log-NNNN.txt, активный = максимальный номер.
// Первая строка файла — заголовок с датой создания (человекочитаемость).
// Счётчик номера хранится в NVS и согласуется с каталогом при старте.
static const char* LOG_DIR_PATH = "/logs";
static uint32_t s_activeLogIndex = 0;  // номер активного файла (0 = не задан)

/// Путь к файлу журнала по его номеру.
static String logFilePath(uint32_t idx) {
  char p[32];
  snprintf(p, sizeof(p), "/logs/log-%04u.txt", (unsigned)idx);
  return String(p);
}

/// Разбирает имя файла журнала вида "log-NNNN.txt" (допускается путь).
static bool parseLogFileName(const String& name, uint32_t& idx) {
  String base = name;
  int slash = base.lastIndexOf('/');
  if (slash >= 0) base = base.substring(slash + 1);
  if (!base.startsWith("log-") || !base.endsWith(".txt")) return false;
  unsigned num = 0;
  if (sscanf(base.c_str(), "log-%4u.txt", &num) != 1) return false;
  idx = num;
  return true;
}

/// Максимальный номер файла журнала в каталоге /logs (0 — файлов нет).
static uint32_t scanMaxLogFileIndex() {
  uint32_t maxIdx = 0;
  File root = SD.open(LOG_DIR_PATH);
  if (!root) return 0;
  File f = root.openNextFile();
  while (f) {
    if (!f.isDirectory()) {
      uint32_t idx;
      if (parseLogFileName(String(f.name()), idx) && idx > maxIdx) maxIdx = idx;
    }
    f.close();
    f = root.openNextFile();
  }
  root.close();
  return maxIdx;
}

/// Пишет заголовок файла журнала (дата создания или "unknown" без RTC).
static void writeLogHeader(File& f, uint32_t idx) {
  extern SystemFlags flags;
  extern uint32_t getRtcNowCached();
  char hdr[80];
  int n;
  uint32_t nowSec = flags.rtcInitialized ? getRtcNowCached() : 0;
  if (nowSec != 0) {
    DateTime now(nowSec);
    n = snprintf(hdr, sizeof(hdr), "# created %02d.%02d.%04d %02d:%02d:%02d (file %04u)\n",
                 now.day(), now.month(), now.year(), now.hour(), now.minute(), now.second(),
                 (unsigned)idx);
  } else {
    n = snprintf(hdr, sizeof(hdr), "# created unknown (file %04u)\n", (unsigned)idx);
  }
  f.write((const uint8_t*)hdr, n);
}

/// Удаляет самые старые файлы журнала, оставляя последние LOG_FILE_MAX_FILES.
/// Активный файл не удаляется никогда. Вызывается под SdLockGuard.
static void pruneOldLogFiles() {
  uint32_t idxs[64];
  int cnt = 0;
  File root = SD.open(LOG_DIR_PATH);
  if (!root) return;
  File f = root.openNextFile();
  while (f) {
    if (!f.isDirectory()) {
      uint32_t idx;
      if (parseLogFileName(String(f.name()), idx) && cnt < 64) idxs[cnt++] = idx;
    }
    f.close();
    f = root.openNextFile();
  }
  root.close();
  if (cnt <= (int)LOG_FILE_MAX_FILES) return;
  // сортировка по возрастанию (простая вставками — файлов немного)
  for (int i = 1; i < cnt; i++) {
    uint32_t v = idxs[i];
    int j = i - 1;
    while (j >= 0 && idxs[j] > v) { idxs[j + 1] = idxs[j]; j--; }
    idxs[j + 1] = v;
  }
  int toDelete = cnt - (int)LOG_FILE_MAX_FILES;
  for (int i = 0; i < toDelete; i++) {
    if (idxs[i] == s_activeLogIndex) continue;
    String p = logFilePath(idxs[i]);
    if (SD.remove(p)) Serial.printf("[EventLog] retention removed %s\n", p.c_str());
  }
}

/// Согласует номер активного файла с NVS и каталогом и создаёт файл при
/// необходимости. Вызывается под SdLockGuard. Возвращает true при успехе.
static bool ensureActiveLogFile() {
  if (!logsOnSD()) return false;
  if (!SD.exists(LOG_DIR_PATH)) SD.mkdir(LOG_DIR_PATH);
  if (s_activeLogIndex == 0) {
    uint32_t scanned = scanMaxLogFileIndex();
    uint32_t stored = 0;
    extern bool prefsIsAvailable();
    extern Preferences preferences;
    if (prefsIsAvailable()) stored = preferences.getULong(PREF_KEY_LOG_FILE_INDEX, 0);
    uint32_t idx = (scanned > stored) ? scanned : stored;
    s_activeLogIndex = (idx == 0) ? 1 : idx;  // первый файл — 0001
    if (prefsIsAvailable()) preferences.putULong(PREF_KEY_LOG_FILE_INDEX, s_activeLogIndex);
  }
  String path = logFilePath(s_activeLogIndex);
  if (!SD.exists(path)) {
    File f = SD.open(path, FILE_WRITE);
    if (!f) return false;
    writeLogHeader(f, s_activeLogIndex);
    f.close();
    Serial.printf("[EventLog] created %s\n", path.c_str());
  }
  return true;
}

// ============ ИНИЦИАЛИЗАЦИЯ ФАЙЛОВОЙ СИСТЕМЫ ============

/// Однократно конвертирует старый бинарный журнал /events.log в текстовый формат.
/// Работает только при наличии SD-карты; без карты делать нечего.
void migrateOldBinaryLog() {
    SdLockGuard _sd;
    const char *path = "/events.log";
    File f;
    if (logsOnSD()) {
      f = SD.open(path, "r");
    }
    if (!f) return;
    size_t sz = f.size();
    if (sz >= sizeof(EventLog) && (sz % sizeof(EventLog)) == 0) {
        EventLog tmp;
        if (f.read((uint8_t*)&tmp, sizeof(tmp)) == sizeof(tmp)) {
            // crude plausibility check on date fields
            if (tmp.month >= 1 && tmp.month <= 12 && tmp.day >= 1 && tmp.day <= 31) {
                // looks binary, perform conversion
                f.close();
                std::vector<EventLog> list;
                File fr;
                if (logsOnSD()) {
                  fr = SD.open(path, "r");
                }
                while (fr && fr.available() >= sizeof(EventLog)) {
                    EventLog ev;
                    fr.read((uint8_t*)&ev, sizeof(ev));
                    list.push_back(ev);
                }
                if (fr) fr.close();
                File fw;
                if (logsOnSD()) {
                  fw = SD.open(path, "w");
                }
                if (fw) {
                    for (auto &e : list) {
                        char buf[128];
                        int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d - type:%02d param:%u lvl:%d\n",
                                           e.day, e.month, e.year, e.hour, e.minute,
                                           e.eventType, e.eventParam, (int)e.level);
                        fw.write((uint8_t*)buf, len);
                    }
                    fw.close();
                }
                Serial.println("[EventLog] migrated old binary log to text format");
            }
        }
    }
    f.close();
}

// ============ БУФЕРИЗОВАННАЯ ЗАПИСЬ ЖУРНАЛА НА SD ============
// Строки копятся в ОЗУ и сбрасываются на карту пакетом (по порогу объёма или
// по таймауту). Это снижает число операций open/write/close и износ карты.
static const size_t SD_LOG_FLUSH_BYTES = 1024;               // порог объёма буфера
static const unsigned long SD_LOG_FLUSH_INTERVAL_MS = 5000;  // порог по времени
static String sdLogBuffer;                                   // накопленные строки
static unsigned long sdLogLastFlushMs = 0;                   // время последнего сброса
static int sdLogWriteErrors = 0;                             // счётчик ошибок подряд
static const int SD_LOG_MAX_ERRORS = 3;                      // после — отключаем SD

// Флаг: событие о сбое SD уже записано (не спамим журнал при каждом сбое).
static bool s_sdErrorReported = false;

/// Пишет в журнал событие о сбое/отключении SD-карты (однократно на эпизод).
/// ВАЖНО: вызывать ПОСЛЕ перевода sdPresent=false, чтобы запись не пыталась снова
/// лезть на карту (logsOnSD() уже вернёт false) и не было рекурсии во flush.
static void reportSdFailure(int errCount) {
  if (s_sdErrorReported) return;
  s_sdErrorReported = true;
  saveEventLog(LOG_ERROR, EVENT_SD_ERROR, (uint16_t)errCount);
}

/// Принудительная ротация журнала: текущий активный файл становится архивом,
/// создаётся новый с инкрементированным номером. Возвращает true при успехе.
bool rotateEventLogFile() {
  SdLockGuard _sd;
  extern bool sdPresent;
  if (!sdPresent) return false;
  if (!ensureActiveLogFile()) return false;
  uint32_t next = s_activeLogIndex + 1;
  File nf = SD.open(logFilePath(next), FILE_WRITE);
  if (!nf) {
    Serial.printf("[EventLog] rotate failed: cannot create %s\n", logFilePath(next).c_str());
    return false;
  }
  writeLogHeader(nf, next);
  nf.close();
  s_activeLogIndex = next;
  extern bool prefsIsAvailable();
  extern Preferences preferences;
  if (prefsIsAvailable()) preferences.putULong(PREF_KEY_LOG_FILE_INDEX, next);
  pruneOldLogFiles();
  Serial.printf("[EventLog] rotated -> %s\n", logFilePath(next).c_str());
  return true;
}

/// Авто-ротация при превышении размера активного файла. Вызывается под
/// SdLockGuard (ротация берёт тот же рекурсивный мьютекс).
static void rotateLogFileIfNeeded() {
  if (!logsOnSD() || s_activeLogIndex == 0) return;
  File f = SD.open(logFilePath(s_activeLogIndex), "r");
  if (!f) return;
  size_t sz = f.size();
  f.close();
  if (sz < LOG_FILE_ROTATE_BYTES) return;
  rotateEventLogFile();
}

/// Инициализация подсистемы журнала: создаёт мьютекс ОЗУ-буфера и согласует
/// номер активного файла с NVS/каталогом. Вызывать из setup() после initSD()
/// и перед loadEventLogs().
void initEventLogging() {
  logMuxEnsure();
  refreshLogFilterCache();  // первичный прогрев RAM-кэша фильтра логов
  SdLockGuard _sd;
  if (logsOnSD()) ensureActiveLogFile();
}

/// Путь к активному файлу журнала (пустая строка, если журнал на SD недоступен).
String getActiveLogFilePath() {
  if (!logsOnSD()) return String();
  SdLockGuard _sd;
  if (s_activeLogIndex == 0 && !ensureActiveLogFile()) return String();
  return logFilePath(s_activeLogIndex);
}

/// Сброс буфера на SD. force=true — писать немедленно, иначе только при
/// переполнении буфера или истечении интервала. Безопасен при повторном
/// захвате SD-мьютекса (рекурсивный).
void flushEventLogsToSD(bool force) {
  if (sdLogBuffer.length() == 0) return;
  if (!force) {
    bool dueByTime = (millis() - sdLogLastFlushMs) >= SD_LOG_FLUSH_INTERVAL_MS;
    if (!dueByTime && sdLogBuffer.length() < SD_LOG_FLUSH_BYTES) return;
  }
  SdLockGuard _sd;
  extern bool sdPresent;
  if (!sdPresent) { sdLogBuffer = ""; return; }

  // Гарантируем наличие активного файла журнала (числовая схема имён).
  if (!ensureActiveLogFile()) {
    sdLogWriteErrors++;
    Serial.printf("[ERROR] Failed to ensure active log file (err %d)\n", sdLogWriteErrors);
    if (sdLogWriteErrors >= SD_LOG_MAX_ERRORS) {
      sdPresent = false;
      sdLogBuffer = "";
      reportSdFailure(sdLogWriteErrors);
    }
    return;
  }

  bool ok = false;
  File f = SD.open(logFilePath(s_activeLogIndex), FILE_APPEND);
  if (f) {
    size_t n = f.write((const uint8_t*)sdLogBuffer.c_str(), sdLogBuffer.length());
    f.close();
    if (n == sdLogBuffer.length()) {
      ok = true;
    } else {
      sdLogWriteErrors++;
      Serial.printf("[ERROR] Partial flush to SD (err %d)\n", sdLogWriteErrors);
    }
  } else {
    sdLogWriteErrors++;
    Serial.printf("[ERROR] Failed to open SD for flush (err %d)\n", sdLogWriteErrors);
  }

  if (ok) {
    sdLogBuffer = "";
    sdLogWriteErrors = 0;
    sdLogLastFlushMs = millis();
    // Авто-ротация при превышении размера активного файла.
    rotateLogFileIfNeeded();
  } else if (sdLogWriteErrors >= SD_LOG_MAX_ERRORS) {
    sdPresent = false;
    sdLogBuffer = "";
    Serial.println("[SD] too many errors, disabling SD");
    reportSdFailure(sdLogWriteErrors);
  }
}

// ============ СОХРАНЕНИЕ СОБЫТИЙ ============

// Монотонная версия журнала: инкрементируется при каждом новом событии.
// Читается веб-сервером (getLogVersion) для push-уведомления WS-клиентов.
static volatile uint32_t s_logVersion = 0;

uint32_t getLogVersion() { return s_logVersion; }

// Кэш маски фильтра логов. saveEventLog() вызывается из задач AsyncTCP/MQTT,
// и читать объект Preferences оттуда нельзя (web_server открывает/закрывает
// его — см. находку №2 в web_server.cpp). Значение обновляется из главного
// цикла (единственный безопасный владелец NVS) через refreshLogFilterCache().
static uint32_t s_logFilterMask = (uint32_t)PREF_KEY_LOG_FILTER_DEFAULT;

/// Обновляет RAM-кэш маски фильтра логов (не чаще 1 раза в секунду).
void refreshLogFilterCache() {
  static unsigned long lastRead = 0;
  unsigned long now = millis();
  if (lastRead != 0 && (now - lastRead) < 1000UL) return;
  lastRead = now;
  extern bool prefsIsAvailable();
  extern Preferences preferences;
  if (prefsIsAvailable()) {
    s_logFilterMask = preferences.getULong(PREF_KEY_LOG_FILTER, (uint32_t)PREF_KEY_LOG_FILTER_DEFAULT);
  }
}

/// Сохраняет событие в журнал (перегрузка с двумя параметрами)
void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param) {
  saveEventLog(level, eventType, param, 0);
}

/// Сохраняет событие в журнал (в памяти и на SD)
void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param, uint16_t additionalInfo) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  extern RTC_DS3231 rtc;
  
  // dedupe state kept across calls
  static EventLog lastPersisted = {0};
  static uint16_t repeatCount = 0;
  static unsigned long lastPersistedMs = 0;  // время последней записи (окно дедупа)

  // Получаем текущую дату/время (безопасно — может вызываться до инициализации RTC).
  // Время берём из кэша главного цикла: saveEventLog вызывается и из сетевых задач
  // (web/MQTT), а прямой rtc.now() из другой задачи конфликтует по I2C (общая шина
  // с LCD) с главным циклом и может дать «мусорное» время.
  DateTime now;
  extern SystemFlags flags;
  extern uint32_t getRtcNowCached();
  if (flags.rtcInitialized) {
    uint32_t nowSec = getRtcNowCached();
    if (nowSec == 0) {
      nowSec = rtc.now().unixtime();  // кэш ещё не готов — редкий ранний вызов
    }
    now = DateTime(nowSec);
  } else {
    // RTC ещё не инициализирован — используем заглушку и избегаем I2C-вызова
    now = DateTime(1970, 1, 1, 0, 0, 0);
  }
  
  // Сохраняем в ОЗУ буфер (циклический) под мьютексом: saveEventLog может
  // вызываться из главного цикла, AsyncTCP (web) и MQTT-callback одновременно.
  EventLog entry;
  entry.day = now.day();
  entry.month = now.month();
  entry.year = now.year();
  entry.hour = now.hour();
  entry.minute = now.minute();
  entry.eventType = eventType;
  entry.eventParam = param;
  entry.level = level;
  entry.additionalInfo = additionalInfo; // treat as source or extra
  int savedIndex = 0;
  {
    LogLockGuard _ll;
    savedIndex = eventLogIndex;
    eventLogs[eventLogIndex] = entry;
    eventLogIndex = (eventLogIndex + 1) % EVENT_LOG_BUFFER_SIZE;
    s_logVersion++;  // сигнал WS-клиентам о новом событии
  }

#ifdef DEBUG_LOG
  // Отладочный вывод — только под флагом, иначе сотни строк в минуту.
  Serial.printf("[EventLog] saved to RAM idx=%d type=%d level=%d param=%u src=%u\n", savedIndex, eventType, level, (unsigned int)param, additionalInfo);
#endif

  // Фильтр берём из RAM-кэша (обновляется из главного цикла), чтобы НЕ читать
  // объект Preferences из задач AsyncTCP/MQTT — см. refreshLogFilterCache().
  uint32_t filterMask = s_logFilterMask;

  auto mapEventToBit = [&](uint8_t evType, LogLevel lvl)->uint32_t {
    switch(evType) {
      case EVENT_EMERGENCY: return LOG_FILTER_EMERGENCY;
      case EVENT_WATCHDOG_RESET: return LOG_FILTER_WATCHDOG;
      case EVENT_SENSOR_ERROR: return LOG_FILTER_SENSOR;
      case EVENT_SETTINGS_CHANGE: return LOG_FILTER_SETTINGS;
      case EVENT_MANUAL_OPERATION: return LOG_FILTER_MANUAL;
      case EVENT_FILTER_WASH_START: return LOG_FILTER_MANUAL;
      case EVENT_WIFI_CONNECTED: return LOG_FILTER_WIFI;
      case EVENT_WIFI_AP_STARTED: return LOG_FILTER_WIFI;
      case EVENT_WIFI_AP_STOPPED: return LOG_FILTER_WIFI;
      case EVENT_WIFI_DISCONNECTED: return LOG_FILTER_WIFI;
      case EVENT_MQTT_CONNECTED: return LOG_FILTER_WIFI;
      case EVENT_MQTT_DISCONNECTED: return LOG_FILTER_WIFI;
      case EVENT_SYSTEM_START:
      case EVENT_SYSTEM_STOP: return LOG_FILTER_STATECHANGE;
      case EVENT_SYSTEM_STATE_CHANGE:
      case EVENT_UNEXPECTED_STATE_CHANGE: return LOG_FILTER_STATECHANGE;
      case EVENT_RUNTIME_STATE_RESTORED:
      case EVENT_RUNTIME_RESTORE_REPEATED:
      case EVENT_WATER_RETREATMENT: return LOG_FILTER_STATECHANGE;
      case EVENT_RESET_REASON: return LOG_FILTER_STATECHANGE;
      case EVENT_DEVICE_REBOOT: return LOG_FILTER_STATECHANGE;
      // Локальное OTA-обновление прошивки (веб/SD) — системное событие
      // жизненного цикла; пишем на SD, чтобы факт обновления сохранялся.
      case EVENT_FIRMWARE_UPDATE_START:
      case EVENT_FIRMWARE_UPDATE_SUCCESS:
      case EVENT_FIRMWARE_UPDATE_FAIL: return LOG_FILTER_STATECHANGE;
      // Действия в меню и удалённые команды (рестарт цикла и т.п.) — сохраняем
      // в журнал как ручные операции, иначе они не доживают до истории на SD.
      case EVENT_MENU_ACTION: return LOG_FILTER_MANUAL;
      // Синхронизация времени, часовой пояс и слабый сигнал — сетевые события.
      case EVENT_NTP_SYNC_SUCCESS:
      case EVENT_NTP_SYNC_FAILED:
      case EVENT_TIMEZONE_CHANGED:
      case EVENT_WIFI_WEAK_SIGNAL: return LOG_FILTER_WIFI;
      // Сухой ход насосов/промывки — привязаны к датчикам уровня/давления.
      case EVENT_PUMP1_DRYRUN:
      case EVENT_PUMP2_DRYRUN:
      case EVENT_BACKWASH_DRY_RUN: return LOG_FILTER_SENSOR;
      case EVENT_STATS_CLEAR: return LOG_FILTER_SETTINGS;
      case EVENT_SD_ERROR: return LOG_FILTER_ERRORS;
      case EVENT_TIME_JUMP: return LOG_FILTER_WIFI;
      case EVENT_TIME_CHECKPOINT_RESTORED: return LOG_FILTER_STATECHANGE;
      case EVENT_RTC_SANITY_FAIL: return LOG_FILTER_ERRORS;
      default: return 0;
    }
  };    

  bool shouldWrite = false;
  if (level == LOG_ERROR && (filterMask & LOG_FILTER_ERRORS)) shouldWrite = true;
  uint32_t bit = mapEventToBit(eventType, level);
  if (bit != 0 && (filterMask & bit)) shouldWrite = true;

  // Публикуем событие через MQTT ВСЕГДА, независимо от фильтра записи на SD.
  // Фильтр логов управляет только записью на SD-карту, но не стримингом.
  // Это гарантирует, что мобильное приложение получает все события в реальном времени.
  #ifdef ENABLE_WIFI
  vqtt_publishSingleEvent(entry);
  #endif

  if (shouldWrite) {
    SdLockGuard _sd;  // сериализуем доступ к SD/SPI
    unsigned long nowMs = millis();
    // Дедупликация edge-triggered ТОЛЬКО в пределах окна времени: одинаковые
    // события, идущие подряд в пределах EVENT_DEDUPE_WINDOW_MS, считаем повторами.
    // То же событие, повторённое позже (например, следующий цикл наполнения или
    // промывки через часы), пишется полноценно — иначе история циклов схлопнулась
    // бы в одну строку "(repeated N times)" без даты и времени.
    bool sameAsLast = (entry.eventType == lastPersisted.eventType &&
                       entry.eventParam == lastPersisted.eventParam &&
                       entry.level == lastPersisted.level &&
                       entry.additionalInfo == lastPersisted.additionalInfo);
    if (sameAsLast && (nowMs - lastPersistedMs) < EVENT_DEDUPE_WINDOW_MS) {
      repeatCount++;
      lastPersistedMs = nowMs;  // окно скользит: серия повторов продлевает его
      return; // skip writing duplicate
    }

    // Если были повторы — сначала дописываем строку-сводку в SD-буфер.
    // ВНИМАНИЕ: сводка идёт только в SD (sdLogBuffer); ОЗУ-кольцо eventLogs её
    // не получает, поэтому RAM и SD могут расходиться по содержанию. Это
    // осознанно: кольцо хранит только реальные события, а сводка — деталь
    // дискового журнала. Расхождение задокументировано, а не устранено.
    if (repeatCount > 0) {
      char rpt[100];
      int rlen = snprintf(rpt, sizeof(rpt), "(previous event repeated %u times)\n", repeatCount);
      if (logsOnSD()) {
        sdLogBuffer.concat(rpt, rlen);
        if (sdLogBuffer.length() >= SD_LOG_FLUSH_BYTES) flushEventLogsToSD(true);
      }
      repeatCount = 0;
    }
    // Формируем человекочитаемую строку (секунды + описание + источник).
    char buf[EVENT_LOG_LINE_LEN];
    int len = formatLogLine(entry, now.second(), buf, sizeof(buf));
    bool written = false;
    if (logsOnSD()) {
      // Батчевая запись: строка копится в ОЗУ и сбрасывается пакетом.
      // Периодический сброс по таймауту выполняет flushEventLogsToSD() из loop().
      sdLogBuffer.concat(buf, len);
      // Критичные события (ошибки/авария/смена состояния) сбрасываем немедленно,
      // чтобы минимизировать окно потери при пропаже питания.
      bool critical = (level == LOG_ERROR) ||
                      (eventType == EVENT_EMERGENCY) ||
                      (eventType == EVENT_SYSTEM_STATE_CHANGE);
      if (critical || sdLogBuffer.length() >= SD_LOG_FLUSH_BYTES) {
        flushEventLogsToSD(true);   // рекурсивный SD-мьютекс — безопасно
      }
      written = true;
    }
    if (!written) {
      // SPIFFS support dropped: nothing more we can do
      Serial.printf("[ERROR] Failed to save event %d\n", eventType);
    }

    // Запоминаем последнее записанное событие и время для дедупликации повторов
    lastPersisted = entry;
    lastPersistedMs = nowMs;
  } else {
    Serial.printf("[DEBUG] Event %d skipped by log filter\n", eventType);
  }
}


/// Сохраняет журнал статистики WDT
void saveWDTStats() {
  SdLockGuard _sd;
  extern WDTStats wdtStats;
  
  if (logsOnSD()) {
    File f = SD.open("/wdt_stats.bin", "w");
    if (f) {
      f.write((uint8_t*)&wdtStats, sizeof(wdtStats));
      f.close();
    }
  }
}

// Export/rotation helpers consolidated later in this file (keep single implementations)

// ============ ЗАГРУЗКА СОБЫТИЙ ============

/// Загружает события с SD в ОЗУ-буфер
/// Helper to parse a text line into an EventLog struct.
/// Handles two formats:
///   DD.MM.YYYY HH:MM - type:XX param:XX lvl:X ...   (without seconds, from prune/deleteOld)
///   DD.MM.YYYY HH:MM:SS - type:XX param:XX lvl:X ... (with seconds, from saveEventLog)
static bool parseLogLine(const char* line, EventLog &out) {
    if (!line) return false;
    int d,m,y,h,mi,s,type,param,lvl;
    // Try with seconds first
    int scanned = sscanf(line, "%d.%d.%d %d:%d:%d - type:%d param:%d lvl:%d",
                         &d,&m,&y,&h,&mi,&s,&type,&param,&lvl);
    if (scanned == 9) {
        // Format with seconds — parsed successfully
    } else {
        // Try without seconds
        scanned = sscanf(line, "%d.%d.%d %d:%d - type:%d param:%d lvl:%d",
                         &d,&m,&y,&h,&mi,&type,&param,&lvl);
        if (scanned != 8) return false;
    }
    out.day = (uint8_t)d;
    out.month = (uint8_t)m;
    out.year = (uint16_t)y;
    out.hour = (uint8_t)h;
    out.minute = (uint8_t)mi;
    out.eventType = (uint8_t)type;
    out.eventParam = (uint16_t)param;
    out.level = (LogLevel)lvl;
    // Восстанавливаем источник (additionalInfo) из текстового тега в конце строки.
    out.additionalInfo = SRC_NONE;
    if (strstr(line, "[web]")) out.additionalInfo = SRC_WEB;
    else if (strstr(line, "[mqtt]")) out.additionalInfo = SRC_MQTT;
    else if (strstr(line, "[button]")) out.additionalInfo = SRC_BUTTON;
    else if (strstr(line, "[system]")) out.additionalInfo = SRC_SYSTEM;
    return true;
}

/// Формирует строку журнала единого формата:
/// "DD.MM.YYYY HH:MM:SS - type:NN param:PP lvl:L - <описание> [источник]\n".
/// seconds передаётся отдельно (в структуре EventLog секунд нет).
static int formatLogLine(const EventLog& e, int seconds, char* buf, size_t n) {
    if (!buf || n == 0) return 0;
    char desc[80];
    getEventTypeLong(e.level, e.eventType, e.eventParam, desc, sizeof(desc));
    int len = snprintf(buf, n, "%02d.%02d.%04d %02d:%02d:%02d - type:%02d param:%u lvl:%d - %s",
                       e.day, e.month, e.year, e.hour, e.minute, seconds,
                       e.eventType, e.eventParam, (int)e.level, desc);
    if (len < 0) return 0;
    if (e.additionalInfo != SRC_NONE && e.additionalInfo <= SRC_SYSTEM && len < (int)n) {
        len += snprintf(buf + len, n - len, " %s",
                        getLogSourceString((LogSource)e.additionalInfo));
    }
    if (len < (int)n - 1) {
        buf[len++] = '\n';
        buf[len] = '\0';
    } else {
        buf[n - 1] = '\0';
    }
    return len;
}

/// Однократная миграция старого журнала /events.log в новую числовую схему.
static void migrateLegacyLogFile() {
  if (!SD.exists("/events.log")) return;
  if (!SD.exists(LOG_DIR_PATH)) SD.mkdir(LOG_DIR_PATH);
  // Не перезаписываем уже существующий первый файл новой схемы. Старый журнал
  // НЕ удаляем молча — переименовываем в .bak, решение об удалении принимает
  // человек (иначе история теряется безвозвратно).
  if (SD.exists("/logs/log-0001.txt")) {
    if (!SD.exists("/events.log.bak")) {
      SD.rename("/events.log", "/events.log.bak");
      Serial.println("[EventLog] kept legacy /events.log as /events.log.bak");
    } else {
      SD.remove("/events.log");
    }
    return;
  }
  File src = SD.open("/events.log", FILE_READ);
  if (!src) return;
  File dst = SD.open("/logs/log-0001.txt", FILE_WRITE);
  if (dst) {
    writeLogHeader(dst, 1);
    uint8_t b[128];
    size_t n;
    while ((n = src.read(b, sizeof(b))) > 0) dst.write(b, n);
    dst.close();
    Serial.println("[EventLog] migrated /events.log -> /logs/log-0001.txt");
  }
  src.close();
  SD.remove("/events.log");
}

/// Загружает последние EVENT_LOG_BUFFER_SIZE событий активного файла в ОЗУ-буфер.
void loadEventLogs() {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;

  if (!logsOnSD()) return;
  migrateLegacyLogFile();
  if (!ensureActiveLogFile()) return;

  File f = SD.open(logFilePath(s_activeLogIndex), "r");
  if (!f) return;

  // Читаем файл блоками (512 байт) в фиксированный буфер и режем строки по '\n'.
  // В отличие от readStringUntil('\n') это не создаёт String на каждую строку —
  // нет сотен тысяч аллокаций и фрагментации кучи при большом активном файле.
  static EventLog tail[EVENT_LOG_BUFFER_SIZE];
  int count = 0;
  char line[EVENT_LOG_LINE_LEN];
  size_t lineLen = 0;
  uint8_t chunk[512];
  size_t bytesRead;
  while ((bytesRead = f.read(chunk, sizeof(chunk))) > 0) {
    for (size_t i = 0; i < bytesRead; i++) {
      char c = (char)chunk[i];
      if (c == '\n') {
        if (lineLen > 0) {
          line[lineLen] = '\0';
          EventLog ev;
          if (parseLogLine(line, ev)) {
            tail[count % EVENT_LOG_BUFFER_SIZE] = ev;
            count++;
          }
          lineLen = 0;
        }
      } else if (c != '\r' && lineLen < sizeof(line) - 1) {
        line[lineLen++] = c;
      }
    }
    WDT_RESET();
  }
  // Последняя строка может не иметь завершающего '\n'.
  if (lineLen > 0) {
    line[lineLen] = '\0';
    EventLog ev;
    if (parseLogLine(line, ev)) {
      tail[count % EVENT_LOG_BUFFER_SIZE] = ev;
      count++;
    }
  }
  f.close();

  int n = (count < EVENT_LOG_BUFFER_SIZE) ? count : EVENT_LOG_BUFFER_SIZE;
  int start = (count > EVENT_LOG_BUFFER_SIZE) ? (count % EVENT_LOG_BUFFER_SIZE) : 0;
  {
    LogLockGuard _ll;
    memset(eventLogs, 0, sizeof(eventLogs));
    for (int i = 0; i < n; i++) {
      eventLogs[i] = tail[(start + i) % EVENT_LOG_BUFFER_SIZE];
    }
    eventLogIndex = n % EVENT_LOG_BUFFER_SIZE;
  }
}


/// Экспорт журнала: принудительная ротация. Текущий активный файл остаётся
/// архивом, создаётся новый файл с инкрементированным номером.
bool exportLogsToSD() {
  SdLockGuard _sd;
  WDT_RESET();
  extern bool sdPresent;
  if (!sdPresent) {
    Serial.println("[SD] exportLogsToSD: sdPresent false");
    return false;
  }
  if (!logsOnSD()) return false;
  // Сначала сбрасываем буферизованные строки, чтобы активный файл был полным.
  flushEventLogsToSD(true);
  bool ok = rotateEventLogFile();
  Serial.printf("[SD] exportLogsToSD -> %s\n", ok ? "rotated" : "failed");
  return ok;
}

/// Загружает статистику WDT из хранилища (SD)
void loadWDTStats() {
  SdLockGuard _sd;
  extern WDTStats wdtStats;
  
  if (logsOnSD()) {
    if (!SD.exists("/wdt_stats.bin")) {
      memset(&wdtStats, 0, sizeof(wdtStats));
      return;
    }
    File f = SD.open("/wdt_stats.bin", "r");
    if (f) {
      f.read((uint8_t*)&wdtStats, sizeof(wdtStats));
      f.close();
    }
  }
}

// ============ УПРАВЛЕНИЕ ЛОГАМИ ============

/// Удаляет все события из журнала (ОЗУ + все файлы log-NNNN.txt на SD).
void clearEventLogs() {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  {
    LogLockGuard _ll;
    memset(eventLogs, 0, sizeof(eventLogs));
    eventLogIndex = 0;
  }

  if (logsOnSD()) {
    // Собираем номера файлов, затем удаляем (нельзя удалять во время обхода).
    uint32_t idxs[64];
    int cnt = 0;
    File root = SD.open(LOG_DIR_PATH);
    if (root) {
      File f = root.openNextFile();
      while (f) {
        if (!f.isDirectory()) {
          uint32_t idx;
          if (parseLogFileName(String(f.name()), idx) && cnt < 64) idxs[cnt++] = idx;
        }
        f.close();
        f = root.openNextFile();
      }
      root.close();
    }
    for (int i = 0; i < cnt; i++) SD.remove(logFilePath(idxs[i]));
    SD.remove("/events.log");   // legacy-файл старой схемы
    s_activeLogIndex = 0;
    extern bool prefsIsAvailable();
    extern Preferences preferences;
    if (prefsIsAvailable()) preferences.putULong(PREF_KEY_LOG_FILE_INDEX, 0);
    sdLogBuffer = "";
  }
}

/// Удаляет старые события (старше maxAgeSeconds) из ОЗУ и активного файла.
/// Файл фильтруется ПОСТРОЧНО во временный файл и заменяется — история,
/// не поместившаяся в ОЗУ-буфер, НЕ теряется (устранён главный риск потери).
void deleteOldEventLogs(uint32_t maxAgeSeconds) {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  extern SystemFlags flags;
  extern uint32_t getRtcNowCached();
  uint32_t nowSec = flags.rtcInitialized ? getRtcNowCached() : 0;

  // 1) Фильтруем ОЗУ-буфер (для консистентности живого просмотра).
  {
    LogLockGuard _ll;
    EventLog filtered[EVENT_LOG_BUFFER_SIZE];
    int newCount = 0;
    for (int i = 0; i < EVENT_LOG_BUFFER_SIZE; i++) {
      if (eventLogs[i].eventType == 0) continue;
      DateTime eventTime(eventLogs[i].year, eventLogs[i].month, eventLogs[i].day,
                         eventLogs[i].hour, eventLogs[i].minute, 0);
      uint32_t age = (nowSec >= eventTime.unixtime()) ? (nowSec - eventTime.unixtime()) : 0;
      if (age <= maxAgeSeconds && newCount < EVENT_LOG_BUFFER_SIZE) {
        filtered[newCount++] = eventLogs[i];
      }
    }
    memset(eventLogs, 0, sizeof(eventLogs));
    for (int i = 0; i < newCount; i++) eventLogs[i] = filtered[i];
    eventLogIndex = newCount % EVENT_LOG_BUFFER_SIZE;
  }

  // 2) Фильтруем активный файл построчно (без перезаписи из ОЗУ-буфера).
  if (logsOnSD() && ensureActiveLogFile()) {
    String path = logFilePath(s_activeLogIndex);
    File src = SD.open(path, FILE_READ);
    if (src) {
      String tmpPath = "/logs/log-tmp.txt";
      SD.remove(tmpPath);
      File dst = SD.open(tmpPath, FILE_WRITE);
      bool ok = false;
      if (dst) {
        writeLogHeader(dst, s_activeLogIndex);
        while (src.available()) {
          String line = src.readStringUntil('\n');
          if (line.length() == 0) continue;
          EventLog ev;
          if (parseLogLine(line.c_str(), ev)) {
            DateTime et(ev.year, ev.month, ev.day, ev.hour, ev.minute, 0);
            uint32_t age = (nowSec >= et.unixtime()) ? (nowSec - et.unixtime()) : 0;
            if (age <= maxAgeSeconds) {
              dst.print(line);
              dst.print('\n');
            }
          }
          // Непарсируемые строки (заголовки) отбрасываем.
          WDT_RESET();
        }
        dst.close();
        ok = true;
      }
      src.close();
      if (ok) {
        SD.remove(path);
        SD.rename(tmpPath, path);
      } else {
        SD.remove(tmpPath);
      }
    }
  }
}

/// Получает количество событий в журнале
int getEventLogCount() {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  LogLockGuard _ll;
  int count = 0;
  for (int i = 0; i < EVENT_LOG_BUFFER_SIZE; i++) {
    if (eventLogs[i].eventType != 0) {
      count++;
    }
  }
  return count;
}

/// Удаляет устаревшие архивы журнала в указанном каталоге SD.
/// Поддерживает имена events-YYYYMMDD.log и events-YYYYMMDD-HHMMSS[-N].log.
static void pruneArchiveDir(const char* dir, uint32_t maxAgeSeconds) {
  File root = SD.open(dir);
  if (!root) return;
  File file = root.openNextFile();
  while (file) {
    if (!file.isDirectory()) {
      String name = String(file.name());
      // basename (на случай, если name содержит полный путь)
      String base = name;
      int slash = base.lastIndexOf('/');
      if (slash >= 0) base = base.substring(slash + 1);
      if (base.startsWith("events-") && base.endsWith(".log")) {
        int y = 0, m = 0, d = 0;
        if (sscanf(base.c_str(), "events-%4d%2d%2d", &y, &m, &d) == 3) {
          extern RTC_DS3231 rtc;
          DateTime now = rtc.now();
          DateTime dt(y, m, d, 0, 0, 0);
          if (now.unixtime() >= dt.unixtime()) {
            uint32_t age = now.unixtime() - dt.unixtime();
            if (age > maxAgeSeconds) {
              String full = name;
              if (!full.startsWith("/")) {
                full = String(dir);
                if (!full.endsWith("/")) full += "/";
                full += base;
              }
              SD.remove(full);
              Serial.printf("[SD] pruned archive %s\n", full.c_str());
            }
          }
        }
      }
    }
    file.close();
    file = root.openNextFile();
  }
  root.close();
}

/// Приводит RAM и файлы в соответствие, удаляя события старше указанного возраста.
/// Активный файл фильтруется построчно (без перезаписи из ОЗУ-буфера), legacy-
/// архивы и избыточные файлы журнала удаляются.
void pruneEventLogs(uint32_t maxAgeSeconds) {
  SdLockGuard _sd;
  // deleteOldEventLogs фильтрует ОЗУ и активный файл (берёт тот же мьютекс).
  deleteOldEventLogs(maxAgeSeconds);
  if (logsOnSD()) {
    // legacy-архивы events-YYYYMMDD*.log
    pruneArchiveDir("/", maxAgeSeconds);
    pruneArchiveDir("/logs", maxAgeSeconds);
    // ретеншн по количеству для новых файлов log-NNNN.txt
    pruneOldLogFiles();
  }
}

/// Экспортирует весь журнал в читаемый текст (строки разделены \n)
/// Учитывает циклическую природу буфера eventLogs[EVENT_LOG_BUFFER_SIZE].
String exportEventsAsText() {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex; // next write position
  LogLockGuard _ll;
  int total = getEventLogCount();
  
  // Pre-allocate to avoid heap fragmentation from repeated +=
  // Max possible size: 200 entries * ~160 bytes each = ~32KB
  String out;
  out.reserve(total * 160 + 64);

  // Добавляем заголовок с мета-информацией для диагностики
  char header[64];
  int headerLen = snprintf(header, sizeof(header),
    "# Events: %d | Buffer: %d/%d\n", total, total, (int)EVENT_LOG_BUFFER_SIZE);
  out.concat(header, headerLen);

  // Если нет событий — возвращаем только заголовок с пометкой
  if (total == 0) {
    out.concat("(no events)\n");
    return out;
  }

  // If buffer never wrapped, entries are packed at [0..total-1].
  // If it wrapped, the oldest entry is at eventLogIndex.
  int start = (total < EVENT_LOG_BUFFER_SIZE) ? 0 : eventLogIndex;

  for (int n = 0; n < total; ++n) {
    int idx = (start + n) % EVENT_LOG_BUFFER_SIZE;
    EventLog &e = eventLogs[idx];
    if (e.eventType == 0) continue;
    char desc[80];
    getEventTypeLong(e.level, e.eventType, e.eventParam, desc, sizeof(desc));
    char buf[EVENT_LOG_LINE_LEN];
    // Упрощённый формат: убрали type:XX param:XX lvl:X — они не нужны пользователю
    int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d - %s\n",
             e.day, e.month, e.year, e.hour, e.minute, desc);
    // Используем concat() вместо += String(buf), чтобы не создавать
    // временный String на каждой итерации — это фрагментирует кучу
    // и вызывает ошибку 500 при нехватке непрерывной памяти.
    out.concat(buf, len);
  }
  return out;
}

/// Стримит события напрямую в Print-интерфейс (например, AsyncResponseStream)
/// без создания промежуточной String. Это предотвращает двойное выделение памяти
/// и ошибку 500 при нехватке кучи.
void streamEventsAsText(Print& output) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  LogLockGuard _ll;
  int total = getEventLogCount();

  int start = (total < EVENT_LOG_BUFFER_SIZE) ? 0 : eventLogIndex;
  bool anyWritten = false;

  for (int n = 0; n < total; ++n) {
    int idx = (start + n) % EVENT_LOG_BUFFER_SIZE;
    EventLog &e = eventLogs[idx];
    if (e.eventType == 0) continue;
    char desc[80];
    getEventTypeLong(e.level, e.eventType, e.eventParam, desc, sizeof(desc));
    char buf[EVENT_LOG_LINE_LEN];
    int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d - type:%02d param:%u lvl:%d - %s\n",
             e.day, e.month, e.year, e.hour, e.minute,
             e.eventType, e.eventParam, (int)e.level,
             desc);
    output.write((const uint8_t*)buf, len);
    anyWritten = true;
  }
  if (!anyWritten) {
    output.print("(no events)\n");
  }
}

// ============ ПОТОЧНЫЙ ГЕНЕРАТОР ТЕКСТА ЖУРНАЛА (chunked) ============

EventLogTextStreamer::EventLogTextStreamer(int maxEvents)
    : maxEvents_(maxEvents), total_(0), start_(0), next_(0),
      initialized_(false), wroteAny_(false), lineLen_(0), linePos_(0) {}

void EventLogTextStreamer::initIfNeeded() {
  if (initialized_) return;
  initialized_ = true;
  extern uint8_t eventLogIndex;
  total_ = getEventLogCount();
  // Старейший элемент кольцевого буфера
  start_ = (total_ < EVENT_LOG_BUFFER_SIZE) ? 0 : eventLogIndex;
  int first = 0;
  if (maxEvents_ > 0 && total_ > maxEvents_) {
    first = total_ - maxEvents_;  // отдаём только последние maxEvents_ событий
  }
  next_ = first;
  lineLen_ = 0;
  linePos_ = 0;
}

size_t EventLogTextStreamer::fill(uint8_t* buffer, size_t maxLen) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  LogLockGuard _ll;
  initIfNeeded();

  size_t written = 0;
  while (written < maxLen) {
    if (linePos_ >= lineLen_) {
      // Нужно сформировать следующую строку
      if (next_ < total_) {
        int idx = (start_ + next_) % EVENT_LOG_BUFFER_SIZE;
        EventLog& e = eventLogs[idx];
        next_++;
        if (e.eventType == 0) continue;  // пропускаем пустые слоты
        char desc[80];
        getEventTypeLong(e.level, e.eventType, e.eventParam, desc, sizeof(desc));
        lineLen_ = snprintf(line_, sizeof(line_),
            "%02d.%02d.%04d %02d:%02d - type:%02d param:%u lvl:%d - %s\n",
            e.day, e.month, e.year, e.hour, e.minute,
            e.eventType, e.eventParam, (int)e.level, desc);
        // snprintf возвращает длину, которая БЫЛА БЫ записана; обрезаем по факту
        if (lineLen_ < 0) lineLen_ = 0;
        if (lineLen_ > (int)sizeof(line_) - 1) lineLen_ = (int)sizeof(line_) - 1;
        linePos_ = 0;
        wroteAny_ = true;
      } else if (!wroteAny_) {
        const char* none = "(no events)\n";
        size_t n = strlen(none);
        if (n > sizeof(line_)) n = sizeof(line_);
        memcpy(line_, none, n);
        lineLen_ = (int)n;
        linePos_ = 0;
        wroteAny_ = true;
      } else {
        break;  // данные закончились
      }
    }

    size_t avail = (size_t)(lineLen_ - linePos_);
    size_t room = maxLen - written;
    size_t n = (avail < room) ? avail : room;
    if (n == 0) break;
    memcpy(buffer + written, line_ + linePos_, n);
    linePos_ += (int)n;
    written += n;
  }
  return written;
}

/// Получает количество событий (обертка для совместимости)
int getEventCount() {
  return getEventLogCount();
}

/// Копирует n-ое событие в хронологическом порядке (0=oldest, N-1=newest) в out.
/// Возвращает копию по значению, а не указатель в кольцо: вызывающий читает поля
/// уже после снятия мьютекса, и параллельная запись saveEventLog могла бы затереть
/// слот прямо между возвратом указателя и чтением полей.
bool getEventByIndexSimple(int index, EventLog& out) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex; // next write position

  LogLockGuard _ll;
  int total = getEventLogCount();
  if (index < 0 || index >= total) return false;

  // Если буфер ещё не заполнился полностью — записи упакованы в [0..total-1]
  int start = (total < EVENT_LOG_BUFFER_SIZE) ? 0 : eventLogIndex; // старейший элемент

  int storageIndex = (start + index) % EVENT_LOG_BUFFER_SIZE;
  // На всякий случай: если слот пустой — ищем ближайшую непустую запись.
  if (eventLogs[storageIndex].eventType == 0) {
    int i = storageIndex;
    bool found = false;
    for (int k = 0; k < EVENT_LOG_BUFFER_SIZE; ++k) {
      if (eventLogs[i].eventType != 0) { storageIndex = i; found = true; break; }
      i = (i + 1) % EVENT_LOG_BUFFER_SIZE;
    }
    if (!found) return false;
  }
  out = eventLogs[storageIndex];
  return true;
}

// ============ ФИЛЬТРАЦИЯ СОБЫТИЙ ============

/// Фильтрует события по кодам
int filterEventsByCode(uint16_t eventCode, int* outIndices, int maxCount) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern int filteredEventCount;
  extern int filteredEventIndices[EVENT_LOG_BUFFER_SIZE];
  
  LogLockGuard _ll;
  filteredEventCount = 0;
  
  for (int i = 0; i < EVENT_LOG_BUFFER_SIZE && filteredEventCount < maxCount; i++) {
    if (eventLogs[i].eventType == (uint8_t)eventCode) {
      filteredEventIndices[filteredEventCount] = i;
      filteredEventCount++;
    }
  }
  
  if (outIndices) {
    memcpy(outIndices, filteredEventIndices, filteredEventCount * sizeof(int));
  }
  
  return filteredEventCount;
}

/// Получает текст события по его коду
const char* getEventText(uint16_t eventCode) {
  // Final behavior: keep event log text in English only.
  switch(eventCode) {
    case EVENT_FILTER_WASH_START: return "Filter wash started";
    case EVENT_EMERGENCY:          return "Emergency triggered";
    case EVENT_SYSTEM_START:       return "System started";
    case EVENT_SYSTEM_STOP:        return "System stopped";
    case EVENT_STATS_CLEAR:        return "Statistics cleared";
    case EVENT_SETTINGS_CHANGE:    return "Settings changed";
    case EVENT_SYSTEM_STATE_CHANGE:return "State change";
    case EVENT_MANUAL_OPERATION:   return "Manual operation";
    case EVENT_MENU_ACTION:        return "Menu action";
    case EVENT_WATCHDOG_RESET:     return "Watchdog reset";
    case EVENT_RTC_LOST_POWER:     return "RTC lost power";
    case EVENT_SENSOR_ERROR:       return "Sensor error";
    case EVENT_UNEXPECTED_STATE_CHANGE:
                                  return "Unexpected state change";
    case EVENT_RUNTIME_STATE_RESTORED:
                                  return "Runtime state restored";
    case EVENT_WATER_RETREATMENT:  return "Untreated water - treatment restarted";
    case EVENT_RUNTIME_RESTORE_REPEATED:
                                  return "Repeated power-loss restores";
    case EVENT_WIFI_CONNECTED:     return "Wi-Fi connected";
    case EVENT_WIFI_AP_STARTED:    return "Wi-Fi AP started";
    case EVENT_WIFI_AP_STOPPED:    return "Wi-Fi AP stopped";
    case EVENT_BACKWASH_DRY_RUN:   return "Backwash dry run detected";
    case EVENT_MQTT_DISCONNECTED:  return "MQTT disconnected";
    case EVENT_MQTT_CONNECTED:     return "MQTT connected";
    case EVENT_WIFI_DISCONNECTED:  return "Wi-Fi disconnected";
    // Новые типы событий (добавлены при расширении диагностики):
    // сухой ход насосов, синхронизация времени по NTP, смена часового пояса,
    // слабый сигнал Wi-Fi — используются в журнале и push-уведомлениях.
    case EVENT_PUMP1_DRYRUN:       return "Pump1 dry run";
    case EVENT_PUMP2_DRYRUN:       return "Pump2 dry run";
    case EVENT_NTP_SYNC_SUCCESS:   return "NTP sync success";
    case EVENT_NTP_SYNC_FAILED:    return "NTP sync failed";
    case EVENT_TIMEZONE_CHANGED:   return "Timezone changed";
    case EVENT_WIFI_WEAK_SIGNAL:   return "Wi-Fi weak signal";
    case EVENT_RESET_REASON:       return "Reset reason";
    case EVENT_DEVICE_REBOOT:      return "Device reboot";
    case EVENT_SD_ERROR:           return "SD card error";
    case EVENT_TIME_JUMP:          return "Time jump detected";
    case EVENT_TIME_CHECKPOINT_RESTORED: return "Time restored from checkpoint";
    case EVENT_RTC_SANITY_FAIL:    return "RTC sanity check failed";
    // Локальное OTA-обновление прошивки (веб/SD)
    case EVENT_FIRMWARE_UPDATE_START:   return "Firmware update started";
    case EVENT_FIRMWARE_UPDATE_SUCCESS: return "Firmware update success";
    case EVENT_FIRMWARE_UPDATE_FAIL:    return "Firmware update failed";
    default:                       return "Unknown event";
  }
}

// ============ КАТЕГОРИИ (ГРУППЫ) СОБЫТИЙ ============

/// Определяет группу события по его типу. Группы помогают персоналу
/// ориентироваться в журнале и фильтровать его по смыслу.
EventCategory getEventCategory(uint8_t eventType) {
  switch (eventType) {
    // Автоматика (технологический процесс обработки воды)
    case EVENT_SYSTEM_STATE_CHANGE:
    case EVENT_FILTER_WASH_START:
    case EVENT_WATER_RETREATMENT:
    case EVENT_BACKWASH_DRY_RUN:
    case EVENT_RUNTIME_STATE_RESTORED:
    case EVENT_RUNTIME_RESTORE_REPEATED:
    case EVENT_PUMP1_DRYRUN:
    case EVENT_PUMP2_DRYRUN:
      return CAT_AUTOMATION;

    // Сеть и связь
    case EVENT_WIFI_CONNECTED:
    case EVENT_WIFI_DISCONNECTED:
    case EVENT_WIFI_AP_STARTED:
    case EVENT_WIFI_AP_STOPPED:
    case EVENT_WIFI_WEAK_SIGNAL:
    case EVENT_MQTT_CONNECTED:
    case EVENT_MQTT_DISCONNECTED:
    case EVENT_NTP_SYNC_SUCCESS:
    case EVENT_NTP_SYNC_FAILED:
    case EVENT_TIMEZONE_CHANGED:
      return CAT_NETWORK;

    // Аварии и ошибки
    case EVENT_EMERGENCY:
    case EVENT_SENSOR_ERROR:
      return CAT_ALARM;

    // Системные события (по умолчанию)
    default:
      return CAT_SYSTEM;
  }
}

/// Возвращает текстовый тег группы, например "[NET]"
const char* getEventCategoryTag(uint8_t eventType) {
  switch (getEventCategory(eventType)) {
    case CAT_AUTOMATION: return "[AUTO]";
    case CAT_NETWORK:    return "[NET]";
    case CAT_ALARM:      return "[ALRM]";
    case CAT_SYSTEM:
    default:             return "[SYS]";
  }
}

/// Возвращает читаемое имя группы, например "Network"
const char* getEventCategoryName(uint8_t eventType) {
  switch (getEventCategory(eventType)) {
    case CAT_AUTOMATION: return "Automation";
    case CAT_NETWORK:    return "Network";
    case CAT_ALARM:      return "Alarm";
    case CAT_SYSTEM:
    default:             return "System";
  }
}

/// Получить краткое описание события
void getEventTypeShort(LogLevel level, uint8_t eventType, uint16_t param, char* buffer, uint8_t size) {
  if (!buffer || size == 0) return;
  
  // Префикс уровня
  const char* levelPrefix = "";
  switch (level) {
    case LOG_DEBUG: levelPrefix = "[D] "; break;
    case LOG_INFO: levelPrefix = "[I] "; break;
    case LOG_WARNING: levelPrefix = "[W] "; break;
    case LOG_ERROR: levelPrefix = "[E] "; break;
  }
  
  const char* text = getEventText(eventType);
  char temp[32];
  if (eventType == EVENT_SYSTEM_STATE_CHANGE) {
    char stateDesc[16];
    getStateDescription(param, stateDesc, sizeof(stateDesc));
    snprintf(temp, sizeof(temp), "%s%s", levelPrefix, stateDesc);
  } else {
    snprintf(temp, sizeof(temp), "%s%s", levelPrefix, text);
  }
  strncpy(buffer, temp, size - 1);
  buffer[size - 1] = '\0';
}

/// Получить развернутое описание события
// Convert numeric source to human text
static const char* getLogSourceString(LogSource src) {
  switch (src) {
    case SRC_WEB: return "[web]";
    case SRC_MQTT: return "[mqtt]";
    case SRC_BUTTON: return "[button]";
    case SRC_SYSTEM: return "[system]";
    default: return "";
  }
}

void getEventTypeLong(LogLevel level, uint8_t eventType, uint16_t param, char* buffer, uint8_t size) {
  if (!buffer || size == 0) return;
  // Начинаем с группового тега, затем короткое описание с префиксом уровня,
  // например "[NET] [I] Wi-Fi connected".
  char shortDesc[48];
  getEventTypeShort(level, eventType, param, shortDesc, sizeof(shortDesc));
  snprintf(buffer, size, "%s %s", getEventCategoryTag(eventType), shortDesc);
  // Append parameter details for certain events
  char extra[80] = "";
  switch(eventType) {
    case EVENT_SYSTEM_STATE_CHANGE: {
      char stateDesc[24];
      getStateDescription(param, stateDesc, sizeof(stateDesc));
      snprintf(extra, sizeof(extra), "; state=%s", stateDesc);
      break;
    }
    case EVENT_MANUAL_OPERATION: {
      char opDesc[32];
      getManualOperationDescription(param, opDesc, sizeof(opDesc));
      snprintf(extra, sizeof(extra), "; op=%s", opDesc);
      break;
    }
    case EVENT_SENSOR_ERROR: {
      snprintf(extra, sizeof(extra), "; code=%u", (unsigned)param);
      break;
    }
    case EVENT_SETTINGS_CHANGE: {
      // param может содержать код настройки, но при общих системных изменениях
      // равен SETTING_GENERIC — тогда конкретное описание не выводим (иначе
      // param=0 ошибочно отображался как "Settling").
      if (param != SETTING_GENERIC && param <= SETTING_TIMER_BACKWASH) {
        char setDesc[32];
        getSettingDescription(param, setDesc, sizeof(setDesc));
        snprintf(extra, sizeof(extra), "; %s", setDesc);
      }
      break;
    }
    // Параметрические расшифровки для новых событий (добавлены сегодня):
    // для каждого типа выводим дополнительную интерпретацию значения param.
    case EVENT_EMERGENCY: {
      // param==1 -> manually reset, otherwise -> triggered
      snprintf(extra, sizeof(extra), "; %s", (param == 1) ? "reset" : "triggered");
      break;
    }
    case EVENT_PUMP1_DRYRUN:
    case EVENT_PUMP2_DRYRUN: {
      // param хранит разницу уровней/давлений, вызвавшую сухой ход
      snprintf(extra, sizeof(extra), "; delta=%u", (unsigned)param);
      break;
    }
    case EVENT_NTP_SYNC_SUCCESS: {
      // param закодирован как (таймзона + 128) — показываем UTC+/-N
      snprintf(extra, sizeof(extra), "; tz=UTC%+d", (int)param - 128);
      break;
    }
    case EVENT_NTP_SYNC_FAILED: {
      // param содержит число неудачных попыток синхронизации
      snprintf(extra, sizeof(extra), "; attempts=%u", (unsigned)param);
      break;
    }
    case EVENT_MQTT_CONNECTED: {
      // param содержит длительность простоя связи в минутах
      snprintf(extra, sizeof(extra), "; downtime=%um", (unsigned)param);
      break;
    }
    case EVENT_TIMEZONE_CHANGED: {
      // param закодирован как (таймзона + 128) — показываем UTC+/-N
      snprintf(extra, sizeof(extra), "; tz=UTC%+d", (int)param - 128);
      break;
    }
    case EVENT_WIFI_WEAK_SIGNAL: {
      // param интерпретируется как знаковый RSSI (dBm)
      snprintf(extra, sizeof(extra), "; rssi=%d dBm", (int)(int8_t)param);
      break;
    }
    case EVENT_RUNTIME_STATE_RESTORED: {
      // param содержит восстановленное после перезагрузки состояние системы
      char stateDesc[24];
      getStateDescription(param, stateDesc, sizeof(stateDesc));
      snprintf(extra, sizeof(extra), "; state=%s", stateDesc);
      break;
    }
    case EVENT_RUNTIME_RESTORE_REPEATED: {
      // param содержит накопленное количество восстановлений после сбоев питания
      snprintf(extra, sizeof(extra), "; count=%u", (unsigned)param);
      break;
    }
    case EVENT_RESET_REASON: {
      // param содержит код esp_reset_reason_t — расшифровываем в класс сброса
      const char* rtxt = "unknown";
      switch ((esp_reset_reason_t)param) {
        case ESP_RST_POWERON:   rtxt = "power-on";  break;
        case ESP_RST_EXT:       rtxt = "external";  break;
        case ESP_RST_SW:        rtxt = "software";  break;
        case ESP_RST_PANIC:     rtxt = "panic";     break;
        case ESP_RST_INT_WDT:   rtxt = "int-wdt";   break;
        case ESP_RST_TASK_WDT:  rtxt = "task-wdt";  break;
        case ESP_RST_WDT:       rtxt = "wdt";       break;
        case ESP_RST_DEEPSLEEP: rtxt = "deepsleep"; break;
        case ESP_RST_BROWNOUT:  rtxt = "brownout";  break;
        case ESP_RST_SDIO:      rtxt = "sdio";      break;
        default: break;
      }
      snprintf(extra, sizeof(extra), "; %s", rtxt);
      break;
    }
    default:
      break;
  }
  if (extra[0] != '\0') {
    strncat(buffer, extra, size - strlen(buffer) - 1);
  }
  // append source if available (additionalInfo handled externally when calling)
  // user of this function should append source separately if they want
}

/// Описание типа события
void getEventTypeDescription(uint8_t eventType, char* buffer, uint8_t size) {
  getEventTypeShort(LOG_INFO, eventType, 0, buffer, size);
}

/// Описание состояния системы
void getStateDescription(uint8_t state, char* buffer, uint8_t size) {
  if (!buffer || size == 0) return;
  const char* text = "Unknown";
  switch (state) {
    case STATE_IDLE: text = "Idle"; break;
    case STATE_FILLING_TANK1: text = "Filling"; break;
    case STATE_OZONATION: text = "Ozonation"; break;
    case STATE_AERATION: text = "Aeration"; break;
    case STATE_SETTLING: text = "Settling"; break;
    case STATE_FILTRATION: text = "Filtration"; break;
    case STATE_BACKWASH: text = "Backwash"; break;
    default: text = "Unknown"; break;
  }
  strncpy(buffer, text, size - 1);
  buffer[size - 1] = '\0';
}

/// Описание типа настройки
void getSettingDescription(uint8_t settingType, char* buffer, uint8_t size) {
  if (!buffer || size == 0) return;
  const char* text = "Setting";
  switch (settingType) {
    case SETTING_TIMER_SETLING: text = "Settling"; break;
    case SETTING_TIMER_AERATION: text = "Aeration"; break;
    case SETTING_TIMER_OZONATION: text = "Ozonation"; break;
    case SETTING_TIMER_FILTER_WASH: text = "Filter Wash"; break;
    case SETTING_TIMER_BACKLIGHT: text = "Backlight"; break;
    case SETTING_FILTER_PERIOD: text = "Filter Period"; break;
    case SETTING_TANK1_MIN: text = "Tank1 Min"; break;
    case SETTING_TANK1_MAX: text = "Tank1 Max"; break;
    case SETTING_TANK2_MIN: text = "Tank2 Min"; break;
    case SETTING_TANK2_MAX: text = "Tank2 Max"; break;
    case SETTING_SCHEDULE_START:  text = "Schedule Start"; break;
    case SETTING_SCHEDULE_END:    text = "Schedule End"; break;
    case SETTING_SCHEDULE_TOGGLE: text = "Schedule"; break;
    case SETTING_NIGHT_START:     text = "Night Start"; break;
    case SETTING_NIGHT_END:       text = "Night End"; break;
    case SETTING_NIGHT_TOGGLE:    text = "Night Mode"; break;
    case SETTING_RTC_DATE:        text = "RTC Date"; break;
    case SETTING_RTC_TIME:        text = "RTC Time"; break;
    case SETTING_TIMER_FILLING:   text = "Filling"; break;
    case SETTING_TIMER_FILTRATION:text = "Filtration"; break;
    case SETTING_PUMP_DRY_TIMEOUT:text = "Pump Dry Timeout"; break;
    case SETTING_PUMP_MIN_DELTA:  text = "Pump Min Delta"; break;
    case SETTING_PUMP_DRY_CONSEC: text = "Pump Dry Checks"; break;
    case SETTING_WATCHDOG_TOGGLE: text = "Watchdog"; break;
    case SETTING_TIMER_BACKWASH:  text = "Backwash"; break;
    default: text = "Unknown"; break;
  }
  strncpy(buffer, text, size - 1);
  buffer[size - 1] = '\0';
}

/// Описание ручной операции
void getManualOperationDescription(uint8_t operation, char* buffer, uint8_t size) {
  if (!buffer || size == 0) return;
  const char* text = "Unknown";
  switch (operation) {
    // operation==0 означает ручной сброс аварии (добавлено сегодня)
    case 0: text = "Emergency reset"; break;
    case MANUAL_PUMP1_ON:  text = "Pump1 ON"; break;
    case MANUAL_PUMP1_OFF: text = "Pump1 OFF"; break;
    case MANUAL_PUMP2_ON:  text = "Pump2 ON"; break;
    case MANUAL_PUMP2_OFF: text = "Pump2 OFF"; break;
    case MANUAL_AERATION_ON:  text = "Aeration ON"; break;
    case MANUAL_AERATION_OFF: text = "Aeration OFF"; break;
    case MANUAL_OZONE_ON:  text = "Ozone ON"; break;
    case MANUAL_OZONE_OFF: text = "Ozone OFF"; break;
    case MANUAL_FILTER_ON:  text = "Filter ON"; break;
    case MANUAL_FILTER_OFF: text = "Filter OFF"; break;
    case MANUAL_BACKWASH_ON:  text = "Backwash ON"; break;
    case MANUAL_BACKWASH_OFF: text = "Backwash OFF"; break;
    // Команды переключения режимов и признак отклонённой команды
    // в автоматическом режиме (добавлены сегодня).
    case MANUAL_SET_AUTOMATIC: text = "Set Automatic mode"; break;
    case MANUAL_SET_MANUAL:    text = "Set Manual mode"; break;
    case MANUAL_COMMAND_REJECTED_AUTO: text = "Rejected (not manual mode)"; break;
    default: text = "Unknown"; break;
  }
  strncpy(buffer, text, size - 1);
  buffer[size - 1] = '\0';
}

// ============ ПРОВЕРКА И ОЧИСТКА ============

/// Проверяет и удаляет старые логи (если нужно)
void checkAndCleanOldLogs() {
  // Очищаем логи старше 30 дней, но не чаще 1 раза в 6 часов
  static unsigned long lastCleanup = 0;
  const unsigned long cleanupInterval = 6UL * 60UL * 60UL * 1000UL; // 6 часов

  unsigned long now = millis();
  if (lastCleanup == 0 || (now - lastCleanup) >= cleanupInterval) {
    lastCleanup = now;
    deleteOldEventLogs(30 * 24 * 3600UL);
  }
}

// `printEventLogs()` and `exportEventLogsCSV()` removed — use `exportEventsAsText()` or SPIFFS export utilities.


// Возвращает время последнего события указанного типа и параметра
// Ищет от конца к началу и заполняет hour/minute
bool getLastEventTime(uint8_t eventType, uint16_t param, uint8_t &hour, uint8_t &minute) {
  int total = getEventCount();
  for (int i = total - 1; i >= 0; --i) {
    EventLog ev;
    if (!getEventByIndexSimple(i, ev)) continue;
    if (ev.eventType == eventType && ev.eventParam == param) {
      hour = ev.hour;
      minute = ev.minute;
      return true;
    }
  }
  return false;
}

// ============ ОТОБРАЖЕНИЕ НА LCD ============

/// Отображение одной записи в списке (стандартный формат)
void displayEventList(int currentIndex, int totalEvents) {
  extern SafeLCD lcd;
  // Map display index (0 = newest) to storage index (0 = oldest)
  int mappedIndex = (totalEvents > 0) ? (totalEvents - 1 - currentIndex) : currentIndex;
  EventLog event;
  if (!getEventByIndexSimple(mappedIndex, event)) return;
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Event ");
  lcd.print(currentIndex + 1);
  lcd.print("/");
  lcd.print(totalEvents);

  char eventDesc[20];
  getEventTypeShort(event.level, event.eventType, event.eventParam, eventDesc, sizeof(eventDesc));
  lcd.setCursor(0, 1);
  lcd.print(eventDesc);

  // Show time on line 2 (HH:MM) and date on line 3 (DD.MM)
  lcd.setCursor(0, 2);
  if (event.eventType != 0) {
    if (event.hour < 10) lcd.print('0');
    lcd.print(event.hour);
    lcd.print(":");
    if (event.minute < 10) lcd.print('0');
    lcd.print(event.minute);
  } else {
    lcd.print("No data");
  }

  lcd.setCursor(0, 3);
  if (event.eventType != 0) {
    if (event.day < 10) lcd.print('0');
    lcd.print(event.day); lcd.print('.');
    if (event.month < 10) lcd.print('0');
    lcd.print(event.month);
  } else {
    for (int i = 0; i < 5; ++i) lcd.print(' ');
  }
}

/// Отображение деталей события
void displayEventDetails(int eventIndex, int totalEvents) {
  extern SafeLCD lcd;
  // Map display index (0 = newest) to storage index
  int mappedIndex = (totalEvents > 0) ? (totalEvents - 1 - eventIndex) : eventIndex;
  EventLog event;
  if (!getEventByIndexSimple(mappedIndex, event)) return;

  lcd.clear();
  // Line 0: date DD.MM.YYYY
  lcd.setCursor(0, 0);
  if (event.day < 10) lcd.print('0');
  lcd.print(event.day); lcd.print('.');
  if (event.month < 10) lcd.print('0');
  lcd.print(event.month); lcd.print('.');
  lcd.print(event.year);

  // Line 1: time HH:MM
  lcd.setCursor(0, 1);
  if (event.hour < 10) lcd.print('0');
  lcd.print(event.hour);
  lcd.print(':');
  if (event.minute < 10) lcd.print('0');
  lcd.print(event.minute);

  // Line 2: event name (possibly truncated)
  lcd.setCursor(0, 2);
  {
    String txt = getEventText(event.eventType);
    if (txt.length() > 20) txt = txt.substring(0, 20);
    lcd.print(txt);
    for (int i = txt.length(); i < 20; ++i) lcd.print(' ');
  }

  // Line 3: code and importance (level)
  lcd.setCursor(0, 3);
  char buf[21];
  // Format level label as [D]/[I]/[W]/[E]
  char levelLabel[4] = "[ ]";
  switch (event.level) {
    case LOG_DEBUG: levelLabel[1] = 'D'; break;
    case LOG_INFO: levelLabel[1] = 'I'; break;
    case LOG_WARNING: levelLabel[1] = 'W'; break;
    case LOG_ERROR: levelLabel[1] = 'E'; break;
    default: levelLabel[1] = ' '; break;
  }
  snprintf(buf, sizeof(buf), "Code:%03d %s", event.eventType, levelLabel);
  lcd.print(buf);
  for (int i = strlen(buf); i < 20; ++i) lcd.print(' ');
}

// Простой браузер логов (использует энкодер)
void eventLogBrowser(int totalEvents) {
  extern SafeLCD lcd;
  if (totalEvents <= 0) return;

  int currentIndex = 0;
  int lastIndex = -1;
  unsigned long viewStart = millis();

  // Если кнопка всё ещё нажата (например, от входа в меню), дождёмся отпускания
  unsigned long waitStart = millis();
  while (digitalRead(pinSW) == LOW) {
    if (millis() - waitStart > 1000) break; // не вешаемся, если долго держат
    delay(10);
  }
  delay(50); // небольшая стабилизация после отпускания

  while (true) {
    WDT_RESET();
    // Таймаут 10 минут
    if (millis() - viewStart > 10UL * 60UL * 1000UL) break;

    int delta = readEncoderDelta();
    if (delta != 0) {
      currentIndex += delta;
      if (currentIndex < 0) currentIndex = 0;
      if (currentIndex >= totalEvents) currentIndex = totalEvents - 1;
      lastIndex = -1; // форсировать перерисовку
    }
    if (currentIndex != lastIndex) {
      displayEventList(currentIndex, totalEvents);
      lastIndex = currentIndex;
    }

    // Обрабатываем только новое нажатие (переход HIGH->LOW), игнорируя удержание
    static bool prevButtonHigh = true;
    bool currButtonLow = (digitalRead(pinSW) == LOW);
    if (currButtonLow && prevButtonHigh) {
      // Новое падение — начало нажатия
      unsigned long pressStart = millis();
      while (digitalRead(pinSW) == LOW) {
        WDT_RESET();
        if (millis() - pressStart > 700) {
          // Долгое удержание — дождаться отпускания и выйти
          while (digitalRead(pinSW) == LOW) {
            delay(10);
          }
          extern volatile bool encoderButtonPressed;
          encoderButtonPressed = false;
          return; // выход из браузера
        }
        delay(10);
      }
      // Короткое нажатие — показать детали
      {
        extern volatile bool encoderButtonPressed;
        encoderButtonPressed = false;
      }
          displayEventDetails(currentIndex, totalEvents);

      // Ждём явного нажатия кнопки для выхода из детального просмотра
      unsigned long waitStart = millis();
      while (true) {
        WDT_RESET();
        if (digitalRead(pinSW) == LOW) {
          // Ожидаем отпускания кнопки
          unsigned long pressStart = millis();
          while (digitalRead(pinSW) == LOW) {
            WDT_RESET();
            // Защита от залипания - 10 секунд
            if (millis() - pressStart > 10000) break;
            delay(10);
          }
          break; // Возврат в список
        }
        // Защита: если прошло очень много времени (10 минут), выходим автоматом
        if (millis() - waitStart > 10UL * 60UL * 1000UL) break;
        delay(50);
      }
      lastIndex = -1; // обновить список после возврата
    }
    prevButtonHigh = !currButtonLow;

    delay(50);
  }
}










