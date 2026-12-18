/**
 * @file timers.cpp
 * @brief Реализация управления таймерами и RTC
 * @details Функции работы с часами реального времени и watchdog
 */

#include <Arduino.h>
#include "timers.h"
#include "config.h"
#include "structures.h"
#include <esp_system.h>  
#include <esp_task_wdt.h> 
#include <rom/rtc.h>
#include <time.h>
#include <sys/time.h>
#include "esp_sntp.h"   // SNTP: колбэк подтверждения синхронизации (см. ntpSyncLoop)

// ============ ПЕРСИСТЕНТНЫЙ ЧЕКПОЙНТ ВРЕМЕНИ (NVS) ============
// Последнее ДОВЕРЕННОЕ локальное время (unix, как в RTC). Обновляется раз в час
// из главного цикла (timeServiceLoop). Используется для грубого посева часов при
// потере питания RTC (вместо времени компиляции прошивки) и для sanity-check RTC.
static uint32_t loadTimeCheckpoint() {
  extern Preferences preferences;
  return preferences.getULong(PREF_KEY_TIME_CHECKPOINT, 0);
}
static void storeTimeCheckpoint(uint32_t localSec) {
  extern Preferences preferences;
  preferences.putULong(PREF_KEY_TIME_CHECKPOINT, localSec);
}

// ============ ИНИЦИАЛИЗАЦИЯ RTC ============

/// Инициализирует модуль RTC.
/// ВАЖНО: при потере питания (севший аккумулятор DS3231) НЕ считаем время
/// достоверным. Часы выставляем в приблизительное значение (время сборки),
/// чтобы rtc.now() не возвращал мусор, но флаг flags.timeTrusted остаётся 0 до
/// успешной синхронизации NTP. Это не даёт расписанию/ночному режиму «залипнуть»
/// из-за неверного времени (см. isWithinSchedule/isNightMode).
void initRTC() {
  extern RTC_DS3231 rtc;
  extern SystemFlags flags;
  extern void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);
  extern void flushEventLogsToSD(bool force);

  if (!rtc.begin()) {
    Serial.println("[ERROR] RTC initialization failed");
    flags.rtcInitialized = 0;
    flags.timeTrusted = 0;
    return;
  }

  bool lost = rtc.lostPower();

  // RTC отвечает — rtc.now() теперь безопасен.
  flags.rtcInitialized = 1;

  if (lost) {
    // Питание RTC терялось (севший/отсутствующий аккумулятор DS3231). Вместо
    // времени компиляции прошивки (фиксированная дата, со временем безнадёжно
    // устаревает) пытаемся восстановить последнее ДОВЕРЕННОЕ время из NVS-чекпойнта.
    // Время всё равно недостоверно до синхронизации NTP.
    uint32_t chk = loadTimeCheckpoint();
    if (chk > 0) {
      rtc.adjust(DateTime(chk));
      Serial.println("[WARNING] RTC lost power, restored from NVS checkpoint "
                     "(time untrusted until NTP)");
      saveEventLog(LOG_WARNING, EVENT_TIME_CHECKPOINT_RESTORED, 0);
    } else {
      Serial.println("[WARNING] RTC lost power, setting approximate compile time "
                     "(no checkpoint, time untrusted until NTP)");
      rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    }
    // Время недостоверно до синхронизации NTP.
    flags.timeTrusted = 0;
    // Логируем событие потери питания RTC. Метка берётся из уже выставленных
    // часов — осмысленная дата, а не заглушка.
    saveEventLog(LOG_ERROR, EVENT_RTC_LOST_POWER, 0);
    flushEventLogsToSD(true);  // фиксируем критичное событие немедленно
  } else {
    // Питание не терялось — сверяем RTC с NVS-чекпойнтом (sanity-check): RTC не
    // может быть «раньше» последнего доверенного времени. Если это так, подозреваем
    // сбой/подделку модуля и не доверяем времени до синхронизации NTP.
    uint32_t chk = loadTimeCheckpoint();
    uint32_t rtcNow = rtc.now().unixtime();
    if (chk > 0 && (int64_t)rtcNow + (int64_t)RTC_SANITY_BACKWARD_TOLERANCE_S < (int64_t)chk) {
      Serial.printf("[WARNING] RTC sanity fail: rtc=%lu < checkpoint=%lu — time untrusted\n",
                    (unsigned long)rtcNow, (unsigned long)chk);
      flags.timeTrusted = 0;
      saveEventLog(LOG_WARNING, EVENT_RTC_SANITY_FAIL, 0);
    } else {
      flags.timeTrusted = 1;
      Serial.println("[INFO] RTC ok (power retained), time trusted");
    }
  }
}

/// Устанавливает дату и время в RTC
void setRTCDateTime(uint16_t year, uint8_t month, uint8_t day,
                    uint8_t hour, uint8_t minute, uint8_t second) {
  extern RTC_DS3231 rtc;
  rtc.adjust(DateTime(year, month, day, hour, minute, second));
}

/// Получает текущую дату и время
DateTime getRTCDateTime() {
  extern RTC_DS3231 rtc;
  return rtc.now();
}

/// Получает текущий час
uint8_t getCurrentHour() {
  return getRTCDateTime().hour();
}

/// Получает текущую минуту
uint8_t getCurrentMinute() {
  return getRTCDateTime().minute();
}

/// Получает текущую секунду
uint8_t getCurrentSecond() {
  return getRTCDateTime().second();
}

// ============ КЭШ ТЕКУЩЕГО RTC-ВРЕМЕНИ (защита I2C от гонок между задачами) ====
//
// Шина I2C (Wire) общая для DS3231 (RTC) и LCD и НЕ защищена мьютексом.
// Если RTC читается из сетевых задач (web/MQTT) параллельно с главным циклом
// (который в это же время пишет в LCD), транзакции могут перемешиваться, и
// rtc.now() вернёт «мусорное» время. Для периода промывки это критично: одно
// завышенное чтение -> elapsed >= периода -> ложная «пора мыть».
//
// Решение: RTC читаем ТОЛЬКО из главного цикла (refreshRtcTimeCache, раз в
// секунду), а все остальные потребители берут значение из кэша getRtcNowCached().
static volatile uint32_t rtcNowCacheSec = 0;
static volatile bool rtcNowCacheValid = false;
static unsigned long rtcCacheLastMs = 0;

/// Обновляет кэш текущего RTC-времени. Вызывать только из главного цикла.
void refreshRtcTimeCache() {
  extern RTC_DS3231 rtc;
  extern SystemFlags flags;
  if (!flags.rtcInitialized) return;

  unsigned long nowMs = millis();
  uint32_t nowSec = rtc.now().unixtime();

  // Детектор скачков: сравниваем фактический прирост RTC с ожидаемым по millis().
  // Расхождение > 30 с означает либо внешнюю коррекцию (NTP/TZ), либо сбой чтения.
  if (rtcNowCacheValid && rtcCacheLastMs != 0) {
    int64_t expected = (int64_t)((nowMs - rtcCacheLastMs) / 1000UL);
    int64_t actual = (int64_t)nowSec - (int64_t)rtcNowCacheSec;
    int64_t diff = actual - expected;
    if (diff < 0) diff = -diff;
    if (diff > 30) {
      Serial.printf("[RTC] WARNING: time jump detected: actual=%+lld s, expected~%+lld s "
                    "(prev=%lu, now=%lu)\n",
                    (long long)actual, (long long)expected,
                    (unsigned long)rtcNowCacheSec, (unsigned long)nowSec);
      // Фиксируем скачок времени в журнале (не чаще раза в 5 минут), чтобы
      // коррекции NTP/TZ и сбои чтения RTC были видны в истории, а не только в Serial.
      static unsigned long lastJumpLogMs = 0;
      if (nowMs - lastJumpLogMs > 5UL * 60UL * 1000UL) {
        lastJumpLogMs = nowMs;
        extern void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);
        int64_t mag = diff;
        if (mag > 65535) mag = 65535;
        saveEventLog(LOG_WARNING, EVENT_TIME_JUMP, (uint16_t)mag);
      }
    }
  }

  // --- Диагностика расхождения источников времени (Serial, раз в 60 с) ---
  // Сравниваем ход трёх источников: точного DS3231 (nowSec), системного времени
  // ESP32 (time(), между синхронизациями SNTP идёт на RC-генераторе) и millis().
  // Дельты rtc/sys сравнимы — у них постоянная разница на величину часового
  // пояса. После исправления ложной синхронизации RTC пишется только по
  // подтверждённому NTP, а time() правится SNTP раз в час, поэтому РОСТ поля
  // cumDrift со временем = реальный аппаратный дрейф модуля DS3231; если же
  // «уезжает» espSys — виноват внутренний RC-генератор ESP32.
  {
    static unsigned long lastDiagMs = 0;
    static uint32_t lastDiagRtcSec = 0;
    static int64_t lastDiagSysSec = 0;
    static int64_t cumDriftSec = 0;  // накопленный уход с первой валидной отметки
    time_t sysSec = time(nullptr);
    if (lastDiagMs == 0) {
      lastDiagMs = nowMs;
      lastDiagRtcSec = nowSec;
      lastDiagSysSec = (int64_t)sysSec;
    } else if (nowMs - lastDiagMs >= 60000UL) {
      // Дельта считается только если системное время ESP32 было и остаётся
      // валидным: до первой синхронизации SNTP time()==0, тогда просто
      // перебазируемся — иначе первая строка печатает гигантский мусор.
      if (lastDiagSysSec > 24 * 3600 && (int64_t)sysSec > 24 * 3600) {
        int64_t rtcDelta = (int64_t)nowSec - (int64_t)lastDiagRtcSec;
        int64_t sysDelta = (int64_t)sysSec - lastDiagSysSec;
        int64_t msDelta  = (int64_t)((nowMs - lastDiagMs) / 1000UL);
        cumDriftSec += (rtcDelta - sysDelta);
        Serial.printf("[TIME_DIAG] ds3231=%lu espSys=%lld deltas(s): ds3231=%lld espSys=%lld millis=%lld drift/min=%lld cumDrift=%lld\n",
                      (unsigned long)nowSec, (long long)sysSec,
                      (long long)rtcDelta, (long long)sysDelta, (long long)msDelta,
                      (long long)(rtcDelta - sysDelta), (long long)cumDriftSec);
      }
      lastDiagMs = nowMs;
      lastDiagRtcSec = nowSec;
      lastDiagSysSec = (int64_t)sysSec;
    }
  }

  rtcNowCacheSec = nowSec;
  rtcNowCacheValid = true;
  rtcCacheLastMs = nowMs;
}

/// Текущее RTC-время (unix, сек) из кэша главного цикла. 0 — кэш ещё не готов.
uint32_t getRtcNowCached() {
  return rtcNowCacheValid ? rtcNowCacheSec : 0;
}

// ============ ДИСЦИПЛИНА ВРЕМЕНИ (NTP / RTC / NVS-чекпойнт) ============

uint32_t getCurrentTimeLocalSec() {
  return getRtcNowCached();
}

uint32_t getCurrentTimeUtc() {
  uint32_t local = getRtcNowCached();
  if (local == 0) return 0;
  extern SafetySettings safetySettings;
  int64_t utc = (int64_t)local - (int64_t)safetySettings.timeZoneOffset * 3600;
  return (utc > 0) ? (uint32_t)utc : 0;
}

bool isTimeTrusted() {
  extern SystemFlags flags;
  return flags.timeTrusted != 0;
}

/// Посев системного времени ESP32 из RTC (локальное -> UTC) при старте.
void seedSystemTimeFromRTC() {
  extern RTC_DS3231 rtc;
  extern SystemFlags flags;
  extern SafetySettings safetySettings;
  if (!flags.rtcInitialized) {
    Serial.println("[TIME] Seed skipped: RTC not initialized");
    return;
  }
  if (!flags.timeTrusted) {
    Serial.println("[TIME] Seed skipped: RTC time not trusted (will seed after NTP)");
    return;
  }
  DateTime local = rtc.now();
  time_t utc = (time_t)((int64_t)local.unixtime() - (int64_t)safetySettings.timeZoneOffset * 3600);
  struct timeval tv;
  tv.tv_sec = utc;
  tv.tv_usec = 0;
  settimeofday(&tv, nullptr);
  struct tm utcTm = *gmtime(&utc);
  Serial.printf("[TIME] System time seeded from RTC: UTC %04d-%02d-%02d %02d:%02d:%02d (TZ %+d)\n",
                utcTm.tm_year + 1900, utcTm.tm_mon + 1, utcTm.tm_mday,
                utcTm.tm_hour, utcTm.tm_min, utcTm.tm_sec,
                safetySettings.timeZoneOffset);
}

/// Периодические задачи времени из главного цикла.
void timeServiceLoop() {
  extern SystemFlags flags;
  unsigned long nowMs = millis();

  // 1) NVS-чекпойнт последнего доверенного времени (раз в час, только когда время
  //    достоверно). Служит резервом для посева часов при потере питания RTC.
  static unsigned long lastChkMs = 0;
  if (flags.rtcInitialized && flags.timeTrusted) {
    uint32_t localSec = getRtcNowCached();
    if (localSec != 0 && (lastChkMs == 0 || (nowMs - lastChkMs) >= TIME_CHECKPOINT_INTERVAL_MS)) {
      storeTimeCheckpoint(localSec);
      lastChkMs = nowMs;
    }
  }

#ifdef ENABLE_WIFI
  // 2) Периодическая ресинхронизация NTP, даже без переподключения Wi-Fi, чтобы
  //    эталонная коррекция не зависела только от события GOT_IP.
  static unsigned long lastResyncMs = 0;
  if (lastResyncMs == 0) lastResyncMs = nowMs;
  if (WiFi.status() == WL_CONNECTED && (nowMs - lastResyncMs) >= NTP_RESYNC_INTERVAL_MS) {
    syncTimeWithNTP();
    lastResyncMs = nowMs;
  }
#endif
}

/// Возвращает true, если время истекло с момента startTime
bool isTimeElapsed(unsigned long& lastTime, unsigned long interval) {
  unsigned long currentTime = millis();
  if (currentTime - lastTime >= interval) {
    lastTime = currentTime;
    return true;
  }
  return false;
}

// ============ СОГЛАСОВАНИЕ РАБОЧИХ ТАЙМЕРОВ И ТАЙМАУТОВ БЕЗОПАСНОСТИ ============

/// Запас (в минутах) между рабочим таймером и таймаутом безопасности:
/// max(WORK_TIMER_SAFETY_MARGIN_MIN, WORK_TIMER_SAFETY_MARGIN_PCT% от длительности).
static uint16_t workSafetyMarginMinutes(uint16_t workMinutes) {
  uint32_t pct = ((uint32_t)workMinutes * WORK_TIMER_SAFETY_MARGIN_PCT + 99U) / 100U;
  if (pct < WORK_TIMER_SAFETY_MARGIN_MIN) pct = WORK_TIMER_SAFETY_MARGIN_MIN;
  return (uint16_t)pct;
}

/// Таймаут безопасности (минуты) для типа рабочего таймера. 0 — нет ограничения.
static uint16_t safetyTimeoutMinutesForType(uint8_t timerType) {
  extern SafetySettings safetySettings;
  switch (timerType) {
    case 0: return safetySettings.timeoutSettling;    // Settling
    case 1: return safetySettings.timeoutAeration;    // Aeration
    case 2: return safetySettings.timeoutOzonation;   // Ozonation
    case 3: return safetySettings.timeoutBackwash;    // FilterWash
    default: return 0;                                // Backlight — без ограничения
  }
}

/// Длительность рабочего таймера (секунды) для типа.
static uint32_t workTimerSecondsForType(uint8_t timerType) {
  extern uint32_t setlingDuration, aerationDuration, ozonationDuration,
                  filterWashDuration, backlightDuration;
  switch (timerType) {
    case 0: return setlingDuration;
    case 1: return aerationDuration;
    case 2: return ozonationDuration;
    case 3: return filterWashDuration;
    case 4: return backlightDuration;
    default: return 0;
  }
}

uint32_t getMaxWorkTimerSeconds(uint8_t timerType) {
  uint16_t safetyMin = safetyTimeoutMinutesForType(timerType);
  if (safetyMin == 0) return 0;  // для данного типа ограничения нет
  // Наибольшее W (минуты), при котором W + margin(W) <= safetyMin.
  uint16_t w = safetyMin;
  while (w > 0 && (uint32_t)w + workSafetyMarginMinutes(w) > safetyMin) {
    w--;
  }
  return (uint32_t)w * 60UL;
}

uint16_t getMinSafetyTimeoutMinutes(uint8_t timerType) {
  if (timerType > 3) return 0;  // только Settling/Aeration/Ozonation/FilterWash
  uint32_t workSec = workTimerSecondsForType(timerType);
  if (workSec == 0) return 0;
  uint16_t workMin = (uint16_t)((workSec + 59UL) / 60UL);
  return (uint16_t)(workMin + workSafetyMarginMinutes(workMin));
}

// ============ ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ ПРЕОБРАЗОВАНИЯ ВРЕМЕНИ ============

/// Преобразует время из UTC в локальное время с использованием часового пояса
/// @param utcSeconds UTC время в секундах (unix timestamp)
/// @param tzOffsetHours Смещение часового пояса в часах
/// @return DateTime объект с локальным временем
DateTime utcToLocal(time_t utcSeconds, int8_t tzOffsetHours) {
  // Применяем смещение часового пояса
  time_t localSeconds = utcSeconds + (tzOffsetHours * 3600);
  return DateTime(localSeconds);
}

/// Преобразует локальное время обратно в UTC, используя часовой пояс
/// @param localTime Локальное время (DateTime объект)
/// @param tzOffsetHours Смещение часового пояса в часах
/// @return Unix timestamp (UTC)
time_t localToUTC(const DateTime& localTime, int8_t tzOffsetHours) {
  // Преобразуем DateTime в unix timestamp (как будто это UTC)
  struct tm tm;
  tm.tm_year = localTime.year() - 1900;
  tm.tm_mon = localTime.month() - 1;
  tm.tm_mday = localTime.day();
  tm.tm_hour = localTime.hour();
  tm.tm_min = localTime.minute();
  tm.tm_sec = localTime.second();
  tm.tm_isdst = -1;
  
  time_t localAsUnix = mktime(&tm);
  
  // Вычитаем смещение часового пояса чтобы получить истинное UTC
  time_t utcSeconds = localAsUnix - (tzOffsetHours * 3600);
  
  return utcSeconds;
}

// ============ СИНХРОНИЗАЦИЯ ВРЕМЕНИ (NTP) ============

// Неблокирующая FSM NTP-синхронизации (Stage A fix).
// Раньше syncTimeWithNTP() содержал while + delay(500) на 30 секунд прямо в
// главном цикле: при Wi-Fi без интернета SNTP не отвечал, loop замирал и
// таймеры останавливались. Теперь syncTimeWithNTP() только конфигурирует
// SNTP и взводит флаг, а опрос выполняет ntpSyncLoop() из главного цикла.
static bool ntpSyncActive = false;
static unsigned long ntpSyncStartMs = 0;
static unsigned long ntpSyncLastPollMs = 0;
static unsigned int ntpSyncPolls = 0;
static const unsigned long NTP_SYNC_POLL_MS = 500;
static const unsigned long NTP_SYNC_TIMEOUT_MS = 30000;

// Признак, что SNTP в ТЕКУЩЕЙ сессии РЕАЛЬНО получил ответ от сервера.
// Без него нельзя считать синхронизацию успешной: time() остаётся > 24ч после
// прошлой синхронизации и между обновлениями SNTP дрейфует на внутреннем
// RC-генераторе ESP32 (RC_SLOW_CLK, единицы %). Из-за этого повторная сессия
// (например, после переподключения Wi-Fi) «успешно» завершалась на первом же
// опросе и перезаписывала точный DS3231 дрейфующим временем ESP32.
static volatile bool ntpSessionSynced = false;

/// Колбэк SNTP: вызывается после фактического получения времени от сервера.
static void ntpSyncNotificationCb(struct timeval* tv) {
  (void)tv;
  ntpSessionSynced = true;
}

/// Синхронизирует время с NTP сервером после подключения WiFi
void syncTimeWithNTP() {
  extern SafetySettings safetySettings;

  if (ntpSyncActive) {
    return; // сессия уже идёт — не перезапускаем таймер сессии
  }

  Serial.println("[NTP] Requesting time synchronization...");

  // Строим строку часового пояса на основе safetySettings.timeZoneOffset
  char tzString[32];

  // POSIX TZ strings use inverted sign for fixed offsets:
  // UTC+5 (east) is encoded as "UTC-5".
  if (safetySettings.timeZoneOffset == 0) {
    strcpy(tzString, "UTC0");
  } else if (safetySettings.timeZoneOffset > 0) {
    snprintf(tzString, sizeof(tzString), "UTC-%d", safetySettings.timeZoneOffset);
  } else {
    snprintf(tzString, sizeof(tzString), "UTC+%d", -safetySettings.timeZoneOffset);
  }

  Serial.printf("[NTP] Using timezone: %s\n", tzString);

  // Сбрасываем признак синхронизации ДО настройки: успехом этой сессии будет
  // только фактический ответ SNTP (см. ntpSyncNotificationCb), а не устаревшее
  // системное время ESP32 от прошлой сессии.
  ntpSessionSynced = false;
  esp_sntp_set_time_sync_notification_cb(ntpSyncNotificationCb);

  // Настраиваем динамический часовой пояс с NTP серверами
  configTzTime(tzString, "pool.ntp.org", "time.nist.gov", "time.google.com");

  ntpSyncActive = true;
  ntpSyncStartMs = millis();
  ntpSyncLastPollMs = 0;
  ntpSyncPolls = 0;
  Serial.println("[NTP] SNTP configured, waiting for sync (non-blocking, max 30s)...");
}

/// Неблокирующий опрос NTP-сессии. Вызывать из главного цикла.
/// @return true — сессия завершена (успех или таймаут), false — ещё идёт
bool ntpSyncLoop() {
  if (!ntpSyncActive) return true;

  unsigned long now = millis();
  if (ntpSyncLastPollMs != 0 && now - ntpSyncLastPollMs < NTP_SYNC_POLL_MS) {
    return false;
  }
  ntpSyncLastPollMs = now;
  ntpSyncPolls++;

  extern SafetySettings safetySettings;
  extern RTC_DS3231 rtc;
  extern void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);

  time_t nowUtc = time(nullptr);  // UTC время из NTP

  // Успех — только если SNTP в ЭТОЙ сессии реально ответил (ntpSessionSynced) и
  // время валидно. Иначе time() могло быть унаследовано от прошлой сессии и уже
  // «уехать» на RC-генераторе — такую перезапись RTC делать нельзя.
  if (ntpSessionSynced && nowUtc > 24 * 3600) {
    // Время успешно синхронизировано
    // nowUtc содержит UTC время
    struct tm timeinfo_utc = *gmtime(&nowUtc);  // UTC
    struct tm timeinfo_local = *localtime(&nowUtc);  // Локальное время

    Serial.printf("[NTP] UTC time: %04d-%02d-%02d %02d:%02d:%02d\n",
                  timeinfo_utc.tm_year + 1900,
                  timeinfo_utc.tm_mon + 1,
                  timeinfo_utc.tm_mday,
                  timeinfo_utc.tm_hour,
                  timeinfo_utc.tm_min,
                  timeinfo_utc.tm_sec);

    Serial.printf("[NTP] Local time: %04d-%02d-%02d %02d:%02d:%02d (TZ: %+d)\n",
                  timeinfo_local.tm_year + 1900,
                  timeinfo_local.tm_mon + 1,
                  timeinfo_local.tm_mday,
                  timeinfo_local.tm_hour,
                  timeinfo_local.tm_min,
                  timeinfo_local.tm_sec,
                  safetySettings.timeZoneOffset);

    // ВАЖНО: Теперь сохраняем ЛОКАЛЬНОЕ время в RTC (не UTC!)
    // Это позволяет коду отображения работать без коррекций
    DateTime localDateTime(
      timeinfo_local.tm_year + 1900,
      timeinfo_local.tm_mon + 1,
      timeinfo_local.tm_mday,
      timeinfo_local.tm_hour,
      timeinfo_local.tm_min,
      timeinfo_local.tm_sec
    );

    // Считаем дельту коррекции RTC ДО записи и сдвигаем опорную отметку периода
    // промывки на ту же величину. Без этого elapsed = (RTC − отметка) «прыгает»
    // при каждой NTP-синхронизации (особенно если RTC до этого показывал время
    // сборки прошивки) — фильтр «просит промывку» сразу после подключения.
    DateTime oldRtc = rtc.now();
    int64_t rtcDelta = (int64_t)localDateTime.unixtime() - (int64_t)oldRtc.unixtime();

    rtc.adjust(localDateTime);

    extern void adjustBackwashTimestamp(int64_t deltaSeconds);
    adjustBackwashTimestamp(rtcDelta);

    // NTP — эталонный источник: время теперь достоверно.
    extern SystemFlags flags;
    flags.timeTrusted = 1;

    Serial.printf("[NTP] RTC updated with LOCAL time (delta=%+lld s, anchor shifted)\n",
                  (long long)rtcDelta);
    saveEventLog(LOG_INFO, EVENT_NTP_SYNC_SUCCESS, safetySettings.timeZoneOffset + 128);

    // Большая коррекция (например, после сброса RTC из-за севшей батарейки) —
    // отдельное событие, чтобы величина правки была видна в журнале.
    if (rtcDelta > 30 || rtcDelta < -30) {
      int64_t mag = rtcDelta < 0 ? -rtcDelta : rtcDelta;
      if (mag > 65535) mag = 65535;
      saveEventLog(LOG_WARNING, EVENT_TIME_JUMP, (uint16_t)mag);
    }

    ntpSyncActive = false;
    return true;
  }

  // Даем время SNTP клиенту на синхронизацию (макс 30 сек)
  if (now - ntpSyncStartMs >= NTP_SYNC_TIMEOUT_MS) {
    Serial.println("[NTP] Time synchronization failed");
    saveEventLog(LOG_WARNING, EVENT_NTP_SYNC_FAILED, (uint16_t)ntpSyncPolls);
    ntpSyncActive = false;
    return true;
  }

  return false;
}

/// Пересчитывает время в RTC при смене часового пояса
/// Конвертирует текущее локальное время из старого пояса в новый
void recalculateRTCForTimezone(int8_t oldOffset, int8_t newOffset) {
  extern RTC_DS3231 rtc;
  extern void saveEventLog(LogLevel level, uint8_t eventType, uint16_t param);
  
  if (oldOffset == newOffset) {
    Serial.println("[Timezone] No change in offset, skipping recalculation");
    return;
  }
  
  // Получаем текущее время из RTC (это локальное время для oldOffset)
  DateTime currentLocal = rtc.now();
  
  // Преобразуем локальное время в UTC, используя старый offset
  // localTime + offset*3600s = UTC
  time_t utcSeconds = currentLocal.unixtime() - (oldOffset * 3600);
  
  // Теперь применяем новый offset для получения нового локального времени
  // UTC + newOffset*3600s = newLocalTime
  time_t newLocalSeconds = utcSeconds + (newOffset * 3600);
  DateTime newLocal = DateTime(newLocalSeconds);
  
  // Сохраняем новое локальное время в RTC
  rtc.adjust(newLocal);

  // Сдвигаем отметку последней промывки на ту же дельту, чтобы отсчёт периода
  // промывки (по RTC) не «прыгал» при смене часового пояса.
  extern void adjustBackwashTimestampForTimezone(int8_t deltaHours);
  adjustBackwashTimestampForTimezone((int8_t)(newOffset - oldOffset));

  Serial.printf("[Timezone] RTC recalculated: old UTC%+d -> new UTC%+d\n", oldOffset, newOffset);
  Serial.printf("[Timezone] Old local: %04d-%02d-%02d %02d:%02d:%02d\n",
                currentLocal.year(), currentLocal.month(), currentLocal.day(),
                currentLocal.hour(), currentLocal.minute(), currentLocal.second());
  Serial.printf("[Timezone] New local: %04d-%02d-%02d %02d:%02d:%02d\n",
                newLocal.year(), newLocal.month(), newLocal.day(),
                newLocal.hour(), newLocal.minute(), newLocal.second());
  
  saveEventLog(LOG_INFO, EVENT_TIMEZONE_CHANGED, newOffset + 128);
}

// ============ ИНИЦИАЛИЗАЦИЯ WATCHDOG ============

/// Сброс watchdog таймера.
/// Кормим TWDT ВСЕГДА, независимо от тумблера. Раньше при выключенном
/// тумблере (flags.watchdogEnabled=0) сброс счётчика не выполнялся, хотя задача
/// loop могла оставаться подписанной на всё ещё инициализированный TWDT — это
/// приводило к ложному "Task watchdog reset" (в частности, после выхода из
/// блокирующего меню). Теперь подписка задачи постоянна, а тумблер управляет
/// только trigger_panic (см. applyWatchdogSetting).
void wdtReset() {
  // esp_task_wdt_reset() из задачи, не подписанной на TWDT, пишет в лог
  // "task not found" (например, из vqtt-задачи). Проверяем подписку, чтобы не
  // засорять журнал и не выдавать это за реальную ошибку.
  if (esp_task_wdt_status(NULL) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

/// Применяет текущую настройку watchdog (safetySettings.watchdogEnabled)
/// к аппаратному Task Watchdog Timer. Позволяет реально включать/выключать
/// watchdog из инженерного меню.
///
/// TWDT держим ВСЕГДА инициализированным, а задачу loop — всегда подписанной.
/// Тумблер управляет только trigger_panic: при выключении таймаут лишь
/// логируется, без перезагрузки. Это устраняет прежнюю ошибку, когда
/// esp_task_wdt_deinit() не мог деинициализировать TWDT ("Tasks/users still
/// subscribed" — подписки держит ядро Arduino), оставляя его активным в
/// полу-состоянии; затем выход из меню безусловно подписывал loopTask и
/// приводил к ложному Task watchdog reset.
void applyWatchdogSetting() {
  extern SystemFlags flags;
  extern SafetySettings safetySettings;

  uint32_t to = (uint32_t)safetySettings.watchdogTimeout;
  if (to == 0) to = WDT_TIMEOUT_SECONDS;

  esp_task_wdt_config_t cfg = {
      .timeout_ms = to * 1000U,
      .idle_core_mask = 0,
      .trigger_panic = safetySettings.watchdogEnabled ? true : false };
  // ESP-IDF v5 может уже инициализировать TWDT — используем reconfigure
  esp_err_t err = esp_task_wdt_reconfigure(&cfg);
  if (err != ESP_OK) {
    err = esp_task_wdt_init(&cfg);
  }
  // Подписываем текущую (loop) задачу, если она ещё не подписана. Повторный
  // вызов esp_task_wdt_add(NULL) для уже подписанной задачи возвращает ошибку
  // ESP_ERR_INVALID_ARG — проверяем статус, чтобы не засорять лог.
  if (esp_task_wdt_status(NULL) != ESP_OK) {
    esp_task_wdt_add(NULL);
  }

  flags.watchdogEnabled = safetySettings.watchdogEnabled ? 1 : 0;
  Serial.printf("[WDT] %s, timeout=%us\n",
                safetySettings.watchdogEnabled ? "Enabled" : "Disabled (log only)",
                (unsigned)to);
}

/// Инициализирует watchdog таймер
void initWatchdog() {
  applyWatchdogSetting();
}

/// Сбрасывает watchdog таймер (безопасно для неподписанных задач)
void feedWatchdog() {
  if (esp_task_wdt_status(NULL) == ESP_OK) {
    esp_task_wdt_reset();
  }
}

/// Получает причину последнего сброса
const char* getResetReason() {
  esp_reset_reason_t reason = esp_reset_reason();
  
  switch(reason) {
    case ESP_RST_UNKNOWN: return "Unknown reset";
    case ESP_RST_POWERON: return "Power on reset";
    case ESP_RST_EXT: return "External reset";
    case ESP_RST_SW: return "Software reset";
    case ESP_RST_PANIC: return "Panic reset";
    case ESP_RST_INT_WDT: return "Interrupt watchdog reset";
    case ESP_RST_TASK_WDT: return "Task watchdog reset";
    case ESP_RST_WDT: return "Watchdog reset";
    case ESP_RST_DEEPSLEEP: return "Deep sleep reset";
    case ESP_RST_BROWNOUT: return "Brownout reset";
    case ESP_RST_SDIO: return "SDIO reset";
    default: return "Unknown reason";
  }
}

/// Возвращает низкоуровневый код причины последнего сброса (esp_reset_reason)
uint8_t getResetReasonCode() {
  return (uint8_t)esp_reset_reason();
}

/// Выводит информацию о сбросе в Serial.
/// Печатает как высокоуровневую причину ESP-IDF (esp_reset_reason), так и
/// низкоуровневые коды RTC по обоим ядрам (rtc_get_reset_reason) — это позволяет
/// надёжно различить Task/Interrupt WDT, Panic и Brownout при диагностике
/// самопроизвольных перезагрузок (например, при выходе из меню).
void printResetReason() {
  esp_reset_reason_t reason = esp_reset_reason();
  Serial.printf("[RESET] Last reset: %s (esp_reset_reason=%d)\n",
                getResetReason(), (int)reason);
  Serial.printf("[RESET] rtc_reset_reason CPU0=%d CPU1=%d\n",
                (int)rtc_get_reset_reason(0), (int)rtc_get_reset_reason(1));
}

/// Получает информацию по сбросам в структуру (для сохранения)
void updateWDTStats() {
  extern WDTStats wdtStats;
  
  esp_reset_reason_t reason = esp_reset_reason();
  if (reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT) {
    wdtStats.resetCount++;
    wdtStats.lastResetTime = millis();
  }
}

// ============ УПРАВЛЕНИЕ ТАЙМЕРАМИ ============

static uint32_t countdownTotal = 0;
static unsigned long countdownStart = 0;
static bool countdownActive = false;

/// Запускает таймер обратного отсчета
void startCountdownTimer(uint32_t seconds) {
  countdownTotal = seconds;
  countdownStart = millis();
  countdownActive = true;
}

/// Останавливает таймер обратного отсчета
void stopCountdownTimer() {
  countdownActive = false;
}

/// Получает оставшееся время для таймера (в секундах)
uint32_t getCountdownRemaining() {
  if (!countdownActive) return 0;
  unsigned long elapsed = (millis() - countdownStart) / 1000UL;
  if (elapsed >= countdownTotal) return 0;
  return countdownTotal - elapsed;
}

/// Проверяет, завершился ли таймер
bool isCountdownComplete() {
  if (!countdownActive) return false;
  unsigned long elapsed = (millis() - countdownStart) / 1000UL;
  if (elapsed >= countdownTotal) {
    countdownActive = false;
    return true;
  }
  return false;
}

/// Получает общее время для текущего таймера
uint32_t getCountdownTotal() {
  return countdownTotal;
}

// ============ ЗАДЕРЖКИ И СИНХРОНИЗАЦИЯ ============

/// Мягкая задержка с обновлением watchdog
void delayWithWDT(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    feedWatchdog();
    delay(10);
  }
}

/// Синхронизация с RTC (для точности времени)
void syncWithRTC() {
  // Синхронизируем внутренние таймеры с RTC
}

// ============ ВСПОМОГАТЕЛЬНЫЕ ФУНКЦИИ ============

/// Возвращает текущее время в миллисекундах
unsigned long getCurrentTimeMs() {
  return millis();
}

/// Возвращает текущее время RTC в секундах с начала эпохи
unsigned long getCurrentTimeRTC() {
  return getRTCDateTime().unixtime();
}

/// Форматирует время в строку (HH:MM:SS)
void formatTime(uint8_t hour, uint8_t minute, uint8_t second, char* buffer) {
  sprintf(buffer, "%02d:%02d:%02d", hour, minute, second);
}

/// Форматирует дату в строку (DD.MM.YYYY)
void formatDate(uint16_t year, uint8_t month, uint8_t day, char* buffer) {
  sprintf(buffer, "%02d.%02d.%04d", day, month, year);
}

/// Форматирует дату и время
void formatDateTime(uint16_t year, uint8_t month, uint8_t day,
                    uint8_t hour, uint8_t minute, uint8_t second,
                    char* buffer) {
  sprintf(buffer, "%02d.%02d.%04d %02d:%02d:%02d",
          day, month, year, hour, minute, second);
}

/// Выводит текущее время в Serial
void printCurrentTime() {
  DateTime now = getRTCDateTime();
  char buffer[30];
  formatDateTime(now.year(), now.month(), now.day(),
                 now.hour(), now.minute(), now.second(), buffer);
  Serial.println(buffer);
}
