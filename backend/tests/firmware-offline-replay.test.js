import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const firmware = readFileSync(fileURLToPath(new URL('../../esp32/ELOTO_FIXED/ELOTO_FIXED.ino', import.meta.url)), 'utf8');
const section = (start, end) => firmware.split(start, 2)[1].split(end, 1)[0];

test('offline taps are removed from the SD card only after the backend accepts them', () => {
  const upload = section('void uploadOfflineLogsSDCard() {', '\n}\n');
  assert.match(upload, /doc\["replay"\] = true;/);
  assert.match(upload, /if \(\(httpCode >= 200 && httpCode < 300\) \|\| permanentReject\) \{[\s\S]*?dropOfflineLogPrefix\(consumedBytes\)/);
});

test('a box that is not registered yet keeps its offline taps on the SD card instead of dropping them', () => {
  const upload = section('void uploadOfflineLogsSDCard() {', '\n}\n');
  // Hanya isi record yang rusak yang dibuang; 401/403/404 adalah masalah pengaturan dan dicoba lagi.
  assert.match(upload, /bool permanentReject = httpCode == 400 \|\| httpCode == 413 \|\| httpCode == 422;/);
  assert.doesNotMatch(upload, /httpCode >= 400 && httpCode < 500/);
  assert.match(upload, /if \(httpCode == 401 \|\| httpCode == 403 \|\| httpCode == 404\) \{/);
});
