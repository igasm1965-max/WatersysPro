# Как подключить приложение к облачному серверу — простая инструкция

Эта инструкция написана максимально простым языком. Выполняйте шаги по порядку.

---

## Что у нас есть (картинка в голове)

```
┌──────────────┐         интернет          ┌──────────────────────┐
│  ESP32       │ ──── MQTT (wqtt.ru) ────▶ │  Сервер на VPS       │
│  (щит в дому)│                            │  (Docker)            │
└──────────────┘                            │  ┌────────────────┐  │
                                            │  │ Backend  :3000 │  │
┌──────────────┐         интернет          │  │ Postgres       │  │
│ Телефон      │ ◀── HTTP + MQTT ─────────▶ │  │ Mosquitto      │  │
│ (приложение) │                            │  └────────────────┘  │
└──────────────┘                            └──────────────────────┘
```

- **VPS** — это обычный компьютер в дата-центре, который работает 24/7. Арендуется за ~200–500 ₽/мес.
- На нём запускается наш сервер через **Docker** (файл `docker-compose.cloud.yml`).
- Телефон и ESP32 общаются с сервером по его **публичному IP-адресу**.

---

## Шаг 1. Арендовать VPS

1. Зарегистрируйтесь у любого провайдера: **Timeweb Cloud**, **Selectel**, **DigitalOcean**, **Beget VPS**.
2. Создайте сервер с параметрами:
   - ОС: **Ubuntu 22.04** (или 24.04)
   - Минимум: **1 CPU, 1–2 ГБ RAM, 20 ГБ диска**
3. После создания провайдер покажет вам:
   - **IP-адрес сервера** — например `185.104.113.20` ← запишите, это и есть адрес для приложения!
   - **Пароль root** (или вы сами зададите SSH-ключ)

> 📌 IP приходит на почту и виден в панели управления. Запишите его — далее он везде обозначен как `<IP-VPS>`.

---

## Шаг 2. Подключиться к серверу

С компьютера (Windows: PowerShell или терминал VS Code):

```bash
ssh root@<IP-VPS>
```

Пример:

```bash
ssh root@185.104.113.20
```

Введите пароль. Если видите приглашение вида `root@имя-сервера:~#` — вы внутри.

---

## Шаг 3. Установить Docker (одна команда)

```bash
curl -fsSL https://get.docker.com | sh
```

Проверка (должна показать версию):

```bash
docker --version
```

---

## Шаг 4. Загрузить проект на сервер

```bash
apt install -y git
cd /opt
git clone <URL-вашего-репозитория> watersys
cd watersys
```

Если репозиторий приватный — GitHub попросит логин и **Personal Access Token** (создаётся в GitHub → Settings → Developer settings → Personal access tokens).

Если проект уже был на сервере, просто обновите:

```bash
cd /opt/watersys
git pull origin main
```

---

## Шаг 5. Создать файл настроек

```bash
cp .env.cloud.example .env.cloud
nano .env.cloud
```

**Обязательно измените три строчки** (нажимая стрелки и печатая прямо в nano):

| Переменная | Что это | Чем заполнить |
|-----------|---------|---------------|
| `REMOTE_ADMIN_TOKEN` | Пароль-токен для управления устройством | Выполните в терминале `openssl rand -hex 32` и вставьте результат |
| `JWT_SECRET` | Секретный ключ сервера | Тоже `openssl rand -hex 32` (другой результат) |
| `POSTGRES_PASSWORD` | Пароль базы данных | Любой длинный пароль, минимум 16 символов |

Сохранение в nano: **Ctrl+O**, Enter, затем **Ctrl+X** для выхода.

> 📌 Запишите `REMOTE_ADMIN_TOKEN` — он понадобится в приложении (поле «Admin token устройства ESP32»).

---

## Шаг 6. Запустить сервер

```bash
docker compose -f docker-compose.cloud.yml up -d --build
```

Первая сборка займёт 2–5 минут. Проверка:

```bash
docker compose -f docker-compose.cloud.yml ps
```

Все контейнеры должны быть в статусе **Up** (running).

---

## Шаг 7. Открыть порт 3000

```bash
ufw allow 3000
ufw allow 22
ufw enable
```

> Если у провайдера есть свой firewall в панели управления — откройте порт **3000** и там тоже.

---

## Шаг 8. Проверить, что всё работает

**На сервере:**

```bash
curl http://localhost:3000/api/health
```

Ожидаемый ответ:

```json
{"ok":true,"dbReady":true,"docsReady":true}
```

**С вашего компьютера** (не на сервере!):

```bash
curl http://<IP-VPS>:3000/api/health
```

Если ответ пришёл — сервер доступен из интернета. 🎉

---

## Шаг 9. Ввести адрес в мобильном приложении

1. Откройте приложение WatersysPro на телефоне.
2. Зайдите в **Настройки (Settings)**.
3. В поле **«Адрес сервера»** введите:

   ```
   http://<IP-VPS>:3000
   ```

   Пример: `http://185.104.113.20:3000`

   ⚠️ Без `/api` на конце — приложение само добавит. Без слэша на конце.
   ⚠️ Это **публичный IP VPS**, а НЕ адрес вида `192.168.x.x` (тот был для локального компьютера).

4. В поле **«Admin token устройства (ESP32)»** введите тот же `REMOTE_ADMIN_TOKEN` из шага 5.
5. Нажмите **Сохранить**.

Проверка в приложении: экран **Логи → MQTT → Загрузить логи**.

---

## Шаг 10. Настроить ESP32 (устройство)

В веб-интерфейсе устройства (открывается по IP щита в локальной сети) укажите:

- **MQTT-брокер:** `m1.wqtt.ru:19160` (логин/пароль из личного кабинета wqtt.ru)
- **Адрес сервера:** `http://<IP-VPS>:3000`
- **Токен:** тот же `REMOTE_ADMIN_TOKEN`

---

## Сводная таблица адресов

| Что | Где используется | Значение |
|-----|------------------|----------|
| Адрес сервера (приложение) | Настройки приложения → «Адрес сервера» | `http://<IP-VPS>:3000` |
| Проверка здоровья | Браузер | `http://<IP-VPS>:3000/api/health` |
| Логи устройства | Браузер / curl | `http://<IP-VPS>:3000/api/device-logs-db/watersystem` |
| MQTT-брокер (приложение) | Настройки приложения → MQTT | `m1.wqtt.ru`, WSS-порт `19163` |
| MQTT-брокер (backend) | `.env.cloud` → `MQTT_BROKER` | `mqtt://m1.wqtt.ru:19160` |
| Admin token | Приложение + `.env.cloud` | значение `REMOTE_ADMIN_TOKEN` |
| Локальный компьютер (для сравнения) | Пока ПК включён | `http://192.168.3.73:3000` |

---

## Если что-то не работает

**Приложение пишет «Network Error»:**
1. Откройте на телефоне браузер: `http://<IP-VPS>:3000/api/health`. Есть ответ? Значит проблема в приложении (проверьте адрес). Нет ответа? Значит проблема в сервере.
2. Проверьте firewall: `ufw status` — должно быть `3000/tcp ALLOW`.

**Сервер не запускается:**
```bash
docker compose -f docker-compose.cloud.yml logs backend   # посмотреть ошибки
docker compose -f docker-compose.cloud.yml down
docker compose -f docker-compose.cloud.yml up -d --build  # пересобрать заново
```

**Логи не загружаются (404):** устройство ещё не отправило логи — подождите 1–2 минуты после включения щита, проверьте, что ESP32 подключён к MQTT.

**Обновить сервер после изменения кода:**
```bash
cd /opt/watersys
git pull origin main
docker compose -f docker-compose.cloud.yml up -d --build
```

**Перезапуск сервера:**
```bash
docker compose -f docker-compose.cloud.yml restart backend
```

**Резервная копия базы:**
```bash
docker exec watersys-postgres-1 pg_dump -U postgres watersys > backup_$(date +%Y%m%d).sql
```

---

## Уведомления на телефон через «умный дом»

Система публикует всё состояние в MQTT, поэтому любой умный дом, умеющий работать с MQTT (Home Assistant, MajorDoMo, ioBroker и т.п.), может подписаться на те же топики и слать push-уведомления на телефон.

**Топики, которые публикует устройство (брокер `m1.wqtt.ru`):**

| Топик | Что внутри |
|-------|-----------|
| `watersystem/telemetry` | Телеметрия в JSON (уровни, датчики, реле) — [vqtt.cpp:688](../src/vqtt.cpp:688) |
| `watersystem/state` | Состояние системы в JSON — [vqtt.cpp:788](../src/vqtt.cpp:788) |
| `watersystem/logs/event` | События аварий в реальном времени — [vqtt.cpp:769](../src/vqtt.cpp:769) |
| `watersystem/status` | Статус онлайн/офлайн |

### Вариант 1: Home Assistant (рекомендуется)

1. Установите Home Assistant (на оставшемся от Synology/старом ПК/на том же VPS в Docker).
2. Настройте MQTT-интеграцию на брокер `m1.wqtt.ru` (логин/пароль из личного кабинета).
3. Установите на телефон приложение **Home Assistant Companion** — оно даёт push-уведомления.
4. В `configuration.yaml` добавьте датчики:

```yaml
mqtt:
  sensor:
    - name: "Уровень воды"
      state_topic: "watersystem/telemetry"
      value_template: "{{ value_json.level }}"
    binary_sensor:
      - name: "Авария"
        state_topic: "watersystem/logs/event"
        payload_on: "ALARM"
        off_delay: 60
```

5. Автоматизация уведомления:

```yaml
automation:
  - alias: "Авария водоснабжения"
    trigger:
      - platform: state
        entity_id: binary_sensor.avariga
        to: "on"
    action:
      - service: notify.mobile_app_telefon
        data:
          title: "⚠️ WatersysPro: авария"
          message: "{{ trigger.to_state.attributes }}"
```

### Вариант 2: Яндекс Алиса / Sber

Прямого MQTT у Алисы и Сбера нет — они подключаются через посредника:
- **Home Assistant + Yandex Smart Home** (интеграция `yandex_smart_home`) — Алиса увидит датчики как устройства, push-уведомления идут через приложение Алисы или HA.
- Без HA — только платные облачные мосты, не рекомендуется.

### Вариант 3: без умного дома (уже работает)

Backend уже умеет слать уведомления сам (см. [notificationService.js](../backend/src/notificationService.js)):
- **Telegram** — основной канал, настраивается через `TG_BOT_TOKEN` и `TG_CHAT_ID` в `.env.cloud`;
- **SMS** (SMS Aero / Twilio) — резервный;
- **MAX** через MQTT-мост dash.wqtt.ru (`WQTT_TOKEN`).

---

## Как бесплатно получить HTTPS (по желанию)

HTTP (`http://`) работает сразу. Для HTTPS нужен домен:
1. Купите/зарегистрируйте домен, направьте его A-запись на `<IP-VPS>`.
2. Установите nginx + certbot (инструкция: [backend/nginx.conf.example](../backend/nginx.conf.example)).
3. Тогда в приложении адрес будет `https://ваш-домен.com`.

До HTTPS можно спокойно пользоваться HTTP — трафик не настолько чувствительный, а токен приложение хранит в защищённом хранилище телефона.
