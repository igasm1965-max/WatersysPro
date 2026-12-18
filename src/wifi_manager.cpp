#include "wifi_manager.h"
#include "prefs.h"
#include "event_logging.h"
#include "config.h"
#include "timers.h"

extern Preferences preferences;

// ============================================================================
// Константы
// ============================================================================

static const unsigned long MAX_WIFI_BACKOFF_MS = 60000;    ///< Максимальный backoff попыток STA
static const unsigned long WIFI_ATTEMPT_TIMEOUT_MS = 15000;///< Таймаут одной попытки STA
static const int WIFI_MAX_ATTEMPTS = 3;                    ///< Попыток STA до перехода в AP-only
// В AP+STA одно радио делит время между AP и STA. Если роутер недоступен,
// сканирование/ассоциация STA периодически прерывают beacon'ы AP, и клиенты
// отваливаются. Поэтому после неудачных попыток радио переводится в AP-only,
// а STA повторяется редко и контролируемо.
static const unsigned long STA_RETRY_AFTER_SUSPEND_MS = 300000; ///< Повторная попытка STA из AP-only (5 мин)

static const unsigned long AP_CHECK_INTERVAL_MS = 30000;        ///< Период проверки живости AP
static const unsigned long AP_RESTART_MIN_INTERVAL_MS = 300000; ///< Не чаще 1 рестарта AP в 5 минут при "залипшем" интерфейсе
static const unsigned long AP_POLICY_CHECK_INTERVAL_MS = 3000;  ///< Период страховочной проверки политики AP (основное гашение — по событию STA)
static const unsigned long AP_POLICY_FLAP_GUARD_MS = 5000;      ///< Окно подавления восстановления AP после гашения по политике (защита от дребезга)

// Convenience wrapper that only calls getString when the key
// actually exists; this prevents the Preferences library from
// emitting "NOT_FOUND" errors during normal first-boot operation.
static String safeGet(const char *key, const String &def = "") {
    if (preferences.isKey(key)) {
        return preferences.getString(key, def);
    }
    return def;
}

// ============================================================================
// Состояние модуля
// ============================================================================

static WifiState wifiState = WIFI_IDLE;
static String cachedSsid = "";
static String cachedPass = "";
static unsigned long attemptStartMs = 0;
static unsigned long lastAttemptEndMs = 0;
static int attemptCount = 0;
static bool attemptInProgress = false;
static unsigned long currentBackoffMs = 2000;

// --- состояние точки доступа -------------------------------------------------
// apRunning — единственный достоверный признак того, что softAP запущена.
// Флаг нужен потому, что WiFi.getMode() может показывать WIFI_AP_STA,
// хотя сам AP-интерфейс уже "упал" (например, после смены режима).
static bool apRunning = false;
// fallbackApActive — AP уже поднята как fallback после исчерпания попыток STA.
// Без этого флага startAP() вызывалась на каждой итерации главного цикла
// (каждые ~20 мс), из-за чего DHCP не успевал выдать адрес клиенту.
static bool fallbackApActive = false;
// staSuspended — STA-попытки приостановлены, радио работает только в режиме AP.
// Это единственный способ гарантировать стабильные beacon'ы точки доступа,
// когда сохранённый роутер недоступен.
static bool staSuspended = false;
// apDisabledByPolicy — AP была намеренно погашена политикой экономии
// (STA подключён, ap_always_on=0). checkAPHealth() НЕ должен поднимать её в этом
// состоянии, иначе возникает бесконечный цикл старт/стоп AP (см. optimizeWiFiMode).
static bool apDisabledByPolicy = false;
static unsigned long staSuspendedSince = 0;
static unsigned long lastDisconnectLogMs = 0;
static unsigned long lastAPCheckTime = 0;
static unsigned long lastAPRestartMs = 0;
// Момент последнего гашения AP по политике — для защиты от «эха» переключения
// режима радио (AP+STA → STA), которое не должно поднимать AP заново.
static unsigned long lastApPolicyStopMs = 0;
static unsigned int apRestartCount = 0;
static const char *lastApRestartReason = "none";
// Запрос на восстановление AP из обработчика событий Wi-Fi
// (нельзя вызывать softAP() напрямую из колбэка WiFi-задачи).
static volatile bool apRecoveryRequested = false;

static bool needsNTPSync = false;

static String makeApName() {
  uint64_t mac = ESP.getEfuseMac();
  char apName[24];
  sprintf(apName, "WSystem-%02X%02X", (uint8_t)(mac>>16), (uint8_t)(mac>>8));
  return String(apName);
}

/// AP действительно работает: флаг выставлен и интерфейс имеет IP.
static bool isApActive() {
  return apRunning && ((uint32_t)WiFi.softAPIP() != 0);
}

// ============================================================================
// Точка доступа
// ============================================================================

/**
 * @brief Поднимает softAP, если она ещё не запущена.
 *
 * Идемпотентна: повторный вызов при работающей AP ничего не делает и не рвёт
 * DHCP-сессии подключённых клиентов.
 *
 * Порядок вызовов важен для Arduino-ESP32 3.x: AP-интерфейс создаётся только
 * при переключении режима, поэтому softAPConfig() до WiFi.mode() возвращает
 * false и настройки IP/шлюза/DHCP молча не применяются.
 *
 * @param reason Причина запуска (для журнала и диагностики)
 * @return true если AP работает
 */
static bool startAP(const char *reason) {
  if (isApActive()) {
    // AP уже работает — не перезапускаем, чтобы не сбрасывать DHCP и клиентов.
    return true;
  }

  lastApRestartReason = (reason && reason[0]) ? reason : "unspecified";
  String apName = makeApName();

  IPAddress localIp(192, 168, 4, 1);
  IPAddress gateway(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);
  IPAddress dhcpLeaseStart(192, 168, 4, 2);

  // 1) Режим — ДО конфигурации интерфейса.
  //    В AP-only режиме STA выключена, чтобы сканирования не прерывали AP.
  WiFi.mode(staSuspended ? WIFI_AP : WIFI_AP_STA);
  delay(10);

  // 2) Настройки AP (результат проверяем: при ошибке AP стартует на дефолтных).
  if (!WiFi.softAPConfig(localIp, gateway, subnet, dhcpLeaseStart)) {
    Serial.println("[WiFi] softAPConfig failed (AP will use defaults)");
  }

  // 3) Запуск AP.
  bool ok = WiFi.softAP(apName.c_str());
  if (!ok) {
    // Одна повторная попытка после полного сброса режима — иногда помогает
    // при "залипшем" драйвере после серии смен режима.
    Serial.println("[WiFi] softAP failed, retrying after mode reset...");
    WiFi.mode(WIFI_OFF);
    delay(100);
    WiFi.mode(staSuspended ? WIFI_AP : WIFI_AP_STA);
    delay(10);
    WiFi.softAPConfig(localIp, gateway, subnet, dhcpLeaseStart);
    ok = WiFi.softAP(apName.c_str());
  }

  if (!ok) {
    Serial.printf("[WiFi] softAP failed (reason: %s)\n", lastApRestartReason);
    apRunning = false;
    if (!attemptInProgress) {
      wifiState = WIFI_FAILED;
    }
    return false;
  }

  apRunning = true;
  apDisabledByPolicy = false;  // AP запущена явно — политика её не гасила
  lastAPRestartMs = millis();
  lastAPCheckTime = lastAPRestartMs;
  apRestartCount++;

  Serial.printf("[WiFi] AP started: %s, IP: %s, reason: %s\n",
                apName.c_str(),
                WiFi.softAPIP().toString().c_str(),
                lastApRestartReason);
  // Не спамим журнал при частых рестартах AP (например, в цикле переподключения):
  // событие пишем не чаще раза в 60 с, иначе частые старты AP забивают историю.
  static unsigned long lastApStartedLogMs = 0;
  unsigned long apNowMs = millis();
  if (lastApStartedLogMs == 0 || apNowMs - lastApStartedLogMs >= 60000UL) {
    lastApStartedLogMs = apNowMs;
    saveEventLog(LOG_INFO, EVENT_WIFI_AP_STARTED, 0);
  }

  // AP-only режим сохраняет прежнюю семантику WIFI_IDLE для веб-интерфейса.
  // Во время попыток STA состояние не перетираем.
  if (!attemptInProgress && WiFi.status() != WL_CONNECTED) {
    wifiState = WIFI_IDLE;
  }
  return true;
}

/**
 * @brief Переводит радио в режим «только AP» для стабильной точки доступа.
 *
 * В AP+STA одно радио делит время между обслуживанием AP и сканированием/
 * ассоциацией STA. Если сохранённый роутер недоступен, драйвер сканирует
 * непрерывно, beacon'ы AP пропадают и клиенты отваливаются. В AP-only режиме
 * точка доступа работает стабильно; STA повторяется раз в
 * STA_RETRY_AFTER_SUSPEND_MS или сразу после ввода новых credentials.
 *
 * @param reason Причина перехода (для журнала и диагностики)
 */
static void enterApOnlyMode(const char *reason) {
  staSuspended = true;
  staSuspendedSince = millis();
  attemptInProgress = false;
  fallbackApActive = true;

  if (WiFi.getMode() != WIFI_AP) {
    Serial.println("[WiFi] Switching to AP-only mode (STA suspended)");
    WiFi.mode(WIFI_AP);
    delay(10);
    apRunning = false;
  }

  startAP(reason);
}

/**
 * @brief Проверяет живость AP и восстанавливает её при необходимости.
 *
 * Раньше "активность" определялась только по биту WiFi.getMode(), поэтому
 * упавший AP-интерфейс не обнаруживался и не лечился. Теперь проверяется
 * реальное состояние (флаг + softAPIP()), а клиенты AP не сбрасываются.
 */
static void checkAPHealth() {
  unsigned long now = millis();
  if (now - lastAPCheckTime < AP_CHECK_INTERVAL_MS) {
    return;
  }
  lastAPCheckTime = now;

  if (isApActive()) {
    Serial.printf("[WiFi] AP health: ok, clients=%d, ip=%s, restarts=%u\n",
                  WiFi.softAPgetStationNum(),
                  WiFi.softAPIP().toString().c_str(),
                  apRestartCount);
    return;
  }

  // Не трогаем AP, если к ней подключены клиенты — иначе разорвём их сессию.
  if (WiFi.softAPgetStationNum() > 0) {
    Serial.println("[WiFi] AP health: clients present, skip restart");
    return;
  }

  // AP выключена НАМЕРЕННО политикой экономии (STA подключён, ap_always_on=0).
  // Не поднимаем её: иначе checkAPHealth и optimizeWiFiMode образуют бесконечный
  // цикл «Wi-Fi AP started → Settings changed» каждые ~30 с. При потере STA условие
  // WiFi.status()!=WL_CONNECTED перестаёт выполняться, и AP поднимается штатно.
  if (apDisabledByPolicy && WiFi.status() == WL_CONNECTED) {
    return;
  }

  if (!apRunning) {
    // AP вообще не запущена — поднимаем сразу (интервал проверки уже выдержан).
    Serial.println("[WiFi] AP is down - restarting");
    startAP("health-check-down");
    return;
  }

  // Флаг говорит, что AP должна быть, но интерфейс мёртв — троттлинг рестартов.
  if (lastAPRestartMs != 0 && (now - lastAPRestartMs) < AP_RESTART_MIN_INTERVAL_MS) {
    Serial.println("[WiFi] AP interface down, restart throttled");
    return;
  }
  Serial.println("[WiFi] AP interface down - restarting");
  startAP("health-check-interface-down");
}

// ============================================================================
// Подключение к внешней сети (STA)
// ============================================================================

static void startConnectAttempt() {
  if (cachedSsid.length() == 0) {
    startAP("no-credentials");
    return;
  }

  // Попытка STA возможна только в режиме AP+STA.
  staSuspended = false;

  Serial.printf("[WiFi] Starting connect attempt %d to '%s'...\n",
                attemptCount + 1, cachedSsid.c_str());

  // AP должна быть доступна всё время попыток STA (сервисный доступ 192.168.4.1).
  if (!isApActive()) {
    startAP("before-sta-connect");
  }

  // Режим меняем ТОЛЬКО если он ещё не AP_STA: смена режима перезапускает
  // радио, сносит AP и сбрасывает DHCP-сервер подключённых клиентов.
  if (WiFi.getMode() != WIFI_AP_STA) {
    WiFi.mode(WIFI_AP_STA);
    delay(10);
    // После смены режима AP-интерфейс пересоздаётся — поднимаем AP заново.
    apRunning = false;
    if (!startAP("mode-switch")) {
      Serial.println("[WiFi] Cannot start AP before STA connect");
    }
  }

  // Не вызываем WiFi.disconnect(true): полное отключение STA переводит радио
  // в другой режим и рвёт AP. WiFi.begin() сам перезапускает STA-подключение.
  WiFi.begin(cachedSsid.c_str(), cachedPass.c_str());
  // Disable WiFi power-save (WIFI_PS_NONE). With WIFI_PS_MIN_MODEM (default) the
  // radio sleeps periodically and drops packets — this aborts TLS handshakes to
  // the MQTT broker (broker-side "unexpected eof while reading") and causes
  // mid-session disconnects. Keep the link awake for stable MQTT over TCP/TLS.
  WiFi.setSleep(false);
  attemptStartMs = millis();
  attemptInProgress = true;
  wifiState = WIFI_CONNECTING;
}

static void scheduleNextAttempt() {
  lastAttemptEndMs = millis();
  attemptInProgress = false;
  attemptCount++;
  if (currentBackoffMs < MAX_WIFI_BACKOFF_MS) {
    currentBackoffMs = currentBackoffMs * 2;
    if (currentBackoffMs > MAX_WIFI_BACKOFF_MS) currentBackoffMs = MAX_WIFI_BACKOFF_MS;
  }
  Serial.printf("[WiFi] Next WiFi backoff: %lu ms\n", currentBackoffMs);
}

// convert a wifi disconnect reason code to a brief message.  
// These strings are borrowed from the esp-idf documentation; the
// codes >200 vary by SDK version. 201 is commonly seen when the
// AP rejects association (wrong password, unsupported channel, etc.).
static const char *reasonToString(uint8_t r) {
  switch (r) {
    case 1: return "UNSPECIFIED";
    case 2: return "AUTH_EXPIRE";
    case 3: return "AUTH_LEAVE";
    case 4: return "ASSOC_EXPIRE";
    case 5: return "ASSOC_TOOMANY";
    case 6: return "NOT_AUTHED";
    case 7: return "NOT_ASSOCED";
    case 8: return "ASSOC_LEAVE";
    case 9: return "ASSOC_NOT_AUTHED";
    case 10: return "DISASSOC_PWRCAP_BAD";
    case 11: return "DISASSOC_SUPCHAN_BAD";
    case 12: return "";
    case 13: return "IE_INVALID";
    case 14: return "MIC_FAILURE";
    case 15: return "4WAY_HANDSHAKE_TIMEOUT";
    case 16: return "GROUP_KEY_HANDSHAKE_TIMEOUT";
    case 17: return "IE_IN_4WAY_DIFFERS";
    case 18: return "GROUP_CIPHER_INVALID";
    case 19: return "PAIRWISE_CIPHER_INVALID";
    case 20: return "AKMP_INVALID";
    case 21: return "UNSUPP_RSN_IE_VERSION";
    case 22: return "INVALID_RSN_IE_CAP";
    case 23: return "CIPHER_SUITE_REJECTED";
    case 24: return "BEACON_TIMEOUT";
    case 25: return "NO_AP_FOUND";
    case 26: return "AUTH_FAIL";
    case 31: return "ASSOC_FAIL";
    case 32: return "HANDSHAKE_TIMEOUT";
    case 201: return "AUTH_REJECT_OR_NO_AP (check SSID/password, band)";
    default: return "unknown";
  }
}

// Forward declaration for NTP sync function
extern void syncTimeWithNTP();

static void registerStaEventHandlers() {
  // Log connection/disconnection events and reason codes to help
  // diagnose failures (password wrong, band unsupported, etc.).
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info){
    if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
      Serial.printf("[WiFi] STA got IP: %s\n", WiFi.localIP().toString().c_str());
      
      // Установляем флаг для синхронизации NTP в главном loop (избегаем проблем TCPIP блокировки)
      Serial.println("[WiFi] Запланирована синхронизация времени по NTP...");
      needsNTPSync = true;
    }
  }, ARDUINO_EVENT_WIFI_STA_GOT_IP);

  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info){
    // info.wifi_sta_disconnected.reason is only valid for disconnect events
    uint8_t r = info.wifi_sta_disconnected.reason;
    // Драйвер может генерировать события часто; подробный лог ограничиваем,
    // чтобы не засорять Serial при длительном отсутствии роутера.
    unsigned long nowMs = millis();
    if (nowMs - lastDisconnectLogMs >= 5000) {
      lastDisconnectLogMs = nowMs;
      Serial.printf("[WiFi] STA disconnected (reason %d=%s)\n", r, reasonToString(r));
      // Дополнительная диагностика
      Serial.printf("[WiFi] RSSI before disconnect: %d\n", WiFi.RSSI());
      Serial.printf("[WiFi] AP SSID: %s\n", WiFi.SSID().c_str());
      Serial.printf("[WiFi] BSSID: %s\n", WiFi.BSSIDstr().c_str());
    }
    
    // Адаптивный backoff в зависимости от причины отключения
    if (r == 201 || r == 2 || r == 15) {
      // Аутентификация/рукопожатие - серьезная проблема, увеличиваем backoff
      unsigned long newBackoff = currentBackoffMs * 3;
      currentBackoffMs = (newBackoff < MAX_WIFI_BACKOFF_MS) ? newBackoff : MAX_WIFI_BACKOFF_MS;
      Serial.printf("[WiFi] Authentication issue, increased backoff to %lu ms\n", currentBackoffMs);
    } else if (r == 200 || r == 202) {
      // Временная проблема (beacon timeout, assoc fail) - умеренный backoff
      unsigned long newBackoff = currentBackoffMs * 2;
      currentBackoffMs = (newBackoff < MAX_WIFI_BACKOFF_MS) ? newBackoff : MAX_WIFI_BACKOFF_MS;
      Serial.printf("[WiFi] Temporary issue, increased backoff to %lu ms\n", currentBackoffMs);
    } else {
      // Другие причины - стандартный backoff
      unsigned long newBackoff = currentBackoffMs * 2;
      currentBackoffMs = (newBackoff < MAX_WIFI_BACKOFF_MS) ? newBackoff : MAX_WIFI_BACKOFF_MS;
    }
    
    // Считаем неудачную попытку. Отключение обычно приходит РАНЬШЕ таймаута,
    // поэтому без этого счётчик не растёт, attemptCount остаётся 0 и переход
    // в AP-only режим никогда не наступает.
    if (attemptInProgress && attemptCount < WIFI_MAX_ATTEMPTS) {
      attemptCount++;
      Serial.printf("[WiFi] Attempt %d failed\n", attemptCount);
    }

    // Сбрасываем флаг attemptInProgress чтобы loopWifiManager мог запланировать новую попытку
    attemptInProgress = false;
    lastAttemptEndMs = millis();
    // Просим loopWifiManager восстановить AP (нельзя вызывать softAP из колбэка).
    // Исключение: отключение сразу после гашения AP по политике — это «эхо»
    // переключения режима радио (AP+STA → STA), а не потеря роутера. Не поднимаем
    // AP в этом окне, иначе получаем цикл старт/стоп AP.
    if (apDisabledByPolicy && (millis() - lastApPolicyStopMs) < AP_POLICY_FLAP_GUARD_MS) {
      Serial.println("[WiFi] STA disconnect right after policy AP stop - recovery suppressed");
    } else {
      apRecoveryRequested = true;
    }
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
}

void initWifiManager() {
  // register one‑time event handlers for STA mode
  registerStaEventHandlers();

  // Отключаем авто-реконнект драйвера: он повторял ассоциацию каждые ~2 с,
  // непрерывно сканируя эфир и "отбирая" радио у точки доступа.
  // Переподключением управляет loopWifiManager() по своему расписанию.
  WiFi.setAutoReconnect(false);

  // Load cached credentials using the safe helper so that missing
  // keys do not result in error messages from the Preferences stack.
  cachedSsid = safeGet(PREF_KEY_WIFI_SSID, "");
  cachedPass = safeGet(PREF_KEY_WIFI_PASS, "");

  // AP поднимается сразу (сервисный доступ 192.168.4.1 и первичная настройка),
  // в том числе на время фоновых попыток подключения к внешней сети. После
  // успешного STA-подключения при ap_always_on=0 она гасится политикой
  // optimizeWiFiMode() и автоматически возвращается при потере связи с роутером.
  startAP("init");

  if (cachedSsid.length() > 0) {
    attemptCount = 0;
    currentBackoffMs = 2000;
    fallbackApActive = false;
    startConnectAttempt();
  }
}

/**
 * @brief Гасит точку доступа по политике экономии (STA подключён, ap_always_on=0).
 *
 * Единая точка гашения AP: вызывается и по событию успешного подключения STA
 * (мгновенно, без ожидания таймера), и периодической страховочной проверкой
 * optimizeWiFiMode(). Гасит AP ТОЛЬКО когда это безопасно: STA подключён, к AP не
 * подключено ни одного клиента (иначе разорвём его сессию) и включён режим
 * экономии (ap_always_on=0). При verbose=true пишет в Serial причину, по которой AP
 * оставлена включённой, — чтобы вопрос «почему AP не выключилась» был виден в логе.
 *
 * @param reason  Причина вызова (для журнала/диагностики)
 * @param verbose Логировать ли причину пропуска (для событийного вызова — да,
 *                для частой периодической проверки — нет)
 * @return true если AP была погашена этим вызовом
 */
static bool disableApByPolicy(const char *reason, bool verbose) {
  // AP уже не активна — выходим сразу, без чтения NVS (функция вызывается часто).
  if (!isApActive()) {
    return false;
  }

  // Режим «AP всегда включена» — политика экономии не применяется.
  bool apAlwaysOn = preferences.getBool(PREF_KEY_AP_ALWAYS_ON, DEFAULT_AP_ALWAYS_ON != 0);
  if (apAlwaysOn) {
    if (verbose) {
      Serial.println("[WiFi] AP policy: ap_always_on=1, AP stays up");
    }
    return false;
  }

  // Нет подключения к роутеру — AP нужна как сервисный доступ 192.168.4.1.
  if (WiFi.status() != WL_CONNECTED) {
    if (verbose) {
      Serial.printf("[WiFi] AP policy: STA not connected (status=%d), AP stays up\n",
                    (int)WiFi.status());
    }
    return false;
  }

  // К AP подключены клиенты — не рвём их сессию.
  int clients = WiFi.softAPgetStationNum();
  if (clients > 0) {
    if (verbose) {
      Serial.printf("[WiFi] AP policy: %d client(s) on AP, skip stop\n", clients);
    }
    return false;
  }

  // Режим радио не AP+STA — гасить интерфейс AP нечем.
  if (WiFi.getMode() != WIFI_AP_STA) {
    if (verbose) {
      Serial.printf("[WiFi] AP policy: mode=%d is not AP+STA, skip stop\n",
                    (int)WiFi.getMode());
    }
    return false;
  }

  // Гасим AP: переводим радио в режим «только STA».
  WiFi.mode(WIFI_STA);
  apRunning = false;
  apDisabledByPolicy = true;
  lastApPolicyStopMs = millis();
  Serial.printf("[WiFi] AP disabled by policy (%s), STA only mode\n", reason);
  saveEventLog(LOG_INFO, EVENT_WIFI_AP_STOPPED, 0);
  return true;
}

/**
 * @brief Политика использования AP.
 *
 * По умолчанию (DEFAULT_AP_ALWAYS_ON = 0) AP отключается сразу после успешного
 * подключения к роутеру, чтобы точка доступа не «светилась» и не занимала
 * радио. Сервисный AP-доступ 192.168.4.1 включается заново автоматически при
 * потере связи с роутером (см. apRecoveryRequested в loopWifiManager).
 * Режим «AP всегда включена» доступен через PREF_KEY_AP_ALWAYS_ON = 1.
 */
static void optimizeWiFiMode() {
  static unsigned long lastOptimizeCheck = 0;
  unsigned long now = millis();
  
  // Страховочная проверка политики AP. Основное гашение выполняется по событию
  // успешного подключения STA (см. loopWifiManager) — здесь лишь подчищаем случаи,
  // когда клиент был на AP в момент подключения и позже отключился.
  if (now - lastOptimizeCheck < AP_POLICY_CHECK_INTERVAL_MS) {
    return;
  }
  lastOptimizeCheck = now;

  bool apAlwaysOn = preferences.getBool(PREF_KEY_AP_ALWAYS_ON, DEFAULT_AP_ALWAYS_ON != 0);
  if (apAlwaysOn) {
    // Политика «AP всегда включена»: AP должна работать постоянно. Сбрасываем
    // флаг намеренного отключения, чтобы checkAPHealth мог её восстановить.
    apDisabledByPolicy = false;
    if (!isApActive()) {
      Serial.println("[WiFi] AP always-on policy: AP is down, restoring");
      startAP("always-on-policy");
    }
    return;
  }

  // Режим экономии: страховочное гашение AP (verbose=false, чтобы не спамить).
  disableApByPolicy("optimize", false);
}

// Мониторинг качества сигнала Wi-Fi
static void monitorWiFiSignal() {
  static unsigned long lastRSSICheck = 0;
  static bool weakSignalActive = false;
  unsigned long now = millis();
  
  // Проверяем не чаще чем раз в 30 секунд
  if (now - lastRSSICheck < 30000) {
    return;
  }
  lastRSSICheck = now;
  
  if (WiFi.status() == WL_CONNECTED) {
    int rssi = WiFi.RSSI();
    bool weak = (rssi < -75);

    // Edge-triggered: логируем только переход good->weak, а не каждый опрос,
    // чтобы не плодить одинаковые записи при постоянно слабом сигнале.
    if (weak && !weakSignalActive) {
      weakSignalActive = true;
      Serial.printf("[WiFi] Warning: Weak signal (%d dBm)\n", rssi);
      // Сохраняем событие в лог для последующего анализа
      saveEventLog(LOG_WARNING, EVENT_WIFI_WEAK_SIGNAL, rssi);
    } else if (!weak && weakSignalActive) {
      weakSignalActive = false;
      Serial.printf("[WiFi] Signal recovered (%d dBm)\n", rssi);
    }
  }
}

void loopWifiManager() {
  // called frequently from main loop
  unsigned long now = millis();

  // 0) Восстановление AP, запрошенное из обработчика событий Wi-Fi
  if (apRecoveryRequested) {
    apRecoveryRequested = false;
    if (!isApActive()) {
      startAP("sta-disconnected");
    }
  }

  // Проверяем здоровье точки доступа
  checkAPHealth();
  
  // Политика использования AP (по умолчанию AP всегда включена)
  optimizeWiFiMode();
  
  // Мониторинг качества сигнала
  monitorWiFiSignal();

  // STA приостановлена: радио работает только в режиме AP (стабильный 192.168.4.1).
  // Раз в STA_RETRY_AFTER_SUSPEND_MS даём одну контролируемую попытку подключения.
  if (staSuspended) {
    if (now - staSuspendedSince >= STA_RETRY_AFTER_SUSPEND_MS) {
      Serial.println("[WiFi] AP-only: periodic STA retry window");
      staSuspended = false;
      attemptCount = 0;
      currentBackoffMs = 2000;
      fallbackApActive = false;
      lastAttemptEndMs = now;
      startConnectAttempt();
    } else {
      return;
    }
  }
  
  if (attemptInProgress) {
    if (WiFi.status() == WL_CONNECTED) {
      wifiState = WIFI_CONNECTED;
      int rssi = WiFi.RSSI();
      Serial.printf("[WiFi] Connected, IP: %s RSSI: %d dBm\n", WiFi.localIP().toString().c_str(), rssi);
      saveEventLog(LOG_INFO, EVENT_WIFI_CONNECTED, 0); // log connect
      attemptInProgress = false;
      attemptCount = 0; // reset
      currentBackoffMs = 2000;
      fallbackApActive = false;
      // update lastAttemptEndMs so we don't immediately schedule a new attempt
      lastAttemptEndMs = now;
      // Гасим AP сразу по факту подключения STA — без ожидания периодической
      // проверки (раньше это происходило с задержкой до 15 с).
      disableApByPolicy("sta-connected", true);
      return;
    }
    if (now - attemptStartMs > WIFI_ATTEMPT_TIMEOUT_MS) {
      Serial.println("[WiFi] Connect attempt timed out");
      Serial.printf("[WiFi] status after timeout: %d\n", WiFi.status());
      scheduleNextAttempt();
    }
    return;
  }

  // not in progress - check if we need to schedule next attempt
  // If already connected, keep wifiState and do not start new attempts
  if (WiFi.status() == WL_CONNECTED) {
    wifiState = WIFI_CONNECTED;
    attemptCount = 0;
    currentBackoffMs = 2000;
    lastAttemptEndMs = now;
    fallbackApActive = false;
    return;
  }

  // Нет сохранённых credentials — работает только AP, попытки STA не нужны.
  if (cachedSsid.length() == 0) {
    return;
  }

  if (attemptCount < WIFI_MAX_ATTEMPTS) {
    if (now - lastAttemptEndMs >= currentBackoffMs) {
      Serial.printf("[WiFi] Scheduling next connect attempt (attempt %d)\n", attemptCount + 1);
      startConnectAttempt();
    }
    return;
  }

  // Попытки исчерпаны: переводим радио в AP-only (STA выключена), чтобы
  // сканирования не прерывали beacon'ы точки доступа. Переход выполняется
  // РОВНО ОДИН РАЗ, а не на каждой итерации цикла.
  if (!fallbackApActive) {
    Serial.println("[WiFi] Max attempts reached, switching to AP-only mode");
    enterApOnlyMode("max-attempts-reached");
  }
}

void wifi_setCredentials(const String &ssid, const String &pass) {
  // Идемпотентность: если креды не изменились, НЕ перезапускаем STA-подключение и
  // НЕ пишем событие. Иначе повторная отправка тех же настроек из UI/приложения
  // каждые ~30 с вызывала цикл «Wi-Fi AP started → Settings changed» (спам журнала,
  // лишние сбросы радио и износ NVS).
  if (cachedSsid.length() > 0 && ssid == cachedSsid && pass == cachedPass) {
    Serial.println("[WiFi] setCredentials: unchanged, skipping");
    return;
  }
  // persist and start connect sequence
  preferences.putString(PREF_KEY_WIFI_SSID, ssid);
  preferences.putString(PREF_KEY_WIFI_PASS, pass);
  cachedSsid = ssid;
  cachedPass = pass;
  attemptCount = 0;
  currentBackoffMs = 2000;
  attemptInProgress = false;
  fallbackApActive = false;
  apRecoveryRequested = false;
  staSuspended = false;
  startConnectAttempt();
  saveEventLog(LOG_INFO, EVENT_SETTINGS_CHANGE, SETTING_GENERIC);
}

void wifi_clearCredentials() {
  // Идемпотентность: если креды уже пусты — не повторяем AP-only переход и не спамим.
  if (cachedSsid.length() == 0) {
    Serial.println("[WiFi] clearCredentials: already empty, skipping");
    return;
  }
  preferences.remove(PREF_KEY_WIFI_SSID);
  preferences.remove(PREF_KEY_WIFI_PASS);
  cachedSsid = "";
  cachedPass = "";
  attemptCount = 0;
  currentBackoffMs = 2000;
  attemptInProgress = false;
  fallbackApActive = false;
  apRecoveryRequested = false;
  lastAttemptEndMs = millis();
  // Без credentials STA не нужна — работаем в стабильном AP-only режиме.
  enterApOnlyMode("credentials-cleared");
  saveEventLog(LOG_INFO, EVENT_SETTINGS_CHANGE, SETTING_GENERIC);
}

WifiState wifi_getState() { return wifiState; }
String wifi_getSSID() { return cachedSsid; }
int wifi_getAttemptCount() { return attemptCount; }

String wifi_getIP() {
  if (WiFi.status() == WL_CONNECTED && (uint32_t)WiFi.localIP() != 0) {
    return WiFi.localIP().toString();
  }
  if (isApActive()) {
    return WiFi.softAPIP().toString();
  }
  return "0.0.0.0";
}

bool wifi_isAPActive() { return isApActive(); }
String wifi_getAPIP() { return WiFi.softAPIP().toString(); }

bool wifi_needsNTPSync() {
  return needsNTPSync;
}

void wifi_clearNTPSyncFlag() {
  needsNTPSync = false;
}

// Возвращает статистику Wi-Fi для мониторинга
String wifi_getStats() {
  String stats = "";
  stats += "State: ";
  switch(wifiState) {
    case WIFI_IDLE: stats += "IDLE"; break;
    case WIFI_CONNECTING: stats += "CONNECTING"; break;
    case WIFI_CONNECTED: stats += "CONNECTED"; break;
    case WIFI_FAILED: stats += "FAILED"; break;
  }
  stats += ", Attempts: " + String(attemptCount);
  stats += ", AP running: " + String(isApActive() ? "yes" : "no");
  stats += ", STA suspended: " + String(staSuspended ? "yes" : "no");
  stats += ", AP IP: " + WiFi.softAPIP().toString();
  stats += ", AP restarts: " + String(apRestartCount);
  stats += ", Last AP restart: " + String(lastApRestartReason);
  stats += ", RSSI: " + String(WiFi.RSSI());
  stats += ", Clients: " + String(WiFi.softAPgetStationNum());
  return stats;
}

// Возвращает детальную информацию о Wi-Fi соединении
String wifi_getDetailedInfo() {
  String info = "";
  info += "Mode: ";
  wifi_mode_t mode = WiFi.getMode();
  if (mode & WIFI_MODE_AP) info += "AP ";
  if (mode & WIFI_MODE_STA) info += "STA ";
  info += "\nAP running: ";
  info += isApActive() ? "yes" : "no";
  
  if (WiFi.status() == WL_CONNECTED) {
    info += "\nSTA IP: " + WiFi.localIP().toString();
    info += "\nGateway: " + WiFi.gatewayIP().toString();
    info += "\nSSID: " + WiFi.SSID();
    info += "\nBSSID: " + WiFi.BSSIDstr();
    info += "\nChannel: " + String(WiFi.channel());
  }
  
  info += "\nAP IP: " + WiFi.softAPIP().toString();
  info += "\nAP Clients: " + String(WiFi.softAPgetStationNum());
  info += "\nAP SSID: " + makeApName();
  info += "\nAP restarts: " + String(apRestartCount);
  info += "\nLast AP restart reason: " + String(lastApRestartReason);
  
  return info;
}
