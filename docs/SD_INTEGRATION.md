# Поддержка microSD (SPI) — интеграция

Версия: **1.4.1**. Документ относится к прошивке ESP32.

## Кратко

- Инициализация `initSD()` в SPI-режиме с выводом статуса в Serial.
- Пины по умолчанию: SCK=GPIO4, MISO=GPIO19, MOSI=GPIO23, CS=GPIO33, CD=GPIO39 (опционально).
- В `setup()` вызывается `initSD()`. Если карта не подключена — система продолжает
  работать: логи остаются в RAM и публикуются в MQTT, веб-интерфейс отдаётся из LittleFS.
- Внутренняя файловая система — **LittleFS** (768 KB, `board_build.filesystem = littlefs`).
  SPIFFS полностью удалён из проекта (см. [`platformio.ini`](../platformio.ini)).

## Схема подключения (SPI mode)

- SD VCC  → 3.3V (обязательно)
- SD GND  → GND
- SD MOSI → GPIO23
- SD MISO → GPIO19
- SD SCK  → GPIO4
- SD CS   → GPIO33
- (опц.) SD CD → GPIO39 (input only)

> Внимание: не подключайте VCC к 5V; если модуль содержит level‑shifter/регулятор — проверьте документацию модуля.

## Что делает прошивка

- [`include/config.h`](../include/config.h) — defines SD-пинов.
- [`include/utils.h`](../include/utils.h) / [`src/utils.cpp`](../src/utils.cpp) —
  `initSD()`, `migrateUiToSd()`, `formatSDCard()`, `getSdFreeBytes()`, `getSdTotalBytes()`,
  а также синхронизация доступа `sdLockInit()`, `sdLock()`, `sdUnlock()`, `SdLockGuard`.
- [`src/main.cpp`](../src/main.cpp) — вызов `initSD()` в `setup()`.
- [`src/event_logging.cpp`](../src/event_logging.cpp) — запись логов на SD, экспорт, prune.

## Схема логирования

```mermaid
flowchart TD
    A[saveEventLog] --> B[RAM ring buffer 200]
    B --> C[MQTT publish always]
    B --> D{shouldWrite по LOG_FILTER}
    D -- да --> E[SdLockGuard]
    E --> F[буфер строк в ОЗУ]
    F --> G[flush пакетом: порог ~1 КБ или 5 с]
    H[exportLogsToSD по флагу] --> I[копия в logs/events-YYYYMMDD-HHMMSS.log]
    I --> J[truncate events.log]
    K[pruneEventLogs] --> L[deleteOldEventLogs RAM]
    K --> M[поиск events-* в корне и logs/]
```

## Файлы на SD-карте

Статические ресурсы (копируются из LittleFS при монтировании карты, если файла нет
или его размер отличается):

- `/index.html` — основной веб-интерфейс (SPA).
- `/logfilter.html` — страница управления фильтром логов.

Runtime-файлы, создаваемые прошивкой:

- `/events.log` — активный журнал событий (текст, построчно).
- `/logs/events-YYYYMMDD-HHMMSS.log` — архивы журнала (создаются при экспорте,
  имя уникально по времени; при совпадении добавляется суффикс).
- `/wdt_stats.bin` — бинарная статистика watchdog.
- `/sd_test.txt` — тестовый файл, пишется при монтировании.

## Запись логов на SD

- **Батчевая запись**: строки копятся в ОЗУ и сбрасываются на карту пакетом —
  по достижении порога (~1 КБ) или по таймауту (5 с из главного цикла). Это снижает
  число операций open/write/close и износ карты.
  Принудительный сброс (`flushEventLogsToSD(true)`) выполняется перед экспортом,
  очисткой и выключением.
- **Потокобезопасность**: доступ к SD/SPI сериализован рекурсивным FreeRTOS-мьютексом
  (`sdLock`/`sdUnlock`/`SdLockGuard`). Это защищает шину от одновременных обращений
  из главного цикла и задач AsyncTCP/MQTT (раньше использовался spinlock — некорректен
  для медленных SPI-операций).
- **Отложенные операции**: тяжёлые действия (`/api/export_logs`, prune) выполняются
  не в задаче веб-сервера, а в главном цикле по флагам (`exportLogsRequested`,
  `pruneLogsRequested`).
- **Ротация/архивация**: `exportLogsToSD()` пишет архив в `/logs/`; `pruneEventLogs()`
  удаляет устаревшие архивы и в корне, и в `/logs/` (хелпер `pruneArchiveDir()`).
- **Форматирование**: `formatSDCard()` очищает карту рекурсивно (включая `/logs`).
- **Свободное место**: перед экспортом проверяется `getSdFreeBytes()`; в `/status`
  и WebSocket-статус добавлены поля `sd_free` / `sd_total`.

## Автоперенос UI на карту

Функция `migrateUiToSd()` при обнаружении карты копирует `/index.html` и
`/logfilter.html` из LittleFS на SD (если файла нет или его размер отличается).
Веб-сервер отдаёт эти ресурсы сначала с SD, затем из LittleFS (хелпер
`sendStaticResource()`), и только в крайнем случае возвращает 404.

## Веб-API для работы с SD

- `GET /api/sd_files` — JSON-массив имён файлов на карте.
- `GET /api/sd_file?name=<имя>` — скачивание файла (защита от `..`); отдаётся чанками,
  каждый read под мьютексом SD.
- `POST /api/sd_files` с телом `{token:<админ>, action:"delete", name:"..."}` — удаление файла.
- `GET /api/export_logs` — запрос экспорта журнала на SD (выполняется отложенно в loop).
- `POST /api/logs` с телом `{"action":"clear"|"prune","token":"...","days":<n>}` —
  очистка или архивация/удаление старых событий.
- `POST /api/sd_upload?token=...` (multipart/form-data, поле `file`) — загрузка файла на SD.
- `GET /logs.txt` — журнал текстом чанками (`EventLogTextStreamer`), последние 100 событий,
  проверка свободной кучи (503 при нехватке памяти).

Ответ `/status` и WebSocket-броккаст содержат поле `sd` (0/1), а также `sd_free`/`sd_total`.

## Индикатор SD в Web UI

Элемент `#sdIndicator` обновляется через класс состояния (`sd-ok` при наличии карты,
`sd-missing` при отсутствии) и текст; при наличии карты показывается свободное место.
Раньше `renderStatus()` затирал разметку `innerText`, из-за чего «огонёк» не работал.

## Как проверить

1. Подключите карту по указанной разводке.
2. Перезагрузите устройство и откройте Serial (115200).
3. В логах должны появиться строки:
   - `[SD] Initializing (SPI)...`
   - `[SD] mounted, cardType=X` — если карта обнаружена и доступна.
4. Проверьте `/api/sd_files`, экспорт (`/api/export_logs`), prune и форматирование.

## Сценарий «нет карты»

Система работает штатно: логи пишутся в RAM-буфер и публикуются в MQTT, веб-интерфейс
отдаётся из LittleFS. Индикатор SD в UI показывает `sd-missing`.

## Связанные документы

- [CHANGELOG.md](../CHANGELOG.md) — история изменений
- [docs/ARCHITECTURE.md](ARCHITECTURE.md) — архитектура системы
- [docs/POWER_LOSS_RECOVERY_RU.md](POWER_LOSS_RECOVERY_RU.md) — восстановление после сбоя питания
