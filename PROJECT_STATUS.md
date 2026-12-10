# 📋 WaterSysPro v1.5.0 - PROJECT STATUS

## ✅ СТАТУС ПРОЕКТА

### 🎯 Завершено
- ✅ Прошивка, backend и мобильное приложение работают
- ✅ Production hardening (TLS-валидация, CORS, аутентификация Mosquitto)
- ✅ Мониторинг Prometheus + Grafana
- ✅ Восстановление незавершённого цикла после пропажи питания (v1.4.0)
- ✅ Исправления SD/логирования и рестарт цикла (v1.4.1)
- ✅ Локальное OTA-обновление прошивки (Web UI и SD-карта) (v1.5.0)
- ✅ Документация приведена к версии 1.5.0
- ✅ Скрипт релизной сборки прошивки (scripts/make_release.py)

---

## 📊 КЛЮЧЕВЫЕ ВЕХИ

| Версия | Содержание |
|--------|-----------|
| v1.0.0 | Начальный релиз: FSM, SD-карта, текстовые логи |
| v1.1.0 | MQTT TLS, мобильное приложение, оптимизация памяти |
| v1.2.0 | Ручной режим, аварии, флаги состояния |
| v1.2.1 | MQTT/TLS стабильность (keepalive 120s, QoS 1) |
| v1.2.2 | P0 hardening (TLS, CORS, аутентификация) |
| v1.3.0 | Rate limiting, аудит-лог, Prometheus, Grafana |
| v1.3.5 | Стриминг логов вместо промежуточной String |
| v1.3.7 / v1.3.8 | Стабильность Wi-Fi AP/STA (AP always-on, backoff) |
| v1.4.0 | Восстановление режима после пропажи питания (NVS-чекпоинт) |
| v1.4.1 | SD/логирование (батчинг, ротация, индикатор), рестарт цикла |
| v1.5.0 | Локальное OTA-обновление прошивки (Web UI и SD), модуль ota_update, отображение версии |

---

## 🎯 DEVICE STATUS

```
Устройство: ESP32 (esp32dev)
Веб-интерфейс: UI из LittleFS (768 KB), при наличии карты — с SD
Файловая система: LittleFS (внутренний UI); логи — на SD (SPI)

MQTT:
- Plain: m1.wqpt.ru:19160
- TLS:   m1.wqpt.ru:19161 (пиннинг CA ISRG Root X1)
- Телеметрия: периодическая публикация (интервал настраивается)
- Команды: <topic_base>/cmd/# (QoS 1)

Watchdog: 60s, рантайм-тумблер в инженерном меню (по умолчанию включён)
Восстановление после сбоя питания: включено (чекпоинт NVS)
```

---

## 📈 СТАТИСТИКА

| Метрика | Значение |
|---------|----------|
| Текущая версия | 1.5.0 |
| Предыдущие версии | 1.4.1, 1.4.0, 1.3.8, 1.3.7, 1.3.5, 1.3.0, 1.2.2, 1.2.1, 1.2.0, 1.1.0, 1.0.0 |
| MQTT modes | 2 (plain + TLS) |
| Состояний FSM | 7 |
| Экранов мобильного приложения | 4 (Dashboard, Settings, Logs, PIN) |
| Backend endpoints | 15+ |
| Мониторинг | Prometheus + Grafana |
| SQL-миграции | 2 |
| Rate limiting | 3 уровня (API / auth / command) |

---

## ✨ КЛЮЧЕВЫЕ ДОСТИЖЕНИЯ

### 🏆 Критические исправления
- ✅ MQTT TLS (PubSubClient, пиннинг CA) → РЕШЕНО
- ✅ Оптимизация памяти (агрессивные флаги компилятора)
- ✅ Стабильность Wi-Fi AP/STA (AP always-on, backoff, «только AP»)
- ✅ Стриминг/чанковые логи (без больших выделений в куче)
- ✅ Потокобезопасность SD/SPI (рекурсивный FreeRTOS-мьютекс)
- ✅ Восстановление режима после пропажи питания (NVS-чекпоинт)

### 🛡️ Безопасность (P0 hardening)
- ✅ Валидация TLS-сертификата (MITM-защита)
- ✅ CORS-ограничение (ALLOWED_ORIGINS)
- ✅ Admin token только из заголовка
- ✅ Аутентификация Mosquitto
- ✅ Безопасное хранение кредов в мобильном приложении (expo-secure-store)

### 📈 Инфраструктура
- ✅ Rate limiting (3 уровня)
- ✅ Аудит-лог (команды и логины)
- ✅ Prometheus-метрики и Grafana
- ✅ SQL-миграции
- ✅ Бэкап БД (gzip + S3)
- ✅ Релизная сборка прошивки (версия в имени файла, SHA256, merged full-flash образ)

---

## 🚀 ГОТОВНОСТЬ

### Immediate Use
✅ Прошивка работает полностью
✅ MQTT plain + TLS готовы
✅ Web UI (LittleFS / SD) функционирует
✅ Инженерное меню интегрировано

### Production Deployment
✅ Docker-поддержка (локальный + cloud)
✅ Backend с rate limiting и аудитом
✅ Prometheus + Grafana
✅ WebSocket ready
✅ Secure credential storage

---

## 🎓 БЫСТРЫЕ КОМАНДЫ

### Сборка и прошивка
```bash
platformio run                # compile
platformio run -t upload      # flash
platformio device monitor     # serial 115200
python scripts/make_release.py --merged   # релизный бинарник + merged образ в dist/
```

### Мобильная APK
```bash
cd mobile
npm install -g eas-cli  # один раз
eas login               # один раз
eas build -p android    # сборка APK
```

---

## 🔗 ВАЖНЫЕ ФАЙЛЫ

**Документация:**
- [DOCUMENTATION_INDEX.md](DOCUMENTATION_INDEX.md) - указатель документации
- [CHANGELOG.md](CHANGELOG.md) - подробный список изменений
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) - архитектура системы
- [docs/SD_INTEGRATION.md](docs/SD_INTEGRATION.md) - интеграция SD-карты
- [docs/POWER_LOSS_RECOVERY_RU.md](docs/POWER_LOSS_RECOVERY_RU.md) - восстановление после сбоя питания

**Для разработчика:**
- [README.md](README.md) - полный обзор проекта
- [VERSIONING.md](VERSIONING.md) - управление версиями
- [scripts/make_release.py](scripts/make_release.py) - сборка релизного бинарника прошивки

**Для мобильной разработки:**
- [mobile/README.md](mobile/README.md) - точка входа по приложению
- [mobile/BUILD.md](mobile/BUILD.md) - сборка APK

**Для прибора:**
- [platformio.ini](platformio.ini) - конфигурация сборки
- [include/config.h](include/config.h) - пины, константы, ключи Preferences
- [src/vqtt.cpp](src/vqtt.cpp) - MQTT реализация

**Для деплоя:**
- [plans/DEPLOY_INSTRUCTIONS.md](plans/DEPLOY_INSTRUCTIONS.md) - деплой на VPS
- [docker-compose.cloud.yml](docker-compose.cloud.yml) - production стек

---

**Status: ACTIVE ✅**

WaterSysPro v1.5.0 - прошивка, backend и мобильное приложение готовы к развёртыванию.
