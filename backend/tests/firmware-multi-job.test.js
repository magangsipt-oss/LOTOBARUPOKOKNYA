import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { FIRMWARE_MAX_BLE_TAGS, FIRMWARE_MAX_WORKERS } from '../domain/telemetry.js';

const firmwarePath = fileURLToPath(new URL('../../esp32/ELOTO_FIXED/ELOTO_FIXED.ino', import.meta.url));
const firmware = readFileSync(firmwarePath, 'utf8');
const section = (start, end) => firmware.split(start, 2)[1].split(end, 1)[0];

test('the job list state is appended so saved session state numbers stay valid', () => {
  const states = section('enum SystemState {', '};');
  // State baru hanya boleh ditambahkan di akhir; kunci pemulihan tidak pernah disimpan ke SD.
  assert.match(states, /STATE_WELCOME, STATE_GEOFENCE,[\s\S]*STATE_JOB_LIST,\s*STATE_SESSION_LOCKED\b[^,]*$/);
});

test('menu adds a job instead of an extra supervisor and KEMBALI returns to the pre-menu screen', () => {
  const menu = section('const char *menuItems[MENU_ITEM_COUNT] = {', '};');
  assert.match(menu, /"2\. TAMBAH PEKERJAAN"/);
  assert.match(menu, /"3\. TAMBAH MEKANIK"/);
  assert.match(menu, /"5\. KEMBALI"/);
  assert.doesNotMatch(menu, /TAMBAH PENGAWAS/);
  // Layar sebelum menu: daftar personel, atau DAFTAR PEKERJAAN bila ada lebih dari satu pekerjaan.
  const home = section('void openSessionHome() {', '\n}\n');
  assert.match(home, /if \(activeTeamCount\(\) > 1\) openJobList\(\);\s*else openWorkerList\(\);/);
  const menuKeys = section('} else if (selectedMenuIndex == 3) {', 'forceFullRedraw = true;');
  assert.match(menuKeys, /selectedMenuIndex == 4\) \{\s*openSessionHome\(\);/);
});

test('every supervisor tap opens a new job and only the first opens the backend session', () => {
  const tapIn = section('switch (operationalState) {', 'case STATE_MEKANIK_IN:');
  assert.match(tapIn, /bool firstSupervisor = safetyQueue\.topIndex < 0;/);
  assert.match(tapIn, /int team = findFreeTeam\(\);/);
  assert.match(tapIn, /if \(firstSupervisor\) \{[\s\S]*?"SUPERVISOR_LOCK_IN"[\s\S]*?\} else \{[\s\S]*?"SUPERVISOR_EXTRA_LOCK_IN"/);
});

test('mechanics leave in any order but only from the selected job, and its supervisor leaves last', () => {
  const tapOut = section('case STATE_MEKANIK_OUT: {', 'case STATE_WAIT_SPV_OUT: {');
  assert.match(tapOut, /if \(team != activeTeam\)/);
  assert.match(tapOut, /workerIdx == teamLeadIndex\(team\)/);
  // Tidak ada lagi urutan keluar LIFO berbasis posisi antrean.
  assert.doesNotMatch(tapOut, /safetyQueue\.topIndex/);
  const spvOut = section('case STATE_WAIT_SPV_OUT: {', 'default:');
  assert.match(spvOut, /countTeamMembers\(activeTeam\) > 1/);
});

test('only the last job supervisor sends SUPERVISOR_LOG_OUT; others return to the job list', () => {
  const spvOut = section('case STATE_WAIT_SPV_OUT: {', 'default:');
  assert.match(spvOut, /countTeamMembers\(activeTeam\) > 1\)[\s\S]*?break;[\s\S]*?completeTeamSupervisorExit\(lead, uid, card, nullptr\);/);
  const exit = section('void completeTeamSupervisorExit(int lead, const String &uid, const WorkerInfo &card, const char *statusOverride) {', '\n}\n');
  const [lastJob, otherJobs] = exit.split('// Pekerjaan lain masih di dalam');
  assert.match(lastJob, /if \(safetyQueue\.topIndex == 0\)[\s\S]*"SUPERVISOR_LOG_OUT"[\s\S]*STATE_SPV_OUT_CONFIRM/);
  assert.doesNotMatch(otherJobs, /"SUPERVISOR_LOG_OUT"/);
  assert.match(otherJobs, /"SUPERVISOR_EXTRA_LOG_OUT"/);
  assert.match(otherJobs, /openSessionHome\(\);/);
});

test('keypad navigation cannot remove tapped-in personnel or open the relay while anyone is inside', () => {
  const footer = section('void executeFooterChoice() {', '\n// Jalankan aksi tombol');
  const registered = footer.split('currentState == STATE_ALL_WORKERS_REGISTERED) {', 2)[1].split('} else if', 1)[0];
  assert.doesNotMatch(registered, /removeQueueAt/);
  assert.equal((footer.match(/if \(refuseRelayWhilePersonnelInside\(\)\) return;/g) || []).length, 2);
  assert.match(firmware, /int minCount = countTeamMechanics\(activeTeam\);/);
});

test('sessions keep jobs across reboot and resume the menu when personnel are still recorded', () => {
  assert.match(firmware, /obj\["team"\] = safetyQueue\.workers\[i\]\.team;/);
  assert.match(firmware, /safetyQueue\.workers\[idx\]\.team = constrain\(\(int\)\(obj\["team"\] \| 0\)/);
  assert.match(firmware, /else if \(safetyQueue\.topIndex >= 0\) \{[\s\S]{0,600}currentState = STATE_MENU;/);
});

test('finishing tap-in goes to the job list once more than one job is inside', () => {
  const home = section('void openHomeAfterTapIn() {', '\n}\n');
  assert.match(home, /if \(activeTeamCount\(\) > 1\) \{\s*openJobList\(\);/);
  const footer = section('void executeFooterChoice() {', '\n// Jalankan aksi tombol');
  const registered = footer.split('currentState == STATE_ALL_WORKERS_REGISTERED) {', 2)[1].split('} else if', 2).slice(0, 2).join('} else if');
  assert.match(registered, /openHomeAfterTapIn\(\);/);
  const quota = footer.split('currentState == STATE_SET_MEKANIK_COUNT) {', 2)[1].split('currentState == STATE_ALL_WORKERS_REGISTERED', 1)[0];
  assert.match(quota, /targetMekanikCount <= mekanikDiDalam\) \{\s*openHomeAfterTapIn\(\);/);
});

test('forced exit removes the job in one SD save, reports each person, and leaves the relay to final confirmation', () => {
  const approve = section('void approveForcedExit(const String &uid, const WorkerInfo &card, bool takeover) {', '\n}\n');
  assert.match(approve, /"MECHANIC_FORCED_OUT"/);
  assert.match(approve, /dropQueueEntryAt\(i\);/);
  assert.doesNotMatch(approve, /removeQueueAt\(/);
  assert.equal((approve.match(/saveSessionToSD\(\);/g) || []).length, 1);
  assert.doesNotMatch(approve, /PIN_RELAY|relayOpen\s*=|openInstallRelay/);
  assert.match(approve, /completeTeamSupervisorExit\(lead, uid, approver, status\.c_str\(\)\);/);
  const tapEvents = section('bool isTapEventName(String event) {', '\n}\n');
  for (const event of ['MECHANIC_FORCED_OUT', 'SUPERVISOR_FORCED_OUT', 'SUPERVISOR_TAKEOVER']) {
    assert.match(tapEvents, new RegExp(`"${event}"`));
  }
});

test('a full forced exit fits the live network queue instead of falling back to sessionless offline replay', () => {
  assert.match(firmware, /const UBaseType_t NETWORK_QUEUE_DEPTH = MAX_WORKERS \+ \d+;/);
  assert.match(firmware, /networkQueue = xQueueCreate\(NETWORK_QUEUE_DEPTH, sizeof\(NetworkJob\)\);/);
});

test('backend limits follow the firmware personnel and iTag capacity', () => {
  const maxWorkers = Number(firmware.match(/const uint8_t MAX_WORKERS\s*=\s*(\d+);/)[1]);
  const tagMargin = Number(firmware.match(/const uint8_t GEO_MAX_TAGS = MAX_WORKERS \+ (\d+);/)[1]);
  assert.equal(FIRMWARE_MAX_WORKERS, maxWorkers);
  assert.equal(FIRMWARE_MAX_BLE_TAGS, maxWorkers + tagMargin);
});

test('BLE snapshots for every personnel stay off the 8 KB loop stack', () => {
  const service = section('void serviceGeofence() {', '\n}\n');
  assert.match(service, /static GeoTag tags\[GEO_MAX_TAGS\];/);
  assert.doesNotMatch(service, /GeoSlotSnap slots\[/);
  const page = section('void drawGeofencePage() {', '\n}\n');
  assert.doesNotMatch(page, /GeoSlotSnap slots\[MAX_WORKERS\]/);
  const report = section('void reportBlePresence() {', '\n}\n');
  assert.doesNotMatch(report, /^\s*GeoSlotSnap slots\[/m);
});
