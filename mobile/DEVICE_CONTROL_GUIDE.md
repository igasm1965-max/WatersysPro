# 📱 Приложение для удалённого управления WatersysPro

## 🎯 Назначение приложения

Мобильное приложение (React Native / Expo) позволяет:
- 📊 **Мониторить** состояние устройства в реальном времени (MQTT live telemetry)
- 🎮 **Управлять** реле и режимами устройства удалённо
- 📜 **Просматривать** журнал событий (канал MQTT `watersystem/logs`)
- 🔔 **Получать** push-уведомления о событиях (Expo)
- 🔐 **Защитить** доступ 4-значным PIN-кодом

> Вход по аккаунту (JWT/LoginScreen) не используется: приложение работает только с PIN,
> а сетевые операции — через MQTT и REST API. `LoginScreen` в проекте оставлен как deprecated
> и не подключён в [`mobile/App.tsx`](App.tsx).

---

## 🏗️ Архитектура приложения

```
┌─────────────────────────────────────────────────────┐
│         Mobile App (React Native / Expo)            │
│  ─────────────────────────────────────────────────  │
│  DashboardScreen │ SettingsScreen │ LogsScreen │ Pin │
└─────────────────────────────────────────────────────┘
                        │
          ┌─────────────┴───────────────┐
          ▼                             ▼
┌───────────────────────┐   ┌───────────────────────────┐
│ MQTT over WSS         │   │ REST API (axios)          │
│ (custom pure-JS client)│   │ backend / устройство      │
└───────────────────────┘   └───────────────────────────┘
                        │
                        ▼
┌─────────────────────────────────────────────────────┐
│        ESP32 WatersysPro Device                     │
│   (WiFi + MQTT + реле + датчики)                    │
└─────────────────────────────────────────────────────┘
```

---

## 🎨 Экраны приложения

### DashboardScreen — главная панель
- Статус подключения и MQTT live telemetry
- Состояние реле (насосы, аэрация, озон, фильтр, промывка) и уровней баков
- Управление реле (ручной режим / автоматический)
- При получении телеметрии IP устройства сохраняется в глобальный контекст (`AppContext.deviceIp`)

### SettingsScreen — настройки
- Параметры подключения к серверу и MQTT
- Настройки push-уведомлений (регистрация Expo push-токена)
- Смена PIN-кода
- Безопасное хранение кредов (expo-secure-store)

### LogsScreen — журнал событий
- Автоматическая подписка на MQTT-топик `watersystem/logs` (последние ~30 событий)
- Подписка на `watersystem/logs/event` — новые события в реальном времени
- Кнопка «Открыть веб-интерфейс» — открывает web UI устройства в браузере
  (IP берётся из `AppContext.deviceIp`, установленного на Dashboard)

### PinScreen — защита доступа
- Ввод 4-значного PIN-кода

---

## 📡 MQTT-контракт

Топик-база по умолчанию — `watersystem`.

| Назначение | Топик |
|-----------|-------|
| Телеметрия | `watersystem/telemetry` |
| Состояние | `watersystem/state` |
| Присутствие | `watersystem/status` |
| Журнал (пакет) | `watersystem/logs` |
| Новое событие | `watersystem/logs/event` |
| Команды | `watersystem/cmd/<target>` (QoS 1) |

Поддерживаемые цели команд: `pump1`, `pump2`, `aeration`, `ozone`, `filter`, `backwash`,
`set_mode` (manual/auto), `reset_emergency`, `getlogs`, `restart_cycle`, `reboot`.

> `restart_cycle` принудительно перезапускает автоматику с начала цикла
> (только в автоматическом режиме и вне аварии).

> `reboot` выполняет полную перезагрузку устройства (ESP32). Доступна в любом
> режиме; журнал событий фиксируется на SD перед перезагрузкой. На дашборде
> приложения кнопки «Рестарт цикла» и «Перезапуск устройства» находятся в
> карточке «Управление устройством».

---

## 🔧 Конфигурация

### Подключение к серверу
В [`mobile/src/services/api.ts`](src/services/api.ts) указан адрес backend. Замените его
на адрес вашего сервера/устройства перед сборкой:

```typescript
const API_URL = 'http://192.168.3.13/api';
// production:
// const API_URL = 'https://api.yourdomain.com/api';
```

### MQTT
Параметры брокера задаются в настройках приложения (сервисы
[`mobile/src/services/mqttService.ts`](src/services/mqttService.ts) /
[`mqttClient.ts`](src/services/mqttClient.ts)).

---

## 📲 Использование приложения

### 1. Первый запуск
```
1. Запустите приложение
2. Задайте PIN-код
3. Настройте адрес сервера и MQTT в Settings
4. Разрешите push-уведомления
5. Перейдите на Dashboard и проверьте телеметрию
```

### 2. Мониторинг
- Текущие значения обновляются в реальном времени через MQTT
- Управление реле кнопками на дашборде (в ручном режиме)

### 3. Просмотр логов
- Откройте LogsScreen — события приходят по MQTT автоматически
- Для полного интерфейса нажмите «Открыть веб-интерфейс»

### 4. Уведомления
- Оповещения о критических состояниях приходят через Expo Push
- Токен регистрируется на backend (см. [`mobile/FCM_SETUP_RU.md`](FCM_SETUP_RU.md))

---

## 🚀 Развертывание

### Для тестирования (Expo Go)
```bash
cd mobile
npm install
npm start
# Отсканируйте QR-код в Expo Go
```

### Для production APK
```bash
npm install -g eas-cli
eas login
eas build -p android
```

Windows-скрипт: `mobile\build-apk.bat`. Подробнее — [`mobile/BUILD.md`](BUILD.md).

### Docker-развёртывание backend
```bash
docker-compose up -d
```
Backend запустится на `http://localhost:3000`.

---

## 🔐 Безопасность

- PIN-код защищает доступ к приложению
- Секреты хранятся в защищённом хранилище (`expo-secure-store`)
- HTTPS/WSS рекомендуется для production
- Backend ограничивает CORS allowlist-ом (`ALLOWED_ORIGINS`)

---

## 🆘 Troubleshooting

### «Cannot connect to device»
1. Проверьте адрес сервера в `api.ts`
2. Убедитесь, что сервер и MQTT-брокер запущены
3. Проверьте правила firewall

### «MQTT disconnected»
1. Проверьте параметры брокера (адрес, порт, учётные данные)
2. Убедитесь, что устройство публикует телеметрию
3. Проверьте proxy/firewall для WebSocket

### «Push notifications not working»
1. Проверьте разрешение уведомлений в ОС
2. Убедитесь, что push-токен зарегистрирован на backend
3. Проверьте настройку Firebase — [`mobile/FCM_SETUP_RU.md`](FCM_SETUP_RU.md)

---

## 📚 Дополнительно

- Исходный код приложения: [`mobile/`](.)
- Точка входа: [`mobile/README.md`](README.md)
- Сборка APK: [`mobile/BUILD.md`](BUILD.md)
- Push (FCM): [`mobile/FCM_SETUP_RU.md`](FCM_SETUP_RU.md)
- Архитектура системы: [`docs/ARCHITECTURE.md`](../docs/ARCHITECTURE.md)
