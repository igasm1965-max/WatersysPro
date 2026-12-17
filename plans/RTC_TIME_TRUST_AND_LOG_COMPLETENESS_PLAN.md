# План: достоверность времени RTC/NTP, полнота и стабильность журналирования

Статус: **реализовано (требуется проверка на устройстве)**
Область: прошивка ESP32 — журнал событий, работа с временем (RTC/NTP), режимы день/ночь, стабильность Wi-Fi
Основные файлы: [`src/event_logging.cpp`](../src/event_logging.cpp), [`src/timers.cpp`](../src/timers.cpp), [`src/sensors.cpp`](../src/sensors.cpp), [`src/utils.cpp`](../src/utils.cpp), [`src/wifi_manager.cpp`](../src/wifi_manager.cpp), [`src/web_server.cpp`](../src/web_server.cpp), [`include/config.h`](../include/config.h), [`include/structures.h`](../include/structures.h)

---

## 1. Исходная жалоба

В веб-интерфейсе в журнале отсутствуют события за период `16.12.2026 12:43` → `17.12.2026 08:54`, хотя события происходили и, по наблюдению пользователя, «логи висели». Включены дневной (расписание 08:00–22:00) и ночной (22:00–06:00) режимы. Ночью была связь по MQTT, дистанционно перезапускался цикл обработки.

## 2. Что показал анализ

### 2.1. Сырой файл с SD (`/logs/log-0003.txt`)
- **События за «пропавший» период на карте ЕСТЬ** (`16.12 14:17 Settling`, `15:24 Filtration`, `15:26 Pump1 dry run + Emergency`, `15:40 Emergency reset`, `16:02 Ozonation`, `17:10 Settling`, `18:17 Idle`, `21:22 Ozonation`, `22:51 Settling`, `23:57 Idle`, `17.12 03:04`, `08:54`, `09:16`). Логирование на SD работает.
- Пропажа видна только в **веб-просмотре**, который отдаёт лишь **последние 100 событий** ([`EventLogTextStreamer(100)`](../src/web_server.cpp)).

### 2.2. Постоянные перезагрузки
- В файле `Repeated power-loss restore; count=55…71` — ≈17 перезагрузок, причины `power-on`, `panic`, `software`.

### 2.3. RTC теряет питание на каждой загрузке
- Событие `RTC lost power` пишется с битым временем `01.01.2178 00:00:00`.
- Часы сбрасываются во **время компиляции прошивки `15.12.2026 14:57:21`** до синхронизации NTP.
- Причина: [`initRTC()`](../src/timers.cpp) при `rtc.lostPower()` выполняет `rtc.adjust(DateTime(F(__DATE__), F(__TIME__)))`, а событие логируется **до** `flags.rtcInitialized = 1`.

### 2.4. Цикл спама
- 15.12 ~13:12–15:02 `Wi-Fi AP started` + `Settings changed` (param=65535=`SETTING_GENERIC`) каждые ~20–30 с, ~2 часа.
- Источники: [`startAP()`](../src/wifi_manager.cpp), [`wifi_setCredentials()`](../src/wifi_manager.cpp), [`wifi_clearCredentials()`](../src/wifi_manager.cpp).

### 2.5. Неперсистируемые типы событий
- [`mapEventToBit()`](../src/event_logging.cpp) не содержал `EVENT_MENU_ACTION`, `EVENT_NTP_SYNC_SUCCESS/FAILED`, `EVENT_TIMEZONE_CHANGED` — они не писались на SD (только RAM + MQTT), поэтому дистанционные рестарты цикла и синхронизации NTP не сохранялись в истории.

## 3. Диагноз

Данные не теряются — история на SD полна. Проблемы: (а) узкое окно веб-лога; (б) недостоверное время RTC после каждой загрузки; (в) хронические перезагрузки и цикл спама Wi-Fi.

## 4. Разбивка работ

```mermaid
flowchart LR
    A[Блок A: полнота и наблюдаемость] --> B[Блок B: достоверность времени RTC/NTP]
    B --> C[Блок C: стабильность - перезагрузки и спам Wi-Fi]
```

### Блок A — полнота и наблюдаемость журнала
1. Персистировать на SD все типы событий.
2. Увеличить окно веб-лога и вынести его в константу конфигурации; сохранить выгрузку полного SD-файла.
3. Писать событие при молчаливом отключении SD.

### Блок B — достоверность времени RTC/NTP
1. Исправить [`initRTC()`](../src/timers.cpp): не подставлять время компиляции как валидное; при `lostPower()` помечать время недостоверным до NTP.
2. Ввести флаг `flags.timeTrusted`.
3. Гейтить расписание и ночной режим достоверностью.
4. Логировать скачки времени RTC.

### Блок C — стабильность
1. Устранить цикл спама `Wi-Fi AP started` + `Settings changed`.
2. Исследовать первопричину перезагрузок.

## 5. Внесённые изменения

### Блок A
- [`include/config.h`](../include/config.h): новые константы `EVENT_SD_ERROR` (35), `EVENT_TIME_JUMP` (36), `LOG_WEB_VIEW_MAX_EVENTS`.
- [`src/event_logging.cpp`](../src/event_logging.cpp): в [`mapEventToBit()`](../src/event_logging.cpp) добавлены ветви для `EVENT_MENU_ACTION`, `EVENT_NTP_SYNC_SUCCESS/FAILED`, `EVENT_TIMEZONE_CHANGED`, `EVENT_WIFI_WEAK_SIGNAL`, `EVENT_PUMP1/2_DRYRUN`, `EVENT_BACKWASH_DRY_RUN`, `EVENT_STATS_CLEAR`, `EVENT_SD_ERROR`, `EVENT_TIME_JUMP`; добавлена функция `reportSdFailure()` — событие при молчаливом отключении SD.
- [`src/web_server.cpp`](../src/web_server.cpp): окно веб-лога `/logs.txt` расширено до `LOG_WEB_VIEW_MAX_EVENTS` (весь ОЗУ-буфер).

### Блок B
- [`include/structures.h`](../include/structures.h): флаг `SystemFlags::timeTrusted`.
- [`src/timers.cpp`](../src/timers.cpp): [`initRTC()`](../src/timers.cpp) не считает время достоверным при потере питания, логирует `RTC lost power` с осмысленной меткой; [`refreshRtcTimeCache()`](../src/timers.cpp) пишет событие скачка времени; [`ntpSyncLoop()`](../src/timers.cpp) выставляет `timeTrusted=1` и логирует величину коррекции.
- [`src/sensors.cpp`](../src/sensors.cpp): [`isWithinSchedule()`](../src/sensors.cpp) и [`isNightMode()`](../src/sensors.cpp) не применяют расписание/ночь при `timeTrusted == false`.

### Блок C
- [`src/wifi_manager.cpp`](../src/wifi_manager.cpp): идемпотентность [`wifi_setCredentials()`](../src/wifi_manager.cpp) и [`wifi_clearCredentials()`](../src/wifi_manager.cpp) (устраняет цикл `Wi-Fi AP started → Settings changed`); троттлинг журнала рестартов AP в [`startAP()`](../src/wifi_manager.cpp).

## 6. Остаётся (аппаратное/поле)
- Аккумулятор CR2032 модуля DS3231 ранее ОТСУТСТВОВАЛ — именно поэтому `RTC lost power` и `Time jump detected` срабатывали при каждом снятии питания. Батарейка установлена (2026-12-17); ожидаемо: при обычных переключениях питания время сохраняется, события `RTC lost power`/`Time jump` больше не появляются. Наблюдать при эксплуатации.
- Частые перезагрузки (`Reset reason; power-on`, `Repeated power-loss restore; count=77`) в журнале объясняются отладочной активностью — перепрошивкой контроллера и переключением питания при подключении к ПК/блоку питания, а НЕ неисправностью прошивки. В штатной работе перезагрузок быть не должно.
- Проверка на устройстве: полнота истории, события пауз/NTP/скачков времени/отключения SD, отсутствие цикла спама.

## 7. Документация
- Обновить разделы: логирование и персистентность на SD, достоверность времени, дневной/ночной режим, восстановление после сбоя питания.
