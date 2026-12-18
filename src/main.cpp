/**
 * @file main.cpp
 * @brief Главный файл системы управления водоочисткой на ESP32
 *
 * @details
 * Система управления водоочисткой для ESP32 с поддержкой:
 * - Автоматического цикла обработки воды (озонация, аэрация, фильтрация)
 * - Управления через энкодер с LCD меню (20x4)
 * - Мониторинга уровня воды через УЗ датчики
 * - Логирования событий (RAM + SD-карта, UI в LittleFS)
 * - Защиты от аварийных ситуаций
 * - Расписания работы и ночного режима
 *
 * @version 1.4.1 (ESP32)
 */

// ============ ПОДКЛЮЧЕНИЕ ВСЕХ МОДУЛЕЙ ============
#include <Arduino.h>

#include "config.h"
#include "display.h"
#include "emergency.h"
#include "encoder.h"
#include "engineer_menu.h"
#include "event_logging.h"
#include "prefs.h"
#include "relay_control.h"
#include "sensors.h"
#include "state_machine.h"
#include "structures.h"
#include "timers.h"
#include "utils.h"
#include "web_server.h"
#include "ota_update.h"
#ifdef ENABLE_WIFI
#include "vqtt.h"
#if ENABLE_OTA
#include <ArduinoOTA.h>
#endif
#endif
#include <SD.h>  // required for SD test in setup

#include "wifi_manager.h"

// ============ FORWARD DECLARATIONS ============
// Обеспечиваем видимость функций из других модулей
extern void initializePreferences();
extern void loadAllSettings();
extern void initRTC();
extern void initWatchdog();
extern void initI2C();
extern bool isTimeElapsed(unsigned long& lastTime, unsigned long interval);
extern void updateCountdownTimers();
extern void checkForHang();
extern void saveWDTStats();
extern const char* getResetReason();
extern void runSystemDiagnostics();
extern void restoreBackwashTimer();
extern void loadSafetySettings();
extern void loadTimeZoneSetting();

// ============ ГЛОБАЛЬНЫЕ ПЕРЕМЕННЫЕ (ОБЪЕКТЫ) ============

/// РТЦ модуль
RTC_DS3231 rtc;

/// Система Preferences для ESP32 (вместо EEPROM)
Preferences preferences;

/// LCD дисплей (20x4 на адресе 0x27) — теперь обёртка SafeLCD
SafeLCD lcd(LCD_ADDR, LCD_COLS, LCD_ROWS);

// ============ ГЛОБАЛЬНЫЕ ФЛАГИ И СОСТОЯНИЕ ============

/// Spinlock для синхронизации доступа к flags из разных задач (loop, WebSocket, MQTT)
portMUX_TYPE flagsMux = portMUX_INITIALIZER_UNLOCKED;

/// Флаги состояния системы
SystemFlags flags;

/// Системный контекст (поэтапная миграция глобалов)
SystemContext systemContext = {STATE_IDLE, STATE_IDLE, 0};

unsigned long filterOperationStartTime = 0;
uint32_t lastBackwashTimestamp =
    0;  ///< Unix timestamp последней промывки (для восстановления при перезагрузке)

// ============ ПАРАМЕТРЫ БАКОВ ============

/// Параметры бака 1
TankParams tank1 = {10, 80};
/// Параметры бака 2
TankParams tank2 = {10, 80};
/// Текущий уровень бака 1 (см)
int tank1Level = 0;
/// Текущий уровень бака 2 (см)
int tank2Level = 0;
/// Текущий уровень бака 1 (см, измеренный с помощью УЗ датчика)
int tank1RawDistance = 0;
/// Текущий уровень бака 2 (см, измеренный с помощью УЗ датчика)
int tank2RawDistance = 0;

// ============ СТАТИСТИКА WATCHDOG ============

/// Статистика сбросов WDT
WDTStats wdtStats;

/// Настройки безопасности (инженерное меню)
SafetySettings safetySettings = {
    DEFAULT_TIMEOUT_FILLING,              // timeoutFilling (минуты)
    DEFAULT_TIMEOUT_OZONATION,            // timeoutOzonation
    DEFAULT_TIMEOUT_AERATION,             // timeoutAeration
    DEFAULT_TIMEOUT_SETTLING,             // timeoutSettling
    DEFAULT_TIMEOUT_FILTRATION,           // timeoutFiltration
    DEFAULT_TIMEOUT_BACKWASH,             // timeoutBackwash
    ENGINEER_PASSWORD,                    // engineerPassword
    WATCHDOG_ENABLED,                     // watchdogEnabled
    WDT_TIMEOUT_SECONDS,                  // watchdogTimeout
    DEFAULT_PUMP_DRY_TIMEOUT_SECONDS,     // pumpDryTimeoutSeconds
    DEFAULT_PUMP_MIN_LEVEL_DELTA_CM,      // pumpMinLevelDeltaCm
    DEFAULT_PUMP_DRY_CONSECUTIVE_CHECKS,  // pumpDryConsecutiveChecks
    DEFAULT_SENSOR_POLL_PERIOD            // sensorPollPeriod
};

/// Флаг авторизации в инженерном меню
bool engineerModeUnlocked = false;

// ============ НАСТРОЙКИ ТАЙМЕРОВ (в секундах) ============

uint32_t setlingDuration = 5 * 3600UL;                ///< Время отстаивания (5ч)
uint32_t aerationDuration = 1 * 3600UL + 22 * 60UL;   ///< Время аэрации (1ч 22м)
uint32_t ozonationDuration = 5 * 60UL;                ///< Время озонации (5м)
uint32_t backlightDuration = 5 * 60UL;                ///< Таймаут подсветки (5м)
uint32_t filterWashDuration = 5 * 60UL;               ///< Время промывки (5м)
uint32_t filterCleaningInterval = 7 * 24UL * 3600UL;  ///< Интервал чистки (7 дней)

// ============ РАСПИСАНИЕ И НОЧНОЙ РЕЖИМ ============

byte scheduleStart[3] = {8, 0, 0};  ///< Начало расписания (8:00:00)
byte scheduleEnd[3] = {22, 0, 0};   ///< Конец расписания (22:00:00)
byte nightModeStart[2] = {22, 0};   ///< Начало ночи (22:00)
byte nightModeEnd[2] = {6, 0};      ///< Конец ночи (6:00)

// ============ ОСТАВШИЕСЯ ВРЕМЕНА ТАЙМЕРОВ ============

uint32_t currentAerationRemaining = 0;
uint32_t currentOzonationRemaining = 0;
uint32_t currentSetlingRemaining = 0;
uint32_t currentBackwashRemaining = 0;

// ============ СОХРАНЁННОЕ СОСТОЯНИЕ ПЕРЕД РУЧНЫМ РЕЖИМОМ ============
SystemState savedStateBeforeManual = STATE_IDLE;
unsigned long savedStateStartTime = 0;
uint8_t savedWaterTreatmentInProgress = 0;
uint8_t savedBackwashInProgress = 0;
uint32_t savedOzonationRemaining = 0;
uint32_t savedAerationRemaining = 0;
uint32_t savedSetlingRemaining = 0;
uint32_t savedBackwashRemaining = 0;
unsigned long manualModeEntryTime = 0;

// ============ ЖУРНАЛ СОБЫТИЙ ============

/// Массив событий (последние EVENT_LOG_BUFFER_SIZE записей в ОЗУ)
EventLog eventLogs[EVENT_LOG_BUFFER_SIZE];
/// Индекс текущего события в циклическом буфере
uint8_t eventLogIndex = 0;

// ============ ПЕРЕМЕННЫЕ ДЛЯ ЭНКОДЕРА ============

// encoderPos, encoderButtonPressed, lastEncoderInterrupt объявлены в encoder.cpp
extern volatile int encoderPos;
extern volatile bool encoderButtonPressed;
extern volatile unsigned long lastEncoderInterrupt;

volatile bool buttonPressed = false;
unsigned long lastEncoderAction = 0;
unsigned long lastActivityTime = 0;

// ============ ПЕРЕМЕННЫЕ МЕНЮ ============

unsigned long menuIdleTimerStart = 0;
unsigned long lastEncoderCheck = 0;
unsigned long lastEncoderRotationTime = 0;  ///< Дребезг вращения энкодера
unsigned long lastEncoderButtonTime = 0;    ///< Дребезг кнопки энкодера
int filterWashScrollOffset = 0;
int eventListScrollOffset = 0;
int eventDetailPage = 0;
int currentFilterType = 0;

// ============ ПЕРЕМЕННЫЕ АВАРИЙНОГО РЕЖИМА ============

char emergencyMessage[41] = "";
unsigned long emergencyLastBlinkTime = 0;
unsigned long emergencyLastRuntimeUpdate = 0;

// ============ ПЕРЕМЕННЫЕ ДЛЯ ВОССТАНОВЛЕНИЯ ПОСЛЕ МЕНЮ ============

SystemState stateBeforeMenu = STATE_IDLE;
unsigned long stateTimeBeforeMenu = 0;
int tank1LevelBeforeMenu = 0;
int tank2LevelBeforeMenu = 0;
bool tank1EmptyBeforeMenu = false;
bool tank2EmptyBeforeMenu = false;
bool waterTreatmentWasInProgress = false;
bool filtrationWasInProgress = false;
bool backwashWasInProgress = false;
uint32_t remainingOzonationBeforeMenu = 0;
uint32_t remainingAerationBeforeMenu = 0;
uint32_t remainingSetlingBeforeMenu = 0;

// ============ НОЧНОЙ РЕЖИМ ============

bool nightPauseActive = false;
bool timeoutWasSaved = false;
unsigned long savedBacklightTimeout = 0;
unsigned long backlightTimeout = 5 * 60 * 1000UL;

// ============ СЧЕТЧИКИ И ТАЙМЕРЫ ============

unsigned long lastBlinkUpdate = 0;
unsigned long lastEmergencyUpdate = 0;
unsigned long stateUpdateTimerLast = 0;
unsigned long displayUpdateTimerLast = 0;
unsigned long sensorPollTimerLast = 0;
unsigned long emergencyCheckTimerLast = 0;
unsigned long wdtStatsSaveTimerLast = 0;
unsigned long blinkTimerLast = 0;
unsigned long countdownTimerLast = 0;  // Отдельный таймер для updateCountdownTimers()
unsigned long loopStartTime = 0;
unsigned long hangDetectionTime = 0;
unsigned long runtimeStateSaveTimerLast = 0;

/// Количество дней для отложенной очистки старых логов (запрос из Web UI)
uint32_t pendingPruneDays = 0;

// ============ СТРУКТУРЫ МЕНЮ ============

/// Массив пунктов меню
Menu menuItems[50];
/// Количество пунктов в меню
int menuLen = 0;

// ============ ФИЛЬТРОВАННЫЕ СОБЫТИЯ ============

int filteredEventCount = 0;
int filteredEventIndices[EVENT_LOG_BUFFER_SIZE];

// ============ ПИНЫ И ТАЙМЕРЫ НАСОСОВ ============

unsigned long emergencyPumpTimerStart = 0;
unsigned long emergencyPump2TimerStart = 0;

// ============ ПРОТОТИПЫ ФУНКЦИЙ ============

/// Инициализация пинов
void initPins();

/// Функции синхронизации и тайм-ауты (в loop)
void loopESP32();

#ifdef ENABLE_WIFI
// Единственный путь инициализации Wi-Fi — initWifiManager() из wifi_manager.cpp.
// Дублирующая реализация softAP удалена: два независимых пути запуска AP
// приводили к конфликтам режимов и повторной регистрации обработчиков событий.
#endif

// ============ SETUP - ИНИЦИАЛИЗАЦИЯ СИСТЕМЫ ============

/**
 * @brief Главная функция инициализации
 * @details Вызывается один раз при включении ESP32
 *
 * Порядок инициализации:
 * 1. Инициализация последовательного порта
 * 2. Инициализация пинов (реле, энкодер, датчики)
 * 3. Инициализация дисплея
 * 4. Инициализация I2C шины
 * 5. Инициализация файловой системы LittleFS (UI)
 * 6. Загрузка настроек из Preferences
 * 7. Инициализация RTC часов
 * 8. Инициализация Watchdog
 * 9. Загрузка журнала событий (из SD при доступе, иначе RAM/LittleFS)
 * 10. Логирование старта системы
 */
void setup() {
    Serial.begin(115200);
    delay(1000);

    Serial.println("\n\n=== ESP32 Water System v12.0 ===");
    Serial.printf("Build: %s %s\n", __DATE__, __TIME__);
    Serial.println("Initializing...\n");

    // Диагностика перезагрузок: печатаем причину последнего сброса сразу после старта,
    // чтобы её было видно в Serial-мониторе без доступа к веб-интерфейсу.
    printResetReason();

    // Очистка флагов
    memset(&flags, 0, sizeof(flags));

    // Инициализация LCD дисплея
    lcd.init();
    lcd.backlight();
    lcd.display();
    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("WatersysPro v");
    lcd.print(FIRMWARE_VERSION);
    lcd.setCursor(0, 1);
    lcd.print("Initializing...");
    // Пауза 5 секунд для читаемости заставки
    delay(5000);

    // Инициализация пинов
    initPins();

    // I2C шина
    Wire.begin(I2C_SDA, I2C_SCL);
    initI2C();

    // Файловая система (LittleFS) - инициализируем для веб-интерфейса
    bool littleFSMounted = false;
    for (int attempt = 0; attempt < 3 && !littleFSMounted; attempt++) {
        if (LittleFS.begin(true)) {
            littleFSMounted = true;
            Serial.println("[INFO] LittleFS mounted successfully");
            Serial.printf("[INFO] LittleFS total: %u, used: %u\n", LittleFS.totalBytes(), LittleFS.usedBytes());
        } else {
            Serial.printf("[WARN] LittleFS mount attempt %d failed\n", attempt + 1);
            delay(100);
        }
    }
    if (!littleFSMounted) {
        Serial.println("[ERROR] LittleFS mount failed after 3 attempts!");
    } else {
        // Проверка наличия необходимых файлов веб-интерфейса
        const char* requiredFiles[] = {"/index.html", "/logfilter.html"};
        for (const char* file : requiredFiles) {
            if (!LittleFS.exists(file)) {
                Serial.printf("[WARN] Required file %s not found in LittleFS\n", file);
            }
        }
    }

    // SD card (SPI) - optional; mounts if present and prints status to Serial
    initSD();

    // Инициализация массива событий нулями
    memset(eventLogs, 0, sizeof(eventLogs));

    // Диагностика системы при старте
    runSystemDiagnostics();

    // Загрузка настроек и инициализация хранилища
    initializePreferences();
    loadAllSettings();
    loadSafetySettings();   // Загрузка настроек безопасности (инженерное меню)
    loadTimeZoneSetting();  // Загрузка часового пояса

#ifdef ENABLE_WIFI
                            // Инициализируем RTC до модулей, которые логируют события
                            // (предотвращает crash при rtc.now())
    initRTC();
    // Посев системного времени ESP32 из RTC: делает time()/localtime() валидными
    // даже без сети (NTP затем лишь уточнит значение). Не перезаписывает RTC.
    seedSystemTimeFromRTC();
    initWifiManager();
    initWebServer();
    // VQTT (MQTT) client initialization - will connect when Wi-Fi is available
    initVQTT();

    // OTA (Over-The-Air) обновление прошивки
    #if ENABLE_OTA
    {
      ArduinoOTA.setHostname("watersys");
      ArduinoOTA.setPassword("watersys_ota");  // Пароль для OTA (изменить в продакшене)
      ArduinoOTA.onStart([]() {
        // Общая подготовка (реле OFF, IDLE, чекпоинт) — та же, что для
        // локального обновления через веб-интерфейс и с SD-карты.
        prepareForOta("ota");
        Serial.println("[OTA] Update started — relays OFF");
      });
      ArduinoOTA.onEnd([]() {
        Serial.println("[OTA] Update complete, rebooting...");
      });
      ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
        Serial.printf("[OTA] Progress: %u%%\r", (progress * 100) / total);
      });
      ArduinoOTA.onError([](ota_error_t error) {
        Serial.printf("[OTA] Error[%u]: ", error);
        if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
        else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
        else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
        else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
        else if (error == OTA_END_ERROR) Serial.println("End Failed");
      });
      ArduinoOTA.begin();
      Serial.println("[OTA] Ready");
    }
    #endif
#endif

    // RTC (инициализация уже выполнена ранее)

    // Восстановление таймера промывки после инициализации RTC
    restoreBackwashTimer();

    // Восстановление чекпоинта незавершённого цикла.
    // Здесь читаются только данные (состояние и флаги). Выходы (реле) будут
    // применены позже — после initSensors()/initDisplay(), чтобы не включать
    // насосы по нулевым показаниям датчиков.
    RuntimeRestoreResult restoreResult = loadRuntimeState();
    if (restoreResult == RT_RESTORE_INVALID) {
        // Повреждённый чекпоинт — безопасный старт: воду считаем необработанной,
        // чтобы она не попала в чистый бак без обработки.
        flags.manualMode = 0;
        flags.waterTreatmentInProgress = 0;
        flags.backwashInProgress = 0;
        flags.waterTreated = 0;
        systemContext.currentState = STATE_IDLE;
        systemContext.previousState = STATE_IDLE;
        systemContext.stateStartTime = millis();
        Serial.println("[SETUP] Runtime checkpoint invalid — safe IDLE start");
        saveEventLog(LOG_ERROR, EVENT_UNEXPECTED_STATE_CHANGE, 0);
    } else if (restoreResult == RT_RESTORE_OK) {
        uint32_t restoreCount = getRuntimeRestoreCount();
        Serial.printf("[SETUP] Restoring phase %s after power loss (count=%lu)\n",
                      getStateText(systemContext.currentState), (unsigned long)restoreCount);
        if (restoreCount >= RT_RESTORE_WARN_THRESHOLD) {
            // Частые сбои питания: цикл перезапускается снова и снова.
            // Работу не блокируем, но предупреждаем в журнале и веб-интерфейсе.
            saveEventLog(LOG_WARNING, EVENT_RUNTIME_RESTORE_REPEATED,
                         (uint16_t)restoreCount);
        }
    } else {
        // Чекпоинта нет — обычный старт
        flags.waterTreatmentInProgress = 0;
        flags.backwashInProgress = 0;
    }

    // Инициализация энкодера
    initEncoder();

    // Инициализация датчиков
    initSensors();

    // Инициализация дисплея
    initDisplay();

    // Инициализация подсистемы журнала (мьютекс ОЗУ-буфера + номер активного
    // файла на SD) — до первой записи/загрузки событий.
    initEventLogging();

    // Загрузка журнала событий (SD-карта — может быть медленно)
    loadEventLogs();

    // Инициализация аварийного мониторинга
    initEmergencyMonitoring();

    // Датчики и дисплей инициализированы — можно безопасно применять
    // восстановленную фазу (включить реле и армить защиту насосов).
    if (restoreResult == RT_RESTORE_OK) {
        applyRestoredState();
    } else {
        turnOffAllRelays();
    }

    // Флаги инициализации завершены
    flags.backlightOn = true;
    flags.displayOn = true;
    flags.setupComplete = true;

    lastActivityTime = millis();
    loopStartTime = millis();

    // Логируем старт системы
    saveEventLog(LOG_INFO, EVENT_SYSTEM_START, 0);

    // Диагностика перезагрузок: фиксируем причину последнего сброса в журнале событий,
    // чтобы её можно было увидеть через Web UI / SD-лог / MQTT без Serial-монитора.
    saveEventLog(LOG_INFO, EVENT_RESET_REASON, (uint16_t)getResetReasonCode());

    lcd.clear();
    lcd.setCursor(0, 0);
    lcd.print("System ready!");
    delay(2000);
    forceRedisplay();

    // Watchdog включается ПОСЛЕДНИМ — после всех инициализаций,
    // чтобы медленные операции (SD, I2C, WiFi) не вызвали WDT panic
    initWatchdog();
}

// ============ LOOP - ОСНОВНОЙ ЦИКЛ ============

/**
 * @brief Главный цикл выполнения
 * @details Вызывается непрерывно после setup()
 *
 * Порядок выполнения в цикле:
 * 1. Сброс watchdog таймера
 * 2. Чтение датчиков уровня воды
 * 3. Обработка энкодера
 * 4. Управление подсветкой и дисплеем
 * 5. Обновление аварийного мониторинга
 * 6. Обновление таймеров и их обратного отсчета
 * 7. Проверка и очистка старых логов
 * 8. Валидация состояния реле
 * 9. Проверка на зависание системы
 */
void loop() { loopESP32(); }

void loopESP32() {
    // Сброс watchdog — кормим всегда: при выключенном тумблере TWDT остаётся
    // инициализированным (trigger_panic=false) и лишь логирует таймаут.
    WDT_RESET();

    // OTA: проверяем запросы на обновление прошивки по WiFi
    #if defined(ENABLE_WIFI) && ENABLE_OTA
    ArduinoOTA.handle();
    #endif

    // Мигание для индикации (используется в отображении)
    static unsigned long blinkTimerLast = 0;
    if (isTimeElapsed(blinkTimerLast, 500)) {
        flags.blinkState = !flags.blinkState;
    }

    loopStartTime = millis();

    // Чтение датчиков по настраиваемому периоду (0.1s units: 1..20 -> 100..2000 ms)
    unsigned long pollMs = (unsigned long)safetySettings.sensorPollPeriod * 100UL;
    if (pollMs < 100) pollMs = 100;  // нижняя граница
    if (isTimeElapsed(sensorPollTimerLast, pollMs)) {
        readUltrasonicSensors();
        checkTankEmptyStatus();
        checkSchedule();
    }

    // Обработка энкодера
    handleEncoder();

    // Управление подсветкой
    updateBacklight();

    // Обновление аварийного мониторинга
    updateEmergencyMonitoring();

    // Обновление таймеров (каждую секунду) и кэша текущего RTC-времени.
    // Кэш обновляется ТОЛЬКО здесь (главный цикл); сетевые задачи читают его
    // через getRtcNowCached() и не трогают I2C напрямую (см. refreshRtcTimeCache).
    if (isTimeElapsed(countdownTimerLast, 1000)) {
        updateCountdownTimers();
        refreshRtcTimeCache();
    }

    // Проверка расписания и ночного режима
    checkSchedule();

// Background Wi-Fi and web server periodic tasks
#ifdef ENABLE_WIFI
    loopWifiManager();

    // Синхронизация NTP если WiFi только что подключился
    // (wifi_needsNTPSync / wifi_clearNTPSyncFlag объявлены в wifi_manager.h)
    extern void syncTimeWithNTP();

    if (wifi_needsNTPSync()) {
        syncTimeWithNTP();
        wifi_clearNTPSyncFlag();
    }

    // Неблокирующий опрос NTP (Stage A fix): главный цикл больше не
    // замирает на 30 секунд при Wi-Fi без интернета.
    extern bool ntpSyncLoop();
    ntpSyncLoop();

    webServerPeriodic();
    // Handle MQTT client periodic tasks
    // (connectToBroker может блокировать 5-15с при TLS handshake — сбрасываем loopStartTime после)
    loopVQTT();
    loopStartTime = millis();
#endif

    // Периодические задачи времени: NVS-чекпойнт (раз в час) и ресинхронизация NTP.
    // Вынесено за #ifdef ENABLE_WIFI — запись чекпойнта нужна и без Wi-Fi.
    timeServiceLoop();

    // Обработка меню
    if (flags.inMenu) {
        checkMenuIdleTimeout();
    } else {
        // Проверка энкодера для входа в меню
        // (может вызвать блокирующий цикл меню — после выхода сбрасываем loopStartTime)
        checkEncoderForMenu();
        loopStartTime = millis();  // Сброс после возможного блокирующего меню

        // Обновление дисплея
        if (!flags.emergencyMode && !flags.inFilterWashInfo) {
            updateDisplay();
        }

        // Обработка режима инфо по фильтру
        if (flags.inFilterWashInfo) {
            displayFilterWashInfo();
        }
    }

    // Отложенный сброс аварии, запрошенный из Web UI или MQTT.
    // Применяем только в главном цикле, чтобы не трогать LCD и реле из
    // сетевых задач (AsyncTCP / MQTT на ядре 0) и не вызывать гонку I2C,
    // из-за которой «срывалось» изображение на дисплее устройства.
    bool resetEmergencyRequested = false;
    FLAGS_LOCK();
    if (flags.resetEmergencyRequested) {
        flags.resetEmergencyRequested = 0;
        resetEmergencyRequested = true;
    }
    FLAGS_UNLOCK();
    if (resetEmergencyRequested) {
        resetEmergency();
    }

    // Отложенные операции с логами на SD, запрошенные из Web UI.
    // Выполняются в главном цикле, чтобы не блокировать задачу AsyncTCP
    // и не конфликтовать с записью логов из основного цикла.
    bool doExportLogs = false;
    bool doPruneLogs = false;
    uint32_t pruneDays = 0;
    FLAGS_LOCK();
    if (flags.exportLogsRequested) {
        flags.exportLogsRequested = 0;
        doExportLogs = true;
    }
    if (flags.pruneLogsRequested) {
        flags.pruneLogsRequested = 0;
        doPruneLogs = true;
        pruneDays = pendingPruneDays;
    }
    FLAGS_UNLOCK();
    if (doExportLogs) {
        exportLogsToSD();
    }
    if (doPruneLogs) {
        pruneEventLogs(pruneDays * 86400UL);
    }

    // Отложенная полная перезагрузка устройства, запрошенная из Web UI или MQTT.
    // Выполняется в главном цикле (не в сетевых задачах AsyncTCP/MQTT), чтобы
    // безопасно зафиксировать журнал на SD и не трогать железо из чужих потоков.
    bool rebootRequested = false;
    FLAGS_LOCK();
    if (flags.rebootRequested) {
        flags.rebootRequested = 0;
        rebootRequested = true;
    }
    FLAGS_UNLOCK();
    if (rebootRequested) {
        Serial.println("[MAIN] Device reboot requested via Web/MQTT");
        // Фиксируем буфер журнала на SD перед перезагрузкой, затем reboot.
        flushEventLogsToSD(true);
        delay(200);
        ESP.restart();
    }

    // Обработка аварийного режима
    if (flags.emergencyMode) {
        handleEmergency();
        displayEmergencyScreen();
        checkEmergencyReset();
    } else {
        // Отложенный рестарт цикла, запрошенный из Web UI или MQTT.
        // Применяем только в главном цикле, чтобы не трогать реле и датчики
        // из сетевых задач (AsyncTCP / MQTT callback).
        bool restartCycleRequested = false;
        FLAGS_LOCK();
        if (flags.restartCycleRequested) {
            flags.restartCycleRequested = 0;
            restartCycleRequested = true;
        }
        FLAGS_UNLOCK();
        if (restartCycleRequested) {
            restartWaterTreatmentCycle();
        }

        // Основная логика автомата состояний
        if (isTimeElapsed(stateUpdateTimerLast, 100)) {
            processAutomaticControl();
        }
    }

    // Учет времени работы фильтра
    updateFilterOperationTime();

    // Периодическая очистка старых логов
    checkAndCleanOldLogs();

    // Периодический сброс буфера журнала на SD (по порогу объёма или таймауту)
    flushEventLogsToSD();

    // Обновление RAM-кэша фильтра логов из главного цикла (троттлинг внутри),
    // чтобы saveEventLog не читал Preferences из задач AsyncTCP/MQTT.
    refreshLogFilterCache();

    // Валидация состояния реле
    validateRelayStates();

    // Проверка зависания
    checkForHang();

    // Проверка I2C шины и восстановление LCD (каждые 5 секунд)
    static unsigned long i2cCheckTimerLast = 0;
    if (isTimeElapsed(i2cCheckTimerLast, 5000)) {
        checkAndRecoverI2C();
    }

    // Сохранение статистики WDT
    if (isTimeElapsed(wdtStatsSaveTimerLast, 30000)) {
        saveWDTStats();
    }

    // Страховочная запись чекпоинта раз в 5 минут. Основные записи происходят
    // синхронно при смене состояния (changeState), поэтому частый опрос не нужен
    // и только изнашивает NVS.
    if (isTimeElapsed(runtimeStateSaveTimerLast, RT_STATE_PERIODIC_SAVE_MS)) {
        saveRuntimeState(false);
    }

    // Мягкая задержка
    delay(20);
}

// ============ ИНИЦИАЛИЗАЦИЯ ПИНОВ ============

void initPins() {
    // Реле (выходы)
    pinMode(PUMP_PIN, OUTPUT);
    digitalWrite(PUMP_PIN, LOW);

    pinMode(PUMP2_PIN, OUTPUT);
    digitalWrite(PUMP2_PIN, LOW);

    pinMode(AERATION_PIN, OUTPUT);
    digitalWrite(AERATION_PIN, LOW);

    pinMode(OZONE_PIN, OUTPUT);
    digitalWrite(OZONE_PIN, LOW);

    pinMode(BACKWASH_PIN, OUTPUT);
    digitalWrite(BACKWASH_PIN, LOW);

    pinMode(FILTER_PIN, OUTPUT);
    digitalWrite(FILTER_PIN, LOW);

    // Энкодер (входы) - GPIO34/35 только INPUT, без внутренней подтяжки
    pinMode(pinCLK, INPUT);        // GPIO34 - input only
    pinMode(pinDT, INPUT);         // GPIO35 - input only
    pinMode(pinSW, INPUT_PULLUP);  // GPIO32 - с подтяжкой

    // Датчики УЗ
    pinMode(HC_TRIG1, OUTPUT);
    pinMode(HC_ECHO1, INPUT);
    pinMode(HC_TRIG2, OUTPUT);
    pinMode(HC_ECHO2, INPUT);

    // Встроенный LED
    pinMode(LED_BUILTIN, OUTPUT);
}