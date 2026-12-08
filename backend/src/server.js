/*
  Minimal backend PoC:
  - subscribes to MQTT (device/+/telemetry, device/+/alert)
  - saves telemetry/alerts to Postgres (or in-memory fallback)
  - emits realtime updates via Socket.IO
  - REST endpoints for status/history/command
  - push notifications via Expo (optional)
  - proxies log requests to ESP32 devices
*/

require('dotenv').config();
const express = require('express');
const http = require('http');
const path = require('path');
const fs = require('fs');
const cors = require('cors');
const bodyParser = require('body-parser');
const rateLimit = require('express-rate-limit');
const socketIo = require('socket.io');
const mqtt = require('mqtt');
const { httpGet } = require('./httpClient');
const notificationService = require('./notificationService');
let Expo;
let expo = null;
try {
  Expo = require('expo-server-sdk').Expo;
  // Передаём EXPO_ACCESS_TOKEN, если задан (авторизованные вызовы Expo Push API).
  expo = new Expo({ accessToken: process.env.EXPO_ACCESS_TOKEN || undefined });
} catch (err) {
  console.warn('expo-server-sdk not installed — push notifications disabled');
  expo = null;
}
const {
  getPool,
  isDbAvailable,
  initDb,
  memInsertTelemetry,
  memGetLatestTelemetry,
  memGetDevices,
  memInsertDeviceLog,
  memGetLatestDeviceLog,
  memInsertAlert,
} = require('./db');
const bcrypt = require('bcryptjs');
const jwt = require('jsonwebtoken');

const PORT = process.env.PORT || 3000;
const MQTT_BROKER = process.env.MQTT_BROKER || '';  // Must be configured via env
const MQTT_TOPIC_BASE = process.env.MQTT_TOPIC_BASE || 'watersystem';
const MQTT_CLIENT_ID = process.env.MQTT_CLIENT_ID || `watersys-backend-${Math.random().toString(16).slice(2, 10)}`;
const JWT_SECRET = process.env.JWT_SECRET || '';   // Must be configured via env
const REMOTE_ADMIN_TOKEN = process.env.REMOTE_ADMIN_TOKEN || '';
const REMOTE_REQUIRE_TOKEN = (process.env.REMOTE_REQUIRE_TOKEN || 'true') !== 'false';
// Public self-registration is DISABLED by default (production hardening).
// Set ALLOW_REGISTRATION=true explicitly only for trusted/staging environments.
const ALLOW_REGISTRATION = (process.env.ALLOW_REGISTRATION || 'false') === 'true';
const REPO_ROOT = path.join(__dirname, '..', '..');
const DOCS_APP_ROOT = path.join(REPO_ROOT, 'docs', 'app');
const DOCS_ALLOWED_FILES = new Set([
  'DOCUMENTATION_INDEX.md',
  'README.md',
  'CHANGELOG.md',
  'VERSIONING.md',
  'NTP_SYNC_IMPLEMENTATION.md',
  'PROJECT_STATUS.md',
  'docs/archive/FINAL_ANALYSIS_REPORT.md',
  'docs/ARCHITECTURE.md',
  'docs/SD_INTEGRATION.md',
  'docs/NOTIFICATIONS_SETUP_RU.md',
  'docs/POWER_LOSS_RECOVERY_RU.md',
  'docs/CLOUD_CONNECT_GUIDE_RU.md',
  'docs/PRODUCTION_RELEASE_CHECKLIST.md',
  'docs/archive/PRODUCTION_HARDENING_TRACKER.md',
  'docs/archive/PRODUCTION_READINESS_REPORT_2026-04-20.md',
  'plans/DEPLOY_INSTRUCTIONS.md',
  'plans/wifi_troubleshooting_guide.md',
  'mobile/README.md',
  'mobile/BUILD.md',
  'mobile/DEVICE_CONTROL_GUIDE.md',
  'mobile/FCM_SETUP_RU.md',
]);

const REMOTE_TARGETS = new Set(['pump1', 'pump2', 'aeration', 'ozone', 'filter', 'backwash', 'set_mode', 'reset_emergency']);


const app = express();
// Trust only the nearest proxy (1 hop) for X-Forwarded-For headers set by
// Railway/nginx/CDN. 'true' is rejected by express-rate-limit as too permissive.
app.set('trust proxy', 1);

// CORS: restrict to known origins in production
const ALLOWED_ORIGINS = process.env.ALLOWED_ORIGINS
  ? process.env.ALLOWED_ORIGINS.split(',')
  : ['http://localhost:3000', 'http://localhost:19006'];
app.use(cors({ origin: ALLOWED_ORIGINS, credentials: true }));
app.use(bodyParser.json());

// Rate limiting
const apiLimiter = rateLimit({ windowMs: 15 * 60 * 1000, max: 100, standardHeaders: true, legacyHeaders: false });
const authLimiter = rateLimit({ windowMs: 15 * 60 * 1000, max: 5, message: { error: 'Too many attempts, try again later' } });
const commandLimiter = rateLimit({ windowMs: 60 * 1000, max: 30, message: { error: 'Command rate limit exceeded' } });
app.use('/api/', apiLimiter);
app.use('/api/auth/', authLimiter);
app.use('/api/remote/command', commandLimiter);

const server = http.createServer(app);
const io = socketIo(server, { cors: { origin: ALLOWED_ORIGINS, credentials: true } });

// Simple in-memory cache for push tokens (also persisted to DB)
let pushTokensCache = new Set();
let dbReady = false;
let latestRemote = {
  topicBase: MQTT_TOPIC_BASE,
  deviceId: MQTT_TOPIC_BASE,
  status: 'unknown',
  telemetry: null,
  state: null,
  lastSeenTopic: '',
  lastSeenAt: null,
};
const emergencyActiveByDevice = new Map();

function updateRemoteSeen(topic) {
  latestRemote.lastSeenTopic = topic;
  latestRemote.lastSeenAt = new Date().toISOString();
}

function parseIncomingTopic(topic) {
  // New format used by current ESP firmware: watersystem/<kind>
  if (topic.startsWith(`${MQTT_TOPIC_BASE}/`)) {
    const kind = topic.substring(MQTT_TOPIC_BASE.length + 1);
    return { family: 'base', deviceId: MQTT_TOPIC_BASE, kind };
  }

  // Legacy PoC format: device/<id>/<kind>
  const parts = topic.split('/');
  if (parts.length >= 3 && parts[0] === 'device') {
    return { family: 'legacy', deviceId: parts[1], kind: parts[2] };
  }

  return null;
}

function remoteTokenOk(req) {
  if (!REMOTE_REQUIRE_TOKEN) return true;
  if (!REMOTE_ADMIN_TOKEN) return false;
  // Accept token ONLY from header to prevent leakage in URL logs/browser history
  const token = req.headers['x-admin-token'];
  return token && token === REMOTE_ADMIN_TOKEN;
}

function requireRemoteToken(req, res, next) {
  if (!REMOTE_REQUIRE_TOKEN) return next();
  if (!REMOTE_ADMIN_TOKEN) {
    return res.status(503).json({ error: 'REMOTE_ADMIN_TOKEN is not configured on server' });
  }
  if (!remoteTokenOk(req)) {
    return res.status(401).json({ error: 'invalid admin token' });
  }
  next();
}

async function loadPushTokens() {
  if (!isDbAvailable()) return;
  const p = getPool();
  if (!p) return;
  try {
    const r = await p.query('SELECT token FROM push_tokens');
    r.rows.forEach(r => pushTokensCache.add(r.token));
  } catch (err) {
    console.warn('[DB] Could not load push tokens:', err.message);
  }
}

// Удаляет токен устройства из кэша и БД (используется, когда Expo
// сообщает DeviceNotRegistered — устройство удалило приложение).
// Добавлено сегодня для поддержки /api/push/test и диагностики доставки.
function removePushToken(token) {
  if (pushTokensCache.delete(token)) {
    console.log(`[Push] Removed stale token from cache: ${String(token).slice(0, 40)}...`);
  }
  if (isDbAvailable()) {
    getPool().query('DELETE FROM push_tokens WHERE token=$1', [token])
      .catch(err => console.error('push delete db error', err.message));
  }
}

// Отправка push-уведомлений через Expo Push API с полной диагностикой:
// возвращает объект с количеством отправленных/ошибочных и деталями ошибок,
// а также чистит невалидные токены (DeviceNotRegistered).
// Доработано сегодня: добавлен подсчёт результатов и обработка receipts.
async function sendPushNotification(title, body, data = {}) {
  if (!expo) return { ok: false, reason: 'expo-not-setup', sent: 0, errored: 0, errors: [{ kind: 'setup', error: 'expo-server-sdk not configured' }] };

  const messages = [];
  for (let token of pushTokensCache) {
    if (!Expo.isExpoPushToken(token)) continue;
    messages.push({ to: token, sound: 'default', title, body, data });
  }
  if (messages.length === 0) return { ok: true, reason: 'no-tokens', sent: 0, errored: 0, errors: [] };

  // results накапливает статистику доставки по всем чанкам; idToToken
  // связывает ticket/receipt id с исходным токеном для очистки невалидных.
  const results = { ok: true, sent: 0, errored: 0, errors: [] };
  const idToToken = new Map();

  for (const chunk of expo.chunkPushNotifications(messages)) {
    // Отправляем пачку (chunk) и разбираем ответы (tickets).
    // Невалидные ticket/receipt ошибки учитываются и логируются.
    let tickets = [];
    try {
      tickets = await expo.sendPushNotificationsAsync(chunk);
    } catch (err) {
      console.error('[Push] sendPushNotificationsAsync error:', err.message || err);
      results.ok = false;
      results.errored += chunk.length;
      results.errors.push({ kind: 'send-error', message: err.message || String(err) });
      continue;
    }

    const pendingIds = [];
    for (let i = 0; i < tickets.length; i++) {
      const t = tickets[i];
      if (!t) continue;
      const token = (chunk[i] && chunk[i].to) || '';
      if (t.status === 'ok' && t.id) {
        idToToken.set(t.id, token);
        pendingIds.push(t.id);
      } else {
        results.errored++;
        const detail = (t.details && t.details.error) || t.message || 'unknown';
        results.errors.push({ kind: 'ticket-error', error: detail, token: token.slice(0, 40) + '...' });
        console.warn(`[Push] Ticket error for ${token.slice(0, 40)}...: ${detail}`);
        if (detail === 'DeviceNotRegistered') removePushToken(token);
      }
    }

    if (pendingIds.length > 0) {
      try {
        const receipts = await expo.getPushNotificationReceiptsAsync(pendingIds);
        for (const id of pendingIds) {
          const r = receipts[id];
          if (!r) continue;
          if (r.status === 'ok') {
            results.sent++;
          } else {
            results.errored++;
            const detail = (r.details && r.details.error) || 'unknown';
            const token = idToToken.get(id) || '';
            results.errors.push({ kind: 'receipt-error', error: detail, token: token.slice(0, 40) + '...' });
            console.warn(`[Push] Receipt error ${id}: ${detail}`);
            if (detail === 'DeviceNotRegistered') removePushToken(token);
          }
        }
      } catch (err) {
        console.error('[Push] getPushNotificationReceiptsAsync error:', err.message || err);
      }
    }
  }

  console.log(
    `[Push] "${title}": sent=${results.sent}, errored=${results.errored}` +
    (results.errors.length ? ` errors=${JSON.stringify(results.errors)}` : '')
  );
  return results;
}

// --- MQTT client ---
// MQTT broker connection
// Use the URL directly — mqtt.js handles credentials in URL natively
const mqttOpts = {
  clientId: MQTT_CLIENT_ID,
  keepalive: 120,
  reconnectPeriod: 5000,
  connectTimeout: 10000,
  clean: false,
};
// Add MQTT credentials if provided
if (process.env.MQTT_USER) mqttOpts.username = process.env.MQTT_USER;
if (process.env.MQTT_PASS) mqttOpts.password = process.env.MQTT_PASS;
// Create the MQTT client only if a broker is configured. When MQTT_BROKER is empty
// (misconfiguration/dev), use a no-op stub so startup does not crash and all existing
// client.on/subscribe/publish calls degrade gracefully instead of throwing.
let client;
if (MQTT_BROKER) {
  client = mqtt.connect(MQTT_BROKER, mqttOpts);
} else {
  console.error('[MQTT] MQTT_BROKER not configured — MQTT features disabled.');
  client = { connected: false, subscribe() {}, publish() { return false; }, on() {} };
}
client.on('connect', () => {
  console.log('MQTT connected to', MQTT_BROKER);
  console.log('Remote topic base:', MQTT_TOPIC_BASE);
  client.subscribe('device/+/telemetry');
  client.subscribe('device/+/alert');
  client.subscribe(`${MQTT_TOPIC_BASE}/#`);
  // Subscribe to logs topic explicitly (already covered by # but explicit for clarity)
  client.subscribe(`${MQTT_TOPIC_BASE}/logs`);
});
client.on('error', (err) => {
  console.error('MQTT connection error:', err.message || err);
});
client.on('close', () => {
  console.log('MQTT connection closed');
});
client.on('offline', () => {
  console.log('MQTT went offline');
});
client.on('reconnect', () => {
  console.log('MQTT reconnecting...');
});

client.on('message', async (topic, payload) => {
  try {
    metricsCounters.mqttMessages++;
    const txt = payload.toString();
    const parsed = parseIncomingTopic(topic);
    if (!parsed) return;

    const { deviceId, kind } = parsed;
    updateRemoteSeen(topic);

    let obj = null;
    // Сегодня расширено: теперь парсим JSON не только для telemetry,
    // но и для alert/state. При этом alert/state могут приходить и
    // не-JSON строками, поэтому ошибка парсинга там не фатальна (obj=null).
    if (kind === 'telemetry' || kind === 'alert' || kind === 'state') {
      try {
        obj = JSON.parse(txt);
      } catch (parseErr) {
        if (kind === 'telemetry') {
          console.warn(`[MQTT] Non-JSON telemetry from ${deviceId}:`, parseErr.message);
          return;
        }
        // alert/state могут приходить и как не-JSON; оставляем obj=null
      }
    }

    if (topic === `${MQTT_TOPIC_BASE}/status` || kind === 'status') {
      latestRemote.status = txt;
      io.emit('device_presence', { deviceId, status: txt, topic, ts: latestRemote.lastSeenAt });
      return;
    }

    if (kind === 'telemetry') {
      latestRemote.telemetry = obj;
      latestRemote.deviceId = deviceId;
      if (isDbAvailable()) {
        try {
          await getPool().query('INSERT INTO telemetry(device_id, payload) VALUES($1,$2)', [deviceId, obj]);
        } catch (dbErr) {
          console.error('[MQTT] DB insert telemetry error:', dbErr.message);
          memInsertTelemetry(deviceId, obj);
        }
      } else {
        memInsertTelemetry(deviceId, obj);
      }
      io.emit('status_update', { deviceId, payload: obj });

      const em = obj && obj.emergency ? obj.emergency : null;
      const emActive = !!(em && em.active);
      const emPrev = !!emergencyActiveByDevice.get(deviceId);
      if (emActive && !emPrev) {
        const emMessage = (em && em.message) ? String(em.message) : 'Аварийный режим на устройстве';
        await sendPushNotification(`Авария: ${deviceId}`, emMessage, { deviceId, type: 'emergency' });
        // Оповещение об аварии в Telegram (основной) и SMS (резервный)
        await notificationService.notifyEmergency(deviceId, true, emMessage, 'critical');
      }
      emergencyActiveByDevice.set(deviceId, emActive);
    } else if (kind === 'logs') {
      // Device logs published via MQTT (text payload)
      const logsText = txt;
      // Store in DB (or in-memory) for remote access
      if (isDbAvailable()) {
        try {
          await getPool().query(
            'INSERT INTO device_logs(device_id, content) VALUES($1, $2)',
            [deviceId, logsText]
          );
          // Keep only the latest 5 log entries per device (cleanup old ones)
          await getPool().query(
            `DELETE FROM device_logs WHERE device_id=$1 AND id NOT IN (
              SELECT id FROM device_logs WHERE device_id=$1 ORDER BY ts DESC LIMIT 5
            )`,
            [deviceId]
          );
        } catch (dbErr) {
          console.error('[MQTT] Failed to store device logs in DB:', dbErr.message);
          memInsertDeviceLog(deviceId, logsText);
        }
      } else {
        memInsertDeviceLog(deviceId, logsText);
      }
      io.emit('device_logs', { deviceId, logs: logsText });
    } else if (kind === 'state') {
      latestRemote.state = obj;
      latestRemote.deviceId = deviceId;
      io.emit('device_state', { deviceId, payload: obj });
    } else if (kind === 'alert') {
      if (isDbAvailable()) {
        try {
          await getPool().query('INSERT INTO alerts(device_id, type, severity, message) VALUES($1,$2,$3,$4)',
            [deviceId, obj.type || 'alert', obj.severity || 'warning', obj.message || JSON.stringify(obj)]);
        } catch (dbErr) {
          console.error('[MQTT] DB insert alert error:', dbErr.message);
          memInsertAlert(deviceId, obj.type || 'alert', obj.severity || 'warning', obj.message || JSON.stringify(obj));
        }
      } else {
        memInsertAlert(deviceId, obj.type || 'alert', obj.severity || 'warning', obj.message || JSON.stringify(obj));
      }
      io.emit('alert', { deviceId, ...obj });
      // send push (optional)
      await sendPushNotification(`Alert on ${deviceId}: ${obj.type || 'alert'}`, obj.message || 'See device', { deviceId });
      // Оповещение об аварии (Telegram + SMS). severity берём из объекта или по умолчанию.
      const alertSeverity = String(obj.severity || 'critical');
      await notificationService.notifyEmergency(deviceId, true, obj.message || `Алерт: ${obj.type || 'alert'}`, alertSeverity);
    }
  } catch (err) {
    metricsCounters.mqttErrors++;
    console.error('MQTT message handler error', err);
  }
});

// Serve static assets (firmware for OTA)
app.use('/firmware', express.static('static'));
app.use('/remote', express.static(path.join(__dirname, '..', 'public')));
app.use('/docs', express.static(DOCS_APP_ROOT));

app.get('/docs/content', async (req, res) => {
  try {
    const relPath = String(req.query.path || '').replace(/\\/g, '/');
    if (!DOCS_ALLOWED_FILES.has(relPath)) {
      return res.status(404).send('Document is not available');
    }

    const absPath = path.join(REPO_ROOT, relPath);
    const data = await fs.promises.readFile(absPath, 'utf8');
    res.setHeader('Content-Type', 'text/plain; charset=utf-8');
    return res.status(200).send(data);
  } catch (err) {
    console.error('Docs content error', err);
    return res.status(500).send('Failed to load document');
  }
});

app.get('/api/remote/config', (req, res) => {
  res.json({
    topicBase: MQTT_TOPIC_BASE,
    requireToken: REMOTE_REQUIRE_TOKEN,
  });
});

app.get('/api/remote/latest', requireRemoteToken, (req, res) => {
  res.json({
    ok: true,
    ...latestRemote,
  });
});

app.post('/api/remote/command', requireRemoteToken, (req, res) => {
  const target = String(req.body.target || '').trim();
  const value = String(req.body.value || '').trim().toLowerCase();

  if (!REMOTE_TARGETS.has(target)) {
    return res.status(400).json({ error: 'unsupported target' });
  }

  // Validate value based on target type
  const RELAY_TARGETS = new Set(['pump1', 'pump2', 'aeration', 'ozone', 'filter', 'backwash']);
  if (RELAY_TARGETS.has(target)) {
    if (value !== 'on' && value !== 'off') {
      return res.status(400).json({ error: 'value must be on/off' });
    }
  } else if (target === 'set_mode') {
    if (value !== 'manual' && value !== 'auto') {
      return res.status(400).json({ error: 'value must be manual/auto' });
    }
  } else if (target === 'reset_emergency') {
    // Any value accepted, device expects '1'
  }

  const topic = `${MQTT_TOPIC_BASE}/cmd/${target}`;
  const ok = client.publish(topic, value, { qos: 0, retain: false });
  if (!ok) {
    return res.status(500).json({ error: 'publish failed' });
  }
  metricsCounters.commands++;

  // Audit log (best-effort)
  if (isDbAvailable()) {
    getPool().query(
      'INSERT INTO audit_log(source, action, target, value, ip) VALUES($1,$2,$3,$4,$5)',
      ['remote_api', 'command', target, value, req.ip]
    ).catch(err => console.error('Audit log error', err));
  }

  res.json({ ok: true, topic, payload: value });
});

// --- REST API ---

// Prometheus-compatible metrics endpoint
let metricsCounters = { httpRequests: 0, mqttMessages: 0, mqttErrors: 0, commands: 0 };
app.use((req, res, next) => { metricsCounters.httpRequests++; next(); });

app.get('/metrics', (req, res) => {
  const uptime = process.uptime();
  const mem = process.memoryUsage();
  const lines = [
    '# HELP watersys_uptime_seconds Backend uptime in seconds',
    '# TYPE watersys_uptime_seconds gauge',
    `watersys_uptime_seconds ${uptime.toFixed(0)}`,
    '# HELP watersys_http_requests_total Total HTTP requests',
    '# TYPE watersys_http_requests_total counter',
    `watersys_http_requests_total ${metricsCounters.httpRequests}`,
    '# HELP watersys_mqtt_messages_total Total MQTT messages processed',
    '# TYPE watersys_mqtt_messages_total counter',
    `watersys_mqtt_messages_total ${metricsCounters.mqttMessages}`,
    '# HELP watersys_mqtt_errors_total Total MQTT handler errors',
    '# TYPE watersys_mqtt_errors_total counter',
    `watersys_mqtt_errors_total ${metricsCounters.mqttErrors}`,
    '# HELP watersys_commands_total Total commands sent to devices',
    '# TYPE watersys_commands_total counter',
    `watersys_commands_total ${metricsCounters.commands}`,
    '# HELP watersys_memory_rss_bytes Process RSS memory',
    '# TYPE watersys_memory_rss_bytes gauge',
    `watersys_memory_rss_bytes ${mem.rss}`,
    '# HELP watersys_memory_heap_used_bytes Heap used',
    '# TYPE watersys_memory_heap_used_bytes gauge',
    `watersys_memory_heap_used_bytes ${mem.heapUsed}`,
    '# HELP watersys_db_ready Database connection status',
    '# TYPE watersys_db_ready gauge',
    `watersys_db_ready ${dbReady ? 1 : 0}`,
    '# HELP watersys_mqtt_connected MQTT broker connection status',
    '# TYPE watersys_mqtt_connected gauge',
    `watersys_mqtt_connected ${client.connected ? 1 : 0}`,
    '# HELP watersys_push_tokens_count Registered push tokens',
    '# TYPE watersys_push_tokens_count gauge',
    `watersys_push_tokens_count ${pushTokensCache.size}`,
  ];
  res.setHeader('Content-Type', 'text/plain; version=0.0.4');
  res.send(lines.join('\n') + '\n');
});

// Liveness probe: process is up and serving requests. Always 200 if the server runs.
app.get('/api/health', (req, res) => {
  res.json({ ok: true, dbReady, docsReady: true });
});

// Readiness probe: returns OK only when the backend can actually serve telemetry
// (DB available AND MQTT broker connected). Used by orchestrators/load balancers.
app.get('/api/ready', (req, res) => {
  const mqttOk = !!(client && client.connected);
  const ready = dbReady && mqttOk;
  res.status(ready ? 200 : 503).json({ ok: ready, dbReady, mqttConnected: mqttOk });
});

// Firmware metadata (used by devices to check updates)
app.get('/api/firmware/latest', async (req, res) => {
  try {
    const fwPath = path.join(__dirname, '..', 'static', 'firmware.bin');
    const versionPath = path.join(__dirname, '..', '..', 'VERSION');
    let version = '0.3.0';
    try { version = (await fs.promises.readFile(versionPath, 'utf8')).trim(); } catch {}
    let sha256 = '';
    try {
      const crypto = require('crypto');
      const buf = await fs.promises.readFile(fwPath);
      sha256 = crypto.createHash('sha256').update(buf).digest('hex');
    } catch {}
    const url = `${req.protocol}://${req.get('host')}/firmware/firmware.bin`;
    res.json({ version, url, sha256 });
  } catch (err) {
    res.status(500).json({ error: 'Failed to read firmware info' });
  }
});

app.get('/api/devices', async (req, res) => {
  if (isDbAvailable()) {
    try {
      const r = await getPool().query("SELECT DISTINCT device_id FROM telemetry ORDER BY device_id");
      return res.json(r.rows.map(r => r.device_id));
    } catch (err) {
      console.error('[DB] Error fetching devices:', err.message);
      // Fall through to in-memory
    }
  }
  // In-memory fallback
  const devices = memGetDevices();
  res.json(devices);
});

app.get('/api/status/:deviceId', async (req, res) => {
  const deviceId = req.params.deviceId;
  let telemetry = null;

  if (isDbAvailable()) {
    try {
      const r = await getPool().query('SELECT payload, ts FROM telemetry WHERE device_id=$1 ORDER BY ts DESC LIMIT 1', [deviceId]);
      if (r.rows.length > 0) {
        telemetry = { ts: r.rows[0].ts, payload: r.rows[0].payload };
      }
    } catch (err) {
      console.error('[DB] Error fetching status:', err.message);
    }
  }

  if (!telemetry) {
    const mem = memGetLatestTelemetry(deviceId);
    if (mem) {
      telemetry = { ts: mem.ts, payload: mem.payload };
    }
  }

  if (!telemetry) return res.status(404).json({ error: 'no data' });
  res.json({ deviceId, ts: telemetry.ts, payload: telemetry.payload });
});

app.get('/api/history/:deviceId', async (req, res) => {
  const deviceId = req.params.deviceId;
  const days = Number(req.query.days || 7);
  if (isDbAvailable()) {
    try {
      const r = await getPool().query(
        'SELECT ts, payload FROM telemetry WHERE device_id=$1 AND ts >= now() - ($2::int * interval \'1 day\') ORDER BY ts ASC',
        [deviceId, days]
      );
      return res.json(r.rows.map(row => ({ ts: row.ts, ...row.payload })));
    } catch (err) {
      console.error('[DB] Error fetching history:', err.message);
    }
  }
  // In-memory fallback — return what we have
  const cutoff = Date.now() - days * 86400000;
  const entries = memGetDevices().includes(deviceId)
    ? [memGetLatestTelemetry(deviceId)].filter(Boolean).filter(e => new Date(e.ts).getTime() >= cutoff)
    : [];
  res.json(entries.map(e => ({ ts: e.ts, ...e.payload })));
});

// Aggregated history (daily averages for a metric)
app.get('/api/history-aggregate/:deviceId', async (req, res) => {
  const deviceId = req.params.deviceId;
  const days = Number(req.query.days || 7);
  const metric = req.query.metric || 'pressure';
  if (isDbAvailable()) {
    try {
      const q = `SELECT date_trunc('day', ts) AS day, avg( (payload ->> $3)::numeric ) AS avg_val FROM telemetry WHERE device_id=$1 AND ts >= now() - ($2::int * interval '1 day') GROUP BY day ORDER BY day`;
      const r = await getPool().query(q, [deviceId, days, metric]);
      return res.json(r.rows.map(row => ({ day: row.day, avg: row.avg_val })));
    } catch (err) { console.error(err); }
  }
  res.json([]);
});

// Protected: send command to device (requires JWT)
app.post('/api/command/:deviceId', authenticate, async (req, res) => {
  const deviceId = req.params.deviceId;
  const cmd = req.body;
  client.publish(`device/${deviceId}/command`, JSON.stringify(cmd));
  // Audit log (best-effort)
  if (isDbAvailable()) {
    getPool().query(
      'INSERT INTO audit_log(source, action, target, value, user_info, ip) VALUES($1,$2,$3,$4,$5,$6)',
      ['jwt_api', 'command', deviceId, JSON.stringify(cmd), req.user.email, req.ip]
    ).catch(err => console.error('Audit log error', err));
  }
  res.json({ ok: true });
});

// --- Device logs from MQTT (stored in DB or in-memory) ---
// GET /api/device-logs-db/:deviceId — returns logs published by the device via MQTT
// Always accessible (no direct connection to ESP32 needed)
app.get('/api/device-logs-db/:deviceId', async (req, res) => {
  const deviceId = req.params.deviceId;
  let content = null;
  let ts = null;

  if (isDbAvailable()) {
    try {
      const r = await getPool().query(
        'SELECT content, ts FROM device_logs WHERE device_id=$1 ORDER BY ts DESC LIMIT 1',
        [deviceId]
      );
      if (r.rows.length > 0) {
        content = r.rows[0].content;
        ts = r.rows[0].ts;
      }
    } catch (err) {
      console.error('[DB] Error fetching device logs:', err.message);
    }
  }

  if (!content) {
    const mem = memGetLatestDeviceLog(deviceId);
    if (mem) {
      content = mem.content;
      ts = mem.ts;
    }
  }

  if (!content) {
    return res.status(404).json({
      error: 'no logs',
      deviceId,
      detail: 'Device has not published logs via MQTT yet. Logs are sent every 60 seconds when the device is online.',
    });
  }

  res.json({ deviceId, content, ts });
});

// --- Device log proxy ---
// Proxies log requests from the mobile app to the ESP32 device.
// The device IP is taken from the latest telemetry payload (field "ip").
// GET /api/device-logs/:deviceId?type=events  — returns /logs.txt (event log from RAM)
// GET /api/device-logs/:deviceId?type=sd       — returns /events.log from SD card
app.get('/api/device-logs/:deviceId', async (req, res) => {
  const deviceId = req.params.deviceId;
  const logType = req.query.type || 'events'; // 'events' or 'sd'

  // Look up the device IP from the latest telemetry payload
  try {
    let payload = null;

    if (isDbAvailable()) {
      try {
        const r = await getPool().query(
          "SELECT payload FROM telemetry WHERE device_id=$1 ORDER BY ts DESC LIMIT 1",
          [deviceId]
        );
        if (r.rows.length > 0) {
          payload = r.rows[0].payload;
        }
      } catch (err) {
        console.error('[DB] Error fetching telemetry for proxy:', err.message);
      }
    }

    if (!payload) {
      const mem = memGetLatestTelemetry(deviceId);
      if (mem) {
        payload = mem.payload;
      }
    }

    if (!payload) {
      return res.status(404).json({ error: 'device not found', detail: 'no telemetry data for this device' });
    }

    const deviceIp = payload && (payload.ip || payload.device_ip);
    if (!deviceIp) {
      return res.status(404).json({
        error: 'device IP not available',
        detail: 'The device has not reported its IP address in telemetry yet. Ensure the device is online and sending data.',
      });
    }

    // Build the ESP32 URL
    let espUrl;
    if (logType === 'sd') {
      // Fetch the SD card log file
      espUrl = `http://${deviceIp}/api/sd_file?name=/events.log`;
    } else {
      // Fetch the in-memory event log (default)
      espUrl = `http://${deviceIp}/logs.txt`;
    }

    console.log(`[Proxy] Fetching logs from ${espUrl}`);
    const logData = await httpGet(espUrl, 10000);
    res.json({ deviceId, logType, content: logData });
  } catch (err) {
    console.error(`[Proxy] Error fetching logs for ${deviceId}:`, err.message);
    if (err.message && err.message.includes('ECONNREFUSED')) {
      return res.status(502).json({ error: 'device unreachable', detail: `Cannot connect to device at the reported IP. The device may be offline or on a different network.` });
    }
    if (err.message && err.message.includes('timeout')) {
      return res.status(504).json({ error: 'device timeout', detail: 'The device did not respond in time. It may be busy or unreachable.' });
    }
    res.status(502).json({ error: 'proxy error', detail: err.message });
  }
});

// Public: register Expo push token
app.post('/api/push/register', async (req, res) => {
  const { token } = req.body;
  if (!token) return res.status(400).json({ error: 'token required' });
  pushTokensCache.add(token);
  if (isDbAvailable()) {
    try {
      await getPool().query('INSERT INTO push_tokens(token) VALUES($1) ON CONFLICT (token) DO NOTHING', [token]);
    } catch (err) {
      console.error('push register db error', err);
    }
  }
  res.json({ ok: true });
});

// --- Notification channels (Telegram + SMS) ---

// Status of configured notification channels
app.get('/api/notify/status', async (req, res) => {
  try {
    const status = await notificationService.getStatus();
    res.json({ ok: true, ...status });
  } catch (err) {
    res.status(500).json({ error: 'Failed to get notification status', detail: err.message });
  }
});

// Send a test notification through both channels
app.post('/api/notify/test', async (req, res) => {
  try {
    const result = await notificationService.testChannels();
    res.json({ ok: true, ...result });
  } catch (err) {
    res.status(500).json({ error: 'Test notification failed', detail: err.message });
  }
});

// Send a test PUSH notification to all registered Expo push tokens.
// This verifies the actual FCM/Expo delivery path (unlike /api/notify/test
// which only tests Telegram/SMS/MAX channels).
// Эндпоинт добавлен сегодня для проверки реального канала FCM/Expo.
app.post('/api/push/test', async (req, res) => {
  try {
    if (!expo) {
      return res.status(503).json({ ok: false, error: 'expo-server-sdk not configured' });
    }
    const body = req.body || {};
    const result = await sendPushNotification(
      String(body.title || '🧪 Тест WatersysPro'),
      String(body.message || 'Тестовое push-уведомление. Канал доставки настроен корректно.'),
      { type: 'test', ...(body.data || {}) }
    );
    res.json({ ok: result.ok, registered: pushTokensCache.size, ...result });
  } catch (err) {
    res.status(500).json({ error: 'Test push failed', detail: err.message });
  }
});

// Report the number of registered Expo push tokens (useful for diagnostics).
// Диагностический эндпоинт добавлен сегодня: показывает, настроен ли expo,
// сколько токенов зарегистрировано и их первые 30 символов.
app.get('/api/push/status', (req, res) => {
  res.json({
    ok: true,
    configured: !!expo,
    registered: pushTokensCache.size,
    tokens: Array.from(pushTokensCache).map(t => String(t).slice(0, 30) + '...'),
  });
});

// --- AUTH: register/login + middleware ---
app.post('/api/auth/register', async (req, res) => {
  // Production hardening: public self-registration is OFF by default.
  if (!ALLOW_REGISTRATION) {
    return res.status(403).json({ error: 'registration disabled' });
  }
  if (!isDbAvailable()) {
    return res.status(503).json({ error: 'Database unavailable — registration disabled' });
  }
  const { email, password } = req.body;
  if (!email || !password) return res.status(400).json({ error: 'email+password required' });
  const hash = await bcrypt.hash(password, 10);
  try {
    const insert = await getPool().query(
      'INSERT INTO users(email, password_hash) VALUES($1,$2) RETURNING id, role',
      [email, hash]
    );
    const user = insert.rows[0];
    const token = jwt.sign({ userId: user.id, email, role: user.role }, JWT_SECRET, { expiresIn: '8h' });
    res.json({ ok: true, token });
  } catch (err) {
    console.error('register error', err);
    res.status(500).json({ error: 'db error' });
  }
});

app.post('/api/auth/login', async (req, res) => {
  if (!isDbAvailable()) {
    return res.status(503).json({ error: 'Database unavailable — login disabled' });
  }
  const { email, password } = req.body;
  if (!email || !password) return res.status(400).json({ error: 'email+password required' });
  try {
    const r = await getPool().query('SELECT id, password_hash, role FROM users WHERE email=$1', [email]);
    if (r.rows.length === 0) return res.status(401).json({ error: 'invalid credentials' });
    const u = r.rows[0];
    const ok = await bcrypt.compare(password, u.password_hash);
    if (!ok) {
      getPool().query('INSERT INTO audit_log(source, action, target, ip) VALUES($1,$2,$3,$4)',
        ['auth', 'login_failed', email, req.ip]).catch(() => {});
      return res.status(401).json({ error: 'invalid credentials' });
    }
    getPool().query('INSERT INTO audit_log(source, action, target, user_info, ip) VALUES($1,$2,$3,$4,$5)',
      ['auth', 'login_success', email, String(u.id), req.ip]).catch(() => {});
    const token = jwt.sign({ userId: u.id, email, role: u.role }, JWT_SECRET, { expiresIn: '8h' });
    res.json({ token });
  } catch (err) {
    console.error('login error', err);
    res.status(500).json({ error: 'server error' });
  }
});

function authenticate(req, res, next) {
  const h = req.headers.authorization;
  if (!h || !h.startsWith('Bearer ')) return res.status(401).json({ error: 'unauthorized' });
  const token = h.slice(7);
  try {
    const decoded = jwt.verify(token, JWT_SECRET);
    req.user = decoded;
    next();
  } catch (err) { return res.status(401).json({ error: 'invalid token' }); }
}


// --- Socket.IO ---
io.on('connection', (socket) => {
  console.log('ws client connected', socket.id);
  socket.on('disconnect', () => console.log('ws client disconnected', socket.id));
});

// Export app and server so tests can import them without starting the listener.
module.exports = { app, server };

// --- start ---
// Only auto-start when executed directly (not when imported by tests).
if (require.main === module) {
(async () => {
  try {
    await initDb();
    dbReady = true;
    await loadPushTokens();
    console.log('[DB] PostgreSQL connected and initialized');
  } catch (err) {
    dbReady = false;
    console.error('Startup warning: DB unavailable, running in degraded mode with in-memory storage', err && err.code ? err.code : err.message || err);
  }

  server.listen(PORT, () => {
    console.log(`Backend listening on http://localhost:${PORT}`);
    if (!dbReady) {
      console.log('Docs are available at /docs/, DB-dependent API may fail until PostgreSQL is up.');
        console.log('In-memory storage active — MQTT logs and telemetry will work without PostgreSQL.');
      }
    });
  })();
  }
