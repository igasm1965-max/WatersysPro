# Справочник сообщений: журнал (web/Android) и уведомления

Единый перечень всех текстовых сообщений, которые система WatersysPro выводит:

1. в **журнале событий** (веб-интерфейс, SD-карта, MQTT);
2. в **мобильном приложении** (экран «Логи» и системные подсказки/диалоги);
3. в **push-уведомлениях** (Expo/FCM) и каналах оповещения (Telegram / MAX / SMS).

Источники в коде:

- Коды событий, коды настроек и флаги фильтра — [`include/config.h`](../include/config.h) (блоки «КОДЫ СОБЫТИЙ», «КОДЫ НАСТРОЕК», «LOGGING FILTERS»).
- Формирование текста событий — [`src/event_logging.cpp`](../src/event_logging.cpp): `getEventText()`, `getEventTypeShort()`, `getEventTypeLong()`, `getEventCategory()` / `getEventCategoryTag()`, `getStateDescription()`, `getSettingDescription()`, `getManualOperationDescription()`, `mapEventToBit()`.
- Публикация событий и уведомлений без backend — [`src/vqtt.cpp`](../src/vqtt.cpp) (`vqtt_publishSingleEvent()`, `MAX_NOTIFY_TOPIC`).
- Push-уведомления и каналы — [`backend/src/server.js`](../backend/src/server.js) (`sendPushNotification()`), [`backend/src/notificationService.js`](../backend/src/notificationService.js).
- Экран логов приложения — [`mobile/src/screens/LogsScreen.tsx`](../mobile/src/screens/LogsScreen.tsx).

---

## 1. Форматы строк журнала

Строка журнала собирается из даты/времени, кода события, параметра, уровня и
человекочитаемого описания. Описание всегда начинается с тега группы и уровня.

Поток одного события показан ниже (журнал на SD управляется фильтром, а
MQTT-стриминг выполняется всегда):

```mermaid
flowchart LR
    E[saveEventLog] --> RAM[ОЗУ-буфер 200]
    E --> MQTT["MQTT logs/event — всегда"]
    RAM --> F{Фильтр LOG_FILTER}
    F -- разрешено --> SD["SD /logs/log-NNNN.txt"]
    MQTT --> APP[Android LogsScreen]
```

### 1.1. Формат файлов журнала на SD-карте (`/logs/log-NNNN.txt`) и полного экспорта

Активный журнал хранится в `/logs/log-NNNN.txt` (активный = максимальный номер);
первая строка файла — заголовок `# created DD.MM.YYYY HH:MM:SS (file NNNN)`.
При превышении размера (`LOG_FILE_ROTATE_BYTES` ≈ 128 КБ) выполняется
автоматическая ротация: создаётся следующий по номеру файл, старые удаляются по
ретеншну (хранятся последние `LOG_FILE_MAX_FILES` = 30). Номер активного файла
хранится в NVS и согласуется с каталогом при старте.

```text
DD.MM.YYYY HH:MM:SS - type:NN param:PP lvl:L - [TAG] [X] Описание; детали [источник]
```

- `NN` — числовой код типа события (см. раздел 2);
- `PP` — числовой параметр события (расшифровка в разделе 3);
- `L` — уровень: `0`=DEBUG, `1`=INFO, `2`=WARNING, `3`=ERROR;
- `[TAG]` — группа: `[AUTO]`, `[NET]`, `[SYS]`, `[ALRM]`;
- `[X]` — уровень в виде буквы: `[D]`, `[I]`, `[W]`, `[E]`;
- `[источник]` — добавляется, если событие пришло извне: `[web]`, `[mqtt]`, `[button]`, `[system]`
  (числовое значение `LogSource`: `SRC_NONE=0`, `SRC_WEB=1`, `SRC_MQTT=2`, `SRC_BUTTON=3`, `SRC_SYSTEM=4`).

### 1.2. Формат краткого экспорта (`exportEventsAsText()`, MQTT-топик `logs`)

```text
DD.MM.YYYY HH:MM - [TAG] [X] Описание; детали
```

### 1.3. Формат потока `/logs.txt` (веб-интерфейс, кнопка «View logs»)

```text
DD.MM.YYYY HH:MM - type:NN param:PP lvl:L - [TAG] [X] Описание; детали
```

Окно веб-просмотра ограничено `LOG_WEB_VIEW_MAX_EVENTS` (= `EVENT_LOG_BUFFER_SIZE` = 200,
весь ОЗУ-буфер). Полную историю с SD можно скачать отдельно (`/api/active_log`).

### 1.4. Формат одиночного события (MQTT-топик `logs/event` → Android)

JSON-поле `desc` содержит описание в формате `[TAG] [X] Описание; детали`.
В приложении строка выводится как `ts - desc`:

```text
DD.MM.YYYY HH:MM:SS - [TAG] [X] Описание; детали
```

> В `vqtt_publishSingleEvent()` секунды в поле `ts` всегда равны `00`
> (в структуре `EventLog` секунды не хранятся).

### 1.5. Дедупликация повторяющихся событий

Одинаковые подряд идущие события (тот же `type` и `param`) в пределах окна
`EVENT_DEDUPE_WINDOW_MS` (60 с) не дублируются, а сворачиваются в одну строку:

```text
(previous event repeated N times)
```

Событие того же типа, повторённое позже окна (например, следующий цикл
наполнения/промывки через часы), пишется полноценно — с датой и временем.

Если событий нет, журнал содержит одну строку:

```text
(no events)
```

---

## 2. Список типов событий (тексты `getEventText()`)

| Код | Тег | Константа | Текст в журнале | Типовые уровни |
|----:|-----|-----------|-----------------|----------------|
| 1  | `[AUTO]` | `EVENT_FILTER_WASH_START` | `Filter wash started` | INFO |
| 2  | `[ALRM]` | `EVENT_EMERGENCY` | `Emergency triggered` | ERROR / INFO (сброс) |
| 3  | `[SYS]`  | `EVENT_SYSTEM_START` | `System started` | INFO |
| 4  | `[SYS]`  | `EVENT_SYSTEM_STOP` | `System stopped` | INFO |
| 5  | `[SYS]`  | `EVENT_STATS_CLEAR` | `Statistics cleared` | INFO |
| 6  | `[SYS]`  | `EVENT_SETTINGS_CHANGE` | `Settings changed` | INFO |
| 7  | `[AUTO]` | `EVENT_SYSTEM_STATE_CHANGE` | `State change` | INFO / WARNING |
| 8  | `[SYS]`  | `EVENT_MANUAL_OPERATION` | `Manual operation` | INFO / WARNING |
| 9  | `[SYS]`  | `EVENT_MENU_ACTION` | `Menu action` | INFO |
| 10 | `[SYS]`  | `EVENT_WATCHDOG_RESET` | `Watchdog reset` | ERROR |
| 11 | `[SYS]`  | `EVENT_RTC_LOST_POWER` | `RTC lost power` | ERROR |
| 12 | `[ALRM]` | `EVENT_SENSOR_ERROR` | `Sensor error` | ERROR |
| 13 | `[SYS]`  | `EVENT_UNEXPECTED_STATE_CHANGE` | `Unexpected state change` | WARNING / ERROR |
| 14 | `[AUTO]` | `EVENT_RUNTIME_STATE_RESTORED` | `Runtime state restored` | INFO |
| 15 | `[AUTO]` | `EVENT_PUMP1_DRYRUN` | `Pump1 dry run` | ERROR |
| 16 | `[AUTO]` | `EVENT_PUMP2_DRYRUN` | `Pump2 dry run` | ERROR |
| 17 | `[NET]`  | `EVENT_WIFI_CONNECTED` | `Wi-Fi connected` | INFO |
| 18 | `[NET]`  | `EVENT_WIFI_AP_STARTED` | `Wi-Fi AP started` | INFO |
| 19 | `[NET]`  | `EVENT_NTP_SYNC_SUCCESS` | `NTP sync success` | INFO |
| 20 | `[NET]`  | `EVENT_NTP_SYNC_FAILED` | `NTP sync failed` | WARNING |
| 21 | `[NET]`  | `EVENT_TIMEZONE_CHANGED` | `Timezone changed` | INFO |
| 22 | `[AUTO]` | `EVENT_BACKWASH_DRY_RUN` | `Backwash dry run detected` | WARNING |
| 23 | `[NET]`  | `EVENT_WIFI_WEAK_SIGNAL` | `Wi-Fi weak signal` | WARNING |
| 24 | `[AUTO]` | `EVENT_WATER_RETREATMENT` | `Untreated water - treatment restarted` | WARNING |
| 25 | `[AUTO]` | `EVENT_RUNTIME_RESTORE_REPEATED` | `Repeated power-loss restores` | WARNING |
| 26 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_START` | `Firmware update started` | INFO |
| 27 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_SUCCESS` | `Firmware update success` | INFO |
| 28 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_FAIL` | `Firmware update failed` | ERROR |
| 29 | `[NET]`  | `EVENT_MQTT_DISCONNECTED` | `MQTT disconnected` | WARNING |
| 30 | `[NET]`  | `EVENT_MQTT_CONNECTED` | `MQTT connected` | INFO |
| 31 | `[NET]`  | `EVENT_WIFI_DISCONNECTED` | `Wi-Fi disconnected` | INFO |
| 32 | `[SYS]`  | `EVENT_RESET_REASON` | `Reset reason` | INFO |
| 33 | `[SYS]`  | `EVENT_DEVICE_REBOOT` | `Device reboot` | INFO |
| 34 | `[NET]`  | `EVENT_WIFI_AP_STOPPED` | `Wi-Fi AP stopped` | INFO |
| 35 | `[SYS]`  | `EVENT_SD_ERROR` | `SD card error` | ERROR |
| 36 | `[SYS]`  | `EVENT_TIME_JUMP` | `Time jump detected` | WARNING |
| 37 | `[SYS]`  | `EVENT_TIME_CHECKPOINT_RESTORED` | `Time restored from checkpoint` | WARNING |
| 38 | `[SYS]`  | `EVENT_RTC_SANITY_FAIL` | `RTC sanity check failed` | WARNING |
| — | `[SYS]`  | *(неизвестный код)* | `Unknown event` | — |

> Код `0` зарезервирован и не должен присваиваться ни одному событию.
>
> Коды 26–28 (`EVENT_FIRMWARE_UPDATE_*`) теперь описаны в
> [`getEventText()`](../src/event_logging.cpp:1189) и персистируются на SD
> (бит `LOG_FILTER_STATECHANGE`).

---

## 3. Расшифровки параметров (`; детали`)

Дополнительный суффикс `; …` добавляется к описанию в зависимости от типа события.

### 3.1. Состояния системы (`EVENT_SYSTEM_STATE_CHANGE`, `EVENT_RUNTIME_STATE_RESTORED`)

Формат: `; state=<Состояние>`

| Код | Значение |
|----:|----------|
| 0 | `Idle` |
| 1 | `Filling` |
| 2 | `Ozonation` |
| 3 | `Aeration` |
| 4 | `Settling` |
| 5 | `Filtration` |
| 6 | `Backwash` |
| иное | `Unknown` |

### 3.2. Ручные операции (`EVENT_MANUAL_OPERATION`)

Формат: `; op=<Операция>`

| Код | Значение |
|----:|----------|
| 0 | `Emergency reset` |
| 1 | `Pump1 ON` |
| 2 | `Pump1 OFF` |
| 3 | `Pump2 ON` |
| 4 | `Pump2 OFF` |
| 5 | `Aeration ON` |
| 6 | `Aeration OFF` |
| 7 | `Ozone ON` |
| 8 | `Ozone OFF` |
| 9 | `Filter ON` |
| 10 | `Filter OFF` |
| 11 | `Backwash ON` |
| 12 | `Backwash OFF` |
| 13 | `Set Automatic mode` |
| 14 | `Set Manual mode` |
| 15 | `Rejected (not manual mode)` |
| иное | `Unknown` |

### 3.3. Изменения настроек (`EVENT_SETTINGS_CHANGE`)

Формат: `; <Настройка>` (при `param = SETTING_GENERIC (0xFFFF)` деталь не выводится).
Суффикс добавляется, только если `param != SETTING_GENERIC` и `param <= SETTING_TIMER_BACKWASH (25)`.

| Код | Константа | Значение (декодируется) |
|----:|-----------|-------------------------|
| 0 | `SETTING_TIMER_SETLING` | `Settling` |
| 1 | `SETTING_TIMER_AERATION` | `Aeration` |
| 2 | `SETTING_TIMER_OZONATION` | `Ozonation` |
| 3 | `SETTING_TIMER_FILTER_WASH` | `Filter Wash` |
| 4 | `SETTING_TIMER_BACKLIGHT` | `Backlight` |
| 5 | `SETTING_FILTER_PERIOD` | `Filter Period` |
| 6 | `SETTING_TANK1_MIN` | `Tank1 Min` |
| 7 | `SETTING_TANK1_MAX` | `Tank1 Max` |
| 8 | `SETTING_TANK2_MIN` | `Tank2 Min` |
| 9 | `SETTING_TANK2_MAX` | `Tank2 Max` |
| 10 | `SETTING_SCHEDULE_START` | `Schedule Start` |
| 11 | `SETTING_SCHEDULE_END` | `Schedule End` |
| 12 | `SETTING_SCHEDULE_TOGGLE` | `Schedule` |
| 13 | `SETTING_NIGHT_START` | `Night Start` |
| 14 | `SETTING_NIGHT_END` | `Night End` |
| 15 | `SETTING_NIGHT_TOGGLE` | `Night Mode` |
| 16 | `SETTING_RTC_DATE` | `RTC Date` |
| 17 | `SETTING_RTC_TIME` | `RTC Time` |
| 18 | `SETTING_TIMER_FILLING` | `Filling` |
| 19 | `SETTING_TIMER_FILTRATION` | `Filtration` |
| 20 | `SETTING_PUMP_DRY_TIMEOUT` | `Pump Dry Timeout` |
| 21 | `SETTING_PUMP_MIN_DELTA` | `Pump Min Delta` |
| 22 | `SETTING_PUMP_DRY_CONSEC` | `Pump Dry Checks` |
| 24 | `SETTING_WATCHDOG_TOGGLE` | `Watchdog` |
| 25 | `SETTING_TIMER_BACKWASH` | `Backwash` |
| `0xFFFF` | `SETTING_GENERIC` | *(деталь не выводится)* |

> [`getSettingDescription()`](../src/event_logging.cpp:1476) распознаёт коды 0–25
> (расписание, ночной режим, RTC, таймеры наполнения/фильтрации, пороги сухого хода,
> watchdog, обратная промывка). Код 23 в перечислении не используется (пропуск в нумерации).

### 3.4. Прочие параметрические суффиксы

| Тип события | Суффикс | Пояснение |
|-------------|---------|-----------|
| `EVENT_EMERGENCY` | `; reset` / `; triggered` | `param==1` — ручной сброс, иначе срабатывание |
| `EVENT_SENSOR_ERROR` | `; code=N` | код ошибки датчика |
| `EVENT_PUMP1_DRYRUN`, `EVENT_PUMP2_DRYRUN` | `; delta=N` | разница уровней/давлений, вызвавшая сухой ход |
| `EVENT_NTP_SYNC_SUCCESS` | `; tz=UTC±N` | `param` закодирован как `таймзона + 128` |
| `EVENT_NTP_SYNC_FAILED` | `; attempts=N` | число неудачных попыток синхронизации |
| `EVENT_MQTT_CONNECTED` | `; downtime=Nm` | длительность простоя связи в минутах |
| `EVENT_TIMEZONE_CHANGED` | `; tz=UTC±N` | `param` закодирован как `таймзона + 128` |
| `EVENT_WIFI_WEAK_SIGNAL` | `; rssi=N dBm` | RSSI (знаковый) |
| `EVENT_RUNTIME_STATE_RESTORED` | `; state=<Состояние>` | восстановленное состояние (см. 3.1) |
| `EVENT_RUNTIME_RESTORE_REPEATED` | `; count=N` | накопленное число восстановлений после сбоев питания |
| `EVENT_RESET_REASON` | `; <класс>` | класс последнего сброса (см. 3.5) |
| `EVENT_DEVICE_REBOOT` | — | суффикс не выводится (команда перезагрузки из Web/MQTT) |
| `EVENT_WIFI_AP_STOPPED` | — | суффикс не выводится (остановка AP по политике экономии) |
| `EVENT_SD_ERROR` | — | суффикс не выводится; `param` = число ошибок SD |
| `EVENT_TIME_JUMP` | — | суффикс не выводится; `param` = величина скачка времени, сек |
| `EVENT_TIME_CHECKPOINT_RESTORED` | — | суффикс не выводится (часы восстановлены из NVS-чекпойнта после потери питания RTC) |
| `EVENT_RTC_SANITY_FAIL` | — | суффикс не выводится (RTC «раньше» последнего доверенного времени) |

### 3.5. Классы причины сброса (`EVENT_RESET_REASON`)

| Значение | Класс |
|----------|-------|
| `ESP_RST_POWERON` | `power-on` |
| `ESP_RST_EXT` | `external` |
| `ESP_RST_SW` | `software` |
| `ESP_RST_PANIC` | `panic` |
| `ESP_RST_INT_WDT` | `int-wdt` |
| `ESP_RST_TASK_WDT` | `task-wdt` |
| `ESP_RST_WDT` | `wdt` |
| `ESP_RST_DEEPSLEEP` | `deepsleep` |
| `ESP_RST_BROWNOUT` | `brownout` |
| `ESP_RST_SDIO` | `sdio` |
| иное | `unknown` |

---

## 4. Фильтры журнала (`LOG_FILTER`)

Фильтр управляет **только записью событий на SD-карту**. Публикация в MQTT
(топик `logs/event`) и стриминг выполняются всегда, независимо от фильтра, —
поэтому мобильное приложение получает все события в реальном времени.

### 4.1. Флаги фильтра

| Флаг | Бит | UI-название | Назначение |
|------|-----|-------------|-----------|
| `LOG_FILTER_WIFI` | `1<<0` | `Wi-Fi events` | Wi-Fi / MQTT / NTP / часовой пояс |
| `LOG_FILTER_MANUAL` | `1<<1` | `Manual ops` | ручные операции, промывка фильтра, действия меню |
| `LOG_FILTER_EMERGENCY` | `1<<2` | `Emergency` | аварии |
| `LOG_FILTER_WATCHDOG` | `1<<3` | `Watchdog` | сбросы watchdog |
| `LOG_FILTER_SENSOR` | `1<<4` | `Sensor Err` | ошибки датчиков и сухой ход насосов/промывки |
| `LOG_FILTER_SETTINGS` | `1<<5` | `Settings` | изменения настроек, очистка статистики |
| `LOG_FILTER_WEB` | `1<<6` | `Web/API` | ошибки и действия веб/API |
| `LOG_FILTER_STATECHANGE` | `1<<7` | `State Chg` | переходы состояний, перезагрузки, причина сброса |
| `LOG_FILTER_ERRORS` | `1<<8` | `Errors only` | любые события уровня `LOG_ERROR` |

### 4.2. Маппинг событие → бит (`mapEventToBit()`)

| Бит | События |
|-----|---------|
| `LOG_FILTER_EMERGENCY` | `EVENT_EMERGENCY` |
| `LOG_FILTER_WATCHDOG` | `EVENT_WATCHDOG_RESET` |
| `LOG_FILTER_SENSOR` | `EVENT_SENSOR_ERROR`, `EVENT_PUMP1_DRYRUN`, `EVENT_PUMP2_DRYRUN`, `EVENT_BACKWASH_DRY_RUN` |
| `LOG_FILTER_SETTINGS` | `EVENT_SETTINGS_CHANGE`, `EVENT_STATS_CLEAR` |
| `LOG_FILTER_MANUAL` | `EVENT_MANUAL_OPERATION`, `EVENT_FILTER_WASH_START`, `EVENT_MENU_ACTION` |
| `LOG_FILTER_WIFI` | `EVENT_WIFI_CONNECTED`, `EVENT_WIFI_AP_STARTED`, `EVENT_WIFI_AP_STOPPED`, `EVENT_WIFI_DISCONNECTED`, `EVENT_MQTT_CONNECTED`, `EVENT_MQTT_DISCONNECTED`, `EVENT_NTP_SYNC_SUCCESS`, `EVENT_NTP_SYNC_FAILED`, `EVENT_TIMEZONE_CHANGED`, `EVENT_WIFI_WEAK_SIGNAL`, `EVENT_TIME_JUMP` |
| `LOG_FILTER_STATECHANGE` | `EVENT_SYSTEM_START`, `EVENT_SYSTEM_STOP`, `EVENT_SYSTEM_STATE_CHANGE`, `EVENT_UNEXPECTED_STATE_CHANGE`, `EVENT_RUNTIME_STATE_RESTORED`, `EVENT_RUNTIME_RESTORE_REPEATED`, `EVENT_WATER_RETREATMENT`, `EVENT_RESET_REASON`, `EVENT_DEVICE_REBOOT`, `EVENT_FIRMWARE_UPDATE_START`, `EVENT_FIRMWARE_UPDATE_SUCCESS`, `EVENT_FIRMWARE_UPDATE_FAIL`, `EVENT_TIME_CHECKPOINT_RESTORED` |
| `LOG_FILTER_ERRORS` | `EVENT_SD_ERROR`, `EVENT_RTC_SANITY_FAIL` и любые события уровня `LOG_ERROR` |

> `EVENT_TIME_JUMP` намеренно (по коду) привязан к биту `LOG_FILTER_WIFI`.
> События, не перечисленные в `mapEventToBit()` (например, `EVENT_RTC_LOST_POWER`),
> не имеют собственного бита: на SD они попадают только при уровне `LOG_ERROR`
> и включённом `LOG_FILTER_ERRORS`.

### 4.3. Поведение и настройка

- Логика записи: `shouldWrite = (level == LOG_ERROR && LOG_FILTER_ERRORS) || (bit & filterMask)`.
- Дефолт — все 9 флагов включены (`PREF_KEY_LOG_FILTER_DEFAULT`). Ключ хранения — `PREF_KEY_LOG_FILTER`.
- Миграция: устаревший дефолт (`284` = Emergency|Watchdog|Sensor|Errors) заменяется на новый.
- Точки настройки:
  - веб-API `GET/POST /api/log_filter` (POST требует admin-token);
  - страница [`data/logfilter.html`](../data/logfilter.html) («Event Log Settings»);
  - инженерное меню → **Log Filter** ([`src/engineer_menu.cpp`](../src/engineer_menu.cpp)).

---

## 5. Сообщения мобильного приложения (Android)

### 5.1. Экран «Логи» ([`LogsScreen.tsx`](../mobile/src/screens/LogsScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Заголовок экрана | `Логи устройства` |
| Журнал пуст | `(нет событий) — устройство не зафиксировало событий с момента запуска` |
| Идёт загрузка при подключённом MQTT | `Загрузка логов...` |
| Ожидание подключения | `Подключение к MQTT...` |
| Ошибка загрузки | `MQTT не подключён. Проверьте настройки подключения.` |
| Кнопка повторной загрузки | `Повторить` |
| Статус канала | `MQTT подключён` / `MQTT не подключён` |
| Известен IP | `IP устройства: <ip>` |
| Кнопка веб-интерфейса | `Открыть веб-интерфейс` |
| Нет IP | Диалог `IP не известен` / `IP устройства пока не получен. Дождитесь телеметрии на главном экране.` |
| Не открылся браузер | Диалог `Ошибка` / `Не удалось открыть браузер` |
| Фильтр по группам событий | Чипы `Автоматика` / `Сеть` / `Системные` / `Аварии` (по умолчанию все включены) |

Строки самого журнала приходят из MQTT и выводятся как есть (см. раздел 1).
Группа строки определяется по тегу `[AUTO]`/`[NET]`/`[SYS]`/`[ALRM]` (без тега → `SYS`);
тег подсвечивается цветом группы.

### 5.2. Главный экран ([`DashboardScreen.tsx`](../mobile/src/screens/DashboardScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Срабатывание аварии (переход false→true) | Диалог `АВАРИЯ` / `<сообщение аварии>` или `Аварийный режим активирован` |
| Переключение реле не в ручном режиме | `Реле можно переключать только в ручном режиме.` |
| Нет MQTT при команде/режиме/сбросе | `Нет подключения к MQTT брокеру.` |
| Ожидание телеметрии | `Ожидание телеметрии от устройства...` |
| Нет подключения | `Нет подключения к MQTT брокеру m1.wqtt.ru` |
| Статус MQTT | `MQTT: подключено (wqtt.ru)` / `MQTT: нет связи...` |
| Заголовок блока аварии | `⚠ АВАРИЯ` / `Авария` |
| Описание аварии | `Активна: <сообщение>` / `Авария не активна` |

### 5.3. Экран настроек ([`SettingsScreen.tsx`](../mobile/src/screens/SettingsScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Настройки сохранены | `Настройки сохранены` |
| Нет разрешения на уведомления | `Разрешите уведомления в настройках телефона.` |
| Не получен токен | `Не удалось получить push token.` |
| Успешная регистрация | `Push token зарегистрирован.` |
| Expo Go | `В Expo Go remote push недоступен. Для push нужен development build или APK.` |
| Сервис недоступен | `Google Push Service временно недоступен (SERVICE_NOT_AVAILABLE). Проверьте интернет на телефоне, отключите VPN/Private DNS и повторите через 1-2 минуты.` |
| Нет FCM | `FCM для Android не настроен. Добавьте google-services.json в проект mobile и загрузите FCM credentials в EAS (Firebase service account), затем пересоберите APK.` |
| Прочая ошибка | `Ошибка регистрации push: <текст>` |

### 5.4. Экран PIN-кода ([`PinScreen.tsx`](../mobile/src/screens/PinScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Блокировка | `Слишком много попыток` / `Ввод заблокирован на <N> секунд` |
| Неверный код | `Неверный код` / `Попробуйте ещё раз (осталось попыток: <N>)` |
| Несовпадение кодов | `Коды не совпадают` / `Начните заново` |

---

## 6. Push-уведомления (Expo / FCM)

Отправляются из [`backend/src/server.js`](../backend/src/server.js) через
`sendPushNotification(title, body, data)`.

| Событие | Заголовок (`title`) | Текст (`body`) | `data.type` |
|---------|---------------------|----------------|-------------|
| Авария (переход `emergency.active` false→true) | `Авария: <deviceId>` | `<сообщение аварии>` или `Аварийный режим на устройстве` | `emergency` |
| Алерт (топик `alert`) | `Alert on <deviceId>: <type>` | `<message>` или `See device` | — |
| Тестовое уведомление (`POST /api/push/test`) | `🧪 Тест WatersysPro` (по умолчанию) | `Тестовое push-уведомление. Канал доставки настроен корректно.` | `test` |

---

## 7. Каналы оповещения (Telegram / MAX / SMS)

Формируются в [`backend/src/notificationService.js`](../backend/src/notificationService.js)
(`notifyEmergency()` и `testChannels()`).

### 7.1. Telegram (основной канал)

```text
🚨 <b>АВАРИЯ</b> на устройстве <b><deviceId></b>
Сообщение: <code><msg></code>
Критичность: <severity>
Время: <ts>
[⚠️ Повторное уведомление (<count>/<NOTIFY_REPEAT_MAX>). Авария не устранена за <NOTIFY_REPEAT_MIN> мин.]

Откройте приложение WatersysPro для просмотра состояния и действий.
```

- `<msg>` по умолчанию — `Аварийный режим`.
- `<severity>` по умолчанию — `critical`.
- Строка эскалации добавляется только при повторном уведомлении.

### 7.2. MAX (через WQTT MQTT-мост)

Отправляется тот же текст, что и в Telegram, **без HTML-разметки**
(теги вырезаются: `tgText.replace(/<[^>]+>/g, '')`).

### 7.3. SMS (резервный канал)

```text
WATERSYS: АВАРИЯ <deviceId>: <msg>. Подробнее в приложении.
```

SMS отправляется на первый rising-фронт аварии и на эскалацию.

### 7.4. Тестовые сообщения (`POST /api/notify/test`)

| Канал | Текст |
|-------|-------|
| Telegram | `🧪 Тестовое сообщение от WatersysPro. Канал Telegram настроен корректно.` |
| MAX | `🧪 Тестовое сообщение от WatersysPro. Канал MAX настроен корректно.` |
| SMS | `WATERSYS: тестовое SMS-оповещение.` |

### 7.5. Прямая рассылка щитом в MAX (без backend)

Реализована в [`src/vqtt.cpp`](../src/vqtt.cpp) (`vqtt_publishSingleEvent()`,
топик `maxmsg`, `MAX_NOTIFY_ENABLED`). Антифлуд — не чаще 1 сообщения в 15 секунд
(`MAX_NOTIFY_MIN_INTERVAL_MS`). Дублируются события уровня `LOG_WARNING` и выше.

| Уровень события | Формат |
|-----------------|--------|
| `LOG_ERROR` | `[АВАРИЯ] DD.MM.YYYY HH:MM:SS <описание>` |
| `LOG_WARNING` | `[ВНИМАНИЕ] DD.MM.YYYY HH:MM:SS <описание>` |

Пример:

```text
[АВАРИЯ] 05.11.2026 13:15:00 [AUTO] [E] Pump1 dry run; delta=3
[ВНИМАНИЕ] 05.11.2026 13:20:00 [NET] [W] Wi-Fi weak signal; rssi=-85 dBm
```

---

## 8. Служебные сообщения веб-интерфейса

Тексты, отображаемые в окне журнала и по кнопкам работы с логами
([`data/index.html`](../data/index.html)).

| Ситуация | Текст |
|----------|-------|
| Журнал пуст | `(no events)` |
| Ошибка скачивания | `Download failed` |
| Кнопки управления логами | `Download full SD log`, `View logs`, `Export to SD`, `List SD files`, `Clear logs` |
| Группы журнала (фильтр) | `[AUTO]`, `[NET]`, `[SYS]`, `[ALRM]` |

---

## 9. Сообщения на LCD-дисплее (меню и информационные экраны)

Тексты, отображаемые на LCD-дисплее устройства (20×4) в меню, информационных
экранах и при вводе значений ([`src/menu.cpp`](../src/menu.cpp),
[`src/display.cpp`](../src/display.cpp), [`src/engineer_menu.cpp`](../src/engineer_menu.cpp)).

| Ситуация | Текст на дисплее |
|----------|------------------|
| Успешное сохранение настройки | `Saved!` |
| Ввод рабочего таймера больше допустимого максимума | `Limit exceeded` / `Max: <значение>` / `<название таймера>` |
| Ввод значений через энкодер | `Hours` / `Minutes` / `Seconds` / `Days`; `Turn=chg Click=ok` |
| Подсказки навигации инженерного меню | `Turn=chg Click=next` / `Turn=chg Click=save` / `Turn=move Click=ok` |
| Ошибка диапазона баков | `Error: Min >= Max` |
| Индикатор страницы информационного режима | `<n>/6` (6 информационных экранов) |
| Рабочие таймеры (экран 5) | `Ozonation ЧЧ:ММ:СС` / `Aeration ЧЧ:ММ:СС` / `Settling ЧЧ:ММ:СС` / `Wash ЧЧ:ММ:СС` |
| Период и уровни баков (экран 6) | `Period: <дни>d <часы>h <минуты>m` / `Tank1: min-max cm` / `Tank2: min-max cm` |

> Сообщение `Limit exceeded` появляется, когда рабочий таймер фазы больше
> соответствующего таймаута безопасности из инженерного меню (см. Часть 8.3
> руководства по эксплуатации). Значение не сохраняется; между рабочим таймером
> и таймаутом всегда обеспечивается запас (не менее 1 минуты и не менее 10%).

---

## 10. См. также

- [docs/NOTIFICATIONS_SETUP_RU.md](NOTIFICATIONS_SETUP_RU.md) — настройка каналов уведомлений.
- [docs/SD_INTEGRATION.md](SD_INTEGRATION.md) — интеграция SD-карты и фильтр логов.
- [mobile/FCM_SETUP_RU.md](../mobile/FCM_SETUP_RU.md) — настройка push-уведомлений (Firebase).
- [docs/ARCHITECTURE.md](ARCHITECTURE.md) — архитектура системы и потоков данных.
- [plans/RTC_TIME_TRUST_AND_LOG_COMPLETENESS_PLAN.md](../plans/RTC_TIME_TRUST_AND_LOG_COMPLETENESS_PLAN.md) — достоверность времени и полнота журналирования.
