#include "config.h"
#include "vqtt.h"
#include "structures.h"

#ifdef ENABLE_WIFI
#include "prefs.h"
#include "event_logging.h"
#include "sensors.h"
#include "relay_control.h"
#include "state_machine.h"
#include "emergency.h"

#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <WiFi.h>
#include <NetworkClientSecure.h>
#include <esp_task_wdt.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>

extern Preferences preferences;

// Externs from main and other modules
extern int tank1Level;
extern int tank2Level;
extern String wifi_getIP();

// ============ PubSubClient MQTT Client ============
WiFiClient wifiClient;           // For plain MQTT
NetworkClientSecure wifiClientSecure; // For TLS/MQTT
PubSubClient mqttClient(wifiClient);
PubSubClient mqttClientSecure(wifiClientSecure);

// Pointer to active client
PubSubClient* activeMqtt = NULL;

static bool mqttConnected = false;
static bool wifiWasConnected = false;  // Track WiFi connection changes
static unsigned long lastTelemetryMs = 0;
static unsigned long pubIntervalMs = 10000;
static unsigned long lastLogsPublishMs = 0;
static unsigned long logsPublishIntervalMs = 60000; // publish logs every 60s
static String mqttTopicBase = DEFAULT_MQTT_TOPIC_BASE;
static String mqttClientId;

// --- Уведомления в MAX через WQTT-мост (без backend) -------------------------
// Тревожные события (LOG_WARNING/LOG_ERROR) дублируются текстом в топик
// maxmsg — бот WQTT пересылает их в чат MAX на телефоне.
// Отключить рассылку: закомментировать строку MAX_NOTIFY_ENABLED.
#define MAX_NOTIFY_ENABLED 1
static const char* MAX_NOTIFY_TOPIC = "maxmsg";
static const uint32_t MAX_NOTIFY_MIN_INTERVAL_MS = 15000; // антифлуд: не чаще 1 сообщения / 15 с
static unsigned long lastConnectAttempt = 0;
// Base reconnect delay (before jitter). Raised from 5s to 8s so a burst of
// aborted TLS handshakes no longer hits the broker every few seconds — that
// "retry storm" showed up on the broker as repeated
// "OpenSSL Error: unexpected eof while reading" / "<unknown>, disconnecting".
static unsigned long reconnectIntervalMs = 8000;

// Random jitter added to reconnectIntervalMs so multiple retries / devices are
// not synchronized and an unstable link does not keep hammering the broker.
static unsigned long jitterMs(unsigned long baseMs) {
  return baseMs + (unsigned long)(esp_random() % (baseMs / 2));
}

// Reconnect attempt limiting to prevent infinite loops when internet is down
static int mqttReconnectCount = 0;
static bool mqttConnecting = false;        // Re-entry guard for connectToBroker()
static unsigned long mqttGiveupUntilMs = 0; // Timestamp until which we give up
static const int MQTT_MAX_RECONNECT_ATTEMPTS = 5;
static const unsigned long MQTT_GIVEUP_INTERVAL_MS = 300000; // 5 min pause after exhausting attempts

// ============ Stage B: MQTT в фоновой задаче ============
static void vqttTask(void *pv);   // forward: создаётся в initVQTT()
// TLS/DNS/connect к брокеру выполняются в отдельной FreeRTOS-задаче на ядре 0.
// Главный loop на ядре 1 больше НИКОГДА не блокируется сетевыми операциями —
// таймеры, реле и дисплей идут даже при Wi-Fi без интернета.
static SemaphoreHandle_t mqttMutex = nullptr;   // recursive: callback может публиковать внутри loop()
static TaskHandle_t vqttTaskHandle = nullptr;

// Блокировка PubSubClient. Таймаут короткий: вызовы из главного цикла /
// async-web-задачи при занятой mutex (идёт connect) просто пропускают
// публикацию вместо блокировки вызывающего потока на 20 секунд.
static bool mqttLock(TickType_t ticks = pdMS_TO_TICKS(250)) {
  return mqttMutex && xSemaphoreTakeRecursive(mqttMutex, ticks) == pdTRUE;
}
static void mqttUnlock() { xSemaphoreGiveRecursive(mqttMutex); }

// Неблокирующая проверка соединения (вызывается в контексте vqtt-задачи)
static bool mqttConnectedNow() {
  if (!activeMqtt) return false;
  if (mqttLock()) {
    bool c = activeMqtt->connected();
    mqttUnlock();
    return c;
  }
  return false;
}

// Helper function
static String safeGetPref(const char *key, const String &def = "") {
    if (preferences.isKey(key)) {
    const String value = preferences.getString(key, def);
    if (value.length() > 0) {
      return value;
    }
    }
    return def;
}

// MQTT Callback handler
static void onMqttMessage(char* topic, byte* payload, unsigned int length) {
  extern SystemFlags flags;
  extern SystemContext systemContext;

  String t(topic);
  String p((char*)payload, length);
  Serial.printf("[VQTT] Message received: topic=%s payload=%s\n", t.c_str(), p.c_str());

  // Strip base
  String prefix = mqttTopicBase + "/cmd/";
  if (!t.startsWith(prefix)) return;
  String cmd = t.substring(prefix.length());

  // set_mode and reset_emergency always allowed
  if (cmd == "set_mode") {
    extern SystemState savedStateBeforeManual;
    extern unsigned long savedStateStartTime;
    extern uint8_t savedWaterTreatmentInProgress;
    extern uint8_t savedBackwashInProgress;
    extern uint32_t savedOzonationRemaining;
    extern uint32_t savedAerationRemaining;
    extern uint32_t savedSetlingRemaining;
    extern uint32_t savedBackwashRemaining;
    extern unsigned long manualModeEntryTime;
    extern uint32_t currentOzonationRemaining;
    extern uint32_t currentAerationRemaining;
    extern uint32_t currentSetlingRemaining;
    extern uint32_t currentBackwashRemaining;

    if (p == "manual") {
      // Сохраняем текущее состояние для восстановления при возврате в авто
      savedStateBeforeManual = systemContext.currentState;
      savedStateStartTime = systemContext.stateStartTime;
      FLAGS_LOCK();
      savedWaterTreatmentInProgress = flags.waterTreatmentInProgress;
      savedBackwashInProgress = flags.backwashInProgress;
      FLAGS_UNLOCK();
      savedOzonationRemaining = currentOzonationRemaining;
      savedAerationRemaining = currentAerationRemaining;
      savedSetlingRemaining = currentSetlingRemaining;
      savedBackwashRemaining = currentBackwashRemaining;
      manualModeEntryTime = millis();

      FLAGS_LOCK();
      flags.manualMode = 1;
      FLAGS_UNLOCK();
      if (systemContext.currentState != STATE_IDLE) changeState(STATE_IDLE);
      turnOffAllRelays();
      FLAGS_LOCK();
      flags.waterTreatmentInProgress = 0;
      flags.backwashInProgress = 0;
      FLAGS_UNLOCK();
      saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_SET_MANUAL, SRC_MQTT);
      Serial.println("[VQTT] Mode set to MANUAL");
    } else if (p == "auto") {
      FLAGS_LOCK();
      flags.manualMode = 0;
      FLAGS_UNLOCK();
      turnOffAllRelays();

      // Восстанавливаем состояние, которое было до ручного режима
      if (savedStateBeforeManual != STATE_IDLE) {
        unsigned long timeInManual = millis() - manualModeEntryTime;
        systemContext.previousState = systemContext.currentState;
        systemContext.currentState = savedStateBeforeManual;
        systemContext.stateStartTime = savedStateStartTime + timeInManual;

        FLAGS_LOCK();
        flags.waterTreatmentInProgress = savedWaterTreatmentInProgress;
        flags.backwashInProgress = savedBackwashInProgress;
        FLAGS_UNLOCK();
        currentOzonationRemaining = savedOzonationRemaining;
        currentAerationRemaining = savedAerationRemaining;
        currentSetlingRemaining = savedSetlingRemaining;
        currentBackwashRemaining = savedBackwashRemaining;

        applyStateOutputs(systemContext.currentState);
        Serial.printf("[VQTT] Restored state %d after manual mode\n", savedStateBeforeManual);
      }

      savedStateBeforeManual = STATE_IDLE;
      saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_SET_AUTOMATIC, SRC_MQTT);
      Serial.println("[VQTT] Mode set to AUTO");
    }
    return;
  }

  if (cmd == "reset_emergency") {
    // Применяется в главном цикле — MQTT-задача (ядро 0) не трогает LCD/реле
    // напрямую. Прямой вызов resetEmergency() отсюда приводил к гонке доступа
    // к I2C-дисплею и «срыву» изображения на устройстве.
    FLAGS_LOCK();
    flags.resetEmergencyRequested = 1;
    FLAGS_UNLOCK();
    saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, 0, SRC_MQTT);
    Serial.println("[VQTT] Emergency reset requested via MQTT");
    return;
  }

  // restart_cycle — принудительный рестарт автоматики с начала цикла.
  // Доступен только в автоматическом режиме и вне аварии.
  if (cmd == "restart_cycle") {
    if (flags.manualMode) {
      Serial.println("[VQTT] restart_cycle rejected: manual mode");
      saveEventLog(LOG_WARNING, EVENT_MANUAL_OPERATION, MANUAL_COMMAND_REJECTED_AUTO, SRC_MQTT);
      return;
    }
    if (isInEmergencyMode()) {
      Serial.println("[VQTT] restart_cycle rejected: emergency mode");
      return;
    }
    // Применяется в главном цикле — MQTT callback не трогает реле напрямую.
    FLAGS_LOCK();
    flags.restartCycleRequested = 1;
    FLAGS_UNLOCK();
    saveEventLog(LOG_INFO, EVENT_MENU_ACTION, 0, SRC_MQTT);
    Serial.println("[VQTT] Cycle restart requested via MQTT");
    return;
  }

  // reboot — полная перезагрузка устройства (ESP.restart).
  // Доступна в любом режиме; применяется в главном цикле (MQTT callback не
  // трогает железо/реле напрямую).
  if (cmd == "reboot") {
    FLAGS_LOCK();
    flags.rebootRequested = 1;
    FLAGS_UNLOCK();
    saveEventLog(LOG_INFO, EVENT_DEVICE_REBOOT, 0, SRC_MQTT);
    Serial.println("[VQTT] Device reboot requested via MQTT");
    return;
  }

  // getlogs — принудительная публикация полного лога по запросу
  // Используется мобильным приложением при входе на экран логов
  if (cmd == "getlogs") {
    Serial.println("[VQTT] Forced log publish via getlogs command");
    vqtt_publishLogsWithAck();
    return;
  }

  // Relay commands require manual mode
  if (!flags.manualMode) {
    Serial.println("[VQTT] Command rejected: not in manual mode");
    saveEventLog(LOG_WARNING, EVENT_MANUAL_OPERATION, MANUAL_COMMAND_REJECTED_AUTO, SRC_MQTT);
    return;
  }

  uint16_t opCode = 0;

  if (cmd == "pump1") {
    bool newState = (p == "on");
    if (newState) { turnOnPump1(); opCode = MANUAL_PUMP1_ON; }
    else          { turnOffPump1(); opCode = MANUAL_PUMP1_OFF; }
  } else if (cmd == "pump2") {
    bool newState = (p == "on");
    if (newState) { turnOnPump2(); opCode = MANUAL_PUMP2_ON; }
    else          { turnOffPump2(); opCode = MANUAL_PUMP2_OFF; }
  } else if (cmd == "aeration") {
    bool newState = (p == "on");
    if (newState) { turnOnAeration(); opCode = MANUAL_AERATION_ON; }
    else          { turnOffAeration(); opCode = MANUAL_AERATION_OFF; }
  } else if (cmd == "ozone") {
    // Озон управляет и аэрацией (как на устройстве)
    bool newState = (p == "on");
    if (newState) {
      turnOnOzone();
      turnOnAeration();
      opCode = MANUAL_OZONE_ON;
    } else {
      turnOffOzone();
      turnOffAeration();
      opCode = MANUAL_OZONE_OFF;
    }
  } else if (cmd == "filter") {
    bool newState = (p == "on");
    if (!newState && flags.waterTreatmentInProgress) {
      // Запрет выключения фильтра во время автоцикла (как на устройстве)
      Serial.println("[VQTT] Filter OFF rejected: auto cycle active");
      opCode = MANUAL_FILTER_OFF;
    } else {
      if (newState) {
        turnOnFilter();
        if (!getRelayState(RELAY_PUMP2)) {
          turnOnPump2();
          saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_PUMP2_ON, SRC_MQTT);
        }
        opCode = MANUAL_FILTER_ON;
      } else {
        turnOffFilter();
        if (getRelayState(RELAY_PUMP2) && !getRelayState(RELAY_BACKWASH)) {
          turnOffPump2();
          saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_PUMP2_OFF, SRC_MQTT);
        }
        opCode = MANUAL_FILTER_OFF;
      }
    }
  } else if (cmd == "backwash") {
    bool newState = (p == "on");
    if (newState) {
      turnOnBackwash();
      // Ручная промывка = фильтр промыт: сбрасываем отсчёт периода.
      markFilterWashedNow();
      if (!getRelayState(RELAY_PUMP2)) {
        turnOnPump2();
        saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_PUMP2_ON, SRC_MQTT);
      }
      opCode = MANUAL_BACKWASH_ON;
    } else {
      turnOffBackwash();
      if (getRelayState(RELAY_PUMP2) && !getRelayState(RELAY_FILTER)) {
        turnOffPump2();
        saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, MANUAL_PUMP2_OFF, SRC_MQTT);
      }
      opCode = MANUAL_BACKWASH_OFF;
    }
  }

  if (opCode > 0) {
    saveEventLog(LOG_INFO, EVENT_MANUAL_OPERATION, opCode, SRC_MQTT);
  }
}

// Generate unique device ID
static String makeDeviceId() {
  uint64_t mac = ESP.getEfuseMac();
  uint32_t random = esp_random();
  char id[32];
  sprintf(id, "w_sys_%02X%02X_%08X", (uint8_t)(mac>>16), (uint8_t)(mac>>8), random);
  return String(id);
}

// Stage A fix: быстрая pre-flight проверка доступности интернета.
// Раньше при Wi-Fi без интернета connect к брокеру блокировал главный цикл
// на 20-30+ секунд (DNS-таймаут + SYN-таймаут TCP) на каждой попытке —
// таймеры останавливались "пока не прервёшь соединение". Теперь перед
// любой попыткой подключения делаем короткий TCP probe (2 с на хост)
// к публичным DNS-серверам; если интернета нет — attempt пропускается.
static const IPAddress PROBE_HOSTS[] = {
  IPAddress(77, 88, 8, 8),  // Yandex DNS
  IPAddress(8, 8, 8, 8),    // Google DNS
  IPAddress(1, 1, 1, 1)     // Cloudflare DNS
};
static const int PROBE_HOST_COUNT = sizeof(PROBE_HOSTS) / sizeof(PROBE_HOSTS[0]);
static const uint16_t PROBE_PORT = 53;
static const int32_t PROBE_TIMEOUT_MS = 2000;

static bool internetReachable() {
  // Выполняется в vqtt-задаче (не подписана на TWDT) — WDT_RESET() здесь
  // не нужен: esp_task_wdt_reset() для неподписанной задачи пишет
  // "task not found" в лог.
  for (int i = 0; i < PROBE_HOST_COUNT; i++) {
    WiFiClient probe;
    int rc = probe.connect(PROBE_HOSTS[i], PROBE_PORT, PROBE_TIMEOUT_MS);
    probe.stop();
    if (rc == 1) {
      return true;
    }
  }
  return false;
}

// --- Edge-triggered network logging: одно событие на эпизод недоступности ---
static bool mqttUnavailableLogged = false;  ///< потеря связи уже залогирована в текущем эпизоде
static unsigned long mqttDownSinceMs = 0;   ///< начало текущего эпизода недоступности

/// Логирует недоступность MQTT ровно один раз за эпизод (edge-triggered),
/// чтобы не плодить одинаковые записи на каждом цикле give-up (каждые 5 минут).
static void markMqttUnavailable() {
  if (mqttUnavailableLogged) return;
  mqttUnavailableLogged = true;
  mqttDownSinceMs = millis();
  saveEventLog(LOG_WARNING, EVENT_MQTT_DISCONNECTED, 0);
  Serial.println("[VQTT] Logged MQTT unavailable (once per episode)");
}

// MQTT Connection routine
static void connectToBroker() {
  // Re-entry guard: prevent concurrent connect attempts
  if (mqttConnecting) {
    Serial.println("[VQTT] Connect already in progress, skipping");
    return;
  }

  if (!preferences.getBool(PREF_KEY_MQTT_ENABLED, DEFAULT_MQTT_ENABLED)) {
    Serial.println("[VQTT] MQTT disabled");
    return;
  }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[VQTT] WiFi not connected");
    return;
  }

  // Check if we are in a give-up period after exhausting reconnect attempts
  unsigned long now = millis();
  if (mqttGiveupUntilMs > 0 && now < mqttGiveupUntilMs) {
    Serial.printf("[VQTT] In give-up period until +%lums, skipping\n",
                  mqttGiveupUntilMs - now);
    return;
  }

  // Stage A fix: pre-flight проверка интернета. Wi-Fi подключён, но маршрута
  // в интернет нет — не тратим 20-30 секунд на DNS/SYN-таймауты, просто
  // пропускаем попытку и ждём следующего окна переподключения.
  if (!internetReachable()) {
    Serial.println("[VQTT] No internet reachable — skipping connect attempt (pre-flight check)");
    mqttReconnectCount++;
    if (mqttReconnectCount >= MQTT_MAX_RECONNECT_ATTEMPTS) {
      mqttReconnectCount = 0;
      mqttGiveupUntilMs = millis() + MQTT_GIVEUP_INTERVAL_MS;
      Serial.printf("[VQTT] No internet, giving up until +%lums\n", MQTT_GIVEUP_INTERVAL_MS);
      markMqttUnavailable();
    }
    return;
  }

  String broker = safeGetPref(PREF_KEY_MQTT_BROKER, DEFAULT_MQTT_BROKER);
  if (broker.length() == 0) {
    Serial.println("[VQTT] No broker configured");
    return;
  }

  bool useTLS = preferences.getBool(PREF_KEY_MQTT_SECURE, DEFAULT_MQTT_SECURE);
  bool useInsecureTLS = preferences.getBool(PREF_KEY_MQTT_INSECURE, DEFAULT_MQTT_INSECURE);
  uint32_t port = useTLS ? preferences.getUInt(PREF_KEY_MQTT_TLS_PORT, DEFAULT_MQTT_TLS_PORT)
                         : preferences.getUInt(PREF_KEY_MQTT_PORT, DEFAULT_MQTT_PORT);

  Serial.printf("[VQTT] Configuring MQTT: broker=%s, port=%u, TLS=%s, clientId=%s\n",
                broker.c_str(), (unsigned int)port, useTLS ? "ON" : "OFF", mqttClientId.c_str());

  // Set connecting flag to prevent re-entry during blocking operations
  mqttConnecting = true;

  // DNS resolution
  IPAddress brokerIP;
  {
    unsigned long dnsStart = millis();
    bool dnsOk = WiFi.hostByName(broker.c_str(), brokerIP);
    unsigned long dnsElapsed = millis() - dnsStart;
    if (!dnsOk) {
      Serial.printf("[VQTT] ERROR: DNS failed for %s (%lums)\n", broker.c_str(), dnsElapsed);
      mqttConnecting = false;
      return;
    }
    Serial.printf("[VQTT] DNS resolved: %s -> %s (%lums)\n", broker.c_str(), brokerIP.toString().c_str(), dnsElapsed);
  }

  // Select client and configure
  if (useTLS) {
    Serial.println("[VQTT] Configuring TLS client");
    // Use ISRG Root X1 CA for Let's Encrypt / wqtt.ru broker
    static const char *MQTT_CA_CERT PROGMEM = \
      "-----BEGIN CERTIFICATE-----\n"
      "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\n"
      "-----END CERTIFICATE-----\n";
#ifdef PROD_BUILD
    // Production build: certificate validation is mandatory.
    // mqtt_insec is intentionally ignored here; it must never disable TLS checks in production.
    if (useInsecureTLS) {
      Serial.println("[VQTT] WARNING: mqtt_insec=1 is set but ignored in production build (PROD_BUILD). Certificate validation remains ENABLED.");
    }
    wifiClientSecure.setCACert(MQTT_CA_CERT);
#else
    // Dev build: allow explicit opt-out of certificate validation for testing only.
    if (useInsecureTLS) {
      Serial.println("[VQTT] WARNING: TLS certificate verification is DISABLED (mqtt_insec=1) — DEV BUILD ONLY");
      wifiClientSecure.setInsecure();
    } else {
      wifiClientSecure.setCACert(MQTT_CA_CERT);
    }
#endif
    // 5s is too aggressive for some routers/links and can abort TLS handshake mid-flight.
    wifiClientSecure.setTimeout(20);
    mqttClientSecure.setServer(broker.c_str(), port);
    mqttClientSecure.setCallback(onMqttMessage);
    activeMqtt = &mqttClientSecure;
  } else {
    // Keep plain TCP timeout aligned with TLS path to avoid premature socket close.
    wifiClient.setTimeout(20);
    mqttClient.setServer(broker.c_str(), port);
    mqttClient.setCallback(onMqttMessage);
    activeMqtt = &mqttClient;
  }

  // Attempt connect
  Serial.printf("[VQTT] Connecting to %s:%u (TLS=%s)...\n", broker.c_str(), (unsigned int)port, useTLS ? "ON" : "OFF");

  // Ensure no stale TCP/TLS socket state is reused across reconnect attempts.
  wifiClient.stop();
  wifiClientSecure.stop();
  
  const String user = safeGetPref(PREF_KEY_MQTT_USER, DEFAULT_MQTT_USER);
  const String pass = safeGetPref(PREF_KEY_MQTT_PASS, DEFAULT_MQTT_PASS);
  
  // Stage A fix: задача ОСТАЁТСЯ под контролем watchdog. TLS connect ограничен
  // setTimeout(20 c), а WDT-таймаут 60 c — запас достаточен. Раньше
  // esp_task_wdt_delete(NULL) позволял зависанию при отсутствии интернета
  // жить неограниченно долго без перезагрузки.
  
  bool connectOk = false;
  auto tryConnect = [&](void) -> bool {
    if (user.length() > 0) {
      Serial.printf("[VQTT] Using credentials: user=%s\n", user.c_str());
      return activeMqtt->connect(mqttClientId.c_str(), user.c_str(), pass.c_str());
    }
    return activeMqtt->connect(mqttClientId.c_str());
  };

  connectOk = tryConnect();

  // NOTE: No insecure TLS fallback here on purpose.
  // Previously, a CA parse failure (-8576) silently downgraded to setInsecure(),
  // disabling certificate validation at runtime (MITM risk). For production,
  // a failed CA verification MUST abort the connection rather than weaken it.
  // mqtt_insec (PREF_KEY_MQTT_INSECURE) remains available only as an explicit
  // dev flag; it must never be reached automatically from a secure path.
  if (!connectOk && useTLS && !useInsecureTLS) {
    char tlsErr[128] = {0};
    int tlsCode = wifiClientSecure.lastError(tlsErr, sizeof(tlsErr));
    Serial.printf("[VQTT] TLS handshake failed (code=%d: %s). Aborting secure connection (no insecure fallback).\n",
                  tlsCode, tlsErr[0] ? tlsErr : "n/a");
  }

  // Задача vqtt НЕ подписана на TWDT — прямой вызов esp_task_wdt_reset() из неё
  // писал "task not found" в лог. Сбрасываем счётчик только если задача реально
  // подписана (в текущей конфигурации — нет).
  if (esp_task_wdt_status(NULL) == ESP_OK) {
    esp_task_wdt_reset();
  }
  
  if (connectOk) {
    Serial.println("[VQTT] ✓ Connected to broker!");
    mqttConnected = true;
    // Reset reconnect counters on successful connection
    mqttReconnectCount = 0;
    mqttGiveupUntilMs = 0;

    // Восстановление связи логируем один раз (это переход disconnected->connected),
    // с длительностью простоя, если связь до этого пропадала.
    {
      unsigned int downtimeMin = 0;
      if (mqttUnavailableLogged && mqttDownSinceMs > 0 && millis() > mqttDownSinceMs) {
        downtimeMin = (unsigned int)((millis() - mqttDownSinceMs) / 60000UL);
      }
      saveEventLog(LOG_INFO, EVENT_MQTT_CONNECTED, (uint16_t)downtimeMin);
      mqttUnavailableLogged = false;
    }
    
    // Subscribe to commands with QoS 1 (guaranteed delivery)
    String cmdTopic = mqttTopicBase + "/cmd/#";
    activeMqtt->subscribe(cmdTopic.c_str(), 1);
    Serial.printf("[VQTT] Subscribed to: %s (QoS 1)\n", cmdTopic.c_str());
    
    // Publish online status
    String statusTopic = mqttTopicBase + "/status";
    activeMqtt->publish(statusTopic.c_str(), "online", true);
    Serial.printf("[VQTT] Published status: %s = online\n", statusTopic.c_str());
    
    // Publish initial telemetry
    vqtt_publishTelemetry();
    vqtt_publishState();

    // Force an immediate publish of logs so they appear on the broker ASAP
    // after (re)connect.  This also serves as a diagnostic — if you see
    // watersystem/logs on the broker, the log pipeline works.
    Serial.println("[VQTT] Forcing immediate log publish after connect...");
    vqtt_publishLogs();

    // Publish a small diagnostic "ping" message to verify the publish channel.
    // If you see watersystem/diag on the broker, basic MQTT publish works.
    {
      String diagTopic = mqttTopicBase + "/diag";
      String diagPayload = "connected;uptime=" + String(millis() / 1000);
      bool diagOk = activeMqtt->publish(diagTopic.c_str(), diagPayload.c_str());
      Serial.printf("[VQTT] Published diag to %s: %s\n", diagTopic.c_str(), diagOk ? "OK" : "FAILED");
    }
  } else {
    Serial.printf("[VQTT] Connection FAILED (state=%d)\n", activeMqtt->state());
    if (useTLS) {
      char tlsErr[128] = {0};
      int tlsCode = wifiClientSecure.lastError(tlsErr, sizeof(tlsErr));
      Serial.printf("[VQTT] TLS lastError=%d (%s)\n", tlsCode, tlsErr[0] ? tlsErr : "n/a");
      // ФИКС: сброс неконсистентного состояния сокета после неудачного
      // TLS-хендшейка. Без stop() клиент остаётся в "полуповисшем" состоянии и
      // каждый опрос connected() в loopVQTT генерирует ошибки сокета
      // ("setSocketOption(): fail on 0, errno: 9, Bad file number") — спам в
      // Serial забивает главный цикл и устройство выглядит зависшим.
      wifiClientSecure.stop();
    } else {
      wifiClient.stop();
    }
    mqttConnected = false;

    // Track reconnect attempts to avoid infinite retry when internet is down
    mqttReconnectCount++;
    Serial.printf("[VQTT] Reconnect attempt %d/%d\n", mqttReconnectCount, MQTT_MAX_RECONNECT_ATTEMPTS);
    if (mqttReconnectCount >= MQTT_MAX_RECONNECT_ATTEMPTS) {
      mqttGiveupUntilMs = millis() + MQTT_GIVEUP_INTERVAL_MS;
      Serial.printf("[VQTT] Exceeded max reconnect attempts, giving up until +%lums\n", MQTT_GIVEUP_INTERVAL_MS);
      markMqttUnavailable();
    }
  }

  // Clear connecting flag
  mqttConnecting = false;
}

void initVQTT() {
  // One-time migration: update broker to current defaults if outdated value is stored.
  const String oldBroker = preferences.getString(PREF_KEY_MQTT_BROKER, "");
  // Check for legacy broker addresses that need migration to current defaults
  bool needsMigration = oldBroker.endsWith(".hivemq.cloud")
                     || (oldBroker == "192.168.0.103");
  if (needsMigration) {
    preferences.putBool(PREF_KEY_MQTT_ENABLED, true);
    preferences.putString(PREF_KEY_MQTT_BROKER, DEFAULT_MQTT_BROKER);
    preferences.putUInt(PREF_KEY_MQTT_PORT, DEFAULT_MQTT_PORT);
    preferences.putBool(PREF_KEY_MQTT_SECURE, false);
    preferences.putUInt(PREF_KEY_MQTT_TLS_PORT, DEFAULT_MQTT_TLS_PORT);
    preferences.putString(PREF_KEY_MQTT_USER, DEFAULT_MQTT_USER);
    preferences.putString(PREF_KEY_MQTT_PASS, DEFAULT_MQTT_PASS);
    preferences.putString(PREF_KEY_MQTT_TOPIC_BASE, DEFAULT_MQTT_TOPIC_BASE);
    Serial.printf("[VQTT] Migrated MQTT config from '%s' to '%s'\n", oldBroker.c_str(), DEFAULT_MQTT_BROKER);
  }

  // Seed defaults once for first-time devices and for users without manual MQTT setup.
  if (!preferences.isKey(PREF_KEY_MQTT_ENABLED)) preferences.putBool(PREF_KEY_MQTT_ENABLED, DEFAULT_MQTT_ENABLED);
  if (!preferences.isKey(PREF_KEY_MQTT_BROKER)) preferences.putString(PREF_KEY_MQTT_BROKER, DEFAULT_MQTT_BROKER);
  if (!preferences.isKey(PREF_KEY_MQTT_USER)) preferences.putString(PREF_KEY_MQTT_USER, DEFAULT_MQTT_USER);
  if (!preferences.isKey(PREF_KEY_MQTT_PASS)) preferences.putString(PREF_KEY_MQTT_PASS, DEFAULT_MQTT_PASS);
  if (!preferences.isKey(PREF_KEY_MQTT_TOPIC_BASE)) preferences.putString(PREF_KEY_MQTT_TOPIC_BASE, DEFAULT_MQTT_TOPIC_BASE);
  if (!preferences.isKey(PREF_KEY_MQTT_SECURE)) preferences.putBool(PREF_KEY_MQTT_SECURE, DEFAULT_MQTT_SECURE);
  if (!preferences.isKey(PREF_KEY_MQTT_TLS_PORT)) preferences.putUInt(PREF_KEY_MQTT_TLS_PORT, DEFAULT_MQTT_TLS_PORT);
  if (!preferences.isKey(PREF_KEY_MQTT_INSECURE)) preferences.putBool(PREF_KEY_MQTT_INSECURE, DEFAULT_MQTT_INSECURE);

  // Load Client ID
  String customClientId = safeGetPref(PREF_KEY_MQTT_CLIENT_ID, "");
  mqttClientId = (customClientId.length() > 0) ? customClientId : makeDeviceId();
  
  // Load topic base
  mqttTopicBase = safeGetPref(PREF_KEY_MQTT_TOPIC_BASE, DEFAULT_MQTT_TOPIC_BASE);
  
  // Load publish interval
  uint32_t intervalSec = preferences.getUInt(PREF_KEY_MQTT_PUB_INTERVAL, 10);
  pubIntervalMs = (intervalSec > 0) ? intervalSec * 1000UL : 10000UL;
  
  Serial.printf("[VQTT] Initialized: clientId=%s, topic_base=%s, interval=%lums\n",
                mqttClientId.c_str(), mqttTopicBase.c_str(), pubIntervalMs);
  
  // Initialize default MQTT client (will switch to TLS if needed)
  mqttClient.setServer("", 0);
  mqttClient.setCallback(onMqttMessage);
  mqttClient.setBufferSize(2048);
  mqttClient.setKeepAlive(120);          // 120s keepalive (default 15s too aggressive)
  mqttClientSecure.setBufferSize(2048);
  mqttClientSecure.setKeepAlive(120);
  activeMqtt = &mqttClient;
  
  // Stage B: стартуем фоновую задачу MQTT на ядре 0. Она сама обнаружит
  // подключение Wi-Fi и выполнит первое соединение — setup() не блокируется.
  mqttMutex = xSemaphoreCreateRecursiveMutex();
  if (xTaskCreatePinnedToCore(vqttTask, "vqtt_task", 12288, nullptr, 1,
                              &vqttTaskHandle, 0 /* core 0 */) == pdPASS) {
    Serial.println("[VQTT] Background task started on core 0 (stack 12288B)");
  } else {
    Serial.println("[VQTT] ERROR: failed to create background task");
  }
}

// Точка входа сохранена для совместимости — вся логика теперь в vqttTask.
// Главный цикл НЕ должен вызывать сетевые операции напрямую.
void loopVQTT() {
}

static void loopVQTTCore() {
  if (!preferences.getBool(PREF_KEY_MQTT_ENABLED, DEFAULT_MQTT_ENABLED)) return;
  if (!activeMqtt) return;

  // ФИКС: кэш состояния MQTT-соединения — опрос connected() не чаще 1 раза в
  // секунду (см. комментарий у блока переподключения ниже).
  static unsigned long lastConnPollMs = 0;
  static bool lastConnState = false;

  bool wifiConnected = (WiFi.status() == WL_CONNECTED);
  
  // Detect WiFi connection changes
  if (wifiConnected && !wifiWasConnected) {
    Serial.println("[VQTT] WiFi connected, initiating MQTT connection...");
    wifiWasConnected = true;
    // WiFi just came back — reset reconnect counters so we try again
    mqttReconnectCount = 0;
    mqttGiveupUntilMs = 0;
    lastConnectAttempt = 0;  // Force immediate connection
    connectToBroker();
    lastConnPollMs = millis();
    lastConnState = mqttConnectedNow();
    mqttConnected = lastConnState;
    return;
  }
  
  // Detect WiFi disconnection
  if (!wifiConnected && wifiWasConnected) {
    Serial.println("[VQTT] WiFi disconnected");
    wifiWasConnected = false;
  }
  
  if (!wifiConnected) return;

  // Reconnect if needed.
  // ФИКС: опрос connected() выполняется не чаще 1 раза в секунду — на
  // полуповисшем TLS-клиенте каждый опрос генерирует ошибки сокета (errno 9),
  // при частоте опроса ~каждый проход цикла это создаёт непрерывный спам в
  // Serial и подтормаживает главный цикл.
  // lastConnPollMs/lastConnState объявлены в начале функции.
  unsigned long pollNow = millis();
  if (pollNow - lastConnPollMs >= 1000) {
    lastConnPollMs = pollNow;
    lastConnState = mqttConnectedNow();
    mqttConnected = lastConnState;
  }
  if (!lastConnState) {
    unsigned long now = millis();
    
    if (now - lastConnectAttempt >= jitterMs(reconnectIntervalMs)) {
      Serial.printf("[VQTT] Reconnecting (wifi=%s)...\n", wifiConnected ? "OK" : "DOWN");
      connectToBroker();
      lastConnPollMs = millis();
      lastConnState = mqttConnectedNow();
      mqttConnected = lastConnState;
      lastConnectAttempt = now;
      
      // Exponential backoff
      if (reconnectIntervalMs < 60000) {
        reconnectIntervalMs = (reconnectIntervalMs * 2 > 60000) ? 60000 : (reconnectIntervalMs * 2);
      }
    }
    return;
  }

  // Process pending MQTT messages only when connected.
  // Mutex защищает от гонок с publish() из главного цикла / web-задачи.
  if (mqttLock(pdMS_TO_TICKS(2000))) {
    activeMqtt->loop();
    mqttUnlock();
  }

  // Reset backoff on successful connection
  if (reconnectIntervalMs > 8000) {
    reconnectIntervalMs = 8000;
  }

  // Periodic telemetry publish
  if (millis() - lastTelemetryMs >= pubIntervalMs) {
    lastTelemetryMs = millis();
    vqtt_publishTelemetry();
  }

  // Periodic logs publish (every 60s)
  if (millis() - lastLogsPublishMs >= logsPublishIntervalMs) {
    lastLogsPublishMs = millis();
    vqtt_publishLogs();
  }
}

// Stage B: фоновая задача MQTT на ядре 0. Вся блокирующая сетевая работа
// (DNS, TCP, TLS handshake до ~20 с на попытку) выполняется здесь —
// главный цикл на ядре 1 продолжает крутить таймеры и реле без пауз.
static void vqttTask(void *pv) {
  (void)pv;
  for (;;) {
    loopVQTTCore();
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

bool vqtt_isConnected() {
  // Кэшированное состояние — НЕ вызываем activeMqtt->connected() из чужих
  // задач: на полуповисшем сокете это генерирует ошибки сокета и спам.
  return mqttConnected;
}

String vqtt_getBroker() {
  return safeGetPref(PREF_KEY_MQTT_BROKER, "");
}

String vqtt_getTopicBase() {
  return mqttTopicBase;
}

bool vqtt_testPublish(const char* payload) {
  if (!activeMqtt || !mqttConnectedNow()) return false;
  String topic = mqttTopicBase + "/test";
  bool ok = false;
  if (mqttLock()) {
    ok = activeMqtt->publish(topic.c_str(), payload);
    mqttUnlock();
  }
  Serial.printf("[VQTT] Test publish to %s: %s\n", topic.c_str(), ok ? "OK" : "FAILED");
  return ok;
}

void vqtt_publishTelemetry() {
  if (!activeMqtt || !mqttConnectedNow()) {
    Serial.println("[VQTT] Not connected, skipping telemetry");
    return;
  }
  
  extern SystemFlags flags;
  extern uint32_t currentOzonationRemaining;
  extern uint32_t currentAerationRemaining;
  extern uint32_t currentSetlingRemaining;
  extern uint32_t currentBackwashRemaining;

  DynamicJsonDocument doc(768);
  doc["uptime"] = millis() / 1000;
  doc["ip"] = wifi_getIP();
  doc["tank1"] = tank1Level;
  doc["tank2"] = tank2Level;
  doc["mode"] = flags.manualMode ? "manual" : "auto";
  doc["state"] = (int)systemContext.currentState;

  JsonObject emergency = doc.createNestedObject("emergency");
  emergency["active"] = isInEmergencyMode();
  const char* emMsg = getEmergencyMessage();
  emergency["message"] = (emMsg && emMsg[0]) ? emMsg : "";

  JsonObject fl = doc.createNestedObject("flags");
  fl["tank1Empty"] = flags.tank1Empty;
  fl["tank2Empty"] = flags.tank2Empty;
  fl["filterCleaningNeeded"] = flags.filterCleaningNeeded;
  fl["backwashInProgress"] = flags.backwashInProgress;
  fl["manualMode"] = flags.manualMode;

  JsonObject rel = doc.createNestedObject("relays");
  rel["pump1"] = getRelayState(RELAY_PUMP1) ? 1 : 0;
  rel["pump2"] = getRelayState(RELAY_PUMP2) ? 1 : 0;
  rel["aeration"] = getRelayState(RELAY_AERATION) ? 1 : 0;
  rel["ozone"] = getRelayState(RELAY_OZONE) ? 1 : 0;
  rel["filter"] = getRelayState(RELAY_FILTER) ? 1 : 0;
  rel["backwash"] = getRelayState(RELAY_BACKWASH) ? 1 : 0;

  JsonObject tmr = doc.createNestedObject("timers");
  tmr["ozonation"] = currentOzonationRemaining;
  tmr["aeration"] = currentAerationRemaining;
  tmr["settling"] = currentSetlingRemaining;
  tmr["backwash"] = currentBackwashRemaining;
  // Время до следующей промывки фильтра (секунды, 0 если интервал не задан).
  tmr["filter_next"] = getFilterPeriodRemainingSeconds();
  
  String out;
  serializeJson(doc, out);
  String topic = mqttTopicBase + "/telemetry";
  
  bool ok = false;
  if (mqttLock()) {
    ok = activeMqtt->publish(topic.c_str(), out.c_str());
    mqttUnlock();
  }
  Serial.printf("[VQTT] Published telemetry to %s (%d bytes): %s\n",
                topic.c_str(), out.length(), ok ? "OK" : "FAILED");
}

void vqtt_publishLogs() {
  if (!activeMqtt || !mqttConnectedNow()) {
    Serial.println("[VQTT] Not connected, skipping logs publish");
    return;
  }

  // Get the last 20 log entries as text
  String logsText = exportEventsAsText();

  // Always publish something so the backend DB always has a record.
  // Even "(no events)" is useful — it tells the user the device is alive
  // but hasn't recorded any events yet (e.g. right after boot).
  if (logsText.length() == 0) {
    logsText = "(no events)\n";
  }

  // Truncate to max 2000 bytes to fit in MQTT message
  if (logsText.length() > 2000) {
    // Keep the most recent entries (end of string)
    logsText = logsText.substring(logsText.length() - 2000);
    // Find first newline to avoid cutting a line
    int firstNl = logsText.indexOf('\n');
    if (firstNl > 0 && firstNl < 100) {
      logsText = logsText.substring(firstNl + 1);
    }
  }

  String topic = mqttTopicBase + "/logs";
  bool ok = false;
  if (mqttLock()) {
    ok = activeMqtt->publish(topic.c_str(), logsText.c_str());
    mqttUnlock();
  }
  Serial.printf("[VQTT] Published logs to %s (%d bytes): %s\n",
                topic.c_str(), logsText.length(), ok ? "OK" : "FAILED");
}

/// Публикует логи + подтверждение в топик watersystem/logs/ack.
/// Используется для ответа на команду getlogs — мобильное приложение
/// получает подтверждение, что логи были опубликованы.
void vqtt_publishLogsWithAck() {
  if (!activeMqtt || !mqttConnectedNow()) {
    Serial.println("[VQTT] Cannot publish logs with ack: MQTT not connected");
    return;
  }

  // Публикуем сами логи
  vqtt_publishLogs();

  // Публикуем подтверждение в топик watersystem/logs/ack
  String ackTopic = mqttTopicBase + "/logs/ack";
  String ackPayload = "ok";
  bool ackOk = false;
  if (mqttLock()) {
    ackOk = activeMqtt->publish(ackTopic.c_str(), ackPayload.c_str());
    mqttUnlock();
  }
  Serial.printf("[VQTT] Published log ack to %s: %s\n",
                ackTopic.c_str(), ackOk ? "OK" : "FAILED");
}

/// Publish a single log event to watersystem/logs/event for real-time streaming.
/// Called from saveEventLog() each time a new event is recorded.
void vqtt_publishSingleEvent(const EventLog& event) {
  if (!activeMqtt || !mqttConnectedNow()) {
    return;
  }

  char desc[80];
  getEventTypeLong(event.level, event.eventType, event.eventParam, desc, sizeof(desc));

  DynamicJsonDocument doc(256);
  char ts[24];
  snprintf(ts, sizeof(ts), "%02d.%02d.%04d %02d:%02d:%02d",
           event.day, event.month, event.year, event.hour, event.minute, 0);
  doc["ts"] = ts;
  doc["type"] = event.eventType;
  doc["level"] = (int)event.level;
  doc["desc"] = desc;

#if MAX_NOTIFY_ENABLED
  // Дублируем тревожные события в топик MAX-моста WQTT: бот пересылает
  // сообщения из этого топика в чат MAX на телефоне (уведомления без backend).
  if (event.level >= LOG_WARNING) {
    static uint32_t lastMaxNotifyMs = 0;
    uint32_t nowMs = millis();
    if (nowMs - lastMaxNotifyMs >= MAX_NOTIFY_MIN_INTERVAL_MS) {
      String notifyMsg = String(event.level == LOG_ERROR ? "[АВАРИЯ] " : "[ВНИМАНИЕ] ");
      notifyMsg += ts;
      notifyMsg += ' ';
      notifyMsg += desc;
      bool notified = false;
      if (mqttLock()) {
        notified = activeMqtt->publish(MAX_NOTIFY_TOPIC, notifyMsg.c_str());
        mqttUnlock();
      }
      if (notified) {
        lastMaxNotifyMs = nowMs; // обновляем метку только при успешной публикации
        Serial.printf("[VQTT] Alarm notified to %s: %s\n", MAX_NOTIFY_TOPIC, notifyMsg.c_str());
      }
    }
  }
#endif

  String out;
  serializeJson(doc, out);
  String topic = mqttTopicBase + "/logs/event";
  bool ok = false;
  if (mqttLock()) {
    ok = activeMqtt->publish(topic.c_str(), out.c_str());
    mqttUnlock();
  }
  if (!ok) {
    Serial.printf("[VQTT] Failed to publish single event to %s\n", topic.c_str());
  }
}

void vqtt_publishState() {
  if (!activeMqtt || !mqttConnectedNow()) {
    Serial.println("[VQTT] Not connected, skipping state");
    return;
  }
  
  DynamicJsonDocument doc(192);
  doc["state"] = (int)systemContext.currentState;
  doc["flags"] = 0;
  
  String out;
  serializeJson(doc, out);
  String topic = mqttTopicBase + "/state";
  
  bool ok = false;
  if (mqttLock()) {
    ok = activeMqtt->publish(topic.c_str(), out.c_str());
    mqttUnlock();
  }
  Serial.printf("[VQTT] Published state to %s (%d bytes): %s\n",
                topic.c_str(), out.length(), ok ? "OK" : "FAILED");
}

void vqtt_resetReconnectBackoff() {
  mqttReconnectCount = 0;
  mqttGiveupUntilMs = 0;
  reconnectIntervalMs = 8000;
  mqttConnecting = false;
  Serial.println("[VQTT] Reconnect backoff reset (call from web UI or engineer menu)");
}

#endif // ENABLE_WIFI
