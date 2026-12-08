# Production Hardening Tracker

Статус: рабочий трекер исполнения
Дата старта: 2026-03-19

Правила статусов:
- `To Do` - не начато
- `In Progress` - в работе
- `Blocked` - есть внешний блокер
- `Done` - выполнено и проверено

Шаблон owner:
- `Backend` - backend/API
- `Firmware` - ESP32/прошивка
- `DevOps` - CI/CD, секреты, деплой
- `QA` - тесты, smoke/regression
- `Docs` - документация

## P0 - Блокеры релиза

### P0.1 Секреты и креды: удалить из кода/доков, оставить только env
- [x] **Task ID**: P0.1
- **Owner**: DevOps + Backend + Docs
- **Estimate**: 1.0d
- **Status**: Done
- **Files**: `backend/src/server.js`, `docker-compose.yml`, `backend/.env.example`, `README.md`, `README_RU.md`
- **DoD**:
  - Нет рабочих паролей/токенов в git-tracked файлах.
  - Все секреты читаются только из переменных окружения.
  - Документация содержит только placeholders (`<CHANGE_ME>`).
  - Пройден ручной grep по паттернам `password|token|secret|mqtt://.*:.*@`.

### P0.2 MQTT TLS: запретить небезопасный insecure по умолчанию
- [x] **Task ID**: P0.2
- **Owner**: Firmware
- **Estimate**: 1.0d
- **Status**: Done
- **Files**: `src/vqtt.cpp`, `include/config.h` (при необходимости), `README.md`, `README_RU.md`
- **DoD**:
  - Убрано безусловное `setInsecure()` из production-path.
  - Включена проверка сертификата (CA/pinning).
  - Insecure-режим возможен только отдельным явным dev-флагом.
  - Подключение к TLS брокеру подтверждено smoke-тестом.

### P0.3 Remote API auth: принимать admin token только из заголовка
- [x] **Task ID**: P0.3
- **Owner**: Backend
- **Estimate**: 0.5d
- **Status**: Done
- **Files**: `backend/src/server.js`, `backend/README.md`
- **DoD**:
  - Удалено чтение токена из query/body.
  - Допускается только заголовок `x-admin-token`.
  - Ошибки 401/403 покрыты smoke-сценарием.
  - Документация endpoint-ов обновлена.

### P0.4 CORS hardening: убрать wildcard в production
- [x] **Task ID**: P0.4
- **Owner**: Backend
- **Estimate**: 0.5d
- **Status**: Done
- **Files**: `backend/src/server.js`, `backend/.env.example`, `docker-compose.yml`
- **DoD**:
  - `cors()` настроен через allowlist origin-ов из env (`ALLOWED_ORIGINS`).
  - В production-конфиге нет `*`.
  - Проверены запросы с разрешенного/запрещенного origin.

### P0.5 Release security gate: обязательный чек перед production
- [x] **Task ID**: P0.5
- **Owner**: DevOps + QA + Docs
- **Estimate**: 0.5d
- **Status**: Done
- **Files**: `docs/PRODUCTION_RELEASE_CHECKLIST.md`, `docs/archive/PRODUCTION_HARDENING_TRACKER.md`, `docs/archive/SMOKE_RESULTS_2026-10-15.md`
- **DoD**:
  - Добавлен и используется pre-release checklist (`docs/PRODUCTION_RELEASE_CHECKLIST.md`).
  - Перед релизом фиксируются результаты: build, smoke, secret-scan (2026-10-15).

## P1 - Высокий приоритет

### P1.1 CI pipeline: build + smoke + security scan
- [x] **Task ID**: P1.1
- **Owner**: DevOps
- **Estimate**: 1.5d
- **Status**: Done
- **Files**: `.github/workflows/ci.yml`, `backend/package.json`, `platformio.ini`
- **DoD**:
  - На PR/merge автоматически запускаются проверки (push/PR в `main`/`master`).
  - Firmware build (`esp32dev` + `esp32dev-prod`) и backend smoke проходят в CI.
  - Typecheck мобильного приложения в CI.

### P1.2 Backend readiness: health зависит от DB/MQTT
- [x] **Task ID**: P1.2
- **Owner**: Backend
- **Estimate**: 1.0d
- **Status**: Done
- **Files**: `backend/src/server.js`, `backend/src/db.js`, `backend/README.md`
- **DoD**:
  - Разделены `liveness` и `readiness` endpoint-ы.
  - `readiness` учитывает доступность DB и MQTT.
  - Docker/оркестратор может проверять готовность корректно.

### P1.3 Remote command protections: rate-limit + audit
- [x] **Task ID**: P1.3
- **Owner**: Backend
- **Estimate**: 1.0d
- **Status**: Done
- **Files**: `backend/src/server.js`, `backend/README.md`
- **DoD**:
  - Введен rate-limit (`commandLimiter`: 30/мин, auth: 5/15мин, api limiter).
  - Логируется в `audit_log`: время, источник, target, result (`remote_api`/`jwt_api`/`auth`).
  - 429/401 сценарии подтверждены; smoke pass 2026-10-15 (5/5).

### P1.4 FSM/sensors regression smoke pack
- [ ] **Task ID**: P1.4
- **Owner**: Firmware + QA
- **Estimate**: 1.5d
- **Status**: To Do
- **Files**: `src/state_machine.cpp`, `src/sensors.cpp`, `src/main.cpp`, `docs/*`
- **DoD**:
  - Есть фиксированный набор smoke/regression сценариев.
  - Проверены кейсы: `ping_cm()==0`, stuck flags, переходы BACKWASH->FILTRATION.
  - Результаты теста задокументированы.

## P2 - Улучшения надежности и эксплуатации

### P2.1 Env profiles: dev/stage/prod
- [ ] **Task ID**: P2.1
- **Owner**: DevOps
- **Estimate**: 1.0d
- **Status**: To Do
- **Files**: `docker-compose.yml`, `backend/.env.example`, `platformio.ini`
- **DoD**:
  - Явные профили конфигураций без смешивания production и dev.
  - Production-профиль не содержит дефолтных паролей.

### P2.2 Firmware config cleanup: убрать локальные привязки
- [ ] **Task ID**: P2.2
- **Owner**: Firmware
- **Estimate**: 0.5d
- **Status**: To Do
- **Files**: `platformio.ini`
- **DoD**:
  - `upload_port` и локальные dev-параметры вынесены из production-конфига.
  - Документирован стандарт сборки для CI и релиза.

### P2.3 Logging policy: исключить утечку чувствительных данных
- [ ] **Task ID**: P2.3
- **Owner**: Backend + Firmware
- **Estimate**: 1.0d
- **Status**: To Do
- **Files**: `backend/src/server.js`, `src/vqtt.cpp`, `src/web_server.cpp`
- **DoD**:
  - В логах нет токенов/паролей/секретов.
  - Уровни логов разделены `dev` и `prod`.

### P2.4 Security docs baseline
- [ ] **Task ID**: P2.4
- **Owner**: Docs
- **Estimate**: 0.5d
- **Status**: To Do
- **Files**: `README.md`, `README_RU.md`, `backend/README.md`
- **DoD**:
  - Добавлен раздел Security Baseline.
  - Описаны правила ротации секретов, TLS и admin-token.

## Sprint-план (рекомендуемый)
- [ ] **Sprint 1**: P0.1-P0.5
- [ ] **Sprint 2**: P1.1-P1.4
- [ ] **Sprint 3**: P2.1-P2.4

## Журнал выполнения
- 2026-03-19: Трекер создан.
- 2026-04-20: Добавлен pre-release checklist (`docs/PRODUCTION_RELEASE_CHECKLIST.md`), удалены из индекса git runtime-артефакты Mosquitto (`mosquitto.log`, `mosquitto.db`), обновлен `.gitignore`, убрана жесткая локальная привязка `upload_port` в `platformio.ini`.
- 2026-04-20: Сформирован финальный отчёт готовности к релизу `docs/PRODUCTION_READINESS_REPORT_2026-04-20.md` с Go/No-Go условиями.
- 2026-09-08: **P0.1 Done** — утёкший Telegram-токен убран из `.env.cloud.example` (заменён на `<CHANGE_ME>`); admin-token больше не использует известный дефолт `admin` — генерируется случайно при первом включении (`src/preferences.cpp`).
- 2026-09-08: **P0.2 Done** — убран автоматический insecure TLS-fallback в `src/vqtt.cpp`; `mqtt_insec` игнорируется в production-сборке (`PROD_BUILD`), добавлен профиль `esp32dev-prod` в `platformio.ini`.
- 2026-09-08: **P1.2 Done** — разделены `/api/health` (liveness) и `/api/ready` (readiness: DB + MQTT); `/api/auth/register` закрыт флагом `ALLOW_REGISTRATION` (по умолчанию выключен); пустой `MQTT_BROKER` обрабатывается заглушкой без падения; `usesCleartextTraffic=false` и HTTPS-URL в мобильном приложении.
- 2026-10-15: **P0.3 Done** — admin-token принимается только из заголовка `x-admin-token`; чтение из query/body убрано (`backend/src/server.js`).
- 2026-10-15: **P0.4 Done** — CORS ограничен allowlist-ом `ALLOWED_ORIGINS` из env (wildcard не используется).
- 2026-10-15: **P0.5 Done** — закрыт release security gate; smoke-проверки зафиксированы в `docs/archive/SMOKE_RESULTS_2026-10-15.md` (5/5 pass).
- 2026-10-15: **P1.1 Done** — CI pipeline в `.github/workflows/ci.yml`: сборка firmware (`esp32dev`+`esp32dev-prod`), backend smoke, typecheck mobile.
- 2026-10-15: **P1.3 Done** — rate-limit на auth (5/15мин) и команды (30/мин); аудит в `audit_log` (`remote_api`/`jwt_api`/`auth`).
- 2026-10-15: Создан и запушен тег релиза `v1.3.5`; открыты чек-лист `docs/PRODUCTION_RELEASE_CHECKLIST.md`.
