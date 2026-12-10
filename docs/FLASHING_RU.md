# Прошивка устройства (firmware + LittleFS)

Версия: **1.5.0**
Файл относится к прошивке ESP32 (модуль автомата состояний, веб-интерфейс LittleFS).

Назначение: описать, как правильно прошить устройство, когда нужно записать
**и основную прошивку (app), и файловую систему LittleFS (веб-интерфейс)**,
в какой последовательности это делать и какие есть подводные камни.

---

## 1. Обзор: два независимых артефакта

Устройство содержит два отдельных образа, которые лежат в разных разделах флеша:

| Артефакт | Что это | Источник сборки | Раздел |
|----------|---------|-----------------|--------|
| `firmware.bin` | основная прошивка (приложение) | `src/`, `include/` | `app0` / `app1` (OTA) |
| `littlefs.bin` | файловая система веб-UI | каталог `data/` | `spiffs` (LittleFS) |

Раскладка разделов задаётся [`partitions_ota.csv`](../partitions_ota.csv) и
подключается в [`platformio.ini`](../platformio.ini) (`board_build.partitions`,
`board_build.filesystem = littlefs`).

### Карта разделов

| Раздел | Тип | Смещение | Размер |
|--------|-----|----------|--------|
| `nvs` | data/nvs | `0x9000` | `0x5000` |
| `otadata` | data/ota | `0xe000` | `0x2000` |
| `app0` | app/ota_0 | `0x10000` | `0x180000` |
| `app1` | app/ota_1 | `0x190000` | `0x180000` |
| `spiffs` | data/spiffs | `0x310000` | `0xC0000` |
| `nvs_keys` | data/nvs_keys | `0x3D0000` | `0x1000` |

> Приложение и файловая система занимают **разные** разделы, поэтому они не
> перезаписывают друг друга. Последовательность важна не из-за риска порчи, а
> для согласованности таблицы разделов и содержимого.

---

## 2. Требования

- PlatformIO (CLI или расширение VS Code).
- Плата ESP32 Dev Module, подключённая по USB.
- Номер COM-порта (в примерах — `COM5`; замените на свой).
- Собранные `firmware.bin` и `littlefs.bin`.

---

## 3. Сборка обоих образов

```bash
# основная прошивка
pio run -e esp32dev

# файловая система (веб-UI) из каталога data/
pio run -e esp32dev -t buildfs
```

Результаты:

- `.pio/build/esp32dev/firmware.bin`
- `.pio/build/esp32dev/littlefs.bin`

Продакшн-профиль — `esp32dev-prod` (см. [`platformio.ini`](../platformio.ini)).
Единый релизный набор (с версией в имени, SHA256 и merged-образом) собирается
скриптом [`scripts/make_release.py`](../scripts/make_release.py) (флаги
`--merged --fs`).

---

## 4. Вариант A — обычная перепрошивка (app + LittleFS)

Порядок: **сначала прошивка, затем LittleFS.**

```bash
# 1) основная прошивка
pio run -t upload -e esp32dev --upload-port COM5

# 2) файловая система LittleFS
pio run -t uploadfs -e esp32dev --upload-port COM5

# 3) монитор (опционально)
pio device monitor -p COM5 -b 115200
```

Почему именно так:

- `pio run -t upload` при необходимости дополнительно пишет bootloader и таблицу
  разделов, а также образ приложения в раздел `app`.
- `pio run -t uploadfs` пишет образ LittleFS в раздел `spiffs`, смещение которого
  определяется уже загруженной таблицей разделов. Поэтому логично сначала
  загрузить таблицу разделов с прошивкой, затем файловую систему.
- После каждой команды устройство автоматически перезагружается.

```mermaid
flowchart TD
    A[Сборка pio run] --> B[Сборка ФС pio run -t buildfs]
    B --> C{Нужен полный сброс}
    C -- Да --> D[pio run -t erase]
    C -- Нет --> E[Пропустить erase]
    D --> F[Прошить app: pio run -t upload]
    E --> F
    F --> G[Прошить LittleFS: pio run -t uploadfs]
    G --> H[Ребут и серийный монитор]
```

---

## 5. Вариант B — чистая плата / полный сброс

Если плата «чужая», прошивка повреждена или нужно гарантированно чистое состояние:

```bash
# полное стирание флеша
pio run -t erase -e esp32dev --upload-port COM5

# затем — как в варианте A
pio run -t upload   -e esp32dev --upload-port COM5   # bootloader + partitions + boot_app0 + app
pio run -t uploadfs -e esp32dev --upload-port COM5   # LittleFS
```

После `erase` нужно прошить всё заново, включая загрузчик и таблицу разделов —
это как раз делает `pio run -t upload`. Порядок записи по возрастанию адресов:
bootloader (`0x1000`) → таблица разделов (`0x8000`) → boot_app0 (`0xe000`) →
app (`0x10000`) → LittleFS (`0x310000`).

---

## 6. Единый merged-образ (для чистой платы)

Можно собрать один образ со всеми компонентами и прошить одной командой
`esptool write_flash`. Это делает [`scripts/make_release.py`](../scripts/make_release.py):

```bash
python scripts/make_release.py --merged --fs
```

Скрипт кладёт в `dist/` артефакты `WatersysPro_v<версия>_<env>.bin`,
`..._full.bin` (merged) и `..._littlefs.bin`. Состав merged-образа:

| Смещение | Компонент |
|----------|-----------|
| `0x1000` | bootloader.bin |
| `0x8000` | partitions.bin |
| `0xe000` | boot_app0.bin |
| `0x10000` | firmware.bin |
| `0x310000` | littlefs.bin (если включён в образ) |

---

## 7. OTA обновляет только приложение

Важно: локальное OTA-обновление (Web UI `/api/firmware_upload` и SD
`/api/firmware_from_sd`, модуль [`include/ota_update.h`](../include/ota_update.h))
записывает **только app**, но **не LittleFS**.

Следствие: если новая прошивка требует новый веб-интерфейс, после OTA нужно
отдельно прошить файловую систему по USB:

```bash
pio run -t uploadfs -e esp32dev --upload-port COM5
```

Иначе UI останется от предыдущей версии и может не соответствовать новому API.

---

## 8. Веб-UI может раздаваться с SD-карты

Если в устройство вставлена SD-карта, часть UI-файлов может отдаваться с неё
(автокопирование `/index.html` и `/logfilter.html` из LittleFS на SD реализовано
в [`src/utils.cpp`](../src/utils.cpp), функция `migrateUiToSd()`).

Практический нюанс: обновление LittleFS **не всегда** меняет отдаваемый UI, если
на SD уже лежит файл, совпадающий по размеру (тогда копирование пропускается).
В этом случае UI обновляют напрямую на SD через [`upload_ui.py`](../upload_ui.py)
(эндпоинт `POST /api/sd_upload`).

Файлы для SD-карты находятся в каталоге `закинуть на сд/`.

---

## 9. Диагностика

- Прошивка не стартует / нет веб-UI → проверьте серийный монитор:
  `pio device monitor -p COM5 -b 115200` (скорость `115200`).
- Веб-UI пустой или устаревший → прошейте LittleFS (`pio run -t uploadfs`) и/или
  обновите файлы на SD через [`upload_ui.py`](../upload_ui.py).
- Странное поведение после смены таблицы разделов → сделайте
  `pio run -t erase` и прошейте всё заново (bootloader + partitions + app + FS).
- Порт занят / не найден → укажите `--upload-port COMx` и закройте монитор.

---

## 10. Связанные документы

- [README.md](../README.md) — быстрый старт и сборка.
- [VERSIONING.md](../VERSIONING.md) — версии и сборка релизного бинарника.
- [docs/SD_INTEGRATION.md](SD_INTEGRATION.md) — работа с SD-картой.
- [docs/ARCHITECTURE.md](ARCHITECTURE.md) — архитектура системы.
- [DOCUMENTATION_INDEX.md](../DOCUMENTATION_INDEX.md) — указатель документации.
