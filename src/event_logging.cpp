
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

// helper to determine whether we should write/read logs from SD card
static bool logsOnSD() {
    extern bool sdPresent;
    return sdPresent;
}


/**
 * @file event_logging.cpp
 * @brief Реализация логирования событий (RAM + SD-карта)
 * @details Функции сохранения, чтения и управления событиями
 */

#include <Arduino.h>
#include "event_logging.h"
#include "config.h"
#include "structures.h"
// Web UI assets are stored in LittleFS; logs themselves are stored on SD
// when a card is present. When no card is installed, logs stay in the RAM
// ring buffer and are published over MQTT.
// removed SPIFFS-specific code
#include <SD.h>
#include "menu.h"
#include "display.h"
#include "encoder.h"

// forward declarations
static const char* getLogSourceString(LogSource src);

// ============ ИНИЦИАЛИЗАЦИЯ ФАЙЛОВОЙ СИСТЕМЫ ============

/// Инициализирует файловую систему (LittleFS)
// attempt to convert any old binary-format log file to new text format
void migrateOldBinaryLog() {
    SdLockGuard _sd;
    const char *path = "/events.log";
    // pick filesystem based on card presence
    File f;
    if (logsOnSD()) {
      f = SD.open(path, "r");
    } else {
// removed SPIFFS-specific code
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
                } else {
// removed SPIFFS-specific code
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
                } else {
// removed SPIFFS-specific code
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

void initSPIFFS() {
  // still initialise SPIFFS because we serve UI pages from it; we no longer
  // create or touch the events.log here when an SD card is available.
// removed SPIFFS-specific code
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

  bool ok = false;
  File f = SD.open("/events.log", FILE_APPEND);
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
  } else if (sdLogWriteErrors >= SD_LOG_MAX_ERRORS) {
    sdPresent = false;
    sdLogBuffer = "";
    Serial.println("[SD] too many errors, disabling SD");
  }
}

// ============ СОХРАНЕНИЕ СОБЫТИЙ ============

// Монотонная версия журнала: инкрементируется при каждом новом событии.
// Читается веб-сервером (getLogVersion) для push-уведомления WS-клиентов.
static volatile uint32_t s_logVersion = 0;

uint32_t getLogVersion() { return s_logVersion; }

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
  
  // Сохраняем в ОЗУ буфер (циклический)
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
  eventLogs[eventLogIndex] = entry;
  int savedIndex = eventLogIndex;
  eventLogIndex = (eventLogIndex + 1) % EVENT_LOG_BUFFER_SIZE;
  s_logVersion++;  // сигнал WS-клиентам о новом событии

  // Debug: log to Serial that we saved to RAM
  Serial.printf("[EventLog] saved to RAM idx=%d type=%d level=%d param=%u src=%u\n", savedIndex, eventType, level, (unsigned int)param, additionalInfo);

  // Determine whether logging should be persistent based on the filter
  extern Preferences preferences;
  uint32_t filterMask = preferences.getULong(PREF_KEY_LOG_FILTER, (uint32_t)PREF_KEY_LOG_FILTER_DEFAULT);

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
    // Дедупликация по факту смены события (edge-triggered): подавляем подряд
    // идущие одинаковые события независимо от времени. Первое событие пишем
    // полностью, последующие повторы только считаем; сводка о повторах
    // записывается перед следующим отличающимся событием.
    if (entry.eventType == lastPersisted.eventType &&
        entry.eventParam == lastPersisted.eventParam &&
        entry.level == lastPersisted.level &&
        entry.additionalInfo == lastPersisted.additionalInfo) {
      repeatCount++;
      return; // skip writing duplicate
    }

    // if we had repeats, append a summary line to the SD buffer first
    if (repeatCount > 0) {
      char rpt[100];
      int rlen = snprintf(rpt, sizeof(rpt), "(previous event repeated %u times)\n", repeatCount);
      if (logsOnSD()) {
        sdLogBuffer.concat(rpt, rlen);
        if (sdLogBuffer.length() >= SD_LOG_FLUSH_BYTES) flushEventLogsToSD(true);
      }
      repeatCount = 0;
    }
    // produce a descriptive string for the event
    char desc[80];
    getEventTypeLong(level, eventType, param, desc, sizeof(desc));

    // write a human-readable line including the description
    char buf[EVENT_LOG_LINE_LEN];
    int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d:%02d - type:%02d param:%u lvl:%d - %s",
                       entry.day, entry.month, entry.year,
                       entry.hour, entry.minute, now.second(),
                       entry.eventType, entry.eventParam, (int)entry.level,
                       desc);
    // append source if we've encoded one in additionalInfo
    if (additionalInfo != SRC_NONE && additionalInfo <= SRC_SYSTEM) {
      const char* srcStr = getLogSourceString((LogSource)additionalInfo);
      len += snprintf(buf + len, sizeof(buf) - len, " %s", srcStr);
    }
    // finish line break
    if (len < (int)sizeof(buf) - 1) {
      buf[len++] = '\n';
      buf[len] = '\0';
    }
    bool written = false;
    if (logsOnSD()) {
      // Батчевая запись: строка копится в ОЗУ и сбрасывается пакетом.
      // Периодический сброс по таймауту выполняет flushEventLogsToSD() из loop().
      sdLogBuffer.concat(buf, len);
      if (sdLogBuffer.length() >= SD_LOG_FLUSH_BYTES) {
        flushEventLogsToSD(true);   // рекурсивный SD-мьютекс — безопасно
      }
      written = true;
    }
    if (!written) {
      // SPIFFS support dropped: nothing more we can do
      Serial.printf("[ERROR] Failed to save event %d\n", eventType);
    }

    // Запоминаем последнее записанное событие для дедупликации повторов
    lastPersisted = entry;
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
// removed SPIFFS-specific code
  }
}

// Export/rotation helpers consolidated later in this file (keep single implementations)

// ============ ЗАГРУЗКА СОБЫТИЙ ============

/// Загружает события с SD в ОЗУ-буфер
/// Helper to parse a text line into an EventLog struct.
/// Handles two formats:
///   DD.MM.YYYY HH:MM - type:XX param:XX lvl:X ...   (without seconds, from prune/deleteOld)
///   DD.MM.YYYY HH:MM:SS - type:XX param:XX lvl:X ... (with seconds, from saveEventLog)
static bool parseLogLine(const String &line, EventLog &out) {
    int d,m,y,h,mi,s,type,param,lvl;
    // Try with seconds first
    int scanned = sscanf(line.c_str(), "%d.%d.%d %d:%d:%d - type:%d param:%d lvl:%d",
                         &d,&m,&y,&h,&mi,&s,&type,&param,&lvl);
    if (scanned == 9) {
        // Format with seconds — parsed successfully
    } else {
        // Try without seconds
        scanned = sscanf(line.c_str(), "%d.%d.%d %d:%d - type:%d param:%d lvl:%d",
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
    return true;
}

void loadEventLogs() {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  
  File f;
  if (logsOnSD()) {
    f = SD.open("/events.log", "r");
  } else {
// removed SPIFFS-specific code
  }
  if (!f) return;

  int index = 0;
  while (f.available() && index < 200) {
    String line = f.readStringUntil('\n');
    if (line.length() == 0) continue;
    EventLog ev;
    if (parseLogLine(line, ev)) {
      eventLogs[index++] = ev;
    }
  }
  eventLogIndex = index % EVENT_LOG_BUFFER_SIZE;
  f.close();
}

// NOTE: after moving logs to SD we no longer need a generic SPIFFS->SD
// copy helper.  The only use of copyFileToSD was in exportLogsToSD, which is
// now reimplemented to rotate the SD logfile directly.  We'll keep this
// function around in case older code paths still refer to it but mark it
// deprecated.
static bool copyFileToSD(const char* spiffsPath, const char* sdPath) {
  // deprecated; behave like false
  (void)spiffsPath;
  (void)sdPath;
  return false;
}

/// Экспортирует активный журнал с SD в архив /logs/ и очищает /events.log.
bool exportLogsToSD() {
  SdLockGuard _sd;
  // Robustly archive the current text log to a dated file on SD card
  WDT_RESET();
  extern bool sdPresent;
  if (!sdPresent) {
    Serial.println("[SD] exportLogsToSD: sdPresent false");
    return false;
  }
  extern RTC_DS3231 rtc;
  DateTime now = rtc.now();
  char archiveName[80];
  // place archives under /logs directory with unique name (date + time)
  snprintf(archiveName, sizeof(archiveName), "/logs/events-%04d%02d%02d-%02d%02d%02d.log",
           now.year(), now.month(), now.day(), now.hour(), now.minute(), now.second());

  if (logsOnSD()) {
    // сначала сбрасываем буферизованные строки, чтобы архив был полным
    flushEventLogsToSD(true);

    // ensure archive directory exists
    if (!SD.exists("/logs")) {
      SD.mkdir("/logs");
    }

    // не перезаписываем существующий архив — подбираем уникальное имя
    if (SD.exists(archiveName)) {
      for (int suffix = 1; suffix < 1000 && SD.exists(archiveName); ++suffix) {
        snprintf(archiveName, sizeof(archiveName),
                 "/logs/events-%04d%02d%02d-%02d%02d%02d-%d.log",
                 now.year(), now.month(), now.day(),
                 now.hour(), now.minute(), now.second(), suffix);
      }
    }

    // open source log; if missing, just recreate an empty one and succeed
    File src = SD.open("/events.log", FILE_READ);
    if (!src) {
      File f = SD.open("/events.log", FILE_WRITE);
      if (f) f.close();
      return true;
    }

    // Проверка свободного места: не начинаем копирование при нехватке места
    {
      uint32_t freeBytes = getSdFreeBytes();
      size_t needed = src.size();
      if (freeBytes != 0 && freeBytes < needed + 4096) {
        Serial.printf("[SD] exportLogsToSD: not enough space (free=%u, need=%u)\n",
                      (unsigned)freeBytes, (unsigned)needed);
        src.close();
        return false;
      }
    }

    File dst = SD.open(archiveName, FILE_WRITE);
    if (!dst) {
      src.close();
      return false;
    }

    // copy in small chunks to avoid large RAM usage
    uint8_t buf[64];
    size_t n;
    while ((n = src.read(buf, sizeof(buf))) > 0) {
      if (dst.write(buf, n) != n) {
        src.close();
        dst.close();
        return false;
      }
    }
    src.close();
    dst.close();

    // clear the live log by recreating it empty
    File f = SD.open("/events.log", FILE_WRITE);
    if (f) f.close();
    sdLogBuffer = "";   // буфер уже сброшен, файл пересоздан пустым

    Serial.printf("[SD] exportLogsToSD -> ok, target=%s\n", archiveName);
    return true;
  } else {
    // no SPIFFS support; nothing to do
    return false;
  }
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

/// Удаляет все события из журнала
void clearEventLogs() {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  
  memset(eventLogs, 0, sizeof(eventLogs));
  eventLogIndex = 0;
  
  if (logsOnSD()) {
    SD.remove("/events.log");
    File f = SD.open("/events.log", "w");
    if (f) f.close();
    sdLogBuffer = "";   // сбрасываем буфер, файл пересоздан пустым
  }
}

/// Удаляет старые события (старше N дней)
void deleteOldEventLogs(uint32_t maxAgeSeconds) {
  SdLockGuard _sd;
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex;
  extern RTC_DS3231 rtc;

  DateTime now = rtc.now();

  EventLog filtered[EVENT_LOG_BUFFER_SIZE];
  int newCount = 0;

  for (int i = 0; i < EVENT_LOG_BUFFER_SIZE; i++) {
    if (eventLogs[i].eventType == 0) continue;

    DateTime eventTime(eventLogs[i].year,
                       eventLogs[i].month,
                       eventLogs[i].day,
                       eventLogs[i].hour,
                       eventLogs[i].minute,
                       0);

    uint32_t age = 0;
    if (now.unixtime() >= eventTime.unixtime()) {
      age = now.unixtime() - eventTime.unixtime();
    }

    if (age <= maxAgeSeconds) {
      if (newCount < EVENT_LOG_BUFFER_SIZE) {
        filtered[newCount++] = eventLogs[i];
      }
    }
  }

  memset(eventLogs, 0, sizeof(eventLogs));
  for (int i = 0; i < newCount; i++) {
    eventLogs[i] = filtered[i];
  }
  eventLogIndex = newCount % EVENT_LOG_BUFFER_SIZE;

  // rewrite persistent log in text format on appropriate medium
  if (logsOnSD()) {
    SD.remove("/events.log");
    File f = SD.open("/events.log", "w");
    if (f) {
      for (int i = 0; i < newCount; i++) {
        EventLog &e = eventLogs[i];
        char buf[128];
        int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d - type:%02d param:%u lvl:%d\n",
                           e.day, e.month, e.year, e.hour, e.minute,
                           e.eventType, e.eventParam, (int)e.level);
        f.write((uint8_t*)buf, len);
      }
      f.close();
    }
    sdLogBuffer = "";   // файл перезаписан из ОЗУ-буфера
  }
}

/// Получает количество событий в журнале
int getEventLogCount() {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  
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
/// Архивные файлы на SD также очищаются.
void pruneEventLogs(uint32_t maxAgeSeconds) {
  SdLockGuard _sd;
  // сначала RAM
  deleteOldEventLogs(maxAgeSeconds);
  int total = getEventLogCount();

  if (logsOnSD()) {
    SD.remove("/events.log");
    File f = SD.open("/events.log", "w");
    if (f) {
      for (int i = 0; i < total; i++) {
        EventLog *e = getEventByIndexSimple(i);
        if (!e) continue;
        char buf[128];
        int len = snprintf(buf, sizeof(buf), "%02d.%02d.%04d %02d:%02d - type:%02d param:%u lvl:%d\n",
                           e->day, e->month, e->year, e->hour, e->minute,
                           e->eventType, e->eventParam, (int)e->level);
        f.write((uint8_t*)buf, len);
      }
      f.close();
    }
    sdLogBuffer = "";   // файл перезаписан из ОЗУ-буфера
    // prune archives in both root and /logs (names: events-YYYYMMDD[-HHMMSS].log)
    pruneArchiveDir("/", maxAgeSeconds);
    pruneArchiveDir("/logs", maxAgeSeconds);
  }
}

/// Экспортирует весь журнал в читаемый текст (строки разделены \n)
/// Учитывает циклическую природу буфера eventLogs[EVENT_LOG_BUFFER_SIZE].
String exportEventsAsText() {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex; // next write position
  int total = getEventLogCount();
  
  // Pre-allocate to avoid heap fragmentation from repeated +=
  // Max possible size: 200 entries * ~160 bytes each = ~32KB
  String out;
  out.reserve(total * 160 + 64);

  // Добавляем заголовок с мета-информацией для диагностики
  char header[64];
  int headerLen = snprintf(header, sizeof(header),
    "# Events: %d | Buffer: %d/200\n", total, total);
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

/// Получает событие по индексу
EventLog* getEventLog(int index) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  
  if (index < 0 || index >= 200) {
    return NULL;
  }
  return &eventLogs[index];
}

/// Получает событие по индексу (возвращает n-ое событие в хронологическом порядке: 0=oldest, N-1=newest)
EventLog* getEventByIndexSimple(int index) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern uint8_t eventLogIndex; // next write position

  int total = getEventLogCount();
  if (index < 0 || index >= total) return NULL;

  // Если буфер ещё не заполнился полностью — записи упакованы в [0..total-1]
  int start = (total < EVENT_LOG_BUFFER_SIZE) ? 0 : eventLogIndex; // старейший элемент

  int storageIndex = (start + index) % EVENT_LOG_BUFFER_SIZE;
  // На всякий случай: если слот пустой — пытаемся найти ближайшую непустую запись
  if (eventLogs[storageIndex].eventType == 0) {
    // Ищем вперёд до тех пор, пока не найдём непустой слот
    int i = storageIndex;
    for (int k = 0; k < 200; ++k) {
      if (eventLogs[i].eventType != 0) return &eventLogs[i];
      i = (i + 1) % EVENT_LOG_BUFFER_SIZE;
    }
    return NULL;
  }
  return &eventLogs[storageIndex];
}

// ============ ФИЛЬТРАЦИЯ СОБЫТИЙ ============

/// Фильтрует события по кодам
int filterEventsByCode(uint16_t eventCode, int* outIndices, int maxCount) {
  extern EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
  extern int filteredEventCount;
  extern int filteredEventIndices[EVENT_LOG_BUFFER_SIZE];
  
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
    EventLog* ev = getEventByIndexSimple(i);
    if (!ev) continue;
    if (ev->eventType == eventType && ev->eventParam == param) {
      hour = ev->hour;
      minute = ev->minute;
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
  EventLog* event = getEventByIndexSimple(mappedIndex);
  lcd.clear();
  lcd.setCursor(0, 0);
  lcd.print("Event ");
  lcd.print(currentIndex + 1);
  lcd.print("/");
  lcd.print(totalEvents);

  char eventDesc[20];
  getEventTypeShort(event->level, event->eventType, event->eventParam, eventDesc, sizeof(eventDesc));
  lcd.setCursor(0, 1);
  lcd.print(eventDesc);

  // Show time on line 2 (HH:MM) and date on line 3 (DD.MM)
  lcd.setCursor(0, 2);
  if (event->eventType != 0) {
    if (event->hour < 10) lcd.print('0');
    lcd.print(event->hour);
    lcd.print(":");
    if (event->minute < 10) lcd.print('0');
    lcd.print(event->minute);
  } else {
    lcd.print("No data");
  }

  lcd.setCursor(0, 3);
  if (event->eventType != 0) {
    if (event->day < 10) lcd.print('0');
    lcd.print(event->day); lcd.print('.');
    if (event->month < 10) lcd.print('0');
    lcd.print(event->month);
  } else {
    for (int i = 0; i < 5; ++i) lcd.print(' ');
  }
}

/// Отображение деталей события
void displayEventDetails(int eventIndex, int totalEvents) {
  extern SafeLCD lcd;
  // Map display index (0 = newest) to storage index
  int mappedIndex = (totalEvents > 0) ? (totalEvents - 1 - eventIndex) : eventIndex;
  EventLog* event = getEventByIndexSimple(mappedIndex);
  if (!event) return;

  lcd.clear();
  // Line 0: date DD.MM.YYYY
  lcd.setCursor(0, 0);
  if (event->day < 10) lcd.print('0');
  lcd.print(event->day); lcd.print('.');
  if (event->month < 10) lcd.print('0');
  lcd.print(event->month); lcd.print('.');
  lcd.print(event->year);

  // Line 1: time HH:MM
  lcd.setCursor(0, 1);
  if (event->hour < 10) lcd.print('0');
  lcd.print(event->hour);
  lcd.print(':');
  if (event->minute < 10) lcd.print('0');
  lcd.print(event->minute);

  // Line 2: event name (possibly truncated)
  lcd.setCursor(0, 2);
  {
    String txt = getEventText(event->eventType);
    if (txt.length() > 20) txt = txt.substring(0, 20);
    lcd.print(txt);
    for (int i = txt.length(); i < 20; ++i) lcd.print(' ');
  }

  // Line 3: code and importance (level)
  lcd.setCursor(0, 3);
  char buf[21];
  // Format level label as [D]/[I]/[W]/[E]
  char levelLabel[4] = "[ ]";
  switch (event->level) {
    case LOG_DEBUG: levelLabel[1] = 'D'; break;
    case LOG_INFO: levelLabel[1] = 'I'; break;
    case LOG_WARNING: levelLabel[1] = 'W'; break;
    case LOG_ERROR: levelLabel[1] = 'E'; break;
    default: levelLabel[1] = ' '; break;
  }
  snprintf(buf, sizeof(buf), "Code:%03d %s", event->eventType, levelLabel);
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










