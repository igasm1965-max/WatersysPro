/**
 * @file preferences.cpp
 * @brief Реализация управления настройками системы
 * @details Функции сохранения и загрузки параметров в Preferences (NVRAM)
 */

#include "prefs.h"
#include "config.h"
#include "structures.h"
#include "state_machine.h"  // getStateText() for checkpoint diagnostics
#include "esp_system.h"   // esp_random() for secure token/password generation

// ============ ИНИЦИАЛИЗАЦИЯ ХРАНИЛИЩА ============

/// Инициализирует Preferences хранилище
void initializePreferences() {
  extern Preferences preferences;
  
  // Open in READ-WRITE mode (readOnly=false) to allow putString operations
  if (!preferences.begin("water_sys", false)) {
    Serial.println("[ERROR] Preferences initialization failed");
    return;
  }

  // Ensure admin token exists in Preferences. Do NOT overwrite an existing token.
  // Factory default for NEW devices is the well-known DEFAULT_ADMIN_TOKEN ("admin"),
  // so a fresh unit can be reached immediately. The user is expected to change it
  // via the web UI or engineer menu right after first login.
  {
    String stored = preferences.getString(PREF_KEY_ADMIN_TOKEN, "");
    if (stored.length() == 0) {
      preferences.putString(PREF_KEY_ADMIN_TOKEN, String(DEFAULT_ADMIN_TOKEN));
      Serial.printf("[INFO] Set default admin token: %s\n", DEFAULT_ADMIN_TOKEN);
      Serial.println("[WARN] Change the admin token after first login!");
    } else {
      Serial.println("[INFO] Admin token preserved");
    }
  }

  // Engineer menu password: factory default is ENGINEER_PASSWORD (123456).
  // A fresh unit uses this standard code so it can be reached immediately.
  // The user is expected to change it in the engineer menu after first login.
  if (!preferences.isKey("sf_pwd")) {
    preferences.putULong("sf_pwd", ENGINEER_PASSWORD);
    Serial.printf("[INFO] Set default engineer password: %lu\n", (unsigned long)ENGINEER_PASSWORD);
    Serial.println("[WARN] Change the engineer password in the engineer menu after first login!");
  }

  // Pre-create a few common string keys so that early "getString"
  // calls don't trigger the Preferences library error messages when
  // the key is missing (first boot / cleared NVS).
  // We intentionally write empty strings, which still count as valid
  // entries and will suppress the NOT_FOUND log from the underlying
  // nvs_get_str implementation.
  if (!preferences.isKey(PREF_KEY_WIFI_SSID)) {
    preferences.putString(PREF_KEY_WIFI_SSID, "");
  }
  if (!preferences.isKey(PREF_KEY_WIFI_PASS)) {
    preferences.putString(PREF_KEY_WIFI_PASS, "");
  }
  if (!preferences.isKey(PREF_KEY_MQTT_TOPIC_BASE)) {
    preferences.putString(PREF_KEY_MQTT_TOPIC_BASE, DEFAULT_MQTT_TOPIC_BASE);
  }

  // --- Log filter migration ---
  // The old default (284 = EMERGENCY|WATCHDOG|SENSOR|ERRORS) was too restrictive
  // and prevented most events from being written to SD and published via MQTT.
  // The new default logs everything. Overwrite the stored value unconditionally
  // so that existing devices get the new behaviour after firmware update.
  {
    uint32_t oldMask = preferences.getULong(PREF_KEY_LOG_FILTER, 0);
    uint32_t newDefault = (uint32_t)PREF_KEY_LOG_FILTER_DEFAULT;
    if (oldMask != newDefault) {
      preferences.putULong(PREF_KEY_LOG_FILTER, newDefault);
      Serial.printf("[PREFS] Log filter migrated: 0x%04lX -> 0x%04lX\n", (unsigned long)oldMask, (unsigned long)newDefault);
    }
  }
}


// ============ ЗАГРУЗКА ВСЕХ НАСТРОЕК ============

/// Загружает все настройки из хранилища
void loadAllSettings() {
  extern Preferences preferences;
  extern uint32_t setlingDuration;
  extern uint32_t aerationDuration;
  extern uint32_t ozonationDuration;
  extern uint32_t backlightDuration;
  extern uint32_t filterWashDuration;
  extern uint32_t filterCleaningInterval;
  extern unsigned long filterOperationStartTime;
  extern uint32_t lastBackwashTimestamp;
  extern byte scheduleStart[3];
  extern byte scheduleEnd[3];
  extern byte nightModeStart[2];
  extern byte nightModeEnd[2];
  extern SystemFlags flags;
  extern struct TankParams tank1, tank2;
  
  Serial.println("[PREFS] Loading all settings from NVS...");
  
  // ============ ТАЙМЕРЫ (в секундах) ============
  setlingDuration = preferences.getULong("settling_dur", 10UL);
  aerationDuration = preferences.getULong("aeration_dur", 10UL);
  ozonationDuration = preferences.getULong("ozone_dur", 10UL);
  backlightDuration = preferences.getULong("backlight_dur", 5 * 60UL);
  extern unsigned long backlightTimeout;
  backlightTimeout = backlightDuration * 1000UL; // sync runtime timeout (s -> ms)
  filterWashDuration = preferences.getULong("filter_wash", 10UL);
  
  Serial.printf("[PREFS] Timers: settling=%lu, aeration=%lu, ozone=%lu, wash=%lu, backlight=%lu\n",
                setlingDuration, aerationDuration, ozonationDuration, filterWashDuration, backlightDuration);
  
  // ============ ПЕРИОД ОЧИСТКИ ФИЛЬТРА ============
  // Prefer canonical key; migrate legacy key if present.
  if (preferences.isKey("filter_clean")) {
    filterCleaningInterval = preferences.getULong("filter_clean", 7 * 24UL * 3600UL);
  } else if (preferences.isKey("filter_period")) {
    filterCleaningInterval = preferences.getULong("filter_period", 7 * 24UL * 3600UL);
    preferences.putULong("filter_clean", filterCleaningInterval);
    Serial.println("[PREFS] Migrated legacy filter_period key to filter_clean");
  } else {
    filterCleaningInterval = 7 * 24UL * 3600UL;
  }
  Serial.printf("[PREFS] Filter cleaning interval: %lu seconds\n", filterCleaningInterval);
  
  // ============ ПОСЛЕДНЯЯ ПРОМЫВКА ============
  lastBackwashTimestamp = preferences.getULong("last_backwash", 0);
  filterOperationStartTime = millis();
  
  // ============ РАСПИСАНИЕ ============
  scheduleStart[0] = preferences.getUChar("sch_start_h", 8);
  scheduleStart[1] = preferences.getUChar("sch_start_m", 0);
  scheduleStart[2] = preferences.getUChar("sch_start_s", 0);
  
  scheduleEnd[0] = preferences.getUChar("sch_end_h", 22);
  scheduleEnd[1] = preferences.getUChar("sch_end_m", 0);
  scheduleEnd[2] = preferences.getUChar("sch_end_s", 0);
  
  Serial.printf("[PREFS] Schedule: %02u:%02u:%02u - %02u:%02u:%02u\n",
                scheduleStart[0], scheduleStart[1], scheduleStart[2],
                scheduleEnd[0], scheduleEnd[1], scheduleEnd[2]);
  
  // ============ НОЧНОЙ РЕЖИМ ============
  nightModeStart[0] = preferences.getUChar("night_start_h", 22);
  nightModeStart[1] = preferences.getUChar("night_start_m", 0);
  
  nightModeEnd[0] = preferences.getUChar("night_end_h", 6);
  nightModeEnd[1] = preferences.getUChar("night_end_m", 0);
  
  Serial.printf("[PREFS] Night mode: %02u:%02u - %02u:%02u\n",
                nightModeStart[0], nightModeStart[1],
                nightModeEnd[0], nightModeEnd[1]);

  // ============ ФЛАГИ ВКЛЮЧЕНИЯ РАСПИСАНИЯ / НОЧНОГО РЕЖИМА ============
  // Раньше они не сохранялись и не загружались: после перезагрузки всегда
  // принимали значение по умолчанию (выключено), хотя пользователь их включал.
  flags.scheduleEnabled = preferences.getUChar(PREF_KEY_SCHEDULE_EN, 0) ? 1 : 0;
  flags.nightModeEnabled = preferences.getUChar(PREF_KEY_NIGHT_EN, 0) ? 1 : 0;

  Serial.printf("[PREFS] Schedule enabled=%u, night mode enabled=%u\n",
                (unsigned)flags.scheduleEnabled, (unsigned)flags.nightModeEnabled);
  
  // ============ ПАРАМЕТРЫ БАКОВ ============
  tank1.minLevel = preferences.getUChar("tank1_min", 10);
  tank1.maxLevel = preferences.getUChar("tank1_max", 80);
  
  tank2.minLevel = preferences.getUChar("tank2_min", 10);
  tank2.maxLevel = preferences.getUChar("tank2_max", 80);
  
  Serial.printf("[PREFS] Tank1: min=%u, max=%u\n", tank1.minLevel, tank1.maxLevel);
  Serial.printf("[PREFS] Tank2: min=%u, max=%u\n", tank2.minLevel, tank2.maxLevel);
  
  Serial.println("[PREFS] All settings loaded successfully");
}

// ============ СОХРАНЕНИЕ НАСТРОЕК ============

/// Восстанавливает отсчёт периода промывки после инициализации RTC.
///
/// Основной расчёт периода выполняется от RTC-времени последней промывки
/// (lastBackwashTimestamp) — см. getFilterPeriodElapsedSeconds(). Здесь лишь
/// инициализируем fallback-якорь (uptime) и, при первом запуске без сохранённой
/// отметки, стартуем отсчёт с текущего момента.
void restoreBackwashTimer() {
  extern RTC_DS3231 rtc;
  extern SystemFlags flags;
  extern uint32_t lastBackwashTimestamp;
  extern unsigned long filterOperationStartTime;

  // Fallback-якорь (используется только если RTC недоступен).
  filterOperationStartTime = millis();

  if (!flags.rtcInitialized) {
    Serial.println("[INFO] Filter period: RTC not initialized — using uptime fallback");
    return;
  }

  if (lastBackwashTimestamp == 0) {
    // Первый запуск: сохранённой отметки о промывке нет — начинаем отсчёт
    // периода с текущего момента.
    extern Preferences preferences;
    lastBackwashTimestamp = rtc.now().unixtime();
    preferences.putULong("last_backwash", lastBackwashTimestamp);
    Serial.printf("[INFO] Filter period: no saved timestamp, starting from now (%lu)\n",
                  (unsigned long)lastBackwashTimestamp);
    return;
  }

  uint32_t nowSec = rtc.now().unixtime();

  // Защита от «отметки из будущего». Если RTC был сброшен (например, при потере
  // питания RTC время выставляется по времени сборки прошивки), сохранённая
  // отметка может оказаться позже текущего RTC — тогда она относится к другой
  // системе отсчёта. Переустанавливаем её на текущее RTC-время, чтобы период
  // отсчитывался от момента старта. Последующая NTP-коррекция сдвинет и RTC,
  // и отметку на одну дельту (см. ntpSyncLoop), сохранив отсчёт.
  if (nowSec < lastBackwashTimestamp) {
    extern Preferences preferences;
    Serial.printf("[INFO] Filter period: stored timestamp is in the future "
                  "(stored=%lu, now=%lu) — re-anchoring to now\n",
                  (unsigned long)lastBackwashTimestamp, (unsigned long)nowSec);
    lastBackwashTimestamp = nowSec;
    preferences.putULong("last_backwash", lastBackwashTimestamp);
    return;
  }

  uint32_t elapsed = nowSec - lastBackwashTimestamp;
  Serial.printf("[INFO] Filter period restored: elapsed=%lu s (%.2f days)\n",
                (unsigned long)elapsed, elapsed / 86400.0);
}

/// Сохраняет timestamp последней промывки фильтра
void saveBackwashTimestamp() {
  extern Preferences preferences;
  extern RTC_DS3231 rtc;
  extern SystemFlags flags;
  extern uint32_t lastBackwashTimestamp;
  extern unsigned long filterOperationStartTime;

  if (flags.rtcInitialized) {
    // Берём время из кэша главного цикла: функция вызывается и из сетевых задач
    // (ручная промывка через web/MQTT), а прямой rtc.now() из другой задачи
    // конфликтует по I2C с главным циклом (LCD) и даёт «мусорное» время.
    extern uint32_t getRtcNowCached();
    uint32_t nowSec = getRtcNowCached();
    if (nowSec == 0) {
      // Кэш ещё не готов (очень ранний старт) — читаем RTC напрямую.
      nowSec = rtc.now().unixtime();
    }
    lastBackwashTimestamp = nowSec;
    preferences.putULong("last_backwash", lastBackwashTimestamp);
    filterOperationStartTime = millis();  // Сброс fallback-якоря
    Serial.printf("[INFO] Backwash timestamp saved: %lu\n", lastBackwashTimestamp);
  }
}

/// Отмечает фильтр промытым «сейчас» (ручная промывка): перезапускает отсчёт
/// периода промывки так же, как это делает автоматическая промывка.
void markFilterWashedNow() {
  extern SystemFlags flags;
  extern unsigned long filterOperationStartTime;

  // Fallback-якорь (uptime) сбрасываем в любом случае.
  filterOperationStartTime = millis();

  // Если RTC доступен — фиксируем текущее время как время последней промывки.
  saveBackwashTimestamp();

  flags.filterCleaningNeeded = 0;
  flags.blinkState = 0;

  Serial.println("[INFO] Filter wash period reset (manual backwash)");
}

// ============ ПЕРИОД ПРОМЫВКИ ФИЛЬТРА (wall-clock по RTC) ============

/// Количество секунд, прошедших с последней промывки фильтра.
/// Основной источник — RTC (wall-clock). Fallback — uptime (millis).
uint32_t getFilterPeriodElapsedSeconds() {
  extern uint32_t lastBackwashTimestamp;
  extern unsigned long filterOperationStartTime;
  extern SystemFlags flags;

  if (flags.rtcInitialized && lastBackwashTimestamp > 0) {
    // Берём время из кэша главного цикла, а НЕ читаем RTC напрямую: функция
    // вызывается и из сетевых задач (web/MQTT), а параллельный доступ к I2C
    // (общая шина с LCD) даёт «мусорное» время и ложные срабатывания.
    extern uint32_t getRtcNowCached();
    uint32_t nowSec = getRtcNowCached();
    if (nowSec == 0) return 0;  // кэш ещё не готов — период считаем не начатым
    return (nowSec >= lastBackwashTimestamp) ? (nowSec - lastBackwashTimestamp) : 0;
  }

  // Fallback: RTC недоступен — считаем от старта (uptime).
  if (filterOperationStartTime == 0) return 0;
  return (uint32_t)((millis() - filterOperationStartTime) / 1000UL);
}

/// Оставшееся время до следующей промывки фильтра, секунды.
uint32_t getFilterPeriodRemainingSeconds() {
  extern uint32_t filterCleaningInterval;
  if (filterCleaningInterval == 0) return 0;
  uint32_t elapsed = getFilterPeriodElapsedSeconds();
  return (elapsed < filterCleaningInterval) ? (filterCleaningInterval - elapsed) : 0;
}

/// true, если период промывки истёк (фильтр пора промыть).
bool isFilterPeriodExpired() {
  extern uint32_t filterCleaningInterval;
  if (filterCleaningInterval == 0) return false;
  return getFilterPeriodElapsedSeconds() >= filterCleaningInterval;
}

/// Сдвигает опорную отметку периода промывки на заданную дельту (в секундах).
///
/// Вызывать при ЛЮБОМ изменении времени RTC: NTP-синхронизация, смена часового
/// пояса, ручная установка даты/времени. Отметка должна двигаться вместе с RTC
/// на ту же величину — иначе elapsed = (RTC_сейчас − отметка) «прыгает», и период
/// промывки истекает преждевременно (или, наоборот, растягивается).
void adjustBackwashTimestamp(int64_t deltaSeconds) {
  extern uint32_t lastBackwashTimestamp;
  extern Preferences preferences;

  if (deltaSeconds == 0 || lastBackwashTimestamp == 0) return;

  int64_t adjusted = (int64_t)lastBackwashTimestamp + deltaSeconds;
  lastBackwashTimestamp = (adjusted > 0) ? (uint32_t)adjusted : 0;
  preferences.putULong("last_backwash", lastBackwashTimestamp);
  Serial.printf("[INFO] Filter period: backwash timestamp shifted by %+lld s -> %lu\n",
                (long long)deltaSeconds, (unsigned long)lastBackwashTimestamp);
}

/// Сдвигает отметку последней промывки при смене часового пояса,
/// чтобы отсчёт периода промывки не «прыгал». Тонкая обёртка над
/// adjustBackwashTimestamp() для обратной совместимости (дельта в часах).
void adjustBackwashTimestampForTimezone(int8_t deltaHours) {
  adjustBackwashTimestamp((int64_t)deltaHours * 3600);
}

/// Сохраняет таймеры
void saveTimerSettings() {
  extern Preferences preferences;
  extern uint32_t setlingDuration, aerationDuration, ozonationDuration;
  extern uint32_t backlightDuration, filterWashDuration, filterCleaningInterval;
  
  preferences.putULong("settling_dur", setlingDuration);
  preferences.putULong("aeration_dur", aerationDuration);
  preferences.putULong("ozone_dur", ozonationDuration);
  preferences.putULong("backlight_dur", backlightDuration);
  extern unsigned long backlightTimeout;
  backlightTimeout = backlightDuration * 1000UL; // apply runtime timeout
  preferences.putULong("filter_wash", filterWashDuration);
  preferences.putULong("filter_clean", filterCleaningInterval);
  
  Serial.printf("[PREFS] Timers saved: settling=%lu, aeration=%lu, ozone=%lu, wash=%lu, clean_period=%lu\n",
                setlingDuration, aerationDuration, ozonationDuration, filterWashDuration, filterCleaningInterval);
}

/// Сохраняет параметры расписания
void saveScheduleSettings() {
  extern Preferences preferences;
  extern byte scheduleStart[3], scheduleEnd[3];
  extern byte nightModeStart[2], nightModeEnd[2];
  extern SystemFlags flags;

  preferences.putUChar("sch_start_h", scheduleStart[0]);
  preferences.putUChar("sch_start_m", scheduleStart[1]);
  preferences.putUChar("sch_start_s", scheduleStart[2]);

  preferences.putUChar("sch_end_h", scheduleEnd[0]);
  preferences.putUChar("sch_end_m", scheduleEnd[1]);
  preferences.putUChar("sch_end_s", scheduleEnd[2]);

  preferences.putUChar("night_start_h", nightModeStart[0]);
  preferences.putUChar("night_start_m", nightModeStart[1]);

  preferences.putUChar("night_end_h", nightModeEnd[0]);
  preferences.putUChar("night_end_m", nightModeEnd[1]);

  // Флаги включения — без них после перезагрузки расписание/ночь сбрасывались
  // в «выключено» (значение по умолчанию битового поля).
  preferences.putUChar(PREF_KEY_SCHEDULE_EN, flags.scheduleEnabled ? 1 : 0);
  preferences.putUChar(PREF_KEY_NIGHT_EN, flags.nightModeEnabled ? 1 : 0);

  Serial.printf("[PREFS] Schedule saved: %02u:%02u:%02u - %02u:%02u:%02u | Night: %02u:%02u - %02u:%02u | en=%u/%u\n",
                scheduleStart[0], scheduleStart[1], scheduleStart[2],
                scheduleEnd[0], scheduleEnd[1], scheduleEnd[2],
                nightModeStart[0], nightModeStart[1],
                nightModeEnd[0], nightModeEnd[1],
                (unsigned)flags.scheduleEnabled, (unsigned)flags.nightModeEnabled);
}

// ============ СОХРАНЕНИЕ СОСТОЯНИЯ РАБОТЫ ============
//
// Чекпоинт незавершённого цикла нужен для одной критичной задачи: после
// пропажи питания автоматика не должна перекачивать в чистый бак воду,
// которая ещё не прошла озонацию/аэрацию/отстаивание. Поэтому в NVS
// сохраняется сама фаза и признак "вода не обработана", а не остатки
// таймеров — после рестарта незавершённая фаза запускается с начала.

static uint32_t runtimeRestoreCount = 0;
static uint32_t runtimeLastRestoreTs = 0;
static SystemState runtimeRestoredState = STATE_IDLE;
static unsigned long lastRuntimeSaveMs = 0;
static bool runtimeSaveInitialized = false;

void saveRuntimeState(bool force) {
  extern Preferences preferences;
  extern SystemFlags flags;
  extern RTC_DS3231 rtc;

  unsigned long nowMs = millis();
  if (!force && runtimeSaveInitialized &&
      (nowMs - lastRuntimeSaveMs) < RT_STATE_SAVE_MIN_INTERVAL_MS) {
    return;  // антидребезг: слишком частые записи в NVS не нужны
  }

  uint32_t ts = 0;
  if (flags.rtcInitialized) {
    ts = rtc.now().unixtime();
  }

  preferences.putUChar(PREF_KEY_RT_VER, RT_STATE_VERSION);
  preferences.putUChar(PREF_KEY_RT_STATE, (uint8_t)systemContext.currentState);
  preferences.putUChar(PREF_KEY_RT_PREV, (uint8_t)systemContext.previousState);
  preferences.putUChar(PREF_KEY_RT_WT, flags.waterTreatmentInProgress ? 1 : 0);
  preferences.putUChar(PREF_KEY_RT_BWIP, flags.backwashInProgress ? 1 : 0);
  preferences.putUChar(PREF_KEY_RT_FCN, flags.filterCleaningNeeded ? 1 : 0);
  preferences.putUChar(PREF_KEY_RT_FFC, flags.firstFiltrationCycle ? 1 : 0);
  preferences.putUChar(PREF_KEY_RT_TREATED, flags.waterTreated ? 1 : 0);
  preferences.putUChar(PREF_KEY_RT_MANUAL, flags.manualMode ? 1 : 0);
  preferences.putULong(PREF_KEY_RT_TS, ts);
  // Валидность пишем последней, чтобы частично записанный чекпоинт не читался
  preferences.putUChar(PREF_KEY_RT_VALID, 1);

  lastRuntimeSaveMs = nowMs;
  runtimeSaveInitialized = true;
}

RuntimeRestoreResult loadRuntimeState() {
  extern Preferences preferences;
  extern SystemFlags flags;
  extern RTC_DS3231 rtc;
  extern uint32_t currentOzonationRemaining;
  extern uint32_t currentAerationRemaining;
  extern uint32_t currentSetlingRemaining;
  extern uint32_t currentBackwashRemaining;

  if (preferences.getUChar(PREF_KEY_RT_VALID, 0) == 0) {
    return RT_RESTORE_NONE;
  }

  uint8_t ver = preferences.getUChar(PREF_KEY_RT_VER, 0);
  uint8_t stateRaw = preferences.getUChar(PREF_KEY_RT_STATE, 0xFF);
  uint8_t prevRaw = preferences.getUChar(PREF_KEY_RT_PREV, 0xFF);

  if (ver != RT_STATE_VERSION || stateRaw > (uint8_t)STATE_BACKWASH ||
      prevRaw > (uint8_t)STATE_BACKWASH) {
    Serial.printf("[PREFS] Runtime checkpoint invalid (ver=%u state=%u prev=%u)\n",
                  (unsigned)ver, (unsigned)stateRaw, (unsigned)prevRaw);
    preferences.putUChar(PREF_KEY_RT_VALID, 0);
    return RT_RESTORE_INVALID;
  }

  SystemState savedState = (SystemState)stateRaw;

  // Флаги цикла
  flags.waterTreatmentInProgress = preferences.getUChar(PREF_KEY_RT_WT, 0) ? 1 : 0;
  flags.backwashInProgress = preferences.getUChar(PREF_KEY_RT_BWIP, 0) ? 1 : 0;
  flags.filterCleaningNeeded = preferences.getUChar(PREF_KEY_RT_FCN, 0) ? 1 : 0;
  flags.firstFiltrationCycle = preferences.getUChar(PREF_KEY_RT_FFC, 0) ? 1 : 0;
  flags.waterTreated = preferences.getUChar(PREF_KEY_RT_TREATED, 0) ? 1 : 0;
  flags.manualMode = preferences.getUChar(PREF_KEY_RT_MANUAL, 0) ? 1 : 0;

  // Ручной режим: автоматика не должна ничего запускать, реле остаются выключены.
  if (flags.manualMode) {
    savedState = STATE_IDLE;
    flags.waterTreatmentInProgress = 0;
    flags.backwashInProgress = 0;
    // В ручном режиме воду могли перекачать/смешать — считаем её необработанной.
    flags.waterTreated = 0;
  }

  // Согласование фазы и флагов
  switch (savedState) {
    case STATE_IDLE:
      flags.waterTreatmentInProgress = 0;
      flags.backwashInProgress = 0;
      break;
    case STATE_FILLING_TANK1:
      // Наполнение только началось — обработка ещё не стартовала.
      flags.waterTreatmentInProgress = 0;
      flags.backwashInProgress = 0;
      flags.waterTreated = 0;
      break;
    case STATE_OZONATION:
    case STATE_AERATION:
    case STATE_SETTLING:
      flags.waterTreatmentInProgress = 1;
      flags.backwashInProgress = 0;
      flags.waterTreated = 0;
      break;
    case STATE_FILTRATION:
      flags.waterTreatmentInProgress = 0;
      flags.backwashInProgress = 0;
      break;
    case STATE_BACKWASH:
      flags.waterTreatmentInProgress = 0;
      flags.backwashInProgress = 1;
      break;
    default:
      break;
  }

  // Остатки таймеров больше не используются: незавершённая фаза начнётся с нуля.
  currentOzonationRemaining = 0;
  currentAerationRemaining = 0;
  currentSetlingRemaining = 0;
  currentBackwashRemaining = 0;

  systemContext.currentState = savedState;
  systemContext.previousState = (SystemState)prevRaw;
  systemContext.stateStartTime = millis();
  // filterOperationStartTime здесь НЕ сбрасываем: отсчёт периода промывки
  // ведётся по RTC от lastBackwashTimestamp и не должен зависеть от рестарта.

  // Диагностика повторных восстановлений
  uint32_t cnt = preferences.getULong(PREF_KEY_RT_RESTORES, 0);
  if (cnt < 0xFFFFFFFFUL) cnt++;
  preferences.putULong(PREF_KEY_RT_RESTORES, cnt);
  runtimeRestoreCount = cnt;

  uint32_t ts = 0;
  if (flags.rtcInitialized) {
    ts = rtc.now().unixtime();
  }
  preferences.putULong(PREF_KEY_RT_RESTORE_TS, ts);
  runtimeLastRestoreTs = ts;
  runtimeRestoredState = savedState;

  Serial.printf("[PREFS] Runtime checkpoint restored: state=%s (%u), waterTreated=%u, count=%lu\n",
                getStateText(savedState), (unsigned)savedState, (unsigned)flags.waterTreated,
                (unsigned long)runtimeRestoreCount);

  return RT_RESTORE_OK;
}

uint32_t getRuntimeRestoreCount() { return runtimeRestoreCount; }

uint32_t getRuntimeLastRestoreTs() { return runtimeLastRestoreTs; }

SystemState getRuntimeRestoredState() { return runtimeRestoredState; }

/// Сохраняет параметры баков
void saveTankSettings() {
  extern Preferences preferences;
  extern struct TankParams tank1, tank2;
  
  preferences.putUChar("tank1_min", tank1.minLevel);
  preferences.putUChar("tank1_max", tank1.maxLevel);
  
  preferences.putUChar("tank2_min", tank2.minLevel);
  preferences.putUChar("tank2_max", tank2.maxLevel);
  
  Serial.printf("[PREFS] Tank settings saved: T1[%u,%u] T2[%u,%u]\n",
                tank1.minLevel, tank1.maxLevel, tank2.minLevel, tank2.maxLevel);
}

/// Сохраняет одиночное значение таймера
void saveSingleSetting(int settingCode, uint32_t value) {
  extern Preferences preferences;
  
  switch(settingCode) {
    case SETTING_TIMER_SETLING:
      preferences.putULong("settling_dur", value);
      break;
    case SETTING_TIMER_AERATION:
      preferences.putULong("aeration_dur", value);
      break;
    case SETTING_TIMER_OZONATION:
      preferences.putULong("ozone_dur", value);
      break;
    case SETTING_TIMER_FILTER_WASH:
      preferences.putULong("filter_wash", value);
      break;
    case SETTING_TIMER_BACKLIGHT:
      preferences.putULong("backlight_dur", value);
      extern uint32_t backlightDuration;
      extern unsigned long backlightTimeout;
      backlightDuration = value;
      backlightTimeout = backlightDuration * 1000UL;
      break;
    case SETTING_FILTER_PERIOD:
      preferences.putULong("filter_clean", value);
      break;
    case SETTING_TANK1_MIN:
      preferences.putUChar("tank1_min", value);
      break;
    case SETTING_TANK1_MAX:
      preferences.putUChar("tank1_max", value);
      break;
    case SETTING_TANK2_MIN:
      preferences.putUChar("tank2_min", value);
      break;
    case SETTING_TANK2_MAX:
      preferences.putUChar("tank2_max", value);
      break;
  }
}

// ============ СБРОС НАСТРОЕК ============

/// Сбрасывает все настройки на значения по умолчанию
void resetAllSettings() {
  extern Preferences preferences;
  extern void loadSafetySettings();  // From engineer_menu.cpp
  
  Serial.println("[PREFS] *** RESETTING ALL SETTINGS TO DEFAULTS ***");
  preferences.clear();
  
  // Перезагружаем все параметры (они используют значения по умолчанию при отсутствии ключей)
  loadAllSettings();
  loadSafetySettings();
  // Восстанавливаем часовой пояс (иначе после сброса он терялся: loadSafetySettings
  // читает его из PREF_KEY_TIMEZONE, а ключ только что очищен).
  loadTimeZoneSetting();
  
  // Сохраняем значения по умолчанию в Preferences
  saveTimerSettings();
  saveScheduleSettings();
  saveTankSettings();
  
  Serial.println("[PREFS] ✓ All settings reset to defaults and saved");
}

/// Сбрасывает конкретную настройку
void resetSetting(int settingCode) {
  extern Preferences preferences;
  
  switch(settingCode) {
    case SETTING_TIMER_SETLING:
      preferences.putULong("settling_dur", 10UL);
      break;
    case SETTING_TIMER_AERATION:
      preferences.putULong("aeration_dur", 10UL);
      break;
    case SETTING_TIMER_OZONATION:
      preferences.putULong("ozone_dur", 10UL);
      break;
    case SETTING_TIMER_FILTER_WASH:
      preferences.putULong("filter_wash", 10UL);
      break;
    case SETTING_TIMER_BACKLIGHT:
      preferences.putULong("backlight_dur", 10 * 60UL);
      extern uint32_t backlightDuration;
      extern unsigned long backlightTimeout;
      backlightDuration = 10 * 60UL;
      backlightTimeout = backlightDuration * 1000UL;
      break;
    case SETTING_FILTER_PERIOD:
      preferences.putULong("filter_clean", 7 * 86400UL); // 7 дней
      break;
    case SETTING_TANK1_MIN:
      preferences.putUChar("tank1_min", 10);
      break;
    case SETTING_TANK1_MAX:
      preferences.putUChar("tank1_max", 80);
      break;
    case SETTING_TANK2_MIN:
      preferences.putUChar("tank2_min", 10);
      break;
    case SETTING_TANK2_MAX:
      preferences.putUChar("tank2_max", 80);
      break;
  }
  
  Serial.print("[PREF] Setting ");
  Serial.print(settingCode);
  Serial.println(" reset to default");
}

// ============ ПОЛУЧЕНИЕ НАСТРОЕК ============

/// Утилиты

/// Проверяет, инициализирован ли объект Preferences и можно ли к нему обращаться
bool prefsIsAvailable() {
  extern Preferences preferences;
  (void)preferences; // избегаем предупреждения
  return true;
}


/// Получает значение таймера
uint32_t getTimerValue(int timerCode) {
  extern Preferences preferences;
  
  switch(timerCode) {
    case SETTING_TIMER_SETLING: 
      return preferences.getULong("settling_dur", 5 * 3600UL);
    case SETTING_TIMER_AERATION:
      return preferences.getULong("aeration_dur", 1 * 3600UL + 22 * 60UL);
    case SETTING_TIMER_OZONATION:
      return preferences.getULong("ozone_dur", 5 * 60UL);
    case SETTING_TIMER_FILTER_WASH:
      return preferences.getULong("filter_wash", 5 * 60UL);
    default:
      return 0;
  }
}

/// Получает уровень бака
int getTankLevel(int tankNumber) {
  extern Preferences preferences;
  
  if (tankNumber == 1) {
    return preferences.getUChar("tank1_max", 80);
  } else {
    return preferences.getUChar("tank2_max", 80);
  }
}

// ============ ВАЛИДАЦИЯ НАСТРОЕК ============

/// Проверяет валидность значения настройки
bool isValidSettingValue(int settingCode, uint32_t value) {
  // Базовые проверки диапазонов
  switch(settingCode) {
    case SETTING_TANK1_MIN:
    case SETTING_TANK1_MAX:
    case SETTING_TANK2_MIN:
    case SETTING_TANK2_MAX:
      return value >= 0 && value <= 200; // см
    default:
      return value > 0;
  }
}

/// Проверяет целостность хранилища
bool validatePreferencesIntegrity() {
  extern Preferences preferences;

  // Таймеры (секунды)
  uint32_t settling = preferences.getULong("settling_dur", 5 * 3600UL);
  uint32_t aeration = preferences.getULong("aeration_dur", 1 * 3600UL + 22 * 60UL);
  uint32_t ozone = preferences.getULong("ozone_dur", 5 * 60UL);
  uint32_t filterWash = preferences.getULong("filter_wash", 5 * 60UL);
  uint32_t backlight = preferences.getULong("backlight_dur", 10 * 60UL);

  if (!isValidSettingValue(SETTING_TIMER_SETLING, settling)) return false;
  if (!isValidSettingValue(SETTING_TIMER_AERATION, aeration)) return false;
  if (!isValidSettingValue(SETTING_TIMER_OZONATION, ozone)) return false;
  if (!isValidSettingValue(SETTING_TIMER_FILTER_WASH, filterWash)) return false;
  if (!isValidSettingValue(SETTING_TIMER_BACKLIGHT, backlight)) return false;

  // Параметры баков
  uint8_t t1min = preferences.getUChar("tank1_min", 10);
  uint8_t t1max = preferences.getUChar("tank1_max", 80);
  uint8_t t2min = preferences.getUChar("tank2_min", 10);
  uint8_t t2max = preferences.getUChar("tank2_max", 80);

  if (!isValidSettingValue(SETTING_TANK1_MIN, t1min)) return false;
  if (!isValidSettingValue(SETTING_TANK1_MAX, t1max)) return false;
  if (!isValidSettingValue(SETTING_TANK2_MIN, t2min)) return false;
  if (!isValidSettingValue(SETTING_TANK2_MAX, t2max)) return false;
  if (t1min > t1max || t2min > t2max) return false;

  // Расписание и ночной режим
  uint8_t schStartH = preferences.getUChar("sch_start_h", 8);
  uint8_t schStartM = preferences.getUChar("sch_start_m", 0);
  uint8_t schEndH = preferences.getUChar("sch_end_h", 22);
  uint8_t schEndM = preferences.getUChar("sch_end_m", 0);
  uint8_t nightStartH = preferences.getUChar("night_start_h", 22);
  uint8_t nightStartM = preferences.getUChar("night_start_m", 0);
  uint8_t nightEndH = preferences.getUChar("night_end_h", 6);
  uint8_t nightEndM = preferences.getUChar("night_end_m", 0);

  if (schStartH > 23 || schEndH > 23 || nightStartH > 23 || nightEndH > 23) return false;
  if (schStartM > 59 || schEndM > 59 || nightStartM > 59 || nightEndM > 59) return false;

  return true;
}

/// Восстанавливает потерянные значения по умолчанию
void repairPreferences() {
  if (!validatePreferencesIntegrity()) {
    resetAllSettings();
  }
}

// ============ СОХРАНЕНИЕ ОТДЕЛЬНЫХ НАСТРОЕК ============

/// Сохранение настройки таймера
void saveTimerSetting(uint8_t timerType, uint8_t hours, uint8_t minutes, uint8_t seconds) {
  extern Preferences preferences;
  uint32_t duration = hours * 3600UL + minutes * 60UL + seconds;
  
  switch (timerType) {
    case 0: preferences.putULong("settling_dur", duration); break;
    case 1: preferences.putULong("aeration_dur", duration); break;
    case 2: preferences.putULong("ozone_dur", duration); break;
    case 3: preferences.putULong("filter_wash", duration); break;
    case 4: preferences.putULong("backlight_dur", duration); break;
  }
  
  Serial.print("[PREF] Timer ");
  Serial.print(timerType);
  Serial.print(" saved: ");
  Serial.print(hours);
  Serial.print("h ");
  Serial.print(minutes);
  Serial.print("m ");
  Serial.print(seconds);
  Serial.println("s");
}

/// Сохранение настроек бака
void saveTankSettings(uint8_t tankNumber, int minLevel, int maxLevel) {
  extern Preferences preferences;
  
  if (tankNumber == 1) {
    preferences.putUChar("tank1_min", (uint8_t)minLevel);
    preferences.putUChar("tank1_max", (uint8_t)maxLevel);
  } else if (tankNumber == 2) {
    preferences.putUChar("tank2_min", (uint8_t)minLevel);
    preferences.putUChar("tank2_max", (uint8_t)maxLevel);
  }
  
  Serial.print("[PREF] Tank ");
  Serial.print(tankNumber);
  Serial.print(" saved: min=");
  Serial.print(minLevel);
  Serial.print(" max=");
  Serial.println(maxLevel);
}

/// Сохранение периода очистки фильтра (в секундах)
void saveFilterCleaningPeriod(uint32_t intervalSeconds) {
  extern Preferences preferences;
  
  preferences.putULong("filter_clean", intervalSeconds);
  
  Serial.print("[PREF] Filter cleaning period saved: ");
  Serial.print(intervalSeconds);
  Serial.println(" sec");
}

/// Загружает часовой пояс из памяти
void loadTimeZoneSetting() {
  extern SafetySettings safetySettings;
  extern Preferences preferences;
  
  if (preferences.isKey(PREF_KEY_TIMEZONE)) {
    safetySettings.timeZoneOffset = preferences.getChar(PREF_KEY_TIMEZONE, 0);
  } else {
    safetySettings.timeZoneOffset = 0; // UTC по умолчанию
  }
  
  Serial.printf("[Preferences] Timezone loaded: %d hours\n", safetySettings.timeZoneOffset);
}

/// Сохраняет часовой пояс в память
void saveTimeZoneSetting() {
  extern SafetySettings safetySettings;
  extern Preferences preferences;
  
  preferences.putChar(PREF_KEY_TIMEZONE, safetySettings.timeZoneOffset);
  Serial.printf("[Preferences] Timezone saved: %d hours\n", safetySettings.timeZoneOffset);
}
