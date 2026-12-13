import 'dotenv/config';
import crypto from 'crypto';
import express from 'express';
import helmet from 'helmet';
import { rateLimit, ipKeyGenerator } from 'express-rate-limit';
import path from 'path';
import { fileURLToPath } from 'url';
import webpush from 'web-push';
import pkg from 'pg';

const { Pool } = pkg;
const __filename = fileURLToPath(import.meta.url);
const __dirname = path.dirname(__filename);
const PORT = Number.parseInt(process.env.PORT || '3000', 10);
const HOST = process.env.HOST || '127.0.0.1';
const KNOWN_DEVICES = ['arduino-a'];
const STALE_MARGIN_S = 10 * 60;
const LATE_EVENT_S = 30 * 60;
const MAX_EVENT_DAYS = 30;
const MAX_BODY_SIZE = '16kb';
const MAX_EVENTS_PER_REPORT = 50;
const PUSH_ON_RAIN_END = process.env.PUSH_ON_RAIN_END !== 'false';
const NTFY_SERVER = (process.env.NTFY_SERVER || 'https://ntfy.sh').replace(/\/$/, '');
const NTFY_PUBLISH_URL = (process.env.NTFY_PUBLISH_URL || NTFY_SERVER).replace(/\/$/, '');
const NTFY_TOPIC = process.env.NTFY_TOPIC || '';
const NTFY_TOKEN = process.env.NTFY_TOKEN || '';
const NTFY_ADMIN_TOPIC = process.env.NTFY_ADMIN_TOPIC || '';
const DEFAULT_CONFIG = {hb: 30,ns: 18,ne: 7,};
const CONFIG_LIMITS = {hb: [5, 180],ns: [0, 23],ne: [0, 23],};

const DEVICE_ERRORS = {
  MIC: 'Mikrofon liefert keine Daten',
  SENSOR: 'Sensorfehler',
  ML: 'Fehler im ML-Modell',
  TIME: 'Uhrzeit nicht synchronisiert',
  BATTERY: 'Akku schwach',
  QUEUE: 'Ereignisspeicher war voll, Meldungen gingen verloren',
  NETWORK: 'Letzte Übertragungen sind fehlgeschlagen',
};

const UPDATE_SECRET = process.env.UPDATE_SECRET;
const DEBUG_SECRET = process.env.DEBUG_SECRET || UPDATE_SECRET;
const VAPID_PUBLIC_KEY = process.env.VAPID_PUBLIC_KEY;
const VAPID_PRIVATE_KEY = process.env.VAPID_PRIVATE_KEY;
const VAPID_SUBJECT = process.env.VAPID_SUBJECT || 'https://rainman-server.duckdns.org';

if (!UPDATE_SECRET) {
  throw new Error('UPDATE_SECRET is not configured');
}

if (!VAPID_PUBLIC_KEY || !VAPID_PRIVATE_KEY) {
  throw new Error('VAPID keys are not configured');
}

webpush.setVapidDetails(VAPID_SUBJECT, VAPID_PUBLIC_KEY, VAPID_PRIVATE_KEY);

const pool = new Pool({
  connectionString: process.env.DATABASE_URL,
});

await pool.query(`
  CREATE TABLE IF NOT EXISTS devices (
    id TEXT PRIMARY KEY,
    state TEXT,
    prob REAL,
    errors JSONB NOT NULL DEFAULT '[]',
    last_seen TIMESTAMPTZ,
    next_expected TIMESTAMPTZ,
    sleeping_until TIMESTAMPTZ,
    clock_offset_s INTEGER,
    firmware INTEGER,
    signal INTEGER,
    battery_mv INTEGER,
    stale_notified BOOLEAN NOT NULL DEFAULT FALSE,
    debug_requested_at TIMESTAMPTZ,
    config JSONB NOT NULL DEFAULT '{}',
    config_version INTEGER NOT NULL DEFAULT 1
  )
`);

await pool.query(`
  CREATE TABLE IF NOT EXISTS events (
    id SERIAL PRIMARY KEY,
    device_id TEXT NOT NULL,
    boot_id BIGINT,
    seq INTEGER,
    type TEXT NOT NULL,
    occurred_at TIMESTAMPTZ NOT NULL,
    received_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    prob REAL,
    UNIQUE (device_id, boot_id, seq)
  )
`);

await pool.query(`
  CREATE INDEX IF NOT EXISTS events_device_time_idx
  ON events (device_id, occurred_at)
`);

await pool.query(`
  CREATE TABLE IF NOT EXISTS reports (
    id SERIAL PRIMARY KEY,
    device_id TEXT NOT NULL,
    received_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    state TEXT,
    prob REAL,
    errors JSONB NOT NULL DEFAULT '[]',
    signal INTEGER,
    battery_mv INTEGER
  )
`);

await pool.query(`
  CREATE INDEX IF NOT EXISTS reports_device_time_idx
  ON reports (device_id, received_at)
`);

await pool.query(`
  CREATE TABLE IF NOT EXISTS debug_reports (
    id SERIAL PRIMARY KEY,
    device_id TEXT NOT NULL,
    received_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    data JSONB NOT NULL
  )
`);

await pool.query(`
  CREATE TABLE IF NOT EXISTS push_subscriptions (
    id SERIAL PRIMARY KEY,
    endpoint TEXT NOT NULL UNIQUE,
    p256dh TEXT NOT NULL,
    auth TEXT NOT NULL,
    created_at TIMESTAMPTZ DEFAULT NOW()
  )
`);

for (const id of KNOWN_DEVICES) {
  await pool.query('INSERT INTO devices (id) VALUES ($1) ON CONFLICT (id) DO NOTHING', [id]);
}

const app = express();

app.set('trust proxy', 'loopback');

app.use(
  helmet({
    contentSecurityPolicy: false,
  }),
);

app.use(express.json({ limit: MAX_BODY_SIZE }));
app.use(express.static(path.join(__dirname, 'public')));

function secretMatches(receivedSecret, expectedSecret) {
  if (typeof receivedSecret !== 'string') {
    return false;
  }

  const expected = crypto.createHash('sha256').update(expectedSecret).digest();
  const received = crypto.createHash('sha256').update(receivedSecret).digest();

  return crypto.timingSafeEqual(expected, received);
}

function requireSecret(secret) {
  return (req, res, next) => {
    const authorization = req.get('authorization');

    if (!authorization || !authorization.startsWith('Bearer ')) {
      return res.status(401).json({ error: 'Authentication required' });
    }

    const token = authorization.slice('Bearer '.length).trim();

    if (!secretMatches(token, secret)) {
      return res.status(401).json({ error: 'Invalid authentication' });
    }

    next();
  };
}

const authenticateBox = requireSecret(UPDATE_SECRET);
const authenticateDebug = requireSecret(DEBUG_SECRET);

const boxLimiter = rateLimit({
  windowMs: 60 * 1000,
  limit: 20,
  standardHeaders: 'draft-8',
  legacyHeaders: false,
  keyGenerator: (req) => (typeof req.body?.id === 'string' ? req.body.id : ipKeyGenerator(req.ip)),
  message: { error: 'Too many requests' },
});

function isInt(value, min, max) {
  return Number.isInteger(value) && value >= min && value <= max;
}

function isOptionalInt(value, min, max) {
  return value === undefined || isInt(value, min, max);
}

function validateReport(body) {
  if (!body || typeof body !== 'object' || Array.isArray(body)) {
    return 'Request body must be an object';
  }

  const { id, b, st, p, err, next, sleep, cv, t, fw, sig, bat, ev } = body;

  if (!KNOWN_DEVICES.includes(id)) return 'Unknown device';
  if (!isInt(b, 0, 0xffffffff)) return 'b (boot id) must be an unsigned 32-bit integer';
  if (st !== 'rain' && st !== 'dry') return 'st must be "rain" or "dry"';
  if (!isInt(p, 0, 100)) return 'p must be an integer between 0 and 100';
  if (!isInt(next, 0, 24 * 3600)) return 'next must be seconds until the next report';
  if (!isOptionalInt(sleep, 0, 24 * 3600)) return 'sleep must be seconds of deep sleep';
  if (!isOptionalInt(cv, 0, 1_000_000)) return 'cv must be an integer';
  if (!isOptionalInt(t, 0, 4_102_444_800)) return 't must be a unix time';
  if (!isOptionalInt(fw, 0, 1_000_000)) return 'fw must be an integer';
  if (!isOptionalInt(sig, 0, 99)) return 'sig must be between 0 and 99';
  if (!isOptionalInt(bat, 0, 10_000)) return 'bat must be millivolts';

  if (err !== undefined) {
    if (!Array.isArray(err) || err.length > 10) return 'err must be a short array';
    if (!err.every((code) => Object.hasOwn(DEVICE_ERRORS, code))) return 'Unknown error code in err';
  }

  if (ev !== undefined) {
    if (!Array.isArray(ev) || ev.length > MAX_EVENTS_PER_REPORT) return 'ev must be a short array';

    for (const event of ev) {
      if (!event || typeof event !== 'object') return 'Every event must be an object';
      if (!isInt(event.n, 0, 0x7fffffff)) return 'Event n must be a positive integer';
      if (!['rs', 're', 'boot'].includes(event.e)) return 'Event e must be "rs", "re" or "boot"';
      if (!isInt(event.a, 0, 7 * 24 * 3600)) return 'Event a must be its age in seconds';
      if (!isOptionalInt(event.p, 0, 100)) return 'Event p must be between 0 and 100';
    }
  }

  return null;
}

function validateConfig(config) {
  if (!config || typeof config !== 'object' || Array.isArray(config)) {
    return 'Config must be an object';
  }

  for (const [key, value] of Object.entries(config)) {
    if (!Object.hasOwn(CONFIG_LIMITS, key)) return `Unknown setting ${key}`;
    const [min, max] = CONFIG_LIMITS[key];
    if (!isInt(value, min, max)) return `${key} must be between ${min} and ${max}`;
  }

  return null;
}

async function sendPushToAll(message) {
  const result = await pool.query('SELECT id, endpoint, p256dh, auth FROM push_subscriptions');

  const payload = JSON.stringify({ url: '/', ...message });

  let sent = 0;
  let removed = 0;

  for (const subscription of result.rows) {
    try {
      await webpush.sendNotification(
        {
          endpoint: subscription.endpoint,
          keys: { p256dh: subscription.p256dh, auth: subscription.auth },
        },
        payload,
      );
      sent++;
    } catch (error) {
      if (error.statusCode === 404 || error.statusCode === 410) {
        await pool.query('DELETE FROM push_subscriptions WHERE id = $1', [subscription.id]);
        removed++;
      } else {
        console.error('Push notification failed:', error.statusCode || error.message);
      }
    }
  }

  return { sent, removed, total: result.rows.length };
}

const NTFY_STYLE = {
  rain: { tags: ['cloud_with_rain'], priority: 4 },
  'rain-late': { tags: ['cloud_with_rain'], priority: 3 },
  offline: { tags: ['warning'], priority: 3 },
};

async function sendNtfy(message, topic = NTFY_TOPIC) {
  if (!topic) return { ntfy: 'off' };

  const style = NTFY_STYLE[message.tag] || { tags: ['bell'], priority: 3 };

  const headers = { 'Content-Type': 'application/json' };
  if (NTFY_TOKEN) headers.Authorization = `Bearer ${NTFY_TOKEN}`;

  // JSON publishing, so umlauts in the title work
  const response = await fetch(NTFY_PUBLISH_URL, {
    method: 'POST',
    headers,
    body: JSON.stringify({
      topic,
      title: message.title,
      message: message.body,
      tags: style.tags,
      priority: style.priority,
      click: VAPID_SUBJECT,
    }),
    signal: AbortSignal.timeout(10_000),
  });

  if (!response.ok) {
    throw new Error(`ntfy answered ${response.status}: ${await response.text()}`);
  }

  return { ntfy: 'sent' };
}

// For everyone: rain started / ended.
function pushInBackground(message) {
  sendPushToAll(message).catch((error) => console.error('Push failed:', error));
  sendNtfy(message).catch((error) => console.error('ntfy failed:', error.message));
}

// Only for the admin: technical problems with the box.
function notifyAdmin(message) {
  console.warn(`${message.title}: ${message.body}`);
  sendNtfy(message, NTFY_ADMIN_TOPIC).catch((error) => console.error('ntfy (admin) failed:', error.message));
}

function formatTime(date) {
  return date.toLocaleTimeString('de-DE', {
    hour: '2-digit',
    minute: '2-digit',
    timeZone: 'Europe/Berlin',
  });
}

app.post('/api/report', authenticateBox, boxLimiter, async (req, res) => {
  const validationError = validateReport(req.body);

  if (validationError) {
    return res.status(400).json({ error: validationError });
  }

  const report = req.body;
  const now = new Date();
  const nowS = Math.floor(now.getTime() / 1000);

  const previous = (await pool.query('SELECT * FROM devices WHERE id = $1', [report.id])).rows[0];

  const ack = [];
  const freshRainEvents = [];
  const lateRainEvents = [];

  for (const event of report.ev || []) {
    const type = { rs: 'rain_start', re: 'rain_end', boot: 'boot' }[event.e];
    const occurredAt = new Date(now.getTime() - event.a * 1000);

    const inserted = await pool.query(
      `INSERT INTO events (device_id, boot_id, seq, type, occurred_at, prob)
       VALUES ($1, $2, $3, $4, $5, $6)
       ON CONFLICT (device_id, boot_id, seq) DO NOTHING
       RETURNING id`,
      [report.id, report.b, event.n, type, occurredAt, event.p ?? null],
    );

    ack.push(event.n);

    if (inserted.rowCount === 1 && type !== 'boot') {
      const target = event.a <= LATE_EVENT_S ? freshRainEvents : lateRainEvents;
      target.push({ type, occurredAt });
    }
  }

  const nextExpected = new Date(now.getTime() + report.next * 1000);
  const sleepingUntil = report.sleep ? new Date(now.getTime() + report.sleep * 1000) : null;
  const clockOffset = report.t ? report.t - nowS : null;

  await pool.query(
    `UPDATE devices SET
       state = $2, prob = $3, errors = $4, last_seen = $5, next_expected = $6,
       sleeping_until = $7, clock_offset_s = $8, firmware = $9, signal = $10,
       battery_mv = $11, stale_notified = FALSE
     WHERE id = $1`,
    [
      report.id,
      report.st,
      report.p,
      JSON.stringify(report.err || []),
      now,
      nextExpected,
      sleepingUntil,
      clockOffset,
      report.fw ?? null,
      report.sig ?? null,
      report.bat ?? null,
    ],
  );

  await pool.query(
    `INSERT INTO reports (device_id, received_at, state, prob, errors, signal, battery_mv)
     VALUES ($1, $2, $3, $4, $5, $6, $7)`,
    [report.id, now, report.st, report.p, JSON.stringify(report.err || []), report.sig ?? null, report.bat ?? null],
  );

  if (previous?.stale_notified) {
    await pool.query(
      `INSERT INTO events (device_id, type, occurred_at) VALUES ($1, 'online', $2)`,
      [report.id, now],
    );
  }

  const answer = { ok: true, now: nowS, ack };

  if (previous?.debug_requested_at) {
    answer.dbg = 1;
  }

  const config = { ...DEFAULT_CONFIG, ...(previous?.config || {}) };
  const configVersion = previous?.config_version ?? 1;

  if (report.cv !== configVersion) {
    answer.cfg = config;
    answer.cv = configVersion;
  }

  res.json(answer);

  const lastFresh = freshRainEvents.at(-1);

  if (lastFresh?.type === 'rain_start') {
    pushInBackground({
      title: 'Rainman: Es regnet',
      body: `Regen erkannt um ${formatTime(lastFresh.occurredAt)} Uhr.`,
      tag: 'rain',
    });
  } else if (lastFresh?.type === 'rain_end' && PUSH_ON_RAIN_END) {
    pushInBackground({
      title: 'Rainman: Regen vorbei',
      body: `Seit ${formatTime(lastFresh.occurredAt)} Uhr ist es wieder trocken.`,
      tag: 'rain',
    });
  }

  if (lateRainEvents.length > 0) {
    const starts = lateRainEvents.filter((event) => event.type === 'rain_start');
    const first = starts[0] || lateRainEvents[0];
    pushInBackground({
      title: 'Rainman: Verspätete Meldung',
      body: `Die Box hat nachträglich Regen gemeldet (ab ${formatTime(first.occurredAt)} Uhr).`,
      tag: 'rain-late',
    });
  }
});

app.post('/api/debug-report', authenticateBox, boxLimiter, async (req, res) => {
  const { id } = req.body || {};

  if (!KNOWN_DEVICES.includes(id)) {
    return res.status(400).json({ error: 'Unknown device' });
  }

  await pool.query('INSERT INTO debug_reports (device_id, data) VALUES ($1, $2)', [
    id,
    JSON.stringify(req.body),
  ]);

  await pool.query('UPDATE devices SET debug_requested_at = NULL WHERE id = $1', [id]);

  res.json({ ok: true });
});

function describeDevice(row, now = new Date()) {
  const lastSeen = row.last_seen ? new Date(row.last_seen) : null;
  const nextExpected = row.next_expected ? new Date(row.next_expected) : null;
  const sleepingUntil = row.sleeping_until ? new Date(row.sleeping_until) : null;

  let connection = 'never';

  if (lastSeen) {
    if (nextExpected && now.getTime() > nextExpected.getTime() + STALE_MARGIN_S * 1000) {
      connection = 'stale';
    } else if (sleepingUntil && now < sleepingUntil) {
      connection = 'sleeping';
    } else {
      connection = 'ok';
    }
  }

  return {
    id: row.id,
    state: row.state,
    prob: row.prob,
    connection,
    lastSeen,
    nextExpected,
    sleepingUntil,
    errors: (row.errors || []).map((code) => ({ code, text: DEVICE_ERRORS[code] || code })),
  };
}

app.post('/api/debug/:deviceId/request', authenticateDebug, async (req, res) => {
  const { deviceId } = req.params;

  if (!KNOWN_DEVICES.includes(deviceId)) {
    return res.status(404).json({ error: 'Device not found' });
  }

  const result = await pool.query(
    `UPDATE devices SET debug_requested_at = NOW() WHERE id = $1 RETURNING *`,
    [deviceId],
  );

  const device = describeDevice(result.rows[0]);

  res.json({
    ok: true,
    message:
      'Debug-Bericht angefordert. Die Box schickt ihn bei ihrer nächsten Meldung mit.',
    expectedAt: device.sleepingUntil || device.nextExpected,
  });
});

app.get('/api/debug/:deviceId', authenticateDebug, async (req, res) => {
  const { deviceId } = req.params;

  if (!KNOWN_DEVICES.includes(deviceId)) {
    return res.status(404).json({ error: 'Device not found' });
  }

  const now = new Date();

  const device = (await pool.query('SELECT * FROM devices WHERE id = $1', [deviceId])).rows[0];

  const lastDebug = (
    await pool.query(
      `SELECT received_at, data FROM debug_reports
       WHERE device_id = $1 ORDER BY received_at DESC LIMIT 1`,
      [deviceId],
    )
  ).rows[0];

  const stats = (
    await pool.query(
      `SELECT
         COUNT(*)::int AS reports,
         ROUND(AVG(prob)::numeric, 1)::float AS avg_prob,
         MAX(prob)::float AS max_prob,
         COUNT(*) FILTER (WHERE state = 'rain')::int AS rain_reports,
         ROUND(AVG(signal)::numeric, 1)::float AS avg_signal
       FROM reports
       WHERE device_id = $1 AND received_at > NOW() - INTERVAL '24 hours'`,
      [deviceId],
    )
  ).rows[0];

  const rainEvents = (
    await pool.query(
      `SELECT COUNT(*) FILTER (WHERE type = 'rain_start')::int AS rain_starts,
              COUNT(*) FILTER (WHERE type = 'boot')::int AS reboots
       FROM events
       WHERE device_id = $1 AND occurred_at > NOW() - INTERVAL '24 hours'`,
      [deviceId],
    )
  ).rows[0];

  let debugAnalysis = null;

  if (lastDebug) {
    const data = lastDebug.data;
    const receivedS = Math.floor(new Date(lastDebug.received_at).getTime() / 1000);
    const ml = data.ml || {};

    debugAnalysis = {
      reportAgeS: Math.floor(now.getTime() / 1000) - receivedS,
      // positive = box clock is ahead of the server
      clockOffsetS: Number.isInteger(data.time?.unix) ? data.time.unix - receivedS : null,
      // how much the time filter changed the raw model output
      filterEffect:
        typeof ml.raw === 'number' && typeof ml.filtered === 'number'
          ? Number((ml.filtered - ml.raw).toFixed(3))
          : null,
      // distance of the filtered value to the switching thresholds
      distanceToSwitch:
        typeof ml.filtered === 'number' && typeof ml.thrOn === 'number' && typeof ml.thrOff === 'number'
          ? data.decision?.state === 'rain'
            ? Number((ml.filtered - ml.thrOff).toFixed(3))
            : Number((ml.thrOn - ml.filtered).toFixed(3))
          : null,
    };
  }

  res.json({
    serverTime: now,
    device: {
      ...describeDevice(device, now),
      clockOffsetS: device.clock_offset_s,
      firmware: device.firmware,
      signal: device.signal,
      batteryMv: device.battery_mv,
      config: { ...DEFAULT_CONFIG, ...device.config },
      configVersion: device.config_version,
    },
    debugRequestPending: device.debug_requested_at !== null,
    debugRequestedAt: device.debug_requested_at,
    last24h: { ...stats, ...rainEvents },
    lastDebugReport: lastDebug ? { receivedAt: lastDebug.received_at, ...lastDebug.data } : null,
    analysis: debugAnalysis,
  });
});

app.put('/api/config/:deviceId', authenticateDebug, async (req, res) => {
  const { deviceId } = req.params;

  if (!KNOWN_DEVICES.includes(deviceId)) {
    return res.status(404).json({ error: 'Device not found' });
  }

  const validationError = validateConfig(req.body);

  if (validationError) {
    return res.status(400).json({ error: validationError });
  }

  const result = await pool.query(
    `UPDATE devices
     SET config = config || $2::jsonb, config_version = config_version + 1
     WHERE id = $1
     RETURNING config, config_version`,
    [deviceId, JSON.stringify(req.body)],
  );

  res.json({
    ok: true,
    config: { ...DEFAULT_CONFIG, ...result.rows[0].config },
    configVersion: result.rows[0].config_version,
    note: 'Die Box übernimmt die Einstellungen bei ihrer nächsten Meldung.',
  });
});

app.post('/api/push/test', authenticateDebug, async (req, res) => {
  const message = {
    title: 'Rainman-Test',
    body: 'Benachrichtigungen funktionieren auf diesem Gerät.',
    tag: 'rainman-test',
  };

  const result = await sendPushToAll(message);

  let ntfy;
  try {
    ntfy = (await sendNtfy(message)).ntfy;
  } catch (error) {
    ntfy = `error: ${error.message}`;
  }

  res.json({ ok: true, ...result, ntfy });
});

app.get('/api/status', async (req, res) => {
  const result = await pool.query('SELECT * FROM devices WHERE id = ANY($1) ORDER BY id', [
    KNOWN_DEVICES,
  ]);

  res.json({
    serverTime: new Date(),
    devices: result.rows.map((row) => describeDevice(row)),
  });
});

app.get('/api/events/:deviceId', async (req, res) => {
  const { deviceId } = req.params;

  if (!KNOWN_DEVICES.includes(deviceId)) {
    return res.status(404).json({ error: 'Device not found' });
  }

  const days = Number.parseInt(req.query.days ?? '7', 10);

  if (!Number.isInteger(days) || days < 1 || days > MAX_EVENT_DAYS) {
    return res.status(400).json({ error: `days must be between 1 and ${MAX_EVENT_DAYS}` });
  }

  const result = await pool.query(
    `SELECT type, occurred_at, prob
     FROM events
     WHERE device_id = $1 AND occurred_at > NOW() - ($2 * INTERVAL '1 day')
     ORDER BY occurred_at DESC
     LIMIT 200`,
    [deviceId, days],
  );

  res.json(result.rows);
});

app.get('/api/push/ntfy', (req, res) => {
  res.json(NTFY_TOPIC ? { enabled: true, server: NTFY_SERVER, topic: NTFY_TOPIC } : { enabled: false });
});

app.get('/api/push/public-key', (req, res) => {
  res.json({ publicKey: VAPID_PUBLIC_KEY });
});

app.post('/api/push/subscribe', async (req, res) => {
  const { endpoint, keys } = req.body || {};

  if (
    typeof endpoint !== 'string' ||
    !endpoint.startsWith('https://') ||
    endpoint.length > 1000 ||
    !keys ||
    typeof keys.p256dh !== 'string' ||
    typeof keys.auth !== 'string'
  ) {
    return res.status(400).json({ error: 'Invalid push subscription' });
  }

  await pool.query(
    `INSERT INTO push_subscriptions (endpoint, p256dh, auth)
     VALUES ($1, $2, $3)
     ON CONFLICT (endpoint)
     DO UPDATE SET p256dh = EXCLUDED.p256dh, auth = EXCLUDED.auth`,
    [endpoint, keys.p256dh, keys.auth],
  );

  res.json({ ok: true });
});

app.post('/api/push/unsubscribe', async (req, res) => {
  const { endpoint } = req.body || {};

  if (typeof endpoint !== 'string') {
    return res.status(400).json({ error: 'endpoint missing' });
  }

  await pool.query('DELETE FROM push_subscriptions WHERE endpoint = $1', [endpoint]);
  res.json({ ok: true });
});

async function checkForSilentDevices() {
  const result = await pool.query(
    `UPDATE devices
     SET stale_notified = TRUE
     WHERE stale_notified = FALSE
       AND next_expected IS NOT NULL
       AND NOW() > next_expected + ($1 * INTERVAL '1 second')
     RETURNING id, last_seen`,
    [STALE_MARGIN_S],
  );

  for (const row of result.rows) {
    await pool.query(`INSERT INTO events (device_id, type, occurred_at) VALUES ($1, 'offline', NOW())`, [
      row.id,
    ]);

    notifyAdmin({
      title: 'Rainman meldet sich nicht',
      body: `Letzte Meldung um ${formatTime(new Date(row.last_seen))} Uhr. Die Anzeige ist eventuell veraltet.`,
      tag: 'offline',
    });
  }
}

setInterval(() => {
  checkForSilentDevices().catch((error) => console.error('Watchdog failed:', error));
}, 60 * 1000);

app.use((err, req, res, next) => {
  console.error(err);

  if (res.headersSent) {
    return next(err);
  }

  if (err.type === 'entity.parse.failed') {
    return res.status(400).json({ error: 'Invalid JSON' });
  }

  res.status(500).json({ error: 'Internal server error' });
});

app.listen(PORT, HOST, () => {
  console.log(`Listening on http://${HOST}:${PORT}`);
});
