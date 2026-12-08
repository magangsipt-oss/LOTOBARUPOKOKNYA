const aliases = { IDLE_READY: 'STATE_IDLE', IDLE: 'STATE_IDLE', WAIT_SPV: 'STATE_WAIT_SPV_IN', WAIT_SPV_IN: 'STATE_WAIT_SPV_IN', SET_QUOTA: 'STATE_SET_MEKANIK_COUNT', MEK_IN: 'STATE_MEKANIK_IN', LOCKED_ACTIVE: 'STATE_LOTO_LOCKED_ACTIVE', CHOOSE_ACT: 'STATE_CHOOSE_ACTION', MEK_OUT: 'STATE_MEKANIK_OUT', SPV_OUT: 'STATE_WAIT_SPV_OUT', SPV_OUT_CONFIRM: 'STATE_SPV_OUT_CONFIRM', MAINT_DONE: 'STATE_MAINTENANCE_DONE', REGISTER: 'STATE_REGISTER_RFID', WORKER_LIST: 'STATE_WORKER_LIST', WORKER_DETAIL: 'STATE_WORKER_DETAIL', RFID_DETECTED: 'STATE_RFID_DETECTED', RFID_VALID: 'STATE_RFID_VALID', MENU: 'STATE_MENU', EVENT_LOG: 'STATE_EVENT_LOG', LOGOUT_DENIED: 'STATE_LOGOUT_DENIED', STACK_STATUS: 'STATE_STACK_STATUS', SERVER_OFFLINE: 'STATE_SERVER_OFFLINE', SYSTEM_ERROR: 'STATE_SYSTEM_ERROR', INITIALIZING: 'STATE_INITIALIZING', CONNECTING: 'STATE_CONNECTING', SHOW_IP: 'STATE_SHOW_IP', SYSTEM_READY: 'STATE_SYSTEM_READY', COUNTDOWN: 'STATE_COUNTDOWN', SUPERVISOR_VALID: 'STATE_SUPERVISOR_VALID', MECHANIC_VALID: 'STATE_MECHANIC_VALID', ALL_WORKERS_REGISTERED: 'STATE_ALL_WORKERS_REGISTERED', LOGOUT_SUCCESS: 'STATE_LOGOUT_SUCCESS', ALL_WORKERS_OUT: 'STATE_ALL_WORKERS_OUT', UNLOCKING: 'STATE_UNLOCKING', SYSTEM_READY_FINAL: 'STATE_SYSTEM_READY_FINAL', WELCOME: 'STATE_WELCOME', BOOT_IP: 'STATE_BOOT_IP', START_CONFIRM: 'STATE_START_CONFIRM', MEKANIK_IN: 'STATE_MEKANIK_IN', MEKANIK_OUT: 'STATE_MEKANIK_OUT', REGISTER_RFID: 'STATE_REGISTER_RFID' };
export const TELEMETRY_ONLINE_WINDOW_SECONDS = 90;
export const normalizeState = state => aliases[state] || (state.startsWith('STATE_') ? state : `STATE_${state}`);
const normalizedEvent = event => String(event || '').trim().toUpperCase();
// Batas firmware ELOTO_FIXED.ino: MAX_WORKERS personel di satu unit untuk semua pekerjaan,
// dan GEO_MAX_TAGS = MAX_WORKERS + 14 iTag (iTag personel plus iTag asing di sekitar).
export const FIRMWARE_MAX_WORKERS = 50;
export const FIRMWARE_MAX_BLE_TAGS = FIRMWARE_MAX_WORKERS + 14;
// Reset paksa: personel yang dikeluarkan pengawas tercatat keluar; pengawas yang mengambil alih
// pekerjaan tercatat masuk, lalu keluar lewat SUPERVISOR_LOG_OUT / SUPERVISOR_EXTRA_LOG_OUT.
export const TAP_IN_EVENTS = Object.freeze(['SUPERVISOR_LOCK_IN', 'SUPERVISOR_EXTRA_LOCK_IN', 'MECHANIC_LOG_IN', 'REFUEL_START', 'SUPERVISOR_TAKEOVER']);
export const TAP_OUT_EVENTS = Object.freeze(['SUPERVISOR_LOG_OUT', 'SUPERVISOR_EXTRA_LOG_OUT', 'MECHANIC_LOG_OUT', 'REFUEL_END', 'MECHANIC_FORCED_OUT', 'SUPERVISOR_FORCED_OUT']);
export const eventType = event => TAP_IN_EVENTS.includes(normalizedEvent(event)) ? 'IN' : TAP_OUT_EVENTS.includes(normalizedEvent(event)) ? 'OUT' : 'CHECK';
export const isTap = event => eventType(event) !== 'CHECK';
// Event offline membawa waktu kejadian asli dari box (epoch detik UTC). Nilai yang tidak
// wajar diabaikan, sehingga record tetap tersimpan dengan waktu terima server seperti dulu.
export const REPLAY_MAX_AGE_SECONDS = 366 * 24 * 60 * 60;
export const REPLAY_MAX_FUTURE_SECONDS = 300;
export function replayOccurredAt(body, nowMs = Date.now()) {
  if (!body?.replay || !Number.isSafeInteger(body.occurred_at)) return null;
  const now = Math.floor(nowMs / 1000);
  if (body.occurred_at > now + REPLAY_MAX_FUTURE_SECONDS) return null;
  if (body.occurred_at < now - REPLAY_MAX_AGE_SECONDS) return null;
  return body.occurred_at;
}
export function validateTelemetry(body) {
  const invalid = message => { throw Object.assign(new Error(message), { status: 400 }); };
  if (!body || typeof body !== 'object' || Array.isArray(body)) invalid('Invalid telemetry');

  // Retries must retain the device's event identity for deduplication.
  if (typeof body.event_id !== 'string' || !/^[A-Za-z0-9_.-]{1,100}$/.test(body.event_id)) invalid('Invalid event_id');

  for (const [key, max] of [['event',100],['uid',50],['state',50],['ip',50],['ssid',100],['lcd0',100],['lcd1',100],['supervisor_uid',50],['active_fuelman',100]]) {
    if (body[key] != null && (typeof body[key] !== 'string' || body[key].length > max)) invalid(`Invalid ${key}`);
  }
  for (const [key,max] of [['lat',90],['lng',180]]) if (body[key] != null && (typeof body[key] !== 'number' || !Number.isFinite(body[key]) || Math.abs(body[key]) > max)) invalid(`Invalid ${key}`);
  for (const key of ['gps_fix','relay_open','is_online','replay','sd_card_ok','sd_sync_ok','ble_scan_ok','session_active','refuel_toggle']) if (body[key] != null && ![true,false,0,1].includes(body[key])) invalid(`Invalid ${key}`);
  for (const key of ['sd_user_count','ble_tag_count','mechanics_tapped']) if (body[key] != null && (!Number.isSafeInteger(body[key]) || body[key] < 0)) invalid(`Invalid ${key}`);
  if (body.session_elapsed_ms != null && (!Number.isSafeInteger(body.session_elapsed_ms) || body.session_elapsed_ms < 0)) invalid('Invalid session_elapsed_ms');
  if (body.ble_tag_count > FIRMWARE_MAX_BLE_TAGS) invalid('Invalid ble_tag_count');
  if (body.mechanics_tapped > FIRMWARE_MAX_WORKERS) invalid('Invalid mechanics_tapped');
  if (body.gps_fix && (body.lat == null || body.lng == null)) invalid('GPS fix requires lat and lng');
  if (body.queue != null && (!Array.isArray(body.queue) || body.queue.length > 100 || body.queue.some(x => !x || typeof x.uid !== 'string' || x.uid.length > 50 || typeof x.name !== 'string' || x.name.length > 100 || typeof x.role !== 'string' || x.role.length > 50))) invalid('Invalid queue');
  if (body.uptime_ms != null && (!Number.isSafeInteger(body.uptime_ms) || body.uptime_ms < 0)) invalid('Invalid uptime');
  return body;
}
