# Справочник сообщений: журнал (web/Android) и уведомления

Единый перечень всех текстовых сообщений, которые система WatersysPro выводит:

1. в **журнале событий** (веб-интерфейс, SD-карта, MQTT);
2. в **мобильном приложении** (экран «Логи» и системные подсказки/диалоги);
3. в **push-уведомлениях** (Expo/FCM) и каналах оповещения (Telegram / MAX / SMS).

Источники в коде:

- Формирование текста событий — [`src/event_logging.cpp`](../src/event_logging.cpp) (`getEventText()`, `getEventTypeShort()`, `getEventTypeLong()`, `getEventState/Setting/Manual` описания).
- Публикация событий и уведомлений без backend — [`src/vqtt.cpp`](../src/vqtt.cpp) (`vqtt_publishSingleEvent()`, `MAX_NOTIFY_TOPIC`).
- Push-уведомления и каналы — [`backend/src/server.js`](../backend/src/server.js) (`sendPushNotification()`), [`backend/src/notificationService.js`](../backend/src/notificationService.js).
- Экран логов приложения — [`mobile/src/screens/LogsScreen.tsx`](../mobile/src/screens/LogsScreen.tsx).

---

## 1. Форматы строк журнала

Строка журнала собирается из даты/времени, кода события, параметра, уровня и
человекочитаемого описания. Описание всегда начинается с тега группы и уровня.

### 1.1. Формат файлов журнала на SD-карте (`/logs/log-NNNN.txt`) и полного экспорта

Активный журнал хранится в `/logs/log-NNNN.txt` (активный = максимальный номер);
первая строка файла — заголовок `# created DD.MM.YYYY HH:MM:SS (file NNNN)`.
При превышении размера (~128 КБ) выполняется автоматическая ротация: создаётся
следующий по номеру файл, старые удаляются по ретеншну (хранятся последние 30).
Номер активного файла хранится в NVS и согласуется с каталогом при старте.

```text
DD.MM.YYYY HH:MM:SS - type:NN param:PP lvl:L - [TAG] [X] Описание; детали [источник]
```

- `NN` — числовой код типа события (см. раздел 2);
- `PP` — числовой параметр события (расшифровка в разделе 3);
- `L` — уровень: `0`=DEBUG, `1`=INFO, `2`=WARNING, `3`=ERROR;
- `[TAG]` — группа: `[AUTO]`, `[NET]`, `[SYS]`, `[ALRM]`;
- `[X]` — уровень в виде буквы: `[D]`, `[I]`, `[W]`, `[E]`;
- `[источник]` — добавляется, если событие пришло извне: `[web]`, `[mqtt]`, `[button]`, `[system]`.

### 1.2. Формат краткого экспорта (`exportEventsAsText()`, MQTT-топик `logs`)

```text
DD.MM.YYYY HH:MM - [TAG] [X] Описание; детали
```

### 1.3. Формат потока `/logs.txt` (веб-интерфейс, кнопка «View logs»)

```text
DD.MM.YYYY HH:MM - type:NN param:PP lvl:L - [TAG] [X] Описание; детали
```

### 1.4. Формат одиночного события (MQTT-топик `logs/event` → Android)

JSON-поле `desc` содержит описание в формате `[TAG] [X] Описание; детали`.
В приложении строка выводится как `ts - desc`:

```text
DD.MM.YYYY HH:MM:SS - [TAG] [X] Описание; детали
```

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
| 26 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_START` | *(не заведено — выводится `Unknown event`)* | INFO |
| 27 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_SUCCESS` | *(не заведено — выводится `Unknown event`)* | INFO |
| 28 | `[SYS]`  | `EVENT_FIRMWARE_UPDATE_FAIL` | *(не заведено — выводится `Unknown event`)* | ERROR |
| 29 | `[NET]`  | `EVENT_MQTT_DISCONNECTED` | `MQTT disconnected` | WARNING |
| 30 | `[NET]`  | `EVENT_MQTT_CONNECTED` | `MQTT connected` | INFO |
| 31 | `[NET]`  | `EVENT_WIFI_DISCONNECTED` | `Wi-Fi disconnected` | INFO |
| 32 | `[SYS]`  | `EVENT_RESET_REASON` | `Reset reason` | INFO |
| — | `[SYS]`  | *(неизвестный код)* | `Unknown event` | — |

> Коды 26–28 (`EVENT_FIRMWARE_UPDATE_*`) не описаны в `getEventText()`, поэтому
> в журнале они отображаются как `[SYS] [I/E] Unknown event`. При необходимости
> тексты добавляются в [`getEventText()`](../src/event_logging.cpp:895).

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

Формат: `; <Настройка>` (при `param = SETTING_GENERIC (0xFFFF)` деталь не выводится)

| Код | Значение |
|----:|----------|
| 0 | `Settling` |
| 1 | `Aeration` |
| 2 | `Ozonation` |
| 3 | `Filter Wash` |
| 4 | `Backlight` |
| 5 | `Filter Period` |
| 6 | `Tank1 Min` |
| 7 | `Tank1 Max` |
| 8 | `Tank2 Min` |
| 9 | `Tank2 Max` |
| иное | `Unknown` |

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
| `EVENT_RUNTIME_RESTORE_REPEATED` | `; count=N` | накопленное число восстановлений после сбоев питания |
| `EVENT_RESET_REASON` | `; <класс>` | класс последнего сброса (см. ниже) |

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

## 4. Сообщения мобильного приложения (Android)

### 4.1. Экран «Логи» ([`LogsScreen.tsx`](../mobile/src/screens/LogsScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Журнал пуст | `(нет событий) — устройство не зафиксировало событий с момента запуска` |
| Идёт загрузка при подключённом MQTT | `Загрузка логов...` |
| Ожидание подключения | `Подключение к MQTT...` |
| Ошибка загрузки | `MQTT не подключён. Проверьте настройки подключения.` |
| Статус канала | `MQTT подключён` / `MQTT не подключён` |
| Известен IP | `IP устройства: <ip>` |
| Нет IP | Диалог `IP не известен` / `IP устройства пока не получен. Дождитесь телеметрии на главном экране.` |
| Не открылся браузер | Диалог `Ошибка` / `Не удалось открыть браузер` |

Строки самого журнала приходят из MQTT и выводятся как есть (см. раздел 1).

### 4.2. Главный экран ([`DashboardScreen.tsx`](../mobile/src/screens/DashboardScreen.tsx))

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

### 4.3. Экран настроек ([`SettingsScreen.tsx`](../mobile/src/screens/SettingsScreen.tsx))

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

### 4.4. Экран PIN-кода ([`PinScreen.tsx`](../mobile/src/screens/PinScreen.tsx))

| Ситуация | Текст |
|----------|-------|
| Блокировка | `Слишком много попыток` / `Ввод заблокирован на <N> секунд` |
| Неверный код | `Неверный код` / `Попробуйте ещё раз (осталось попыток: <N>)` |
| Несовпадение кодов | `Коды не совпадают` / `Начните заново` |

---

## 5. Push-уведомления (Expo / FCM)

Отправляются из [`backend/src/server.js`](../backend/src/server.js) через
`sendPushNotification(title, body, data)`.

| Событие | Заголовок (`title`) | Текст (`body`) | `data.type` |
|---------|---------------------|----------------|-------------|
| Авария (переход `emergency.active` false→true) | `Авария: <deviceId>` | `<сообщение аварии>` или `Аварийный режим на устройстве` | `emergency` |
| Алерт (топик `alert`) | `Alert on <deviceId>: <type>` | `<message>` или `See device` | — |
| Тестовое уведомление (`POST /api/push/test`) | `🧪 Тест WatersysPro` (по умолчанию) | `Тестовое push-уведомление. Канал доставки настроен корректно.` | `test` |

---

## 6. Каналы оповещения (Telegram / MAX / SMS)

Формируются в [`backend/src/notificationService.js`](../backend/src/notificationService.js)
(`notifyEmergency()` и `testChannels()`).

### 6.1. Telegram (основной канал)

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

### 6.2. MAX (через WQTT MQTT-мост)

Отправляется тот же текст, что и в Telegram, **без HTML-разметки**.

### 6.3. SMS (резервный канал)

```text
WATERSYS: АВАРИЯ <deviceId>: <msg>. Подробнее в приложении.
```

### 6.4. Тестовые сообщения (`POST /api/notify/test`)

| Канал | Текст |
|-------|-------|
| Telegram | `🧪 Тестовое сообщение от WatersysPro. Канал Telegram настроен корректно.` |
| MAX | `🧪 Тестовое сообщение от WatersysPro. Канал MAX настроен корректно.` |
| SMS | `WATERSYS: тестовое SMS-оповещение.` |

### 6.5. Прямая рассылка щитом в MAX (без backend)

Реализована в [`src/vqtt.cpp`](../src/vqtt.cpp) (`vqtt_publishSingleEvent()`,
топик `maxmsg`). Антифлуд — не чаще 1 сообщения в 15 секунд.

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

## 7. Служебные сообщения веб-интерфейса

Тексты, отображаемые в окне журнала и по кнопкам работы с логами
([`data/index.html`](../data/index.html)).

| Ситуация | Текст |
|----------|-------|
| Журнал пуст | `(no events)` |
| Ошибка скачивания | `Download failed` |
| Кнопки управления логами | `Download logs`, `View logs`, `Export to SD`, `List SD files`, `Clear logs` |
| Группы журнала (фильтр) | `[AUTO]`, `[NET]`, `[SYS]`, `[ALRM]` |

---

## 8. Сообщения на LCD-дисплее (меню и информационные экраны)

Тексты, отображаемые на LCD-дисплее устройства (20×4) в меню, информационных
экранах и при вводе значений ([`src/menu.cpp`](../src/menu.cpp),
[`src/display.cpp`](../src/display.cpp), [`src/engineer_menu.cpp`](../src/engineer_menu.cpp)).

| Ситуация | Текст на дисплее |
|----------|------------------|
| Успешное сохранение настройки | `Saved!` |
| Ввод рабочего таймера больше допустимого максимума | `Limit exceeded` / `Max: <значение>` / `<название таймера>` |
| Ввод значений через энкодер | `Hours` / `Minutes` / `Seconds`; `Turn=chg Click=ok` |
| Ошибка диапазона баков | `Error: Min >= Max` |
| Индикатор страницы информационного режима | `<n>/6` (6 информационных экранов) |
| Рабочие таймеры (экран 5) | `Ozonation ЧЧ:ММ:СС` / `Aeration ЧЧ:ММ:СС` / `Settling ЧЧ:ММ:СС` / `Wash ЧЧ:ММ:СС` |
| Период и уровни баков (экран 6) | `Period: <дни>d <часы>h <минуты>m` / `Tank1: min-max cm` / `Tank2: min-max cm` |

> Сообщение `Limit exceeded` появляется, когда рабочий таймер фазы больше
> соответствующего таймаута безопасности из инженерного меню (см. Часть 8.3
> руководства по эксплуатации). Значение не сохраняется; между рабочим таймером
> и таймаутом всегда обеспечивается запас (не менее 1 минуты и не менее 10%).

---

## 9. См. также

- [docs/NOTIFICATIONS_SETUP_RU.md](NOTIFICATIONS_SETUP_RU.md) — настройка каналов уведомлений.
- [mobile/FCM_SETUP_RU.md](../mobile/FCM_SETUP_RU.md) — настройка push-уведомлений (Firebase).
- [docs/ARCHITECTURE.md](ARCHITECTURE.md) — архитектура системы и потоков данных.
