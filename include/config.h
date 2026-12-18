/**
 * @file config.h
 * @brief Конфигурация системы: пины, константы, макросы для ESP32
 * @details Содержит определения пинов, таймаутов, кодов событий и настроек
 */

#ifndef CONFIG_H
#define CONFIG_H

// ============ ВКЛЮЧЕНИЯ БИБЛИОТЕК ============
#include <Wire.h>
#include <Preferences.h>
#include <LiquidCrystal_I2C.h>
using SafeLCD = LiquidCrystal_I2C;
#include "RTClib.h"
#include <string.h>
#include "esp_task_wdt.h"
#include "rom/rtc.h"
#include <esp32-hal-timer.h>
#include <LittleFS.h>  // LittleFS filesystem for web UI

// ============ РЕЖИМ РАЗРАБОТКИ ============
#define BARE_BOARD_MODE false  ///< true = голая плата (без модулей), false = с модулями

// ============ WIFI ОПЦИЯ ============
#define ENABLE_WIFI true
#ifdef ENABLE_WIFI
  #include <WiFi.h>
  // Leave SSID/PASS empty by default for final builds; use /api/wifi or engineer menu to set credentials
  static const char* WIFI_SSID = "";
  static const char* WIFI_PASSWORD = "";

  // WSS support: set to true to enable building with TLS (requires additional libraries/config)
  // WARNING: enabling requires mbedTLS/AsyncWebServerSecure and thorough testing
  #define ENABLE_WSS false

  // OTA (Over-The-Air) обновление прошивки по WiFi
  #define ENABLE_OTA true
#endif

// ============ MONITORING DEFAULTS ============
#define DEFAULT_PUMP_DRY_TIMEOUT_SECONDS 30   ///< Seconds to wait before declaring potential dry run
#define DEFAULT_PUMP_MIN_LEVEL_DELTA_CM 2     ///< Minimum level change (cm) expected when pump runs
#define DEFAULT_PUMP_DRY_CONSECUTIVE_CHECKS 3 ///< Number of consecutive failing checks before triggering dry-run

// Default sensor polling (filtering removed — kept for compatibility)
#define DEFAULT_SENSOR_POLL_PERIOD 20          ///< Default sensor poll period (0.1s units); 20 = 2.0s
// ============ КОДЫ СОБЫТИЙ ============
/// Событие: начало промывки фильтра
#define EVENT_FILTER_WASH_START 1
/// Событие: аварийное состояние
#define EVENT_EMERGENCY 2
/// Событие: старт системы
#define EVENT_SYSTEM_START 3
/// Событие: остановка системы
#define EVENT_SYSTEM_STOP 4
/// Событие: очистка статистики
#define EVENT_STATS_CLEAR 5
/// Событие: изменение настроек
#define EVENT_SETTINGS_CHANGE 6
/// Событие: смена состояния системы
#define EVENT_SYSTEM_STATE_CHANGE 7
/// Событие: ручное управление
#define EVENT_MANUAL_OPERATION 8
/// Событие: действие в меню
#define EVENT_MENU_ACTION 9
/// Событие: сброс watchdog
#define EVENT_WATCHDOG_RESET 10
/// Событие: потеря питания RTC
#define EVENT_RTC_LOST_POWER 11
/// Событие: ошибка датчика
#define EVENT_SENSOR_ERROR 12
/// Событие: неожиданный переход состояния
#define EVENT_UNEXPECTED_STATE_CHANGE 13
/// Событие: восстановление состояния после перезагрузки
#define EVENT_RUNTIME_STATE_RESTORED 14
#define EVENT_PUMP1_DRYRUN 15  ///< Событие: сухой ход насоса 1
#define EVENT_PUMP2_DRYRUN 16  ///< Событие: сухой ход насоса 2
#define EVENT_WIFI_CONNECTED 17 ///< Событие: Wi-Fi подключено (STA)
#define EVENT_WIFI_AP_STARTED 18 ///< Событие: Wi-Fi AP (fallback) запущена
#define EVENT_NTP_SYNC_SUCCESS 19 ///< Событие: Успешная синхронизация времени через NTP
#define EVENT_NTP_SYNC_FAILED 20 ///< Событие: Ошибка синхронизации времени через NTP
#define EVENT_TIMEZONE_CHANGED 21 ///< Событие: Часовой пояс изменен
#define EVENT_BACKWASH_DRY_RUN 22 ///< Событие: Сухой ход при обратной промывки
#define EVENT_WIFI_WEAK_SIGNAL 23 ///< Событие: Слабый сигнал Wi-Fi (RSSI < -75 dBm)
#define EVENT_WATER_RETREATMENT 24 ///< Событие: вода в баке 1 требует повторной обработки (перекачка заблокирована)
#define EVENT_RUNTIME_RESTORE_REPEATED 25 ///< Событие: повторные восстановления режима после сбоя питания
#define EVENT_FIRMWARE_UPDATE_START 26   ///< Событие: начало локального OTA-обновления прошивки (веб/SD)
#define EVENT_FIRMWARE_UPDATE_SUCCESS 27 ///< Событие: OTA-обновление успешно записано, устройство перезагружается
#define EVENT_FIRMWARE_UPDATE_FAIL 28    ///< Событие: ошибка локального OTA-обновления прошивки
#define EVENT_MQTT_DISCONNECTED 29       ///< Событие: потеря связи с MQTT-брокером (один раз за эпизод)
#define EVENT_MQTT_CONNECTED 30          ///< Событие: восстановление связи с MQTT-брокером (param = простой в минутах)
#define EVENT_WIFI_DISCONNECTED 31       ///< Событие: потеря подключения Wi-Fi (STA)
#define EVENT_RESET_REASON 32            ///< Событие: причина последнего сброса (param = код esp_reset_reason)
#define EVENT_DEVICE_REBOOT 33           ///< Событие: перезагрузка устройства по команде из Web/MQTT
#define EVENT_WIFI_AP_STOPPED 34         ///< Событие: Wi-Fi AP остановлена по политике экономии (STA подключён, ap_always_on=0)
#define EVENT_SD_ERROR 35                ///< Событие: сбой/отключение SD-карты при записи журнала (param = число ошибок)
#define EVENT_TIME_JUMP 36               ///< Событие: обнаружен скачок времени RTC (param = величина скачка, сек)
#define EVENT_TIME_CHECKPOINT_RESTORED 37 ///< Событие: часы восстановлены из NVS-чекпойнта после потери питания RTC
#define EVENT_RTC_SANITY_FAIL 38          ///< Событие: RTC противоречит NVS-чекпойнту (подозрение на сбой/подделку модуля)

// ============ PREFERENCES KEYS ============
#define PREF_KEY_LANG_EN "lang_en"  ///< bool: true=English output, false=Русский
#define PREF_KEY_TIMEZONE "timezone"  ///< int8: часовой пояс в часах от UTC
#define PREF_KEY_SCHEDULE_EN "sch_en"   ///< u8: расписание включено (flags.scheduleEnabled)
#define PREF_KEY_NIGHT_EN "night_en"    ///< u8: ночной режим включён (flags.nightModeEnabled)

// ============ RUNTIME STATE CHECKPOINT (power-loss recovery) ============
// Чекпоинт незавершённого цикла обработки воды. Пишется синхронно при каждом
// переходе состояния, чтобы после пропажи питания автоматика возобновила
// незавершённую фазу с её начала и НЕ перекачивала необработанную воду.
#define RT_STATE_VERSION 2               ///< Версия формата чекпоинта
#define PREF_KEY_RT_VALID "rt_valid"     ///< u8: 1 = чекпоинт валиден
#define PREF_KEY_RT_VER "rt_ver"         ///< u8: версия формата
#define PREF_KEY_RT_STATE "rt_state"     ///< u8: незавершённая фаза (SystemState)
#define PREF_KEY_RT_PREV "rt_prev"       ///< u8: предыдущая фаза
#define PREF_KEY_RT_WT "rt_wt"           ///< u8: waterTreatmentInProgress
#define PREF_KEY_RT_BWIP "rt_bwip"       ///< u8: backwashInProgress
#define PREF_KEY_RT_FCN "rt_fcn"         ///< u8: filterCleaningNeeded
#define PREF_KEY_RT_FFC "rt_ffc"         ///< u8: firstFiltrationCycle
#define PREF_KEY_RT_TREATED "rt_treated" ///< u8: вода в баке 1 прошла полную обработку
#define PREF_KEY_RT_MANUAL "rt_man"      ///< u8: manualMode на момент сбоя
#define PREF_KEY_RT_TS "rt_ts"           ///< u32: Unix-время сбоя (0, если RTC недоступен)
#define PREF_KEY_RT_RESTORES "rt_rst"    ///< u32: счётчик восстановлений после сбоев питания
#define PREF_KEY_RT_RESTORE_TS "rt_rts"  ///< u32: Unix-время последнего восстановления
#define RT_RESTORE_WARN_THRESHOLD 3      ///< После N восстановлений подряд пишем предупреждение
#define RT_STATE_SAVE_MIN_INTERVAL_MS 3000UL   ///< Антидребезг записи чекпоинта
#define RT_STATE_PERIODIC_SAVE_MS 300000UL     ///< Страховочная запись раз в 5 минут

// ============ ДИСЦИПЛИНА ВРЕМЕНИ (NTP / RTC / NVS-чекпойнт) ============
// NTP — авторитетный эталон-корректор. DS3231 — непрерывный хранитель
// настенного времени (LCD/журнал/период промывки). Системное время ESP32 —
// зеркало: сеется из RTC при старте (работает офлайн) и выправляется от NTP.
// NVS-чекпойнт — резерв: последнее доверенное локальное время, обновляется раз
// в час; используется для грубого посева часов при потере питания RTC и как
// sanity-check (RTC не может быть «раньше» последнего доверенного времени).
#define PREF_KEY_TIME_CHECKPOINT "time_chk"     ///< u32: последнее доверенное локальное время (unix, как в RTC)
#define TIME_CHECKPOINT_INTERVAL_MS (60UL * 60UL * 1000UL)   ///< Период записи NVS-чекпойнта (1 час)
#define NTP_RESYNC_INTERVAL_MS (6UL * 60UL * 60UL * 1000UL)  ///< Периодическая ресинхронизация NTP (6 часов)
#define RTC_SANITY_BACKWARD_TOLERANCE_S 60UL    ///< Допустимое отставание RTC от чекпойнта (сек) до подозрения на сбой

// ============ ИНФОРМАЦИОННЫЕ ЭКРАНЫ ГЛАВНОГО ДИСПЛЕЯ ============
/// Количество страниц информационного режима главного дисплея (inFilterWashInfo):
/// 1 — дата/время + промывка, 2 — расписание/ночь, 3 — уровни/реле,
/// 4 — статистика, 5 — рабочие таймеры (полный формат ЧЧ:ММ:СС),
/// 6 — период промывки и уровни баков 1/2 (полный формат).
#define FILTERWASH_INFO_PAGE_COUNT 6

// ============ КОДЫ НАСТРОЕК ============
#define SETTING_TIMER_SETLING 0
#define SETTING_TIMER_AERATION 1
#define SETTING_TIMER_OZONATION 2
#define SETTING_TIMER_FILTER_WASH 3
#define SETTING_TIMER_BACKLIGHT 4
#define SETTING_FILTER_PERIOD 5
#define SETTING_TANK1_MIN 6
#define SETTING_TANK1_MAX 7
#define SETTING_TANK2_MIN 8
#define SETTING_TANK2_MAX 9
#define SETTING_SCHEDULE_START 10
#define SETTING_SCHEDULE_END 11
#define SETTING_SCHEDULE_TOGGLE 12
#define SETTING_NIGHT_START 13
#define SETTING_NIGHT_END 14
#define SETTING_NIGHT_TOGGLE 15
#define SETTING_RTC_DATE 16
#define SETTING_RTC_TIME 17
#define SETTING_TIMER_FILLING 18
#define SETTING_TIMER_FILTRATION 19
#define SETTING_PUMP_DRY_TIMEOUT 20
#define SETTING_PUMP_MIN_DELTA 21
#define SETTING_PUMP_DRY_CONSEC 22
#define SETTING_WATCHDOG_TOGGLE 24
#define SETTING_TIMER_BACKWASH 25
/// Не специфичное изменение настроек (нет конкретного кода настройки) —
/// используется для общих системных изменений, чтобы не подставлять
/// некорректное описание (например, "Settling") при param=0.
#define SETTING_GENERIC 0xFFFF

// ============ КОДЫ РУЧНЫХ ОПЕРАЦИЙ ============
#define MANUAL_PUMP1_ON 1
#define MANUAL_PUMP1_OFF 2
#define MANUAL_PUMP2_ON 3
#define MANUAL_PUMP2_OFF 4
#define MANUAL_AERATION_ON 5
#define MANUAL_AERATION_OFF 6
#define MANUAL_OZONE_ON 7
#define MANUAL_OZONE_OFF 8
#define MANUAL_FILTER_ON 9
#define MANUAL_FILTER_OFF 10
#define MANUAL_BACKWASH_ON 11
#define MANUAL_BACKWASH_OFF 12
#define MANUAL_SET_AUTOMATIC 13
#define MANUAL_SET_MANUAL 14
#define MANUAL_COMMAND_REJECTED_AUTO 15

// ============ КОДЫ ДЕЙСТВИЙ МЕНЮ ============
#define MENU_ENTER 1
#define MENU_EXIT 2
#define MENU_ITEM_SELECT 3

// ============ СОСТОЯНИЯ ЭНКОДЕРА ============
enum eEncoderState {
  eNone,    ///< Нет действие
  eLeft,    ///< Вращение влево
  eRight,   ///< Вращение вправо
  eButton   ///< Нажата кнопка
};

// ============ КОНСТАНТЫ ДИСПЛЕЯ И УПРАВЛЕНИЯ ============
#define CONFIRM_SCREEN_DELAY 3000        ///< Задержка подтверждения на экране (мс)
#define MAX_MENU_TIME 30000              ///< Максимальное время в меню без действий (мс)
#define ENCODER_DEBOUNCE 100             ///< Антидребезг энкодера (мс)
#define ENCODER_POLL_MS 15                ///< Период опроса энкодера в loop (мс) — уменьшён с 30ms до 10-20ms
#define EEPROM_WRITE_MIN_INTERVAL 2000   ///< Минимальный интервал записи (мс)
#define TANK_HYSTERESIS 5                ///< Гистерезис для определения пустоты бака (см)
#define TANK_MAX_SENSOR_DISTANCE 400     ///< Максимальное расстояние датчика (см) - для инверсии
#define MAX_LOOP_TIME 2000               ///< Максимальное время выполнения loop (мс)
#define EMERGENCY_CHECK_INTERVAL 5000    ///< Интервал проверки аварий (мс)
#define EMERGENCY_PUMP_TIMEOUT 120000    ///< Таймаут насоса 1 (мс)
#define EMERGENCY_PUMP2_TIMEOUT 120000   ///< Таймаут насоса 2 (мс)
#define EMERGENCY_LEVEL_CHANGE_THRESHOLD 5 ///< Минимальное изменение уровня (см)

// ============ ИНЖЕНЕРНОЕ МЕНЮ ============
#define ENGINEER_PASSWORD 123456         ///< Пароль для инженерного меню (по умолчанию 6 цифр)
#define PASSWORD_DIGITS 6                ///< Количество цифр в пароле (поддержка 6-значного пароля)
#define PASSWORD_TIMEOUT 60000           ///< Таймаут ввода пароля (мс)

// ============ ТАЙМАУТЫ БЕЗОПАСНОСТИ ПО УМОЛЧАНИЮ (минуты) ============
#define DEFAULT_TIMEOUT_FILLING 30       ///< Таймаут заполнения (мин)
#define DEFAULT_TIMEOUT_OZONATION 120    ///< Таймаут озонации (мин)
#define DEFAULT_TIMEOUT_AERATION 120     ///< Таймаут аэрации (мин)
#define DEFAULT_TIMEOUT_SETTLING 1440    ///< Таймаут отстаивания (мин) = 24ч
#define DEFAULT_TIMEOUT_FILTRATION 120   ///< Таймаут фильтрации (мин)
#define DEFAULT_TIMEOUT_BACKWASH 30      ///< Таймаут промывки (мин)

// ============ ЗАПАС МЕЖДУ РАБОЧИМ ТАЙМЕРОМ И ТАЙМАУТОМ БЕЗОПАСНОСТИ ============
// Рабочий таймер режима (ozonationDuration, aerationDuration, setlingDuration,
// filterWashDuration) должен быть МЕНЬШЕ соответствующего таймаута безопасности,
// иначе в автомате состояний раньше сработает таймаут безопасности и уйдёт в
// аварию, которую нельзя устранить дистанционно (значение рабочего таймера
// правится только на устройстве).
//
// Запас компенсирует дрейф секундного счётчика обратного отсчёта
// ([`isTimeElapsed()`](src/timers.cpp:122) сбрасывает метку в текущий millis(),
// поэтому период тика ≈ 1000 мс + время итерации главного цикла с delay(20)),
// из-за которого рабочий таймер завершается чуть позже реального времени и
// таймаут безопасности успевает сработать первым при почти равных значениях.
#define WORK_TIMER_SAFETY_MARGIN_PCT 10  ///< Запас, % от длительности рабочего таймера
#define WORK_TIMER_SAFETY_MARGIN_MIN 1   ///< Минимальный абсолютный запас (мин)

// ============ КОНСТАНТЫ WATCHDOG ДЛЯ ESP32 ============
#define WDT_TIMEOUT_SECONDS 60            ///< 60с — увеличен для стабильности Wi-Fi и AP
#define WATCHDOG_ENABLED true  ///< Watchdog включён для продакшена
/// Сброс watchdog таймера (учитывает рантайм-настройку safetySettings.watchdogEnabled)
void wdtReset();
#define WDT_RESET() wdtReset()
/// Включение watchdog
#define WDT_ENABLE() { \
  if (WATCHDOG_ENABLED) { \
    esp_task_wdt_config_t _wdt_cfg = { .timeout_ms = (WDT_TIMEOUT_SECONDS * 1000), .idle_core_mask = 0, .trigger_panic = true }; \
    esp_task_wdt_init(&_wdt_cfg); \
    esp_task_wdt_add(NULL); \
  } \
}
/// Отключение watchdog
#define WDT_DISABLE() { if (WATCHDOG_ENABLED) esp_task_wdt_deinit(); }

// ============ ПИНЫ ESP32 ============
// Энкодер (S1=CLK, S2=DT, KEY=SW) - CLK и DT поменяны для инверсии направления
#define pinCLK 35    ///< GPIO35 - S2 (DT) энкодера - инвертировано
#define pinDT 34     ///< GPIO34 - S1 (CLK) энкодера - инвертировано
#define pinSW 32     ///< GPIO32 - KEY (кнопка) энкодера

// Реле управления
#define PUMP_PIN 13      ///< GPIO13 - насос 1 (наполнение)
#define PUMP2_PIN 12     ///< GPIO12 - насос 2 (фильтрация)
#define AERATION_PIN 14  ///< GPIO14 - аэрация
#define OZONE_PIN 27     ///< GPIO27 - озонатор
#define FILTER_PIN 26    ///< GPIO26 - фильтр
#define BACKWASH_PIN 25  ///< GPIO25 - обратная промывка

// Ультразвуковые датчики
#define HC_TRIG1 16  ///< GPIO16 - триггер датчика 1 (бак 1)
#define HC_ECHO1 17  ///< GPIO17 - эхо датчика 1 (бак 1)
#define HC_TRIG2 5   ///< GPIO5 - триггер датчика 2 (бак 2)
#define HC_ECHO2 18  ///< GPIO18 - эхо датчика 2 (бак 2)

// I2C шина
#define I2C_SDA 21  ///< GPIO21 - SDA для LCD и RTC
#define I2C_SCL 22  ///< GPIO22 - SCL для LCD и RTC

// SD (SPI mode) - recommended pins (change if your board conflicts)
#define SD_SCK_PIN  4   ///< GPIO4  - SD SCK
#define SD_MISO_PIN 19  ///< GPIO19 - SD MISO
#define SD_MOSI_PIN 23  ///< GPIO23 - SD MOSI
#define SD_CS_PIN   33  ///< GPIO33 - SD CS (chip select)
#define SD_CD_PIN   39  ///< GPIO39 - SD card detect (optional, input-only)

// Встроенный LED
#define LED_BUILTIN 2  ///< Встроенный светодиод ESP32

// ============ ПАРАМЕТРЫ ДИСПЛЕЯ ============
#define LCD_COLS 20  ///< Количество колонок дисплея
#define LCD_ROWS 4   ///< Количество строк дисплея
#define LCD_ADDR 0x27 ///< I2C адрес LCD дисплея

// Screen/page constants
#define SCREEN_WIDTH LCD_COLS   ///< Ширина экрана (символов)
#define INFO_SCREEN_PAGES 3     ///< Количество информационных страниц (Info screens)

// ============ КЛЮЧИ PREFERENCES ============
#define PREF_NAMESPACE "water_sys"
#define PREF_KEY_SETLING "setling"
#define PREF_KEY_AERATION "aeration"
#define PREF_KEY_OZONATION "ozonation"
#define PREF_KEY_FILTER "filter"
#define PREF_KEY_BACKLIGHT "backlight"
#define PREF_KEY_FILTER_PERIOD "filter_per"
#define PREF_KEY_ADMIN_TOKEN "admin_tok"
// DEFAULT_ADMIN_TOKEN is the factory default for NEW devices. A fresh unit boots
// with token "admin" so it can be reached immediately; the user must change it
// after first login (web UI or engineer menu).
#define DEFAULT_ADMIN_TOKEN "admin"
#define ADMIN_TOKEN_MAX_LEN 20  ///< Максимальная длина admin token (используется по всему коду)
#define PREF_KEY_WIFI_SSID "wifi_ssid"
#define PREF_KEY_WIFI_PASS "wifi_pass"
// Политика точки доступа: 1 = AP 192.168.4.1 включена всегда (сервисный доступ),
// 0 = AP отключается после успешного подключения к внешней сети (режим экономии).
// По умолчанию AP выключается после подключения к роутеру, чтобы точка доступа
// не отображалась в сети и не мешала; сервисный AP-доступ поднимается заново
// автоматически при потере связи с роутером (см. wifi_manager.cpp).
#define PREF_KEY_AP_ALWAYS_ON "ap_always"
#define DEFAULT_AP_ALWAYS_ON 0

// ============ MQTT PREFERENCES ============
#define PREF_KEY_MQTT_ENABLED "mqtt_en"
#define PREF_KEY_MQTT_BROKER "mqtt_broker"
#define PREF_KEY_MQTT_PORT "mqtt_port"
#define PREF_KEY_MQTT_USER "mqtt_user"
#define PREF_KEY_MQTT_PASS "mqtt_pass"
#define PREF_KEY_MQTT_CLIENT_ID "mqtt_cid"
#define PREF_KEY_MQTT_TOPIC_BASE "mqtt_base"
#define PREF_KEY_MQTT_PUB_INTERVAL "mqtt_int"
#define PREF_KEY_MQTT_SECURE "mqtt_tls"         // TLS/SSL enabled flag
#define PREF_KEY_MQTT_TLS_PORT "mqtt_tlsp"      // TLS port (e.g., 19161)
#define PREF_KEY_MQTT_INSECURE "mqtt_insec"     // Skip TLS certificate verification
#define DEFAULT_MQTT_BROKER ""   // Задаётся через инженерное меню или Preferences
#define DEFAULT_MQTT_USER ""     // Задаётся через инженерное меню или Preferences
#define DEFAULT_MQTT_PASS ""     // Задаётся через инженерное меню или Preferences
#define DEFAULT_MQTT_PORT 19160
#define DEFAULT_MQTT_TLS_PORT 19161              // wqtt.ru TLS port
#define DEFAULT_MQTT_ENABLED 0   // MQTT \u0432\u043a\u043b\u044e\u0447\u0430\u0435\u0442\u0441\u044f \u0432\u0440\u0443\u0447\u043d\u0443\u044e \u043f\u043e\u0441\u043b\u0435 \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 \u0431\u0440\u043e\u043a\u0435\u0440\u0430
#define DEFAULT_MQTT_TOPIC_BASE "watersystem"
#define DEFAULT_MQTT_SECURE 0                    // TLS disabled by default
#define DEFAULT_MQTT_INSECURE 0                  // Validate certificates by default

#define PREF_KEY_TANK1_MIN "t1min"
#define PREF_KEY_TANK1_MAX "t1max"
#define PREF_KEY_TANK2_MIN "t2min"
#define PREF_KEY_TANK2_MAX "t2max"

// WQTT (dash.wqtt.ru) integration (optional)
#define PREF_KEY_WQTT_TOKEN "wqtt_tok"
#define PREF_KEY_WQTT_AUTO "wqtt_auto"
#define DEFAULT_WQTT_AUTO 0

// ============ ЖУРНАЛ СОБЫТИЙ ============
// ИНВАРИАНТ: код события 0 (eventType == 0) зарезервирован как маркер пустого
// слота в кольцевом буфере eventLogs[]. Все реальные события имеют коды >= 1
// (см. блок «КОДЫ СОБЫТИЙ» ниже) — не присваивайте ни одному событию код 0.
#define EVENT_LOG_BUFFER_SIZE 200  ///< Максимальное количество событий в ОЗУ-буфере
#define EVENT_LOG_LINE_LEN 200     ///< Длина буфера строки журнала
/// Окно дедупликации повторов событий (мс). Внутри окна одинаковые подряд идущие
/// события считаются повторами; вне окна то же событие пишется полноценно, чтобы
/// сохранить историю повторяющихся циклов (наполнение/промывка) в журнале.
#define EVENT_DEDUPE_WINDOW_MS 60000UL

// ============ ФАЙЛЫ ЖУРНАЛА НА SD (числовая нумерация) ============
// Активный журнал хранится как /logs/log-NNNN.txt (активный = максимальный
// номер). Первая строка файла — заголовок с датой создания (для читаемости).
// Счётчик номера файла хранится в NVS и согласуется с каталогом при старте.
#define PREF_KEY_LOG_FILE_INDEX "log_idx"       ///< u32: номер активного файла журнала
#define LOG_FILE_ROTATE_BYTES (128UL * 1024UL)  ///< Порог размера активного файла для ротации
#define LOG_FILE_MAX_FILES 30                   ///< Сколько последних файлов журнала хранить
/// Сколько последних событий отдаёт веб-лог (/logs.txt). По умолчанию — весь
/// ОЗУ-буфер (200). Полную историю с SD можно выгрузить через /api/active_log.
#define LOG_WEB_VIEW_MAX_EVENTS EVENT_LOG_BUFFER_SIZE

// ============ LOGGING FILTERS ============
#define LOG_FILTER_WIFI           (1UL << 0)  ///< Wi-Fi/connect events
#define LOG_FILTER_MANUAL         (1UL << 1)  ///< Manual operations
#define LOG_FILTER_EMERGENCY      (1UL << 2)  ///< Emergency events
#define LOG_FILTER_WATCHDOG       (1UL << 3)  ///< Watchdog resets
#define LOG_FILTER_SENSOR         (1UL << 4)  ///< Sensor errors
#define LOG_FILTER_SETTINGS       (1UL << 5)  ///< Settings changes
#define LOG_FILTER_WEB            (1UL << 6)  ///< Web/API errors and actions
#define LOG_FILTER_STATECHANGE    (1UL << 7)  ///< State transitions
#define LOG_FILTER_ERRORS         (1UL << 8)  ///< Any LOG_ERROR-level events

#define PREF_KEY_LOG_FILTER "log_filter"
// Log everything by default so that logs are always available via MQTT and direct access.
// Users can restrict via the log filter UI (web or engineer menu) if they want to reduce SD writes.
#define PREF_KEY_LOG_FILTER_DEFAULT (LOG_FILTER_WIFI | LOG_FILTER_MANUAL | LOG_FILTER_EMERGENCY | LOG_FILTER_WATCHDOG | LOG_FILTER_SENSOR | LOG_FILTER_SETTINGS | LOG_FILTER_WEB | LOG_FILTER_STATECHANGE | LOG_FILTER_ERRORS)

// ============ ВЕРСИЯ ПРОШИВКИ ============
/// Версия прошивки. На этапе сборки подставляется из файла VERSION
/// (см. scripts/pio_version.py, extra_scripts в platformio.ini). Значение
/// ниже — только fallback, если сборка идёт без extra_scripts.
#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "1.5.4"
#endif

// ============ КОНСТАНТЫ РЕЛЕ ============
#define RELAY_PUMP1 0       ///< Реле насоса 1
#define RELAY_PUMP2 1       ///< Реле насоса 2
#define RELAY_AERATION 2    ///< Реле аэрации
#define RELAY_OZONE 3       ///< Реле озонатора
#define RELAY_FILTER 4      ///< Реле фильтра
#define RELAY_BACKWASH 5    ///< Реле обратной промывки

#endif // CONFIG_H