import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const read = path => readFileSync(fileURLToPath(new URL(path, import.meta.url)), 'utf8');
const firmware = read('../../esp32/ELOTO_FIXED/ELOTO_FIXED.ino');
const configExample = read('../../esp32/config.example.txt');
const section = (start, end) => firmware.split(start, 2)[1].split(end, 1)[0];

test('iTag MACs are stored as 6 bytes so 64 tags x 2 copies use 2 KB less heap', () => {
  assert.match(firmware, /struct GeoTag \{ uint8_t mac\[6\]; int8_t rssi; uint32_t seen; uint32_t seenScanMs; \};/);
  assert.match(firmware, /static_assert\(sizeof\(GeoTag\) == 16/);
  const callback = section('void onResult(const NimBLEAdvertisedDevice *device) override {', '\n};\n');
  // Urutan byte tampilan (byte tertinggi dulu) sama dengan teks MAC lama "%02X:..." address[5]..[0].
  assert.match(callback, /macBytes\[6\] = \{ address\[5\], address\[4\], address\[3\], address\[2\], address\[1\], address\[0\] \}/);
  assert.match(callback, /memcmp\(macBytes, geoTags\[i\]\.mac, sizeof\(macBytes\)\) == 0/);
  assert.doesNotMatch(callback, /strcasecmp\(mac, geoTags/);
  const service = section('void serviceGeofence() {', '\n}\n');
  assert.match(service, /geoMacText\(tags\[best\]\.mac, worker\.bleMac\);/);
  assert.match(service, /geoParseMac\(worker\.bleMac, workerMac\)/);
  assert.doesNotMatch(service, /strcasecmp\(tags\[t\]\.mac/);
  // Parser manual, bukan sscanf (stack loop 8 KB, +11 KB flash).
  assert.doesNotMatch(section('bool geoParseMac(const char *text, uint8_t out[6]) {', '\n}\n'), /sscanf/);
});

test('BLE slot snapshot keeps the 10-character card UID in a 16-byte field with a 1-byte RSSI', () => {
  assert.match(firmware, /struct GeoSlotSnap \{ char mac\[18\]; char sid\[12\]; char uid\[16\]; int8_t rssi; bool present; bool pending; \};/);
  assert.match(firmware, /if \(frame\.length\(\) == 12 && validateRDM6300Checksum\(frame\)\) \{\s*String uid = frame\.substring\(0, 10\);/);
  assert.match(firmware, /slot\["rssi"\] = \(int\)slots\[i\]\.rssi;/);
});

test('every queued event name fits NetworkJob.event', () => {
  const size = Number(firmware.match(/struct NetworkJob \{\s*char event\[(\d+)\];/)[1]);
  const events = [...firmware.matchAll(/logAuditAsync\((?:[^;"]*\?\s*)?"([A-Z_]+)"(?:\s*:\s*"([A-Z_]+)")?/g)]
    .flatMap(m => [m[1], m[2]]).filter(Boolean);
  assert.ok(events.length > 20);
  const longest = events.reduce((a, b) => (b.length > a.length ? b : a));
  assert.ok(longest.length < size, `${longest} (${longest.length}) must fit event[${size}]`);
  // Semua pemanggil memakai teks tetap atau pilihan teks tetap, bukan string bebas yang bisa terpotong.
  for (const call of firmware.matchAll(/logAuditAsync\(([^,]+),/g)) {
    if (call[1].startsWith('String event')) continue;
    assert.match(call[1], /"/, `logAuditAsync(${call[1]}, ...) uses a literal event`);
  }
});

test('BLE free-heap threshold defaults to 34 KB, keeps the largest-block guard, and is tunable from SD', () => {
  assert.match(firmware, /^uint32_t BLE_INIT_MIN_FREE_HEAP = 34000;/m);
  assert.match(firmware, /^const uint32_t BLE_INIT_MIN_BLOCK = 9000;/m);
  assert.match(firmware, /key == "BLE_MIN_FREE_HEAP"\) \{\s*long bytes = value\.toInt\(\);\s*if \(bytes >= 24000 && bytes <= 60000\)/);
  assert.match(configExample, /^# BLE_MIN_FREE_HEAP=34000$/m);
});

test('HEAP_DEBUG=1 logs heap, largest block, minimum and stack margins every 10 s without touching deleted tasks', () => {
  assert.match(firmware, /key == "HEAP_DEBUG"\) \{\s*heapDebugEnabled = /);
  const debug = section('void serviceHeapDebug() {', '\n}\n');
  assert.match(debug, /if \(!heapDebugEnabled \|\| uint32_t\(millis\(\) - lastAt\) < 10000\) return;/);
  assert.match(debug, /ESP\.getMinFreeHeap\(\)/);
  // Task BLE bisa dihapus saat HTTPS: sisa stack-nya dilaporkan task itu sendiri, bukan dibaca lewat handle.
  assert.doesNotMatch(debug, /geoTaskHandle/);
  assert.match(firmware, /bleTaskStackFree = \(int32_t\)\(uxTaskGetStackHighWaterMark\(NULL\)/);
  assert.match(firmware, /"NetworkTask", 14336, NULL, 1, &networkTaskHandle, 0\)/);
  // Dipanggil dari tick header per detik (loop dan layar tunggu seperti hitung mundur).
  assert.match(section('void serviceHeaderTick() {', '\n}\n'), /serviceBattery\(\);\s*serviceHeapDebug\(\);/);
  assert.match(configExample, /^# HEAP_DEBUG=1$/m);
});
