import test from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';

const read = path => readFileSync(fileURLToPath(new URL(path, import.meta.url)), 'utf8');
const firmware = read('../../esp32/ELOTO_FIXED/ELOTO_FIXED.ino');
const configExample = read('../../esp32/config.example.txt');
const section = (start, end) => firmware.split(start, 2)[1].split(end, 1)[0];

test('12 V battery and charger sensor modules default to GPIO 35 and 32 with a 0-25V divider', () => {
  assert.match(firmware, /int batteryAdcPin = 35;/);
  assert.match(firmware, /int chargeDetectPin = 32;/);
  assert.match(firmware, /float batteryDividerRatio = 5\.0f;/);
  assert.match(firmware, /float chargeDividerRatio = 5\.0f;/);
});

test('charger is detected from the analog +DC voltage, without the old TP4056 digital mode or pull-up', () => {
  const setup = section('void setupBatteryMonitor() {', '\n}\n');
  const service = section('void serviceBattery() {', '\n}\n');
  // Pull-up internal menggeser tegangan modul pembagi; digitalRead tidak bisa membaca ambang tegangan.
  assert.doesNotMatch(setup + service, /INPUT_PULLUP|digitalRead|chargeActiveLow/);
  assert.match(service, /chargeInputVolts = readSensorVolts\(chargeDetectPin, chargeDividerRatio\);/);
  assert.match(service, /chargeInputVolts >= threshold/);
  assert.match(setup, /if \(chargeDetectPin == batteryAdcPin\) chargeDetectPin = -1;/);
});

test('battery percent follows the Li-ion curve per cell of the 3S pack instead of a 1-cell or linear window', () => {
  assert.match(firmware, /uint8_t batteryCellCount = 3;/);
  assert.doesNotMatch(firmware, /batteryFullVolts|batteryEmptyVolts|BATTERY_FULL_V|BATTERY_EMPTY_V/);
  const service = section('void serviceBattery() {', '\n}\n');
  assert.match(service, /float cellVolts = volts \/ batteryCellCount;/);
  assert.match(service, /if \(cellVolts < 2\.5f \|\| cellVolts > 4\.5f\)/);
  assert.match(service, /liIonPercentFromCellVoltage\(batteryVoltageFiltered \/ batteryCellCount\)/);
  const curve = section('int liIonPercentFromCellVoltage(float volts) {', '\n}\n');
  assert.match(curve, /\{4\.20f, 100\}/);
  assert.match(curve, /\{3\.27f, 0\}/);
});

test('every battery setting can be changed from the SD config and is documented', () => {
  for (const key of ['BATTERY_ADC_PIN', 'BATTERY_DIVIDER', 'BATTERY_CELLS', 'CHARGE_PIN', 'CHARGE_DIVIDER', 'CHARGE_MIN_V']) {
    assert.match(firmware, new RegExp(`key == "${key}"`), `${key} parsed`);
    assert.match(configExample, new RegExp(`^# ${key}=`, 'm'), `${key} documented`);
  }
  assert.doesNotMatch(configExample, /CHARGE_ACTIVE/);
  assert.match(configExample, /3\.3 V/);
});

test('while charging the battery fill animates from the real percent up to full, like a phone charger', () => {
  const icon = section('void drawBatteryIndicator(int16_t rightX, int percent, bool charging, bool blinkOn) {', '\n}\n');
  assert.match(icon, /level \+ \(100 - level\) \* batteryChargeAnimFrame \/ BATTERY_CHARGE_ANIM_STEPS/);
  // Angka di dalam ikon tetap persen sebenarnya, bukan frame animasi.
  assert.match(icon, /String label = known \? String\(level\) : String\("--"\);/);
  const tick = section('void serviceHeaderTick() {', '\n}\n');
  assert.match(tick, /if \(batteryCharging\) \{[\s\S]*?BATTERY_CHARGE_ANIM_MS[\s\S]*?drawBatteryIndicator\(HEADER_RIGHT_EDGE, batteryPercent, true, false\);[\s\S]*?\} else \{\s*batteryChargeAnimFrame = 0;/);
});

test('the charge bolt and percent sit together in the middle of the battery body', () => {
  const icon = section('void drawBatteryIndicator(int16_t rightX, int percent, bool charging, bool blinkOn) {', '\n}\n');
  // Setinggi ikon header lain (14 px, dasar di HEADER_ICON_BOTTOM) dengan angka Font 2 agar muat.
  assert.match(icon, /const int16_t w = 34, h = 14, r = 3;/);
  assert.match(icon, /const int16_t y = HEADER_ICON_BOTTOM - h;/);
  assert.match(icon, /tft\.setTextFont\(2\);/);
  assert.match(icon, /int16_t left = x \+ \(w - \(boltSpace \+ tft\.textWidth\(label\)\)\) \/ 2;/);
  assert.match(icon, /drawChargeBolt\(left \+ boltW \/ 2, cy, HEADER_INK\);/);
  assert.match(icon, /tft\.setTextColor\(HEADER_INK\);/);
  assert.match(icon, /tft\.drawString\(label, left \+ boltSpace, cy\);/);
  // Petir tidak lagi digambar di luar badan baterai.
  assert.doesNotMatch(icon, /drawChargeBolt\(x - /);
});

test('the battery is read once at power-on so the first screen shows the percent instead of "--"', () => {
  const setup = section('void setupBatteryMonitor() {', '\n}\n');
  assert.match(setup, /serviceBattery\(\);/);
  // setupBatteryMonitor dipanggil sebelum layar pertama digambar.
  const boot = section('void setup() {', '\n}\n');
  assert.ok(boot.indexOf('setupBatteryMonitor();') < boot.indexOf('tft.init();'));
});

test('no battery voltage while the charger reads a voltage shows 0% instead of "--"', () => {
  const service = section('void serviceBattery() {', '\n}\n');
  // Status charger dihitung lebih dulu agar keputusan 0% memakai pembacaan detik yang sama.
  assert.ok(service.indexOf('chargeInputVolts = readSensorVolts(') < service.indexOf('float volts = readSensorVolts(batteryAdcPin'));
  assert.match(service, /if \(cellVolts < 2\.5f && batteryCharging\) \{\s*batteryPercent = 0;/);
  assert.match(service, /\} else if \(cellVolts < 2\.5f \|\| cellVolts > 4\.5f\) \{\s*batteryPercent = -1;/);
  // Pembacaan pertama saat menyala langsung menentukan status charger.
  assert.match(service, /if \(!chargePrimed\) \{[\s\S]*?chargeVotes = chargingNow \? 2 : 0;/);
});

test('battery fill colour follows the percent: green above 75, yellow 21-75, red at 20 or below, green while charging', () => {
  const color = section('uint16_t batteryFillColor(int level) {', '\n}\n');
  assert.match(color, /if \(level > 75\) return HEADER_HIGH;/);
  assert.match(color, /if \(level > 20\) return HEADER_MID;/);
  assert.match(color, /return HEADER_LOW;/);
  assert.match(firmware, /const uint16_t HEADER_HIGH = HEADER_CHARGE;/);
  assert.match(firmware, /const uint16_t HEADER_MID = 0xFE60;/);
  assert.match(firmware, /const uint16_t HEADER_LOW = 0xE0E3;/);
  const icon = section('void drawBatteryIndicator(int16_t rightX, int percent, bool charging, bool blinkOn) {', '\n}\n');
  assert.match(icon, /charging \? HEADER_CHARGE : batteryFillColor\(level\)/);
});

test('the Wi-Fi icon sits close to the battery, matching the spacing of the other header icons', () => {
  const wifiCx = Number(firmware.match(/drawWifiStatus\((\d+), wifiReady\)/)[1]);
  const rightEdge = Number(firmware.match(/const int16_t HEADER_RIGHT_EDGE = (\d+);/)[1]);
  const icon = section('void drawBatteryIndicator(int16_t rightX, int percent, bool charging, bool blinkOn) {', '\n}\n');
  const batteryW = Number(icon.match(/const int16_t w = (\d+), h = 14/)[1]);
  const batteryX = rightEdge - 3 - batteryW;
  // Kipas Wi-Fi jari-jari 14 px selebar 90 derajat: tepi kanan cx + 10; tanda silang sampai cx + 13.
  const gap = batteryX - (wifiCx + 10) - 1;
  assert.ok(gap >= 8 && gap <= 14, `gap ${gap}px`);
  // Area hapus Wi-Fi (cx - 14 .. cx + 15) tidak boleh menimpa area hapus baterai (mulai x - 3).
  assert.ok(wifiCx + 15 < batteryX - 3);
});

test('ADC readings drop outlier samples instead of a plain 8-sample average', () => {
  const read = section('float readSensorVolts(int pin, float dividerRatio) {', '\n}\n');
  assert.match(read, /const uint8_t SAMPLES = 16, TRIM = 4;/);
  assert.match(read, /for \(uint8_t i = TRIM; i < SAMPLES - TRIM; i\+\+\) sum \+= sorted\[i\];/);
});

test('battery percent is smoothed slowly and moves 1% at a time in one direction, so it does not flicker 30-29-27-30', () => {
  assert.match(firmware, /const float BATTERY_EMA_ALPHA = 0\.05f;/);
  assert.match(firmware, /const uint32_t BATTERY_STEP_MS = 15000;/);
  assert.match(firmware, /const int BATTERY_REVERSE_PERCENT = 5;/);
  const service = section('void serviceBattery() {', '\n}\n');
  // Rata-rata biasa selama 20 detik pertama, lalu perataan lambat.
  assert.match(service, /float alpha = max\(1\.0f \/ batterySamples, BATTERY_EMA_ALPHA\);/);
  assert.match(service, /if \(batteryPercent < 0 \|\| batterySamples <= BATTERY_SETTLE_SAMPLES\) \{\s*(\/\/[^\n]*\s*)*batteryPercent = estimate;/);
  // Tanpa charger hanya turun; saat mengisi hanya naik; arah sebaliknya hanya untuk selisih besar.
  assert.match(service, /bool against = batteryCharging \? diff < 0 : diff > 0;/);
  assert.match(service, /abs\(diff\) >= BATTERY_REVERSE_PERCENT && millis\(\) - chargeChangedAt >= BATTERY_CHARGE_SETTLE_MS\) batteryRecovering = true;/);
  assert.match(service, /\(!against \|\| batteryRecovering\) && millis\(\) - lastStepAt >= BATTERY_STEP_MS\) \{[\s\S]*?batteryPercent \+= diff > 0 \? 1 : -1;/);
  // Histeresis lama 2% yang membiarkan lompatan bolak-balik sudah tidak dipakai.
  assert.doesNotMatch(service, /abs\(percent - batteryPercent\) >= 2/);
});

test('the header clock, battery and status icons keep running during the relay countdown and card notifications', () => {
  // Hitung mundur dan notifikasi menunggu di tempat sehingga loop() berhenti; header diperbarui dari fungsi bersama.
  const tick = section('void serviceHeaderTick() {', '\n}\n');
  assert.match(tick, /updateHeaderClock\(\);\s*serviceBattery\(\);/);
  assert.match(section('void loop() {', '\n}\n'), /serviceHeaderTick\(\);/);
  const countdown = section('void runRelayCountdown(bool exitMode) {', '\n}\n');
  assert.match(countdown, /while \(millis\(\) - startTick < waitDuration\) \{[\s\S]*?serviceHeaderTick\(\);/);
  for (const fn of [
    'void displayCardNotification(String uid, String name, String role, String statusMsg, bool isSuccess) {',
    'void displayErrorCardPopup(String uid, String title, String name, String role, String sid, String bottomHint) {',
    'void displayMenuWarning(const String &title, const String &hint) {',
    'bool handleFuelmanTap(const String &uid, WorkerInfo &card) {',
  ]) {
    assert.match(section(fn, '\n}\n'), /while \(millis\(\) - startNotify < [^)]+\) \{[\s\S]*?serviceHeaderTick\(\);/, fn);
  }
  // Tegangan baterai tidak diukur saat solenoid aktif (tegangan turun sesaat dan berderau).
  assert.match(section('void serviceBattery() {', '\n}\n'), /if \(relayPulseActive\) return;/);
});

test('the header clock keeps counting power-on time and does not restart from 00:00:00 when a session starts', () => {
  const clock = section('void updateHeaderClock(bool forceRedraw) {', '\n}\n');
  assert.match(clock, /String clockText = formatPowerOnTime\(powerOnSeconds\(\)\);/);
  assert.doesNotMatch(clock, /sessionStartTime|isSessionActive/);
});
