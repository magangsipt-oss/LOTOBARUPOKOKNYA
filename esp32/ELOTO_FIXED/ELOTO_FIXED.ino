// E-LOTO integrated BLE confirmation / multi-pekerjaan / reset paksa / kunci pemulihan / shared SPI / single-owner GPS (NEW STABLE REVISION)
// Target: original dual-core ESP32 shield. See PANDUAN_ELOTO.md before upload.
#include <Arduino.h>
#include "../ServerDefaults.h"
#include "../FirmwareSafety.h"
#include "../GpsNavigation.h"
#include "../PhotoCacheIO.h"
#include <NimBLEDevice.h>
#include <freertos/queue.h>
#include <utility>
#include <math.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include "../LowMemoryTlsClient.h"
#include <WebServer.h>
#include <HTTPClient.h>
#include <time.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <FS.h>
#include <SD.h>
#include <TFT_eSPI.h>
#include <TJpg_Decoder.h>
#include <Preferences.h>
#include <esp_system.h>

// ============================================================================
// DEFINISI WARNA TEMA E-LOTO
// ============================================================================
#define ELOTO_BG          0xFFFF
#define ELOTO_HEADER      0xF800
#define ELOTO_TEXT        0x0000
#define ELOTO_MUTED       0x7BEF
#define ELOTO_ACCENT      0xF800
#define ELOTO_DARK_RED    0x8000

#undef TFT_BLACK
#undef TFT_NAVY
#undef TFT_BLUE
#undef TFT_CYAN
#undef TFT_WHITE
#undef TFT_DARKCYAN
#undef TFT_DARKGREEN

#define TFT_BLACK          ELOTO_BG
#define TFT_NAVY           ELOTO_HEADER
#define TFT_BLUE           ELOTO_ACCENT
#define TFT_CYAN           ELOTO_HEADER
#define TFT_WHITE          ELOTO_TEXT
#define TFT_DARKCYAN       ELOTO_HEADER
#define TFT_DARKGREEN      ELOTO_HEADER
#define TFT_YELLOW         ELOTO_HEADER
#define TFT_GREEN          ELOTO_HEADER
#define TFT_LIGHTGREY      ELOTO_TEXT
#define TFT_DARKGREY       ELOTO_DARK_RED

// ============================================================================
// DEFINISI TOMBOL AD KEYBOARD
// ============================================================================
#define KEY_NONE        0
#define KEY_1           1  
#define KEY_2           2  
#define KEY_3           3  
#define KEY_4           4  
#define KEY_5           5  

// ============================================================================
// KONFIGURASI PIN HARDWARE KHURSLABS ESP32 SHIELD V4
// ============================================================================
#define PIN_RELAY       25      
#define PIN_BUZZER      26      
#define RD6300_RX_PIN   14      
#define RD6300_TX_PIN   27      
#define PIN_GPS_RX      16      
#define PIN_GPS_TX      17      
#define PIN_AD_KEY      34      
#define SPI_SCK_PIN     18
#define SPI_MISO_PIN    19
#define SPI_MOSI_PIN    23
#define SD_CS_PIN       5       
#define TFT_CS_PIN      15      
#define TOUCH_CS_PIN    21      
String device_id        = "BOX-CLIENT-001"; // ID box yang terdaftar di dashboard

// ============================================================================
// KONFIGURASI JARINGAN & SERVER
// ============================================================================
String wifi_ssid        = "vivoV29";
String wifi_password    = "112233445566";
struct WifiProfile {
    String ssid;
    String password;
};
const uint8_t MAX_WIFI_PROFILES = 5;
const uint32_t WIFI_PROFILE_TIMEOUT_MS = 15000;
WifiProfile wifiProfiles[MAX_WIFI_PROFILES];
uint8_t wifiProfileCount = 0;
uint8_t nextWifiProfile = 0;
volatile uint32_t wifiAttemptStartedAt = 0;
volatile uint8_t wifiAttemptProfile = 0;
String server_host      = eloto::DEFAULT_SERVER_BASE;
const char* SERVER_PROJECT_PATH  = "";
SemaphoreHandle_t networkIoMutex = NULL;
portMUX_TYPE networkIoWaitersMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t networkIoWaiters = 0;
volatile bool bleStackInitialized = false;
// Diagnostics: who holds networkIoMutex and since when.
char networkIoOwner[48] = "";
volatile uint32_t networkIoOwnerSince = 0;
// BLE dinyalakan ulang hanya setelah jaringan diam, agar burst HTTPS cukup satu siklus deinit/init.
volatile uint32_t lastNetworkIoReleasedAt = 0;
volatile bool bleInitInProgress = false;
volatile uint32_t bleInitStartedAt = 0;
volatile bool bleHalted = false;
const uint32_t BLE_RESUME_QUIET_MS = 1500;
const uint32_t BLE_INIT_HANG_MS = 10000;
// Log lapangan: init berhasil pada free~48 KB/largest~13 KB; macet saat largest~5 KB.
// Kapasitas 50 personel menurunkan heap ~11,5 KB dari versi 20 personel (48 KB -> ~36 KB saat init BLE).
// Penyebab macet di lapangan adalah blok terbesar kecil (BLE_INIT_MIN_BLOCK), jadi batas heap bebas
// diturunkan ke 34 KB dan bisa diatur lewat config SD: BLE_MIN_FREE_HEAP=<byte>. Pantau dengan HEAP_DEBUG=1.
uint32_t BLE_INIT_MIN_FREE_HEAP = 34000;
const uint32_t BLE_INIT_MIN_BLOCK = 9000;
// Flag diagnosis heap dari config SD (HEAP_DEBUG=1). Handle hanya untuk task permanen; task BLE bisa
// dihapus kapan saja saat HTTPS, jadi sisa stack-nya dilaporkan oleh task itu sendiri.
bool heapDebugEnabled = false;
TaskHandle_t networkTaskHandle = NULL;
TaskHandle_t photoSyncTaskHandle = NULL;
volatile int32_t bleTaskStackFree = -1;

void setNetworkIoOwner(const char *owner) {
    strlcpy(networkIoOwner, owner, sizeof(networkIoOwner));
    networkIoOwnerSince = millis();
}

void deinitBleForTls();
void resumeBleScannerAfterTls();

void registerNetworkIoWaiter() {
    portENTER_CRITICAL(&networkIoWaitersMux);
    ++networkIoWaiters;
    portEXIT_CRITICAL(&networkIoWaitersMux);
}

void unregisterNetworkIoWaiter() {
    portENTER_CRITICAL(&networkIoWaitersMux);
    if (networkIoWaiters > 0) --networkIoWaiters;
    portEXIT_CRITICAL(&networkIoWaitersMux);
}

bool networkIoRequestPending() {
    portENTER_CRITICAL(&networkIoWaitersMux);
    bool pending = networkIoWaiters > 0;
    portEXIT_CRITICAL(&networkIoWaitersMux);
    return pending;
}

bool systemClockReady() {
    return time(nullptr) >= 1792121297;
}

using ElotoSecureClient = eloto::LowMemoryTlsClient;

class ServerHttpClient {
    std::unique_ptr<ElotoSecureClient> secureClient;
    HTTPClient request;
    bool networkIoHeld = false;
    SemaphoreHandle_t heldMutex = NULL;
    bool requestReady = false;
    String secureHost;

    void releaseNetworkIo() {
        if (networkIoHeld) {
            networkIoHeld = false;
            lastNetworkIoReleasedAt = millis();
            xSemaphoreGive(heldMutex);
            heldMutex = NULL;
            resumeBleScannerAfterTls();
        }
    }

public:
    ServerHttpClient() = default;

    bool begin(const String &url, uint32_t mutexWaitMs = 3000) {
        request.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
        if (!url.startsWith("https://")) return false;
        if (!systemClockReady()) {
            Serial.printf("[TLS] Request deferred until NTP is ready epoch=%ld\n", (long)time(nullptr));
            return false;
        }
        if (!networkIoMutex) {
            Serial.println("[TLS] Request deferred because BLE/network mutex is unavailable");
            return false;
        }
        registerNetworkIoWaiter();
        SemaphoreHandle_t ioMutex = networkIoMutex;
        BaseType_t mutexAcquired = xSemaphoreTake(ioMutex, pdMS_TO_TICKS(mutexWaitMs));
        unregisterNetworkIoWaiter();
        if (mutexAcquired != pdTRUE) {
            TaskHandle_t holder = xSemaphoreGetMutexHolder(ioMutex);
            Serial.printf("[TLS] Request deferred because BLE/network mutex is busy holder=%s owner=%s held_ms=%lu url=%s\n",
                holder ? pcTaskGetName(holder) : "none", networkIoOwner,
                (unsigned long)(millis() - networkIoOwnerSince), url.c_str());
            return false;
        }
        networkIoHeld = true;
        heldMutex = ioMutex;
        {
            int pathAt = url.indexOf("/api/");
            setNetworkIoOwner(pathAt >= 0 ? url.c_str() + pathAt : url.c_str());
        }
        deinitBleForTls();
        Serial.printf("[TLS] Heap after BLE pause free=%u largest=%u\n",
            (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap());
        int authorityStart = url.indexOf("://") + 3;
        int pathStart = url.indexOf('/', authorityStart);
        String authority = pathStart >= 0 ? url.substring(authorityStart, pathStart) :
            url.substring(authorityStart);
        if (authority.startsWith("[")) {
            Serial.println("[TLS] IPv6 server endpoints are not supported by the current verifier");
            releaseNetworkIo();
            return false;
        }
        int portSeparator = authority.indexOf(':');
        String host = portSeparator >= 0 ? authority.substring(0, portSeparator) : authority;
        if (host.length() == 0 || host.length() >= 64 || host.indexOf('@') >= 0) {
            Serial.println("[TLS] Invalid HTTPS authority; request refused");
            releaseNetworkIo();
            return false;
        }
        if (secureClient && !secureHost.equalsIgnoreCase(host)) {
            Serial.println("[TLS] Reusing a request client for another host is not allowed");
            releaseNetworkIo();
            return false;
        }
        if (!secureClient) {
            secureClient.reset(new (std::nothrow) ElotoSecureClient(host.c_str()));
            if (!secureClient) {
                Serial.println("[TLS] Could not allocate low-memory TLS client");
                releaseNetworkIo();
                return false;
            }
            secureHost = host;
        }
        requestReady = request.begin(*secureClient, url);
        if (!requestReady) {
            request.end();
            secureClient->stop();
            releaseNetworkIo();
            Serial.printf("[TLS] HTTPClient begin failed url=%s\n", url.c_str());
            return false;
        }
        return true;
    }

    template <typename Name, typename Value>
    void addHeader(const Name &name, const Value &value) {
        request.addHeader(name, value);
    }

    void collectHeaders(const char *headerKeys[], size_t headerKeysCount) {
        request.collectHeaders(headerKeys, headerKeysCount);
    }

    void setTimeout(uint16_t timeout) {
        if (secureClient) secureClient->setTimeout(timeout);
        request.setTimeout(timeout);
    }

    int GET() { return requestReady ? request.GET() : -1; }
    int POST(const String &payload) { return requestReady ? request.POST(payload) : -1; }
    int PATCH(const String &payload) { return requestReady ? request.PATCH(payload) : -1; }
    int getSize() { return request.getSize(); }
    String getString() { return request.getString(); }
    String header(const char *name) { return request.header(name); }
    int lastSecureError(char *buffer, size_t size) {
        return secureClient ? secureClient->lastError(buffer, size) : -1;
    }
    Stream &getStream() { return request.getStream(); }
    NetworkClient *getStreamPtr() { return request.getStreamPtr(); }
    void end() {
        if (requestReady) request.end();
        requestReady = false;
        if (secureClient) {
            secureClient->stop();
        }
        releaseNetworkIo();
    }

    ~ServerHttpClient() {
        if (requestReady) request.end();
        releaseNetworkIo();
    }
};

const uint32_t NOTIFICATION_SUCCESS_DURATION = 250;
const uint32_t NOTIFICATION_ERROR_DURATION   = 2000;
// Notifikasi tap menunggu foto pertama dari VPS selama ini, lalu menampilkannya sebentar.
const uint32_t NOTIFICATION_PHOTO_WAIT_MS    = 3500;
const uint32_t NOTIFICATION_PHOTO_SHOW_MS    = 700;
const uint16_t PHOTO_DISPLAY_SIZE            = 150;
const uint16_t PHOTO_FRAME_SIZE              = 150;
const uint32_t PHOTO_SYNC_RETRY_MS            = 3000;
// Same UID is not re-queued within this window; prevents photo GETs starving telemetry.
const uint32_t PHOTO_SYNC_REQUEST_COOLDOWN_MS = 15000;
// Setiap HTTPS mematikan BLE sementara; polling jarang menjaga BLE dan heap tetap stabil.
const uint32_t PERSONNEL_SYNC_INTERVAL_MS     = 60000;
const uint32_t COMMAND_POLL_INTERVAL_MS       = 10000;
// Selama sesi LOTO, polling dijarangkan agar BLE lebih lama memindai (tiap HTTPS menjeda BLE).
const uint32_t COMMAND_POLL_SESSION_INTERVAL_MS = 30000;
const uint32_t PHOTO_PREFETCH_INTERVAL_MS     = 600000;
const uint32_t MIN_HEAP_TO_VERIFY_CARD        = 12000;
const uint32_t MIN_HEAP_TO_POST_TELEMETRY     = 14000;

// Susun alamat dasar server API.
String getServerBaseUrl() {
    String host = server_host;
    host.trim();
    while (host.endsWith("/")) host.remove(host.length() - 1);
    if (host.length() == 0) host = eloto::DEFAULT_SERVER_BASE;
    if (host.startsWith("https://")) {
        return host + SERVER_PROJECT_PATH + "/";
    }
    return "https://" + host + SERVER_PROJECT_PATH + "/";
}

// Gabungkan alamat server dan endpoint API.
String getApiUrl(const char* endpoint) {
    return getServerBaseUrl() + "api/" + endpoint;
}

// Ambil ID perangkat untuk identitas backend.
String getDeviceId() {
    String configuredId = device_id;
    configuredId.trim();
    if (configuredId.length() > 0) return configuredId;

    String mac = WiFi.macAddress();
    mac.replace(":", "");
    mac.toUpperCase();
    return "ESP32-" + mac;
}

// Amankan ID perangkat untuk segmen URL.
String getDeviceIdPath() {
    String deviceId = getDeviceId();
    deviceId.replace(" ", "%20");
    return deviceId;
}

enum SystemState {
    STATE_BOOT_IP, STATE_IDLE, STATE_START_CONFIRM, STATE_WAIT_SPV_IN, STATE_SET_MEKANIK_COUNT, 
    STATE_MEKANIK_IN, STATE_LOTO_LOCKED_ACTIVE, STATE_CHOOSE_ACTION,       
    STATE_MEKANIK_OUT, STATE_WAIT_SPV_OUT, STATE_SPV_OUT_CONFIRM, STATE_MAINTENANCE_DONE, STATE_REGISTER_RFID,
    STATE_WORKER_LIST, STATE_WORKER_DETAIL,
    STATE_RFID_DETECTED, STATE_RFID_VALID, STATE_MENU, STATE_EVENT_LOG,
    STATE_LOGOUT_DENIED, STATE_STACK_STATUS, STATE_SERVER_OFFLINE, STATE_SYSTEM_ERROR,
    STATE_INITIALIZING, STATE_CONNECTING, STATE_SHOW_IP, STATE_SYSTEM_READY, STATE_COUNTDOWN,
    STATE_SUPERVISOR_VALID, STATE_MECHANIC_VALID, STATE_ALL_WORKERS_REGISTERED,
    STATE_LOGOUT_SUCCESS, STATE_ALL_WORKERS_OUT, STATE_UNLOCKING, STATE_SYSTEM_READY_FINAL,
    STATE_WELCOME, STATE_GEOFENCE,
    // Ditambahkan di akhir agar nilai state lama di session.json tetap sama.
    STATE_JOB_LIST,
    STATE_SESSION_LOCKED   // Kunci pemulihan; tidak pernah disimpan ke SD.
};

String stateToString(SystemState s);
// Total personel di unit untuk semua tim (pengawas + mekanik); jumlah per tim bebas.
// Ukuran JSON sesi/telemetri mengikuti isi antrean: uji heap pada perangkat dengan 50 personel
// (BLE butuh heap bebas >= BLE_INIT_MIN_FREE_HEAP). Batas teknis: topIndex bertipe int8_t.
const uint8_t MAX_WORKERS      = 50;
const uint8_t AUDIT_RING_SIZE  = 20;

struct WorkerInfo {
    String uid = ""; 
    String sid = ""; 
    String name = ""; 
    String role = "";
    bool isSpv = false; 
    bool isRegistered = false;
    bool isAssigned = true; 
    bool lookupUnavailable = false;
    bool offlineFallbackAllowed = false;
    char bleMac[18] = "";       // iTag yang terikat ke nomor BLE personel ini
    uint32_t bleBindSince = 0;  // >0: masih mencari iTag yang didekatkan saat tap
    uint8_t team = 0;           // Tim pengawas pemilik personel ini dalam sesi unit
};

// Validasi dan rapikan format SID personel.
String formatSid(String sid) {
    sid.trim();
    sid.toUpperCase();
    bool valid = sid.length() > 0 && sid.length() <= 8;
    for (uint8_t i = 0; valid && i < sid.length(); i++) {
        char c = sid.charAt(i);
        valid = isAlphaNumeric(c) || c == '_' || c == '-';
    }
    return valid ? sid : "-----";
}

String photoCacheUidBaseName(const String &uid) {
    String normalizedUid = uid;
    normalizedUid.trim();
    normalizedUid.toUpperCase();
    uint32_t hash = 2166136261UL;
    for (size_t i = 0; i < normalizedUid.length(); ++i) {
        hash = (hash ^ (uint8_t)normalizedUid[i]) * 16777619UL;
    }

    char name[9] = "U0000000";
    snprintf(name, sizeof(name), "U%07lX", (unsigned long)(hash & 0x0FFFFFFFUL));
    return String(name);
}

String photoCacheBaseName(const String &uid, const String &sid) {
    String safeSid = sid;
    safeSid.trim();
    safeSid.toUpperCase();
    bool valid = safeSid.length() > 0 && safeSid.length() <= 8;
    for (uint8_t i = 0; valid && i < safeSid.length(); ++i) {
        char c = safeSid.charAt(i);
        valid = isAlphaNumeric(c) || c == '_' || c == '-';
    }
    return valid ? safeSid : photoCacheUidBaseName(uid);
}

struct LotoQueue {
    WorkerInfo workers[MAX_WORKERS];
    int8_t topIndex = -1;
};

struct AuditEntry {
    String event = ""; String uid = ""; bool ok = false;
    unsigned long ts = 0; double lat = 0; double lon = 0;
};

struct NetworkJob {
    char event[40];    // nama event terpanjang 35 karakter; 64 slot antrean x 8 byte = hemat 512 B heap
    char uid[16];
    uint32_t epoch;    // Waktu UTC saat event terjadi; 0 bila jam belum sinkron (NTP/GPS)
    uint32_t eventMs;  // millis() saat event terjadi, untuk menghitung waktu bila jam sinkron belakangan
};
// Reset paksa mengirim satu event per personel sekaligus (sampai MAX_WORKERS) ditambah event
// pengawas. Semuanya harus muat di antrean agar terkirim langsung dan tercatat di sesi aktif;
// event yang tidak muat jatuh ke log offline dan backend mencatatnya tanpa nomor sesi.
const UBaseType_t NETWORK_QUEUE_DEPTH = MAX_WORKERS + 14;
// Nomor boot (NVS): millis() di log offline hanya berarti pada boot yang sama.
uint32_t offlineBootId = 0;
// Jaringan task boleh menunggu SD lebih lama (mis. selama relay aktif) agar event offline tidak hilang.
const uint32_t OFFLINE_LOG_SAVE_WAIT_MS = 15000;
// Lama menyala: dihitung dari daya masuk sampai daya putus. Restart tanpa daya putus (software,
// crash, watchdog, brownout) melanjutkan hitungan. Siklus sebelumnya = ketahanan baterai terakhir.
const uint32_t POWER_CHECKPOINT_MS = 60000;
uint32_t powerOnBaseS = 0;           // detik menyala dari boot sebelumnya pada siklus daya yang sama
bool lastPowerCycleKnown = false;
uint32_t lastPowerCycleS = 0;
bool lastPowerCycleBrownout = false; // ada brownout (tegangan drop) sebelum daya putus

struct PhotoSyncJob {
    char uid[16];
    char sid[52];
    bool background;
    uint8_t retries;
};
const uint8_t PHOTO_PREFETCH_MAX_RETRIES = 4;

struct PhotoSyncAttempt {
    String uid;
    uint32_t sidHash = 0;
    unsigned long attemptedAt = 0;
};

// Cache lookup dan antrean foto berbagi batas ini. Sisakan heap untuk TLS dan
// buffer Wi-Fi; seluruh pengguna tetap tersedia di SD, terpisah dari MAX_WORKERS.
const uint8_t MAX_RAM_USERS = 20;
WorkerInfo ramUserCache[MAX_RAM_USERS];
int ramUserCount = 0;
PhotoSyncAttempt photoSyncAttempts[MAX_RAM_USERS];
uint8_t photoSyncAttemptIndex = 0;
uint8_t *photoDisplayData = NULL;
size_t photoDisplaySize = 0;
String photoDisplayUid = "";
String photoDisplaySid = "";
String photoDisplayRequestedUid = "";
bool photoDisplayOnSd = false;
bool photoDisplayRendered = false;
bool photoDisplayCachePending = false;
uint8_t photoDisplayCacheAttempts = 0;
uint32_t photoDisplayReadyAt = 0;
uint32_t photoDisplayCacheAttemptAt = 0;
String photoMissingUid = "";

unsigned long sessionStartTime = 0;
bool isSessionActive = false;

String activeFuelmanUID = "";
String activeFuelmanName = "";
// Pengisian BBM: tap pertama kartu petugas BBM = masuk, tap kedua kartu yang sama = keluar.
// Tap keluar baru diterima setelah jeda ini, agar tap ganda tidak sengaja tidak langsung menutup pengisian.
const uint32_t REFUEL_MIN_TAP_OUT_MS = 60000;
uint32_t activeFuelmanSinceMs = 0;
bool activeFuelmanSinceKnown = false; // false setelah restart: waktu tap masuk tidak diketahui
// true bila simpan sesi terakhir gagal; loop() mengulang agar antrean di SD tidak tertinggal.
bool sessionSavePending   = false;
const unsigned long SESSION_SAVE_RETRY_MS = 2000;
// Reset paksa di layar TAPPING KELUAR / OTORISASI AKHIR (personel lupa tapping keluar):
// tahan OK 3 detik, lalu kartu pengawas pekerjaan terpilih, atau pengawas lain (ambil alih), di-tap.
// Hanya berlaku untuk pekerjaan yang sedang dipilih (activeTeam). Tidak disimpan ke SD (batal saat reboot).
bool forceExitArmed       = false;
unsigned long forceExitArmedAt = 0;
SystemState forceExitArmedState = STATE_MEKANIK_OUT;   // Layar saat reset paksa disiapkan.
const unsigned long FORCE_EXIT_TIMEOUT_MS = 30000;
// Penanda sesi di NVS (flash internal, tidak bergantung SD): jumlah personel tercatat di unit
// dan UID pengawas utama (agar kartunya tetap dikenali saat SD dan server tidak tersedia).
uint8_t nvsSessionCount   = 0;
String nvsLeadUid         = "";
bool nvsSessionKnown      = false;
// Kunci pemulihan: NVS mencatat personel di unit, tapi sesi di SD tidak terbaca/tidak lengkap.
bool sessionRecoveryLock  = false;
uint8_t recoveryExpectedCount = 0;
uint8_t recoveryFoundCount    = 0;
const char *recoveryReason    = "";
int8_t lastMekanikDisplayCount = -99;
int8_t initialMekanikOutCount  = -1;
bool isAddingFromMenu          = false;
bool workerListFromMenu        = false;

// Multi-pekerjaan: satu sesi unit dapat berisi beberapa pekerjaan. Tiap pekerjaan dipimpin
// satu pengawas; mekanik yang tap sesudahnya masuk ke pekerjaan itu. Saat ada lebih dari satu
// pekerjaan, layar sebelum MENU LOTO menjadi DAFTAR PEKERJAAN; pekerjaan yang dipilih menjadi
// cakupan daftar personel dan seluruh isi menu. Mekanik keluar bebas urutan, pengawas keluar
// setelah mekaniknya habis, dan relay hanya dibuka oleh pengawas pekerjaan terakhir di unit.
uint8_t activeTeam = 0;            // Pekerjaan yang sedang diisi / dikeluarkan / dilihat
bool isAddingTeam = false;         // Alur TAMBAH PEKERJAAN dari menu
uint8_t selectedJobListIndex = 0;
const uint8_t MENU_ITEM_COUNT = 5;
volatile bool needsRedraw      = true;
volatile bool forceFullRedraw  = true;
volatile bool photoAlreadyDrawn = false;
double currentLatitude    = 0;
double currentLongitude   = 0;
bool gpsHasFix            = false;
bool firstGpsFixSent      = false;
bool relayOpen            = false;
volatile bool relayPulseActive = false;
bool sdCardMounted        = false;
bool sdSyncOk             = false;
uint16_t sdUserCount       = 0;
bool exitCountdownActive  = false;
volatile bool gpsInitStarted = false;
volatile bool gpsInitDone = false;
volatile bool gpsRecoveryRunning = false;

void initGpsModule();
// Jalankan inisialisasi GPS pada task terpisah.
void gpsInitTask(void *pvParameters) {
    initGpsModule();
    gpsInitDone = true;
    vTaskDelete(NULL);
}

bool hasValidGpsFix();

QueueHandle_t networkQueue;
QueueHandle_t photoSyncQueue = NULL;
SemaphoreHandle_t sdMutex = NULL;
SemaphoreHandle_t photoSyncMutex = NULL;
SemaphoreHandle_t gpsMutex = NULL;
SemaphoreHandle_t spiBusMutex = NULL;

class SpiBusGuard {
public:
    SpiBusGuard() { configASSERT(spiBusMutex); xSemaphoreTakeRecursive(spiBusMutex, portMAX_DELAY); }
    ~SpiBusGuard() { xSemaphoreGiveRecursive(spiBusMutex); }
    SpiBusGuard(const SpiBusGuard&) = delete;
    SpiBusGuard& operator=(const SpiBusGuard&) = delete;
};

class SharedBusTft : public TFT_eSPI {
public:
#define TFT_GUARDED(method)     template<typename... A> auto method(A&&... a)         -> decltype(std::declval<TFT_eSPI&>().method(std::forward<A>(a)...)) {         SpiBusGuard guard; digitalWrite(SD_CS_PIN, HIGH); return TFT_eSPI::method(std::forward<A>(a)...); }
    TFT_GUARDED(drawArc)
    TFT_GUARDED(drawCircle)
    TFT_GUARDED(drawFastHLine)
    TFT_GUARDED(drawFastVLine)
    // Ikon header digambar ulang tiap detik; tanpa kunci ia menyela transfer SD core 0.
    TFT_GUARDED(drawLine)
    TFT_GUARDED(drawWideLine)
    TFT_GUARDED(drawPixel)
    TFT_GUARDED(drawRect)
    TFT_GUARDED(drawRoundRect)
    TFT_GUARDED(drawString)
    TFT_GUARDED(fillCircle)
    TFT_GUARDED(fillRect)
    TFT_GUARDED(fillRoundRect)
    TFT_GUARDED(fillScreen)
    TFT_GUARDED(fillTriangle)
    TFT_GUARDED(init)
    TFT_GUARDED(pushImage)
    TFT_GUARDED(setRotation)
#undef TFT_GUARDED
};

// Ambil mutex SD dan bus SPI bersama.
BaseType_t takeSd(TickType_t timeout) {
    if (!sdMutex || !spiBusMutex) return pdFALSE;
    if (relayPulseActive) return pdFALSE;
    if (xSemaphoreTake(sdMutex, timeout) != pdTRUE) return pdFALSE;
    if (relayPulseActive) {
        xSemaphoreGive(sdMutex);
        return pdFALSE;
    }
    if (xSemaphoreTakeRecursive(spiBusMutex, timeout) != pdTRUE) {
        xSemaphoreGive(sdMutex); return pdFALSE;
    }
    digitalWrite(TFT_CS_PIN, HIGH);
    digitalWrite(TOUCH_CS_PIN, HIGH);
    return pdTRUE;
}
// Lepaskan mutex SD dan bus SPI.
void giveSd() {
    digitalWrite(SD_CS_PIN, HIGH);
    xSemaphoreGiveRecursive(spiBusMutex);
    xSemaphoreGive(sdMutex);
}
SharedBusTft tft;

HardwareSerial gpsSerial(2);

enum GpsPollState { GPS_POLL_IDLE, GPS_POLL_WAITING };
GpsPollState gpsPollState = GPS_POLL_IDLE;
String gpsResponseBuffer = "";
unsigned long gpsPollStartMillis = 0;
unsigned long gpsLastPollMillis = 0;
const unsigned long GPS_POLL_INTERVAL = 1000;
const unsigned long GPS_POLL_TIMEOUT  = 1200; // Toleransi waktu respon SIM808
const unsigned long GPS_NO_RESPONSE_RECOVERY = 20000;
const unsigned long GPS_RECOVERY_COOLDOWN    = 45000;
const unsigned long GPS_FIX_MAX_AGE = 15000;
unsigned long gpsCommunicationStartedAt = 0;
bool gpsRecoveryAttempted = false;
bool gpsPowerOffDetected = false;
uint8_t gpsConsecutivePollFailures = 0;
String gpsAtResponse;
String gpsLastFixUtc;
unsigned long gpsUartBaud = 9600;
bool gpsSearchTracking = false;
unsigned long gpsSearchStartedAt = 0;

// Parameter GPS Smart Lock & Adaptive Polling
bool gpsIsLocked = false;
const float HDOP_ACCURACY_THRESHOLD = 2.5;     // Batas presisi akurat (HDOP <= 2.5)
const uint8_t MIN_SATELLITES_LOCKED = 4;       // Minimal 4 satelit untuk 3D Fix
const unsigned long GPS_LOCKED_INTERVAL = 1000; // Posisi/hilangnya fix tetap diperiksa setiap detik.
static_assert(GPS_LOCKED_INTERVAL + GPS_POLL_TIMEOUT < GPS_NO_RESPONSE_RECOVERY,
    "GPS polling must finish before communication recovery is due");

HardwareSerial rd6300Serial(1);
WebServer server(80);

SystemState currentState = STATE_BOOT_IP;
LotoQueue safetyQueue;
String supervisorUID = ""; String supervisorName = ""; String supervisorRole = "";
String lastScannedSID = "-----";
String lastScannedUID = "---";
uint8_t targetMekanikCount = 0;
uint8_t selectedWorkerIndex = 0;
uint8_t selectedMenuIndex = 0;
uint8_t selectedFooterAction = 0; // Default: 0 = DAFTAR KARTU
SystemState stateBeforeNotification = STATE_IDLE;
SystemState lastRenderedState = STATE_SYSTEM_ERROR;
// Tujuan KEMBALI dari beranda sesi (DAFTAR PERSONEL/PEKERJAAN): layar tapping terakhir bila beranda
// dibuka setelah tapping masuk selesai, MENU bila dibuka dari MENU.
SystemState homeBackState = STATE_MENU;
bool homeBackFromMenu = false;
uint8_t homeBackTeam = 0;
// Tujuan KEMBALI dari tap pengawas pertama: layar yang memulai sesi (SISTEM SIAP atau MODE OFFLINE).
SystemState sessionStartBackState = STATE_SYSTEM_READY;
int8_t lastRenderedWorkerIndex = -1;
String notificationTitle = "";
String notificationMessage = "";
String cachedQueueList = "";

AuditEntry auditRing[AUDIT_RING_SIZE];
uint8_t auditHead = 0; uint16_t auditCount = 0;

#define RD6300_BUFFER_SIZE 128
uint8_t  rd6300ByteBuffer[RD6300_BUFFER_SIZE];
uint16_t rd6300ByteCount  = 0;
unsigned long rd6300LastByteTime = 0;

unsigned long lastScanTime = 0;
unsigned long lastClockUpdateMillis = 0;
unsigned long gpsLastByteMillis = 0;
unsigned long gpsLastFixMillis = 0;
uint32_t gpsByteCount = 0;
uint32_t gpsSentenceCount = 0;
unsigned long gpsLastSerialReportMillis = 0;
unsigned long gpsDebugPrintMillis = 0;
unsigned long gpsLastValidResponseMillis = 0;
unsigned long gpsLastRecoveryMillis = 0;
uint8_t gpsSatellitesInView = 0;
uint8_t gpsSatellitesUsed = 0;
// Baterai Li-ion 3S (18650, BMS 12,6 V: penuh 12,6 V, nominal 11,1 V) dipantau dua modul sensor tegangan yang
// sama (pembagi resistor, mis. "Voltage Sensor 0-25V"): satu ke kabel merah (+) baterai, satu ke +DC input
// modul charger. Semua nilai bisa diubah di config SD. Pin -1 = sensor tidak dipakai; header menampilkan "--".
int batteryAdcPin = 35;            // GPIO ADC1 (32/35/36/39): modul sensor di + baterai
float batteryDividerRatio = 5.0f;  // Vbaterai / Vpin; modul 0-25V = (30k + 7.5k) / 7.5k = 5
uint8_t batteryCellCount = 3;      // sel Li-ion seri (3S); persen dihitung dari tegangan per sel
int chargeDetectPin = 32;          // GPIO ADC1: modul sensor di +DC input charger
float chargeDividerRatio = 5.0f;
float chargeMinVolts = 4.0f;       // +DC charger di atas ini = charger tercolok
int batteryPercent = -1;           // -1 = tidak diketahui
bool batteryCharging = false;
// Animasi isi baterai saat mengisi: frame 0 = persen sebenarnya, frame terakhir = penuh, tiap 500 ms.
const uint8_t BATTERY_CHARGE_ANIM_STEPS = 4;
const uint32_t BATTERY_CHARGE_ANIM_MS = 500;
uint8_t batteryChargeAnimFrame = 0;
bool batteryLowBlinkOn = true;     // fase kedip isi baterai lowbat, dibalik tiap detik di serviceHeaderTick()
float batteryVoltageFiltered = 0.0f;
// Di bagian datar kurva Li-ion (3,73-3,80 V/sel = 20-40%) selisih 10 mV per sel (30 mV baterai, 6 mV di pin ADC)
// sudah 3%, sedangkan derau ADC ESP32 dan lonjakan beban (Wi-Fi, SIM808, solenoid) lebih besar dari itu. Isi
// baterai sebenarnya turun 1% dalam hitungan menit, jadi tegangan dihaluskan lambat dan persen tampil bergerak
// 1% per langkah ke satu arah (turun saat tidak mengisi, naik saat mengisi), seperti indikator baterai ponsel.
const float BATTERY_EMA_ALPHA = 0.05f;        // perataan per detik, konstanta waktu ~20 detik
const uint32_t BATTERY_STEP_MS = 15000;       // persen tampil berubah paling cepat 1% tiap 15 detik
const int BATTERY_REVERSE_PERCENT = 5;        // arah sebaliknya (naik tanpa charger) butuh selisih >= 5%
const uint8_t BATTERY_SETTLE_SAMPLES = 20;    // 20 detik pertama persen mengikuti rata-rata langsung
const uint32_t BATTERY_CHARGE_SETTLE_MS = 60000;  // setelah charger dicolok/dicabut, tunggu perataan menyusul
float chargeInputVolts = 0.0f;
float batteryRawVolts = 0.0f;      // pembacaan terakhir tanpa perataan, untuk log diagnosis
float gpsHdop = 99.9f;
bool gpsHdopValid = false;
bool gpsSatellitesVisibleValid = false;
bool gpsSatellitesUsedValid = false;
uint8_t gpsCn0Max = 0;
bool gpsCn0Valid = false;
double gpsLastSerialLatitude = 0;
double gpsLastSerialLongitude = 0;

// Berlaku juga untuk pembaca jaringan saat loop sedang sibuk menggambar/menangani kartu.
bool hasValidGpsFix() {
    return gpsHasFix && millis() - gpsLastFixMillis < GPS_FIX_MAX_AGE &&
        isfinite(currentLatitude) && isfinite(currentLongitude) &&
        currentLatitude >= -90.0 && currentLatitude <= 90.0 &&
        currentLongitude >= -180.0 && currentLongitude <= 180.0 &&
        (currentLatitude != 0.0 || currentLongitude != 0.0);
}

String lastScannedRfidUID = "";
bool rfidTapArmed = true;
unsigned long lastRfidFrameMillis = 0;
// Kartu lain yang ditempel saat notifikasi tap masih tampil; diproses segera setelah notifikasi ditutup.
String pendingRfidUid = "";

String checkRfidSensor();
// Selama notifikasi tampil: kartu yang sama diabaikan, kartu berbeda menutup notifikasi agar langsung diproses.
bool notificationCardInterrupt(const String &currentUid) {
    String next = checkRfidSensor();
    if (next.length() == 0 || next.equalsIgnoreCase(currentUid)) return false;
    pendingRfidUid = next;
    return true;
}
const uint32_t RFID_REMOVAL_GAP_MS = 250;
// Tap memakai daftar personel hasil sinkron VPS bila sinkron terakhir masih sesegar ini.
volatile uint32_t lastUserSyncOkAt = 0;

bool startupSyncPending = true;
volatile bool registeredUserSyncPending = false;

bool regHasCard = false;         
String regLastUID = "";          
String regLastSID = "";          
String regLastName = "";         
String regLastRole = "";         
String regLastStatus = "";       
bool regLastSuccess = true;      

void processRfidLogic(String uid);
bool handleFuelmanTap(const String &uid, WorkerInfo &card);
String checkRfidSensor();
bool syncDatabaseToSDCard(bool syncPhotos = false);
WorkerInfo searchUserFromSDCard(String uid);
void cacheUserInRAM(const WorkerInfo &card);
bool saveOfflineLogToSDCard(String event, String uid, const String &eventId,
    uint32_t eventEpoch = 0, uint32_t eventMs = 0, uint32_t maxWaitMs = 150);
void uploadOfflineLogsSDCard();
void saveSessionToSD();
void clearSessionFromSD();
bool loadSessionFromSD();
WorkerInfo fetchCardDataAPI(String uid);
WorkerInfo lookupCardForTap(String uid);
bool deviceHasNetwork();
void rebuildCachedQueueString();
void logAuditAsync(String event, String uid);
void openInstallRelay();
void loadUsersToRAM();
void drawScreen();
extern int geoCount;
extern bool geoHealthy;
void drawTftHeader();
void drawBleBadge(bool isConnected);
void drawHeaderStatus();
void setupBatteryMonitor();
void serviceBattery();
void serviceHeaderTick();
void drawBluetoothIcon(int16_t cx, int16_t cy, uint16_t color);
void drawTftFooter(const String &leftText, const String &rightText);
void drawTftFooterSingle(const String &btnText);
void drawTftFooterTriple(const String &leftText, const String &midText, const String &rightText);     
void updateHeaderClock(bool forceRedraw = false);
uint32_t powerOnSeconds();
String formatPowerOnTime(uint32_t seconds);
void drawSinglePersonIcon(int16_t x, int16_t y, float scale, uint16_t color, bool withOutline = false, uint16_t outlineColor = TFT_BLACK);
void drawPhotoPending(int16_t boxX, int16_t boxY, uint16_t boxSize, uint16_t color = ELOTO_HEADER);
uint8_t readADKeypadRaw();
void getLcdText(String &lcd0, String &lcd1);
void sanitizeQueueDeadlock();
void displayCardNotification(String uid, String name, String role, String statusMsg, bool isSuccess);
void displayErrorCardPopup(String uid, String title, String name, String role, String sid, String bottomHint);
bool drawPhotoFromAPI(String uid, int32_t boxX, int32_t boxY, uint16_t boxW, uint16_t boxH, const String &sidHint = "");
void requestPhotoSync(const String &uid, const String &sid, bool background = false);
void servicePhotoDisplayCache();
void photoSyncTask(void *pvParameters);
extern volatile bool bleBindingActive;
void clearMainScreenArea();
void executeFooterChoice();
void openJobList();
void beginTeamExit();
void openWorkerList();
void openSessionHome();
void openHomeAfterTapIn();
void startAddMechanicsToActiveTeam();
void parseGpsResponse(const String &response);
void feedGPS();
void serviceGeofence();
void drawGeofenceWarning();
void drawGeofencePage();
void geoScanTask(void *unused);
void removeQueueAt(int index);
void approveForcedExit(const String &uid, const WorkerInfo &card, bool takeover);
void overrideSessionRecovery(const String &uid, const WorkerInfo &card);
void completeTeamSupervisorExit(int lead, const String &uid, const WorkerInfo &card, const char *statusOverride);
void retryLockedSessionLoad();
void drawCornerAccents(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color);
void drawDecorativeLine(int16_t y, uint16_t color);
void loadConfigFromSD();
void reportBlePresence();
bool discoverServer();
String normalizeRfidUid(String uid);

// Ubah UID heksadesimal menjadi desimal berpadded.
String hexToDecStringPadded(String hexStr) {
    if (hexStr.length() > 8) hexStr = hexStr.substring(hexStr.length() - 8);
    char* end;
    unsigned long decVal = strtoul(hexStr.c_str(), &end, 16);
    String decStr = String(decVal);
    while(decStr.length() < 10) decStr = "0" + decStr; 
    return decStr;
}

// Ubah UID heksadesimal menjadi desimal biasa.
String hexToDecStringUnpadded(String hexStr) {
    if (hexStr.length() > 8) hexStr = hexStr.substring(hexStr.length() - 8);
    char* end;
    unsigned long decVal = strtoul(hexStr.c_str(), &end, 16);
    return String(decVal); 
}

// Baca tombol keypad analog tanpa debounce.
// Batas diambil di titik tengah antar-pita tegangan (tanpa celah): tombol yang ADC-nya
// bergeser karena toleransi resistor/ADC tetap terbaca. Di atas 3300 = tidak ditekan.
uint8_t readADKeypadRaw() {
    uint32_t sum = 0;
    for (int i = 0; i < 16; i++) {
        sum += analogRead(PIN_AD_KEY);
        delayMicroseconds(50);
    }
    int val = sum / 16;
    uint8_t key = KEY_NONE;
    if (val < 325) key = KEY_1;
    else if (val < 1000) key = KEY_2;
    else if (val < 1725) key = KEY_3;
    else if (val < 2425) key = KEY_4;
    else if (val < 3300) key = KEY_5;

    // Log hanya saat hasil berubah, untuk kalibrasi tombol lewat Serial Monitor.
    static uint8_t lastLoggedKey = KEY_NONE;
    if (key != lastLoggedKey) {
        lastLoggedKey = key;
        Serial.printf("[KEYPAD] adc=%d key=%u\n", val, key);
    }
    return key;
}

// Kembalikan tombol setelah pembacaan stabil.
uint8_t getDebouncedKey() {
    static uint8_t stableKey = KEY_NONE;
    static uint8_t candidateKey = KEY_NONE;
    static unsigned long candidateTime = 0;
    uint8_t currentSample = readADKeypadRaw();
    
    if (currentSample != candidateKey) {
        candidateKey = currentSample;
        candidateTime = millis();
    }
    if ((millis() - candidateTime) >= 35) {
        stableKey = candidateKey;
    }
    return stableKey;
}

// Pulihkan berkas SD dari transaksi yang terputus.
bool recoverSdFile(const char *active, const char *temporary, const char *backup) {
    if (SD.exists(backup)) {
        if (!SD.exists(active)) {
            if (!SD.rename(backup, active)) {
                return false;
            }
        } else if (!SD.remove(backup)) {
            return false;
        }
    }
    if (SD.exists(temporary) && !SD.remove(temporary)) {
        return false;
    }
    return true;
}

// Ganti berkas SD secara aman melalui berkas cadangan.
bool commitSdFile(const char *active, const char *temporary, const char *backup) {
    bool hadOldFile = SD.exists(active);
    if (hadOldFile && !SD.rename(active, backup)) {
        return false;
    }
    if (!SD.rename(temporary, active)) {
        if (hadOldFile && !SD.rename(backup, active)) {}
        return false;
    }
    if (hadOldFile && !SD.remove(backup)) {}
    return true;
}

// Pasang SD dan pulihkan berkas sistem yang diperlukan.
bool initializeSDCard() {
    SpiBusGuard busGuard;
    digitalWrite(TFT_CS_PIN, HIGH);
    digitalWrite(TOUCH_CS_PIN, HIGH);
    digitalWrite(SD_CS_PIN, HIGH);
    pinMode(SPI_MISO_PIN, INPUT_PULLUP);
    static bool spiStarted = false;
    if (!spiStarted) {
        TFT_eSPI::getSPIinstance().begin(SPI_SCK_PIN, SPI_MISO_PIN, SPI_MOSI_PIN, SD_CS_PIN);
        spiStarted = true;
    }
    delay(300);

    SD.end();
    bool terhubung = false;
    const uint32_t sckSpeeds[] = { 1000000, 400000 };
    const uint8_t MAX_SD_RETRIES = sizeof(sckSpeeds) / sizeof(sckSpeeds[0]);

    for (uint8_t attempt = 0; attempt < MAX_SD_RETRIES; attempt++) {
        digitalWrite(TFT_CS_PIN, HIGH);
        digitalWrite(TOUCH_CS_PIN, HIGH);
        digitalWrite(SD_CS_PIN, HIGH);
        delay(50);

        bool mounted = SD.begin(SD_CS_PIN, TFT_eSPI::getSPIinstance(), sckSpeeds[attempt], "/sd", 5, false);
        if (mounted) {
            Serial.printf("[SD] Mounted at SCK=%lu Hz\n", (unsigned long)sckSpeeds[attempt]);
            terhubung = true;
            break;
        }
        Serial.printf("[SD] Mount failed at SCK=%lu Hz\n", (unsigned long)sckSpeeds[attempt]);
        SD.end();
        digitalWrite(SD_CS_PIN, HIGH);
        delay(150);
    }

    if (!terhubung) {
        digitalWrite(SD_CS_PIN, HIGH);
        return false;
    }

    uint8_t cardType = SD.cardType();
    if (cardType == CARD_NONE) {
        Serial.println("[SD] No card type detected after mount");
        SD.end();
        return false;
    }
    Serial.printf("[SD] Card type=%u size=%llu MB\n", cardType,
        (unsigned long long)(SD.cardSize() / (1024ULL * 1024ULL)));

    const char *testPath = "/.sd_health_test";
    if (SD.exists(testPath)) SD.remove(testPath);
    File testFile = SD.open(testPath, FILE_WRITE);
    if (!testFile) {
        Serial.println("[SD] Health test failed: cannot open test file for write");
        SD.end();
        digitalWrite(SD_CS_PIN, HIGH);
        return false;
    }
    size_t testBytesWritten = testFile.print("ELOTO_SD_OK");
    testFile.close();

    testFile = SD.open(testPath, FILE_READ);
    String testValue = "";
    if (testFile) {
        while (testFile.available()) {
            testValue += (char)testFile.read();
        }
        testFile.close();
    }
    SD.remove(testPath);
    if (testValue != "ELOTO_SD_OK") {
        Serial.printf("[SD] Health test mismatch written=%u readback=%u bytes\n",
            (unsigned int)testBytesWritten, (unsigned int)testValue.length());
        SD.end();
        digitalWrite(SD_CS_PIN, HIGH);
        return false;
    }
    Serial.println("[SD] Read/write health test passed");

    recoverSdFile("/session.json", "/session.json.tmp", "/session.json.bak");
    recoverSdFile("/users.csv", "/users.csv.tmp", "/users.csv.bak");
    recoverSdFile("/offline_logs.csv", "/offline_logs.csv.tmp", "/offline_logs.csv.bak");

    if (!SD.exists("/foto")) {
        SD.mkdir("/foto");
    }
    
    digitalWrite(SD_CS_PIN, HIGH);
    return terhubung;
}

// Sensor tegangan hanya boleh di ADC1 (ADC2 tidak bisa dibaca saat Wi-Fi aktif); pin lain = tidak dipakai.
int adc1SensorPin(int pin) {
    return (pin == 32 || pin == 35 || pin == 36 || pin == 39) ? pin : -1;
}

// Pakai angka dari config hanya bila masuk akal; teks rusak atau di luar batas mempertahankan nilai bawaan.
void setConfigFloat(float &target, const String &value, float minValue, float maxValue) {
    float parsed = value.toFloat();
    if (parsed >= minValue && parsed <= maxValue) target = parsed;
}

// Muat profil Wi-Fi opsional; placeholder tidak pernah dipakai untuk koneksi.
void loadConfigFromSD() {
    String indexedSsids[MAX_WIFI_PROFILES];
    String indexedPasswords[MAX_WIFI_PROFILES];
    bool indexedPasswordSet[MAX_WIFI_PROFILES] = {};
    if (sdCardMounted) {
        const char *configPaths[] = {"/config.txt", "/config.txt.txt", "/SD_CARD_CONFIG/config.txt"};
        File configFile;
        const char *loadedPath = nullptr;
        for (const char *path : configPaths) {
            if (!SD.exists(path)) continue;
            configFile = SD.open(path, FILE_READ);
            if (configFile) {
                loadedPath = path;
                break;
            }
        }
        if (configFile) {
            Serial.printf("[WIFI] Loading network settings from %s\n", loadedPath);
            while (configFile.available()) {
                String line = configFile.readStringUntil('\n');
                line = String(eloto::normalizeConfigLine(std::string(line.c_str())).c_str());
                line.trim();
                if (line.length() == 0 || line.startsWith("#")) continue;

                int separator = line.indexOf('=');
                if (separator < 0) continue;
                String key = line.substring(0, separator);
                String value = line.substring(separator + 1);
                key.trim();
                value.trim();
                if (key == "SSID") {
                    wifi_ssid = value;
                } else if (key == "PASS") {
                    wifi_password = value;
                } else if (key == "BATTERY_ADC_PIN") {
                    batteryAdcPin = adc1SensorPin(value.toInt());
                } else if (key == "BATTERY_DIVIDER") {
                    setConfigFloat(batteryDividerRatio, value, 1.0f, 10.0f);
                } else if (key == "BATTERY_CELLS") {
                    int cells = value.toInt();
                    if (cells >= 1 && cells <= 6) batteryCellCount = (uint8_t)cells;
                } else if (key == "CHARGE_PIN") {
                    chargeDetectPin = adc1SensorPin(value.toInt());
                } else if (key == "CHARGE_DIVIDER") {
                    setConfigFloat(chargeDividerRatio, value, 1.0f, 10.0f);
                } else if (key == "CHARGE_MIN_V") {
                    setConfigFloat(chargeMinVolts, value, 1.0f, 30.0f);
                } else if (key == "BLE_MIN_FREE_HEAP") {
                    long bytes = value.toInt();
                    if (bytes >= 24000 && bytes <= 60000) BLE_INIT_MIN_FREE_HEAP = (uint32_t)bytes;
                } else if (key == "HEAP_DEBUG") {
                    heapDebugEnabled = value == "1" || value.equalsIgnoreCase("ON") || value.equalsIgnoreCase("TRUE");
                } else {
                    size_t slot = 0;
                    eloto::WifiConfigField field = eloto::WIFI_CONFIG_NONE;
                    if (!eloto::parseIndexedWifiKey(std::string(key.c_str()), MAX_WIFI_PROFILES, slot, field)) continue;
                    if (field == eloto::WIFI_CONFIG_SSID) indexedSsids[slot] = value;
                    else {
                        indexedPasswords[slot] = value;
                        indexedPasswordSet[slot] = true;
                    }
                }
            }
            configFile.close();
        } else {
            Serial.println("[WIFI] No readable config file; using compiled Wi-Fi credentials");
        }
    }

    wifiProfileCount = 0;
    bool hasIndexedProfile = false;
    for (uint8_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
        if (indexedSsids[i].length() > 0) hasIndexedProfile = true;
    }

    if (hasIndexedProfile) {
        for (uint8_t i = 0; i < MAX_WIFI_PROFILES; ++i) {
            const String &ssid = indexedSsids[i];
            const String &password = indexedPasswords[i];
            if (ssid.length() == 0) continue;
            const bool validSsid = eloto::validWifiSsid(std::string(ssid.c_str()));
            const bool validPassword = password.length() == 0 ||
                eloto::validWifiPassword(std::string(password.c_str()));
            const bool placeholder = ssid.startsWith("your-") || ssid.startsWith("ISI_") ||
                password.startsWith("replace-with-") || password.startsWith("your-");
            if (!validSsid || !validPassword || placeholder) {
                Serial.printf("[WIFI] Skipping invalid/placeholder profile %u\n", i + 1);
                continue;
            }
            wifiProfiles[wifiProfileCount].ssid = ssid;
            wifiProfiles[wifiProfileCount].password = indexedPasswordSet[i] ? password : "";
            ++wifiProfileCount;
        }
    }
    if (wifiProfileCount == 0 && wifi_ssid.length() > 0) {
        const bool validSsid = eloto::validWifiSsid(std::string(wifi_ssid.c_str()));
        const bool validPassword = wifi_password.length() == 0 ||
            eloto::validWifiPassword(std::string(wifi_password.c_str()));
        const bool placeholder = wifi_ssid.startsWith("your-") || wifi_ssid.startsWith("ISI_") ||
            wifi_password.startsWith("replace-with-") || wifi_password.startsWith("your-");
        if (validSsid && validPassword && !placeholder) {
            wifiProfiles[0].ssid = wifi_ssid;
            wifiProfiles[0].password = wifi_password;
            wifiProfileCount = 1;
        } else {
            Serial.println("[WIFI] Compiled/legacy Wi-Fi credentials are invalid or placeholders");
        }
    }
    nextWifiProfile = 0;
    Serial.printf("[WIFI] Loaded %u valid profile(s)\n", wifiProfileCount);
}

// Pilih font TFT sesuai ukuran teks.
void setStoryFont(uint8_t pointSize) {
    if (pointSize >= 24) tft.setFreeFont(&FreeMonoBold24pt7b);
    else if (pointSize >= 18) tft.setFreeFont(&FreeMonoBold18pt7b);
    else if (pointSize >= 12) tft.setFreeFont(&FreeMonoBold12pt7b);
    else tft.setFreeFont(&FreeMonoBold9pt7b);
}

// Gambar teks dengan ukuran yang muat di area.
void drawTextFit(const String &text, int32_t x, int32_t y, uint16_t maxWidth, uint16_t color, uint16_t background, uint8_t preferredSize = 12) {
    if (text.length() == 0) return;
    tft.setTextColor(color, background);
    if (preferredSize >= 12) {
        setStoryFont(12);
        if (tft.textWidth(text) <= maxWidth) { tft.drawString(text, x, y); return; }
    }
    setStoryFont(9);
    if (tft.textWidth(text) <= maxWidth) { tft.drawString(text, x, y); return; }
    
    String truncated = text;
    while (truncated.length() > 3 && tft.textWidth(truncated + "...") > maxWidth) {
        truncated.remove(truncated.length() - 1);
    }
    tft.drawString(truncated + "...", x, y);
}

// Gambar ikon satu personel pada TFT.
void drawSinglePersonIcon(int16_t x, int16_t y, float scale, uint16_t color, bool withOutline, uint16_t outlineColor) {
    int16_t headR = (int16_t)(10 * scale);
    int16_t headY = y - (int16_t)(12 * scale);
    int16_t bodyW = (int16_t)(32 * scale);
    int16_t bodyH = (int16_t)(24 * scale);
    int16_t bodyY = y + (int16_t)(2 * scale);
    int16_t bodyR = (int16_t)(10 * scale);
    
    if (withOutline) {
        tft.fillCircle(x, headY, headR + 3, outlineColor);
        tft.fillRoundRect(x - (bodyW / 2) - 4, bodyY - 3, bodyW + 8, bodyH + 6, bodyR + 3, outlineColor);
    }
    tft.fillCircle(x, headY, headR, color);
    tft.fillRoundRect(x - (bodyW / 2), bodyY, bodyW, bodyH, bodyR, color);
}

// Gambar deretan ikon personel di tengah, satu ikon per mekanik.
void drawMechanicIconRow(int16_t cx, int16_t cy, int count) {
    if (count <= 0) return;
    if (count > 10) count = 10; // Lebar layar; jumlah lengkap tetap ditampilkan sebagai teks.
    float scale    = (count <= 5) ? 1.5f : 1.0f;
    int16_t spacing = (count <= 5) ? 62 : 44;
    int16_t startX  = cx - ((count - 1) * spacing) / 2;
    for (int i = 0; i < count; i++) {
        drawSinglePersonIcon(startX + i * spacing, cy, scale, ELOTO_TEXT, false);
    }
}

// Gambar kotak petunjuk di bawah daftar.
void drawHintBox(const String &text) {
    const int16_t boxW = 320;
    const int16_t boxH = 26;
    const int16_t boxX = (480 - boxW) / 2;
    const int16_t boxY = 220;
    tft.fillRoundRect(boxX, boxY, boxW, boxH, 4, ELOTO_BG);
    tft.drawRoundRect(boxX, boxY, boxW, boxH, 4, ELOTO_DARK_RED);
    setStoryFont(9);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString(text, 240, boxY + (boxH / 2));
}

// Tentukan layar yang menampilkan pilihan bawah.
bool hasFooterChoice() {
    return currentState == STATE_WELCOME ||
            currentState == STATE_SHOW_IP ||
            currentState == STATE_START_CONFIRM || currentState == STATE_SYSTEM_READY ||
            currentState == STATE_SUPERVISOR_VALID || currentState == STATE_SET_MEKANIK_COUNT ||
            currentState == STATE_ALL_WORKERS_REGISTERED || currentState == STATE_WORKER_LIST ||
            currentState == STATE_WORKER_DETAIL || currentState == STATE_SPV_OUT_CONFIRM ||
            currentState == STATE_SERVER_OFFLINE || currentState == STATE_JOB_LIST;
}

// Gambar ikon Wi-Fi pada layar.
void drawWifiIcon(int16_t x, int16_t y, uint16_t color) {
    tft.drawArc(x, y, 22, 18, 220, 320, color, ELOTO_BG);
    tft.drawArc(x, y, 14, 11, 220, 320, color, ELOTO_BG);
    tft.fillCircle(x, y, 2, color);
}

// Gambar panah navigasi ke atas atau bawah.
void drawArrowIcon(int16_t x, int16_t y, uint16_t color, bool up) {
    if (up) {
        tft.fillTriangle(x, y - 28, x - 25, y, x + 25, y, color);
        tft.fillRect(x - 10, y, 20, 28, color);
    } else {
        tft.fillTriangle(x, y + 28, x - 25, y, x + 25, y, color);
        tft.fillRect(x - 10, y - 28, 20, 28, color);
    }
}

// Gambar ikon pembaca kartu RFID.
void drawRfidIcon(int16_t x, int16_t y, uint16_t color) {
    tft.drawRoundRect(x - 24, y - 17, 42, 34, 5, color);
    tft.drawCircle(x - 12, y - 5, 3, color);
    tft.drawCircle(x - 12, y + 7, 3, color);
    tft.drawArc(x + 27, y, 13, 9, 225, 315, color, TFT_BLACK);
    tft.drawArc(x + 27, y, 20, 15, 225, 315, color, TFT_BLACK);
}

// Gambar ikon roda gigi untuk pengaturan.
void drawGearIcon(int16_t x, int16_t y, uint16_t color) {
    tft.fillCircle(x, y, 30, color);
    tft.fillCircle(x, y, 14, TFT_BLACK);
    for (uint8_t i = 0; i < 8; i++) {
        float angle = i * 0.785398f;
        int16_t toothX = x + (int16_t)(34 * cos(angle));
        int16_t toothY = y + (int16_t)(34 * sin(angle));
        tft.fillRect(toothX - 5, toothY - 5, 10, 10, color);
    }
}

// Teruskan blok gambar JPEG ke TFT.
bool tft_output(int16_t x, int16_t y, uint16_t w, uint16_t h, uint16_t* bitmap) {
    if (y >= tft.height()) return 0;
    tft.pushImage(x, y, w, h, bitmap);
    return 1;
}

// Header gaya status bar ponsel: bar merah 30 px, ikon putih setinggi 14 px (y 8..22, dasar sejajar),
// teks FreeSansBold 9pt. Status tidak aktif = ikon pudar + silang kecil. Posisi tetap seperti sebelumnya:
//   [GPS 10..27] [BT 42..50 + jumlah] [SD 84..93]   jam di tengah layar   [Wi-Fi 392..412] [baterai 429..467]
// Ikon putih di atas merah; warna RGB eksplisit karena TFT_GREEN/TFT_YELLOW dipetakan ke tema merah-putih.
const int16_t HEADER_H = 30;
const int16_t HEADER_CY = HEADER_H / 2;
const int16_t HEADER_ICON_BOTTOM = 22;
// Area konten semua layar tetap mulai y=42; sisa di bawah header diisi warna latar.
const int16_t HEADER_CONTENT_TOP = 42;
const int16_t HEADER_CLOCK_X = 180;
const int16_t HEADER_CLOCK_W = 120;
// Sisi kanan layar sebagian tertutup bingkai casing: baterai berhenti 12 px dari tepi.
const int16_t HEADER_RIGHT_EDGE = 468;
const uint16_t HEADER_INK = ELOTO_BG;
const uint16_t HEADER_PAPER = ELOTO_HEADER;
const uint16_t HEADER_DIM = 0xFC71;     // RGB(255,140,140): putih pudar di atas merah
const uint16_t HEADER_CHARGE = 0x362B;  // RGB(52,199,89): hijau saat mengisi daya
const uint16_t HEADER_HIGH = HEADER_CHARGE;  // hijau saat baterai > 75% (sama dengan hijau mengisi)
const uint16_t HEADER_MID = 0xFE60;     // RGB(255,204,0): kuning saat baterai 21-75%
const uint16_t HEADER_LOW = 0xE0E3;     // RGB(225,29,29): merah saat baterai <= 20%
const uint16_t COLOR_PURE_BLACK = 0x0000;

void setHeaderFont() {
    tft.setFreeFont(&FreeSansBold9pt7b);
}

// Ikon Bluetooth 9x14 px.
void drawBluetoothIcon(int16_t cx, int16_t cy, uint16_t color) {
    const float w = 1.6f;
    tft.drawWideLine(cx, cy - 7, cx, cy + 7, w, color, HEADER_PAPER);
    tft.drawWideLine(cx, cy - 7, cx + 4, cy - 3, w, color, HEADER_PAPER);
    tft.drawWideLine(cx + 4, cy - 3, cx - 4, cy + 3, w, color, HEADER_PAPER);
    tft.drawWideLine(cx - 4, cy - 3, cx + 4, cy + 3, w, color, HEADER_PAPER);
    tft.drawWideLine(cx + 4, cy + 3, cx, cy + 7, w, color, HEADER_PAPER);
}

// Kembalikan gaya teks ke bawaan layar lain (rata tengah, font 9pt) setelah menggambar header.
void restoreHeaderTextStyle() {
    tft.setTextDatum(MC_DATUM);
    setStoryFont(9);
}

// Silang kecil 6x5 px di pojok kanan bawah ikon untuk status belum siap.
void drawHeaderCross(int16_t cx, int16_t cy) {
    for (int16_t dx = 0; dx < 2; dx++) {
        tft.drawLine(cx - 2 + dx, cy - 2, cx + 2 + dx, cy + 2, HEADER_INK);
        tft.drawLine(cx - 2 + dx, cy + 2, cx + 2 + dx, cy - 2, HEADER_INK);
    }
}

// Sinyal GPS: empat batang naik (lebar 3 px, tinggi 5..14 px); putih saat fix, pudar + silang bila belum.
void drawGpsSignalIcon(int16_t x, bool hasFix) {
    tft.fillRect(x - 4, 0, 32, HEADER_H, HEADER_PAPER);
    uint16_t color = hasFix ? HEADER_INK : HEADER_DIM;
    for (uint8_t i = 0; i < 4; i++) {
        int16_t h = 5 + i * 3;
        tft.fillRect(x + i * 5, HEADER_ICON_BOTTOM - h, 3, h, color);
    }
    if (!hasFix) drawHeaderCross(x + 22, HEADER_ICON_BOTTOM - 2);
}

// Ikon kartu SD 10x14 px dengan sudut terpotong; pudar + silang bila kartu tidak terbaca.
void drawSdCardIcon(int16_t x, bool mounted) {
    const int16_t w = 10, h = 14, y = HEADER_ICON_BOTTOM - h;
    tft.fillRect(x - 6, 0, 24, HEADER_H, HEADER_PAPER);
    uint16_t color = mounted ? HEADER_INK : HEADER_DIM;
    tft.fillRect(x + 3, y, w - 3, h, color);
    tft.fillRect(x, y + 3, w, h - 3, color);
    tft.fillTriangle(x, y + 3, x + 3, y, x + 3, y + 3, color);
    for (uint8_t i = 0; i < 3; i++) tft.fillRect(x + 4 + i * 2, y + 1, 1, 3, HEADER_PAPER);
    if (!mounted) drawHeaderCross(x + w + 3, HEADER_ICON_BOTTOM - 2);
}

// Wi-Fi gaya ponsel: kipas tiga tingkat 20x14 px; pudar + silang bila belum terhubung.
void drawWifiStatus(int16_t cx, bool connected) {
    tft.fillRect(cx - 14, 0, 30, HEADER_H, HEADER_PAPER);
    uint16_t color = connected ? HEADER_INK : HEADER_DIM;
    const int16_t cy = HEADER_ICON_BOTTOM;
    tft.drawArc(cx, cy, 4, 0, 135, 225, color, HEADER_PAPER);
    tft.drawArc(cx, cy, 9, 6, 135, 225, color, HEADER_PAPER);
    tft.drawArc(cx, cy, 14, 11, 135, 225, color, HEADER_PAPER);
    if (!connected) drawHeaderCross(cx + 10, cy - 2);
}

// Ikon petir kecil 7x11 px untuk di dalam badan baterai: tanda sedang diisi daya.
void drawChargeBolt(int16_t cx, int16_t cy, uint16_t color) {
    tft.fillTriangle(cx + 1, cy - 5, cx - 3, cy + 1, cx + 1, cy + 1, color);
    tft.fillTriangle(cx - 1, cy - 1, cx + 3, cy - 1, cx - 2, cy + 5, color);
}

// Warna isi baterai menurut persen: > 75% hijau, 21-75% kuning, <= 20% merah (hijau bergerak saat mengisi).
uint16_t batteryFillColor(int level) {
    if (level > 75) return HEADER_HIGH;
    if (level > 20) return HEADER_MID;
    return HEADER_LOW;
}

// Baterai gaya ponsel 34x14 px, setinggi ikon header lain (dasar di HEADER_ICON_BOTTOM), kepala di kanan.
// Isi tumbuh dari kiri: hijau > 75%, kuning 21-75%, merah <= 20%. Saat mengisi, isi hijau bergerak dari
// persen sekarang sampai penuh lalu mengulang (batteryChargeAnimFrame). Saat <= 20% tanpa charger, isi merah
// berkedip (gaya ponsel lowbat; blinkOn = fase tampil), angka tetap. Petir (7x11) hanya saat mengisi, di
// samping angka persen (Font 2) di tengah badan. Tanpa sensor: "--".
void drawBatteryIndicator(int16_t rightX, int percent, bool charging, bool blinkOn) {
    const int16_t w = 34, h = 14, r = 3;
    const int16_t x = rightX - 3 - w;
    const int16_t y = HEADER_ICON_BOTTOM - h;
    const int16_t cy = y + h / 2;
    tft.fillRect(x - 3, 0, 480 - (x - 3), HEADER_H, HEADER_PAPER);
    bool known = percent >= 0;
    int level = known ? constrain(percent, 0, 100) : 0;
    bool lowWarning = known && level <= 20 && !charging;
    int fillLevel = charging
        ? level + (100 - level) * batteryChargeAnimFrame / BATTERY_CHARGE_ANIM_STEPS
        : level;
    tft.fillRoundRect(x, y, w, h, r, HEADER_DIM);
    tft.fillRect(x + w + 1, y + 4, 2, h - 8, fillLevel >= 100 ? HEADER_INK : HEADER_DIM);
    // Lowbat: isi digambar hanya di fase tampil; minimal 4 px (juga di 0%) agar kedipnya tetap terlihat.
    bool drawFill = lowWarning ? blinkOn : ((known || charging) && fillLevel > 0);
    if (drawFill) {
        int16_t fillW = (int16_t)(w * fillLevel / 100);
        const int16_t minFillW = lowWarning ? 4 : 2;
        if (fillW < minFillW) fillW = minFillW;
        uint16_t fillColor = charging ? HEADER_CHARGE : batteryFillColor(level);
        // Isi merah diberi bingkai merah muda 1 px agar tidak menyatu dengan latar header yang merah.
        const int16_t inset = (fillColor == HEADER_LOW) ? 1 : 0;
        // Potong badan bulat penuh ke lebar isi agar sudut kiri tetap membulat.
        tft.setViewport(x + inset, y + inset, max<int16_t>(fillW - inset, 1), h - 2 * inset, false);
        tft.fillRoundRect(x + inset, y + inset, w - 2 * inset, h - 2 * inset, r - inset, fillColor);
        tft.resetViewport();
    }
    // Petir (saat mengisi) + angka dipusatkan sebagai satu kelompok di dalam badan.
    const int16_t boltW = 7, boltGap = 1;
    String label = known ? String(level) : String("--");
    tft.setTextFont(2);  // angka 8 px per digit: "100" + petir muat di badan 34 px
    tft.setTextSize(1);
    int16_t boltSpace = charging ? boltW + boltGap : 0;
    int16_t left = x + (w - (boltSpace + tft.textWidth(label))) / 2;
    if (charging) drawChargeBolt(left + boltW / 2, cy, HEADER_INK);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(HEADER_INK);  // putih, serasi dengan ikon header lain
    tft.drawString(label, left + boltSpace, cy);
}

// Status BLE: ikon Bluetooth + jumlah tag di sebelahnya; pudar + silang bila tidak ada tag
// atau pemindai bermasalah.
void drawBleBadge(bool isConnected) {
    (void)isConnected;
    const int16_t cx = 46;
    tft.fillRect(38, 0, 40, HEADER_H, HEADER_PAPER);
    bool active = geoHealthy && geoCount > 0;
    drawBluetoothIcon(cx, HEADER_CY, active ? HEADER_INK : HEADER_DIM);
    if (active) {
        tft.setTextDatum(ML_DATUM);
        tft.setTextColor(HEADER_INK);
        setHeaderFont();
        tft.drawString(String(geoCount > 99 ? 99 : geoCount), cx + 8, HEADER_CY);
    } else {
        drawHeaderCross(cx + 7, HEADER_ICON_BOTTOM - 2);
    }
}

// Gambar semua ikon status header (GPS, BLE, SD, Wi-Fi, baterai).
void drawHeaderStatus() {
    drawGpsSignalIcon(10, hasValidGpsFix());
    drawBleBadge(geoHealthy && (geoCount > 0));
    drawSdCardIcon(84, sdCardMounted);
    bool wifiReady = WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0";
    drawWifiStatus(410, wifiReady);  // jarak ke baterai ~10 px, setara jarak antar-ikon di kiri
    drawBatteryIndicator(HEADER_RIGHT_EDGE, batteryPercent, batteryCharging, batteryLowBlinkOn);
    restoreHeaderTextStyle();
}

// Format angka waktu minimal dua digit.
String twoDigits(unsigned long value) {
    return value < 10 ? String("0") + String(value) : String(value);
}

// Perbarui jam header TFT: selalu lama box menyala, berjalan terus sejak daya masuk. Jam ini tidak kembali
// ke 00:00:00 saat sesi dimulai (hitung mundur PERSIAPAN) atau selesai. Lama sesi tetap dikirim ke backend
// lewat session_elapsed_ms.
void updateHeaderClock(bool forceRedraw) {
    static String lastClockText = "";
    String clockText = formatPowerOnTime(powerOnSeconds());
    if (!forceRedraw && clockText == lastClockText) return;
    lastClockText = clockText;

    tft.fillRect(HEADER_CLOCK_X, 0, HEADER_CLOCK_W, HEADER_H, HEADER_PAPER);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(HEADER_INK);
    setHeaderFont();
    tft.drawString(clockText, HEADER_CLOCK_X + HEADER_CLOCK_W / 2, HEADER_CY);
    restoreHeaderTextStyle();
}

// Perkiraan isi satu sel Li-ion dari tegangan istirahat (kurva tidak linear). Saat charger tercolok tegangan
// naik, jadi persen terbaca lebih tinggi dari isi sebenarnya; saat beban berat (solenoid) sedikit lebih rendah.
int liIonPercentFromCellVoltage(float volts) {
    static const float table[][2] = {
        {4.20f, 100}, {4.15f, 95}, {4.11f, 90}, {4.08f, 85}, {4.02f, 80}, {3.98f, 75}, {3.95f, 70},
        {3.91f, 65}, {3.87f, 60}, {3.85f, 55}, {3.84f, 50}, {3.82f, 45}, {3.80f, 40}, {3.79f, 35},
        {3.77f, 30}, {3.75f, 25}, {3.73f, 20}, {3.71f, 15}, {3.69f, 10}, {3.61f, 5}, {3.27f, 0}
    };
    const size_t rows = sizeof(table) / sizeof(table[0]);
    if (volts >= table[0][0]) return 100;
    if (volts <= table[rows - 1][0]) return 0;
    for (size_t i = 1; i < rows; i++) {
        if (volts >= table[i][0]) {
            float span = table[i - 1][0] - table[i][0];
            float t = (volts - table[i][0]) / span;
            return (int)lroundf(table[i][1] + t * (table[i - 1][1] - table[i][1]));
        }
    }
    return 0;
}

// Tegangan di sisi modul sensor: 16 sampel ADC (mV terkalibrasi eFuse) diurutkan, 4 terendah dan 4 tertinggi
// dibuang (lonjakan derau saat Wi-Fi memancar), 8 sisanya dirata-rata lalu dikali rasio pembagi.
// ADC ESP32 jenuh sekitar 3,1 V, jadi rasio 5 membaca paling tinggi sekitar 15,5 V.
float readSensorVolts(int pin, float dividerRatio) {
    const uint8_t SAMPLES = 16, TRIM = 4;
    uint16_t sorted[SAMPLES];
    for (uint8_t i = 0; i < SAMPLES; i++) {
        uint16_t mv = (uint16_t)analogReadMilliVolts(pin);
        uint8_t j = i;
        while (j > 0 && sorted[j - 1] > mv) { sorted[j] = sorted[j - 1]; j--; }
        sorted[j] = mv;
    }
    uint32_t sum = 0;
    for (uint8_t i = TRIM; i < SAMPLES - TRIM; i++) sum += sorted[i];
    return (sum / (float)(SAMPLES - 2 * TRIM)) / 1000.0f * dividerRatio;
}

// Siapkan pin sensor baterai/charger dari config SD. Aman dipanggil lebih dari sekali.
void setupBatteryMonitor() {
    if (chargeDetectPin == batteryAdcPin) chargeDetectPin = -1;  // satu pin tidak bisa membaca dua modul
    // Tanpa pull-up: modul sensor sudah punya resistor ke GND, jadi pin terbaca 0 V saat sumbernya lepas.
    for (int pin : {batteryAdcPin, chargeDetectPin}) {
        if (pin < 0) continue;
        pinMode(pin, INPUT);
        analogSetPinAttenuation(pin, ADC_11db);
    }
    Serial.printf("[BATT] baterai pin=%d x%.2f %uS Li-ion | charger pin=%d x%.2f min %.1fV\n",
        batteryAdcPin, batteryDividerRatio, batteryCellCount,
        chargeDetectPin, chargeDividerRatio, chargeMinVolts);
    // Baca sekali saat menyala agar layar pertama langsung menampilkan persen, bukan "--".
    serviceBattery();
    Serial.printf("[BATT] awal: baterai=%.2fV %d%% | charger=%.2fV\n", batteryRawVolts, batteryPercent, chargeInputVolts);
}

// Baca tegangan baterai (rata-rata + perataan) dan tegangan +DC charger; dipanggil tiap detik.
void serviceBattery() {
    static uint8_t chargeVotes = 0;
    static bool chargePrimed = false;
    static uint32_t lastLogAt = 0;
    static bool lastLoggedCharging = false;
    static uint32_t lastStepAt = 0;
    static uint8_t batterySamples = 0;
    static bool stepCharging = false;
    static uint32_t chargeChangedAt = 0;
    static bool batteryRecovering = false;
    // Selama pulsa relay (hitung mundur solenoid) tegangan baterai turun sesaat dan ada derau solenoid:
    // jangan diukur, tampilkan nilai terakhir. Header tetap diperbarui dari serviceHeaderTick().
    if (relayPulseActive) return;
    if (chargeDetectPin >= 0) {
        chargeInputVolts = readSensorVolts(chargeDetectPin, chargeDividerRatio);
        // Histeresis 0,3 V + dua pembacaan berturut-turut agar ikon tidak berkedip saat colokan goyang.
        float threshold = batteryCharging ? chargeMinVolts - 0.3f : chargeMinVolts;
        bool chargingNow = chargeInputVolts >= threshold;
        if (!chargePrimed) {
            // Saat menyala langsung pakai pembacaan pertama agar layar pertama sudah benar.
            chargePrimed = true;
            chargeVotes = chargingNow ? 2 : 0;
        } else {
            chargeVotes = chargingNow ? min<uint8_t>(chargeVotes + 1, 2) : (chargeVotes > 0 ? chargeVotes - 1 : 0);
        }
        if (chargeVotes == 2) batteryCharging = true;
        else if (chargeVotes == 0) batteryCharging = false;
    } else {
        chargeInputVolts = 0.0f;
        chargeVotes = 0;
        batteryCharging = false;
    }

    if (batteryAdcPin < 0) {
        batteryPercent = -1;
        batteryRawVolts = 0.0f;
    } else {
        float volts = readSensorVolts(batteryAdcPin, batteryDividerRatio);
        batteryRawVolts = volts;
        float cellVolts = volts / batteryCellCount;
        // Di luar rentang sel Li-ion: jangan menebak ("--"). Pengecualian: modul baterai tidak membaca tegangan
        // tetapi charger tercolok = baterai dianggap habis (mis. BMS memutus karena kosong) -> tampil 0%.
        if (cellVolts < 2.5f && batteryCharging) {
            batteryPercent = 0;
            batteryVoltageFiltered = 0.0f;
        } else if (cellVolts < 2.5f || cellVolts > 4.5f) {
            batteryPercent = -1;
            batteryVoltageFiltered = 0.0f;
        } else {
            if (batteryVoltageFiltered <= 0.0f) batterySamples = 0;  // menyala / baterai baru tersambung
            if (batterySamples < 255) batterySamples++;
            // 20 detik pertama: rata-rata biasa (1/n) agar satu pembacaan saat beban tinggi tidak jadi patokan;
            // setelah itu perataan lambat.
            float alpha = max(1.0f / batterySamples, BATTERY_EMA_ALPHA);
            batteryVoltageFiltered += (volts - batteryVoltageFiltered) * alpha;
            int estimate = liIonPercentFromCellVoltage(batteryVoltageFiltered / batteryCellCount);
            if (batteryCharging != stepCharging) {
                // Charger baru dicolok/dicabut: rata-rata tegangan masih menyusul, jangan anggap itu pemulihan.
                stepCharging = batteryCharging;
                chargeChangedAt = millis();
                batteryRecovering = false;
            }
            int diff = estimate - batteryPercent;
            bool against = batteryCharging ? diff < 0 : diff > 0;  // naik tanpa charger / turun saat mengisi
            if (!against) batteryRecovering = false;
            else if (abs(diff) >= BATTERY_REVERSE_PERCENT && millis() - chargeChangedAt >= BATTERY_CHARGE_SETTLE_MS) batteryRecovering = true;
            if (batteryPercent < 0 || batterySamples <= BATTERY_SETTLE_SAMPLES) {
                // Persen langsung tampil saat menyala, lalu dirapikan selama 20 detik pertama.
                batteryPercent = estimate;
                lastStepAt = millis();
            } else if (diff != 0 && (!against || batteryRecovering) && millis() - lastStepAt >= BATTERY_STEP_MS) {
                // Derau kecil ke arah sebaliknya diabaikan, jadi angka tidak bolak-balik 30-29-27-30. Selisih
                // >= 5% (beban berat dilepas, baterai diganti) diikuti sampai angka menyusul tegangan sebenarnya.
                batteryPercent += diff > 0 ? 1 : -1;
                lastStepAt = millis();
            }
        }
    }

    // Log untuk kalibrasi: bandingkan dengan multimeter lalu atur BATTERY_DIVIDER/CHARGE_DIVIDER.
    if (batteryCharging != lastLoggedCharging || millis() - lastLogAt >= 30000UL) {
        lastLogAt = millis();
        lastLoggedCharging = batteryCharging;
        // Tegangan mentah dicetak juga saat persen -1 agar terlihat apa yang sebenarnya terbaca di pin.
        // rata = tegangan setelah perataan (dasar persen); selisih besar dengan baterai= menunjukkan derau/beban.
        Serial.printf("[BATT] baterai=%.2fV rata=%.2fV %d%% (pin %d) | charger=%.2fV %s (pin %d)\n", batteryRawVolts,
            batteryVoltageFiltered, batteryPercent, batteryAdcPin, chargeInputVolts, batteryCharging ? "TERCOLOK" : "lepas",
            chargeDetectPin);
    }
}

// Gambar header: ikon status di kiri dan kanan, jam sesi / lama menyala di tengah.
void drawTftHeader() {
    tft.fillRect(0, 0, 480, HEADER_H, HEADER_PAPER);
    tft.fillRect(0, HEADER_H, 480, HEADER_CONTENT_TOP - HEADER_H, ELOTO_BG);
    updateHeaderClock(true);
    drawHeaderStatus();
}

// Gambar tombol navigasi bawah TFT.
void drawTftFooter(const String &leftText, const String &rightText) {
    tft.fillRect(0, 270, 480, 50, ELOTO_BG);
    tft.drawFastHLine(0, 270, 480, ELOTO_DARK_RED);
    
    if (leftText.length() == 0 && rightText.length() == 0) return;
    
    if (leftText.length() > 0 && rightText.length() > 0) {
        const int16_t buttonY = 278;
        const uint16_t buttonH = 34;
        const uint16_t buttonW = 216;
        const int16_t leftX = 14;
        const int16_t rightX = 250;
        
        uint16_t leftFill = (selectedFooterAction == 0) ? ELOTO_HEADER : ELOTO_BG;
        uint16_t rightFill = (selectedFooterAction == 1) ? ELOTO_HEADER : ELOTO_BG;
        uint16_t leftTextColor = (selectedFooterAction == 0) ? ELOTO_BG : ELOTO_HEADER;
        uint16_t rightTextColor = (selectedFooterAction == 1) ? ELOTO_BG : ELOTO_HEADER;
        
        tft.fillRoundRect(leftX, buttonY, buttonW, buttonH, 4, leftFill);
        tft.drawRoundRect(leftX, buttonY, buttonW, buttonH, 4, ELOTO_HEADER);
        tft.fillRoundRect(rightX, buttonY, buttonW, buttonH, 4, rightFill);
        tft.drawRoundRect(rightX, buttonY, buttonW, buttonH, 4, ELOTO_HEADER);
        
        setStoryFont(9);
        tft.setTextDatum(MC_DATUM);
        drawTextFit(leftText, leftX + buttonW / 2, buttonY + buttonH / 2, buttonW - 12, leftTextColor, leftFill, 9);
        drawTextFit(rightText, rightX + buttonW / 2, buttonY + buttonH / 2, buttonW - 12, rightTextColor, rightFill, 9);
        return;
    }
}

// Gambar satu tombol pada footer TFT.
void drawTftFooterSingle(const String &btnText) {
    tft.fillRect(0, 270, 480, 50, ELOTO_BG);
    tft.drawFastHLine(0, 270, 480, ELOTO_DARK_RED);
    
    if (btnText.length() == 0) return;
    const int16_t buttonW = 216;
    const int16_t buttonH = 34;
    const int16_t buttonX = (480 - buttonW) / 2;
    const int16_t buttonY = 278;
    
    tft.fillRoundRect(buttonX, buttonY, buttonW, buttonH, 4, ELOTO_HEADER);
    tft.drawRoundRect(buttonX, buttonY, buttonW, buttonH, 4, ELOTO_HEADER);
    
    setStoryFont(9);
    tft.setTextDatum(MC_DATUM);
    drawTextFit(btnText, buttonX + buttonW / 2, buttonY + buttonH / 2, buttonW - 12, ELOTO_BG, ELOTO_HEADER, 9);
}

// Gambar tiga tombol pilihan pada footer.
void drawTftFooterTriple(const String &leftText, const String &midText, const String &rightText) {
    tft.fillRect(0, 270, 480, 50, ELOTO_BG);
    tft.drawFastHLine(0, 270, 480, ELOTO_DARK_RED);
    
    const int16_t buttonY = 278;
    const uint16_t buttonH = 34;
    const uint16_t buttonW = 144;
    const int16_t xs[3] = { 14, 168, 322 };
    const String texts[3] = { leftText, midText, rightText };
    
    setStoryFont(9);
    tft.setTextDatum(MC_DATUM);
    for (uint8_t i = 0; i < 3; i++) {
        uint16_t fill = (selectedFooterAction == i) ? ELOTO_HEADER : ELOTO_BG;
        uint16_t textColor = (selectedFooterAction == i) ? ELOTO_BG : ELOTO_HEADER;
        
        tft.fillRoundRect(xs[i], buttonY, buttonW, buttonH, 4, fill);
        tft.drawRoundRect(xs[i], buttonY, buttonW, buttonH, 4, ELOTO_HEADER);
        drawTextFit(texts[i], xs[i] + buttonW / 2, buttonY + buttonH / 2, buttonW - 8, textColor, fill, 9);
    }
}

// Periksa cache foto sebelum memasukkan permintaan baru.
bool hasCachedPhotoOnSD(const String &uid, const String &sid) {
    if (!sdCardMounted || sdMutex == NULL) return false;
    String hexUid = uid;
    hexUid.toUpperCase();
    String paths[5] = {
        "/foto/" + photoCacheBaseName(uid, sid) + ".jpg",
        "/foto/" + photoCacheUidBaseName(uid) + ".jpg",
        "/foto/" + hexUid + ".jpg",
        "/foto/" + hexToDecStringUnpadded(hexUid) + ".jpg",
        "/foto/" + uid + ".jpg"
    };
    if (takeSd(pdMS_TO_TICKS(100)) != pdTRUE) return false;

    bool valid = false;
    for (uint8_t i = 0; i < 5 && !valid; ++i) {
        File photo = SD.open(paths[i], FILE_READ);
        if (!photo) continue;
        size_t size = photo.size();
        uint8_t signature[2] = {};
        valid = size > 100 && size <= 60000 &&
            photo.read(signature, sizeof(signature)) == sizeof(signature) &&
            signature[0] == 0xFF && signature[1] == 0xD8 &&
            photo.seek(size - sizeof(signature)) &&
            photo.read(signature, sizeof(signature)) == sizeof(signature) &&
            signature[0] == 0xFF && signature[1] == 0xD9;
        photo.close();
    }
    digitalWrite(SD_CS_PIN, HIGH);
    giveSd();
    return valid;
}

bool isValidJpeg(const uint8_t *data, size_t size) {
    return data && size > 100 && data[0] == 0xFF && data[1] == 0xD8 &&
        data[size - 2] == 0xFF && data[size - 1] == 0xD9;
}

size_t readPhotoBody(NetworkClient &stream, uint8_t *buffer, size_t expectedSize, uint32_t timeoutMs) {
    size_t received = 0;
    uint32_t startedAt = millis();
    while (received < expectedSize && uint32_t(millis() - startedAt) < timeoutMs) {
        size_t chunk = stream.readBytes(buffer + received, expectedSize - received);
        if (chunk == 0) {
            if (!stream.connected()) break;
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        received += chunk;
    }
    return received;
}

// Simpan foto per-chunk agar unduhan TLS tidak membutuhkan buffer JPEG kontigu.
bool cachePhotoStreamToSD(const String &uid, const String &sid, NetworkClient &stream,
        size_t expectedSize, uint32_t timeoutMs) {
    if (!sdCardMounted || !sdMutex || !spiBusMutex || expectedSize <= 100 ||
        expectedSize > 60000 || relayPulseActive) return false;
    if (xSemaphoreTake(sdMutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        Serial.printf("[PHOTO_SYNC] SD cache deferred uid=%s reason=sd_busy\n", uid.c_str());
        return false;
    }

    String base = "/foto/" + photoCacheBaseName(uid, sid);
    String active = base + ".jpg";
    String temporary = base + ".TMP";
    String backup = base + ".BAK";
    bool saved = false;
    bool fileReady = false;
    const char *failureReason = "stream_timeout";
    File photo;
    if (xSemaphoreTakeRecursive(spiBusMutex, portMAX_DELAY) == pdTRUE) {
        digitalWrite(TFT_CS_PIN, HIGH);
        digitalWrite(TOUCH_CS_PIN, HIGH);
        digitalWrite(SD_CS_PIN, HIGH);
        bool directoryReady = SD.exists("/foto") || SD.mkdir("/foto");
        if (directoryReady) {
            File directory = SD.open("/foto", FILE_READ);
            directoryReady = directory && directory.isDirectory();
            if (directory) directory.close();
        }
        if (directoryReady && recoverSdFile(active.c_str(), temporary.c_str(), backup.c_str())) {
            photo = SD.open(temporary, FILE_WRITE);
            fileReady = static_cast<bool>(photo);
        }
        xSemaphoreGiveRecursive(spiBusMutex);
    }
    if (!fileReady) {
        xSemaphoreGive(sdMutex);
        Serial.printf("[PHOTO_SYNC] SD cache open failed uid=%s reason=cache_setup\n", uid.c_str());
        return false;
    }

    uint8_t chunk[512];
    size_t received = 0;
    uint8_t firstBytes[2] = {};
    uint8_t lastBytes[2] = {};
    uint32_t startedAt = millis();
    bool complete = true;
    while (received < expectedSize && uint32_t(millis() - startedAt) < timeoutMs) {
        if (relayPulseActive) {
            complete = false;
            failureReason = "relay_active";
            break;
        }
        size_t requested = expectedSize - received;
        if (requested > sizeof(chunk)) requested = sizeof(chunk);
        size_t count = stream.readBytes(chunk, requested);
        if (count == 0) {
            if (!stream.connected()) {
                complete = false;
                failureReason = "stream_closed";
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1));
            continue;
        }
        if (received < sizeof(firstBytes)) {
            size_t firstCount = sizeof(firstBytes) - received;
            if (firstCount > count) firstCount = count;
            memcpy(firstBytes + received, chunk, firstCount);
        }
        if (count > 1) {
            lastBytes[0] = chunk[count - 2];
            lastBytes[1] = chunk[count - 1];
        } else {
            lastBytes[0] = lastBytes[1];
            lastBytes[1] = chunk[0];
        }
        if (xSemaphoreTakeRecursive(spiBusMutex, portMAX_DELAY) != pdTRUE) {
            complete = false;
            break;
        }
        size_t written = photo.write(chunk, count);
        xSemaphoreGiveRecursive(spiBusMutex);
        if (written != count) {
            complete = false;
            failureReason = "sd_write";
            break;
        }
        received += count;
    }
    complete = complete && received == expectedSize &&
        firstBytes[0] == 0xFF && firstBytes[1] == 0xD8 &&
        lastBytes[0] == 0xFF && lastBytes[1] == 0xD9;
    if (received == expectedSize && (firstBytes[0] != 0xFF || firstBytes[1] != 0xD8 ||
        lastBytes[0] != 0xFF || lastBytes[1] != 0xD9)) failureReason = "invalid_jpeg";

    if (xSemaphoreTakeRecursive(spiBusMutex, portMAX_DELAY) == pdTRUE) {
        photo.flush();
        photo.close();
        if (complete) {
            File verify = SD.open(temporary, FILE_READ);
            bool verifyOpened = static_cast<bool>(verify);
            size_t verifySize = verifyOpened ? verify.size() : 0;
            bool valid = verify && verifySize == expectedSize;
            uint8_t head[2] = {}, tail[2] = {};
            if (verify) {
                valid = valid && verify.read(head, sizeof(head)) == sizeof(head) &&
                    head[0] == 0xFF && head[1] == 0xD8 &&
                    verify.seek(expectedSize - sizeof(tail)) &&
                    verify.read(tail, sizeof(tail)) == sizeof(tail) &&
                    tail[0] == 0xFF && tail[1] == 0xD9;
                verify.close();
            }
            if (!valid) {
                failureReason = "file_verify";
                Serial.printf("[PHOTO_SYNC] Verify detail path=%s opened=%d size=%u head=%02X%02X tail=%02X%02X\n",
                    temporary.c_str(), verifyOpened ? 1 : 0, (unsigned int)verifySize, head[0], head[1], tail[0], tail[1]);
            }
            else if (commitSdFile(active.c_str(), temporary.c_str(), backup.c_str())) saved = true;
            else failureReason = "commit_failed";
        }
        if (!saved && SD.exists(temporary)) SD.remove(temporary);
        digitalWrite(SD_CS_PIN, HIGH);
        xSemaphoreGiveRecursive(spiBusMutex);
    }
    xSemaphoreGive(sdMutex);
    if (!saved) Serial.printf("[PHOTO_SYNC] SD stream cache failed uid=%s sid=%s received=%u expected=%u complete=%d reason=%s\n",
        uid.c_str(), sid.c_str(), (unsigned int)received, (unsigned int)expectedSize,
        complete ? 1 : 0, failureReason);
    return saved;
}

// Simpan JPEG yang sudah utuh di RAM ke cache SD agar tampilan berikutnya tidak perlu internet.
bool cachePhotoBufferToSD(const String &uid, const String &sid, const uint8_t *data, size_t size) {
    if (!sdCardMounted || !isValidJpeg(data, size) || size > 60000 || relayPulseActive) return false;
    if (takeSd(pdMS_TO_TICKS(500)) != pdTRUE) {
        Serial.printf("[PHOTO_SYNC] SD cache deferred uid=%s reason=sd_busy\n", uid.c_str());
        return false;
    }
    String base = "/foto/" + photoCacheBaseName(uid, sid);
    String active = base + ".jpg";
    String temporary = base + ".TMP";
    String backup = base + ".BAK";
    bool saved = false;
    const char *reason = "cache_setup";
    eloto::photo::WriteResult result;
    bool directoryReady = SD.exists("/foto") || SD.mkdir("/foto");
    if (directoryReady) {
        File directory = SD.open("/foto", FILE_READ);
        directoryReady = directory && directory.isDirectory();
        if (directory) directory.close();
    }
    if (directoryReady && recoverSdFile(active.c_str(), temporary.c_str(), backup.c_str())) {
        // SD dipasang di /sd. Tulis tanpa buffer stdio dan periksa fsync/close,
        // lalu bandingkan SEMUA byte hasil baca; File.size() saja tidak cukup.
        String mountedPath = "/sd" + temporary;
        bool valid = eloto::photo::writeVerifiedJpeg(mountedPath.c_str(), data, size, result);
        reason = valid ? "commit_failed" : result.stage;
        saved = valid && commitSdFile(active.c_str(), temporary.c_str(), backup.c_str());
        if (!saved && SD.exists(temporary)) SD.remove(temporary);
    }
    digitalWrite(SD_CS_PIN, HIGH);
    giveSd();
    if (!saved) Serial.printf("[PHOTO_SYNC] SD buffer cache failed uid=%s bytes=%u written=%u on_card=%u reason=%s errno=%d\n",
        uid.c_str(), (unsigned int)size, (unsigned int)result.written,
        (unsigned int)result.verified, reason, result.error);
    else Serial.printf("[PHOTO_SYNC] SD cache verified uid=%s bytes=%u\n",
        uid.c_str(), (unsigned int)result.verified);
    return saved;
}

// Hanya PhotoSync yang mengganti buffer RAM. Selama penulisan, onSd tetap false,
// sehingga layar tidak membebaskan buffer yang sedang dipakai penulis SD.
void servicePhotoDisplayCache() {
    if (!photoSyncMutex || !sdCardMounted || relayPulseActive) return;
    if (xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) != pdTRUE) return;
    uint32_t now = millis();
    bool ready = photoDisplayCachePending && photoDisplayData && !photoDisplayOnSd &&
        (photoDisplayRendered || !photoDisplayRequestedUid.equalsIgnoreCase(photoDisplayUid) ||
            uint32_t(now - photoDisplayReadyAt) >= PHOTO_SYNC_RETRY_MS);
    bool retryAllowed = photoDisplayCacheAttempts < PHOTO_PREFETCH_MAX_RETRIES &&
        (photoDisplayCacheAttempts == 0 || uint32_t(now - photoDisplayCacheAttemptAt) >= PHOTO_SYNC_RETRY_MS);
    if (!ready || !retryAllowed) {
        xSemaphoreGive(photoSyncMutex);
        return;
    }
    uint8_t *data = photoDisplayData;
    size_t size = photoDisplaySize;
    String uid = photoDisplayUid;
    String sid = photoDisplaySid;
    photoDisplayCacheAttemptAt = now;
    ++photoDisplayCacheAttempts;
    xSemaphoreGive(photoSyncMutex);

    // Jangan pegang mutex foto saat menunggu SD/SPI: layar harus bisa memakai RAM.
    bool saved = cachePhotoBufferToSD(uid, sid, data, size);
    if (xSemaphoreTake(photoSyncMutex, portMAX_DELAY) == pdTRUE) {
        if (photoDisplayData == data && photoDisplayUid.equalsIgnoreCase(uid)) {
            photoDisplayOnSd = saved;
            photoDisplayCachePending = !saved;
        }
        xSemaphoreGive(photoSyncMutex);
    }
    // Setelah onSd=true, layar boleh membebaskan data; jangan akses pointer lagi.
}

// Ambil foto backend di task terpisah supaya proses tapping tetap responsif.
bool fetchPhotoFromAPI(const String &uid, const String &sid) {
    uint32_t freeHeap = ESP.getFreeHeap();
    if (WiFi.status() != WL_CONNECTED) {
        Serial.printf("[PHOTO_SYNC] Deferred before GET uid=%s reason=wifi_down status=%d\n",
            uid.c_str(), WiFi.status());
        return false;
    }
    if (freeHeap < 18000) {
        Serial.printf("[PHOTO_SYNC] Deferred before GET uid=%s reason=low_heap free=%lu\n",
            uid.c_str(), (unsigned long)freeHeap);
        return false;
    }
    if (server_host.length() == 0 && !discoverServer()) {
        Serial.printf("[PHOTO_SYNC] Deferred before GET uid=%s reason=backend_discovery_failed\n", uid.c_str());
        return false;
    }

    String lookupIds[2] = { uid, sid };
    bool allNotFound = true;
    for (uint8_t attempt = 0; attempt < 2; ++attempt) {
        String lookupId = lookupIds[attempt];
        lookupId.trim();
        if (lookupId.length() == 0 || lookupId == "-----" ||
            (attempt > 0 && lookupId.equalsIgnoreCase(lookupIds[0]))) continue;

        String photoUrl = getApiUrl("users/photo/") + lookupId + "?size=" +
            String(PHOTO_DISPLAY_SIZE) + "&quality=40&fit=cover";
        ServerHttpClient http;
        // Task foto sendiri: boleh menunggu kunci HTTPS lebih lama daripada gagal lalu menunggu cooldown.
        if (!http.begin(photoUrl, 10000)) {
            Serial.printf("[PHOTO_SYNC] HTTP begin failed uid=%s lookup=%s\n", uid.c_str(), lookupId.c_str());
            return false;
        }
        const char *responseHeaders[] = { "Content-Type" };
        http.collectHeaders(responseHeaders, 1);
        http.addHeader("X-Device-Id", getDeviceId());
        http.setTimeout(3500);
        int code = http.GET();
        int length = code == HTTP_CODE_OK ? http.getSize() : -1;
        String contentType = http.header("Content-Type");
        bool saved = false;
        bool displayReady = false;
        if (code == HTTP_CODE_OK) {
            // Foto kartu yang sedang tampil masuk RAM; sinkron latar langsung ke SD agar tidak dibuang.
            bool wantDisplay = false;
            if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                wantDisplay = photoDisplayRequestedUid.equalsIgnoreCase(normalizeRfidUid(uid));
                xSemaphoreGive(photoSyncMutex);
            }
            uint32_t availableHeap = ESP.getFreeHeap();
            uint32_t largestBlock = ESP.getMaxAllocHeap();
            if (!contentType.startsWith("image/jpeg")) {
                Serial.printf("[PHOTO_SYNC] Unexpected content type uid=%s type=%s HTTP=%d\n",
                    uid.c_str(), contentType.c_str(), code);
            } else if (length <= 100 || length > 60000) {
                Serial.printf("[PHOTO_SYNC] Invalid JPEG size uid=%s content=%d type=%s\n",
                    uid.c_str(), length, contentType.c_str());
            } else if ((wantDisplay || !sdCardMounted || length <= 16384) &&
                       availableHeap > (uint32_t)length + 12000 && largestBlock >= (uint32_t)length) {
                // Foto kecil diunduh ke RAM dulu lalu ditulis sekaligus: kunci SD tidak ditahan
                // selama HTTPS berjalan, jadi tap kartu tetap bisa langsung membaca foto dari SD.
                uint8_t *jpegData = static_cast<uint8_t *>(malloc((size_t)length));
                if (jpegData != NULL) {
                    NetworkClient *stream = http.getStreamPtr();
                    size_t received = stream ?
                        readPhotoBody(*stream, jpegData, (size_t)length, 15000) : 0;
                    if (received == (size_t)length && isValidJpeg(jpegData, received)) {
                        // Lepaskan TLS lebih dulu. Foto layar tidak boleh menunggu flush SD.
                        http.end();
                        uint8_t *retiredData = NULL;
                        size_t retiredSize = 0;
                        String retiredUid, retiredSid;
                        bool retiredCachePending = false;
                        if (photoSyncMutex &&
                            xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                            if (photoDisplayRequestedUid.equalsIgnoreCase(normalizeRfidUid(uid))) {
                                // Lepaskan kepemilikan buffer lama tanpa menahan foto yang baru.
                                retiredData = photoDisplayData;
                                retiredSize = photoDisplaySize;
                                retiredUid = photoDisplayUid;
                                retiredSid = photoDisplaySid;
                                retiredCachePending = photoDisplayCachePending && !photoDisplayOnSd;
                                photoDisplayData = jpegData;
                                photoDisplaySize = received;
                                photoDisplayUid = normalizeRfidUid(uid);
                                photoDisplaySid = sid;
                                photoDisplayOnSd = false;
                                photoDisplayRendered = false;
                                photoDisplayCachePending = true;
                                photoDisplayCacheAttempts = 0;
                                photoDisplayReadyAt = millis();
                                photoDisplayCacheAttemptAt = 0;
                                if (photoMissingUid.equalsIgnoreCase(photoDisplayUid)) photoMissingUid = "";
                                jpegData = NULL;
                                displayReady = true;
                            }
                            xSemaphoreGive(photoSyncMutex);
                        }
                        if (displayReady) {
                            photoAlreadyDrawn = false;
                            forceFullRedraw = true;
                            needsRedraw = true;
                        } else {
                            // Prefetch tanpa layar aktif tetap disimpan ke SD saat itu juga.
                            saved = cachePhotoBufferToSD(uid, sid, jpegData, received);
                        }
                        Serial.printf("[PHOTO_SYNC] Display buffer uid=%s ready=%d heap=%lu\n",
                            uid.c_str(), displayReady ? 1 : 0, (unsigned long)ESP.getFreeHeap());
                        if (retiredData) {
                            // Buffer lama milik task ini; layar sekarang hanya mengakses buffer baru.
                            if (retiredCachePending) {
                                vTaskDelay(pdMS_TO_TICKS(20));
                                cachePhotoBufferToSD(retiredUid, retiredSid, retiredData, retiredSize);
                            }
                            free(retiredData);
                        }
                    } else {
                        Serial.printf("[PHOTO_SYNC] Invalid/truncated JPEG uid=%s received=%u expected=%d start=%02X%02X end=%02X%02X\n",
                            uid.c_str(), (unsigned int)received, length,
                            received > 0 ? jpegData[0] : 0, received > 1 ? jpegData[1] : 0,
                            received > 1 ? jpegData[received - 2] : 0,
                            received > 0 ? jpegData[received - 1] : 0);
                    }
                    if (jpegData) free(jpegData);
                } else {
                    Serial.printf("[PHOTO_SYNC] JPEG allocation failed uid=%s bytes=%d heap=%lu\n",
                        uid.c_str(), length, (unsigned long)availableHeap);
                }
            } else if (sdCardMounted) {
                NetworkClient *stream = http.getStreamPtr();
                saved = stream && cachePhotoStreamToSD(uid, sid, *stream, (size_t)length, 15000);
            } else {
                Serial.printf("[PHOTO_SYNC] Deferred after GET uid=%s bytes=%d heap=%lu largest_block=%lu\n",
                    uid.c_str(), length, (unsigned long)availableHeap, (unsigned long)largestBlock);
            }
        }
        Serial.printf("[PHOTO_SYNC] GET lookup=%s HTTP=%d type=%s content=%d SD_saved=%d display_ready=%d cache_pending=%d heap=%lu\n",
            lookupId.c_str(), code, contentType.c_str(), length, saved ? 1 : 0, displayReady ? 1 : 0,
            displayReady && sdCardMounted ? 1 : 0,
            (unsigned long)ESP.getFreeHeap());
        http.end();
        if (saved || displayReady) return true;
        if (code == HTTP_CODE_OK) return false;
        if (code == HTTP_CODE_NOT_FOUND) continue;
        allNotFound = false;
        if (attempt == 0 && sid.length() > 0 && !sid.equalsIgnoreCase(uid)) {
            Serial.printf("[PHOTO_SYNC] Retrying photo via SID after UID fetch failure uid=%s sid=%s\n",
                uid.c_str(), sid.c_str());
            continue;
        }
        return false;
    }
    if (allNotFound && photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        // VPS tidak punya foto untuk personel ini; layar tidak perlu menunggu.
        photoMissingUid = normalizeRfidUid(uid);
        xSemaphoreGive(photoSyncMutex);
    }
    return false;
}

// Jadwalkan cache foto untuk kartu yang baru diverifikasi.
void requestPhotoSync(const String &uid, const String &sid, bool background) {
    String cleanUid = normalizeRfidUid(uid);
    String cleanSid = sid;
    cleanSid.trim();
    cleanSid.toUpperCase();
    if (cleanUid.length() == 0 || !photoSyncQueue || !photoSyncMutex ||
        WiFi.status() != WL_CONNECTED) return;
    if (xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(10)) != pdTRUE) return;
    if (photoDisplayData && photoDisplaySize > 100 &&
        photoDisplayUid.equalsIgnoreCase(cleanUid)) {
        xSemaphoreGive(photoSyncMutex);
        return;
    }

    uint32_t sidHash = 2166136261UL;
    for (size_t i = 0; i < cleanSid.length(); ++i) {
        sidHash = (sidHash ^ (uint8_t)cleanSid[i]) * 16777619UL;
    }
    unsigned long now = millis();
    // Foto yang sedang ditunggu layar dicoba ulang cepat; prefetch latar memakai jeda panjang.
    uint32_t cooldown = (!background && photoDisplayRequestedUid.equalsIgnoreCase(cleanUid)) ?
        PHOTO_SYNC_RETRY_MS : PHOTO_SYNC_REQUEST_COOLDOWN_MS;
    for (uint8_t i = 0; i < MAX_RAM_USERS; ++i) {
        if (photoSyncAttempts[i].uid.equalsIgnoreCase(cleanUid) &&
            photoSyncAttempts[i].sidHash == sidHash &&
            now - photoSyncAttempts[i].attemptedAt < cooldown) {
            xSemaphoreGive(photoSyncMutex);
            return;
        }
    }

    PhotoSyncJob job = {};
    cleanUid.toCharArray(job.uid, sizeof(job.uid));
    cleanSid.toCharArray(job.sid, sizeof(job.sid));
    job.background = background;
    BaseType_t queued = background ? xQueueSendToBack(photoSyncQueue, &job, 0) :
        xQueueSendToFront(photoSyncQueue, &job, 0);
    if (queued == pdTRUE) {
        photoSyncAttempts[photoSyncAttemptIndex].uid = cleanUid;
        photoSyncAttempts[photoSyncAttemptIndex].sidHash = sidHash;
        photoSyncAttempts[photoSyncAttemptIndex].attemptedAt = now;
        photoSyncAttemptIndex = (photoSyncAttemptIndex + 1) % MAX_RAM_USERS;
    } else {
        Serial.printf("[PHOTO_SYNC] Queue full; request deferred uid=%s\n", cleanUid.c_str());
    }
    xSemaphoreGive(photoSyncMutex);
}

void photoSyncTask(void *pvParameters) {
    (void)pvParameters;
    PhotoSyncJob job;
    for (;;) {
        servicePhotoDisplayCache();
        if (xQueueReceive(photoSyncQueue, &job, pdMS_TO_TICKS(1000)) == pdTRUE) {
            // Prefetch latar menunggu di luar sesi LOTO: SD & jaringan diprioritaskan untuk tap dan BLE.
            if (job.background && (bleBindingActive || isSessionActive)) {
                xQueueSendToBack(photoSyncQueue, &job, 0);
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            String uid(job.uid);
            String sid(job.sid);
            bool alreadyLoaded = false;
            if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                alreadyLoaded = photoDisplayData && photoDisplaySize > 100 &&
                    photoDisplayUid.equalsIgnoreCase(normalizeRfidUid(uid));
                xSemaphoreGive(photoSyncMutex);
            }
            // Skip stale duplicate jobs whose photo is already in the display buffer.
            if (alreadyLoaded) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (fetchPhotoFromAPI(uid, sid)) {
                photoAlreadyDrawn = false;
                forceFullRedraw = true;
                needsRedraw = true;
            } else {
                String cleanUid = normalizeRfidUid(uid);
                String cleanSid = sid;
                cleanSid.trim();
                cleanSid.toUpperCase();
                uint32_t sidHash = 2166136261UL;
                for (size_t i = 0; i < cleanSid.length(); ++i) {
                    sidHash = (sidHash ^ (uint8_t)cleanSid[i]) * 16777619UL;
                }
                if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    for (uint8_t i = 0; i < MAX_RAM_USERS; ++i) {
                        if (photoSyncAttempts[i].uid.equalsIgnoreCase(cleanUid) &&
                            photoSyncAttempts[i].sidHash == sidHash) {
                            photoSyncAttempts[i].attemptedAt = millis();
                            break;
                        }
                    }
                    xSemaphoreGive(photoSyncMutex);
                }
                Serial.printf("[PHOTO_SYNC] Deferred uid=%s sid=%s\n", uid.c_str(), sid.c_str());
                if (job.background && job.retries < PHOTO_PREFETCH_MAX_RETRIES) {
                    // Prefetch gagal karena jaringan sibuk: antrekan lagi di belakang, jangan dibuang.
                    ++job.retries;
                    vTaskDelay(pdMS_TO_TICKS(2000));
                    if (xQueueSendToBack(photoSyncQueue, &job, 0) == pdTRUE) {
                        Serial.printf("[PHOTO_SYNC] Prefetch retry %u queued uid=%s\n",
                            (unsigned int)job.retries, uid.c_str());
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

// Hitung skala dan posisi JPEG agar muat di kotak, lalu siapkan decoder.
bool prepareJpegRender(uint16_t sourceW, uint16_t sourceH, int32_t boxX, int32_t boxY,
                       uint16_t boxW, uint16_t boxH, int32_t &renderX, int32_t &renderY) {
    uint8_t scale = 1;
    while (scale < 8 && (sourceW / scale > boxW || sourceH / scale > boxH)) scale *= 2;
    uint16_t renderW = sourceW / scale;
    uint16_t renderH = sourceH / scale;
    renderX = boxX + (boxW - renderW) / 2;
    renderY = boxY + (boxH - renderH) / 2;
    if (renderX < boxX || renderY < boxY ||
        renderX + renderW > boxX + boxW || renderY + renderH > boxY + boxH) return false;
    tft.fillRect(boxX, boxY, boxW, boxH, TFT_BLACK);
    TJpgDec.setJpgScale(scale);
    TJpgDec.setCallback(tft_output);
    return true;
}

// Gambar foto dari cache SD; tidak melakukan HTTP di jalur input/tampilan.
bool drawPhotoFromAPI(String uid, int32_t boxX, int32_t boxY, uint16_t boxW, uint16_t boxH, const String &sidHint) {
    uid.trim();
    if (uid.length() == 0) return false;

    String hexUid = uid;
    hexUid.toUpperCase();
    String decUid = hexToDecStringUnpadded(hexUid);
    String cleanUid = normalizeRfidUid(uid);
    if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        photoDisplayRequestedUid = cleanUid;
        xSemaphoreGive(photoSyncMutex);
    }
    bool drawn = false;
    if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (photoDisplayData && photoDisplaySize > 100 &&
            photoDisplayUid.equalsIgnoreCase(cleanUid)) {
            uint16_t sourceW = 0, sourceH = 0;
            if (TJpgDec.getJpgSize(&sourceW, &sourceH, photoDisplayData, photoDisplaySize) == JDR_OK &&
                sourceW > 0 && sourceH > 0) {
                int32_t renderX, renderY;
                if (prepareJpegRender(sourceW, sourceH, boxX, boxY, boxW, boxH, renderX, renderY)) {
                    drawn = TJpgDec.drawJpg(renderX, renderY, photoDisplayData, photoDisplaySize) == JDR_OK;
                    Serial.printf("[PHOTO] Online image rendered uid=%s result=%d bytes=%u\n",
                        uid.c_str(), drawn ? 1 : 0, (unsigned int)photoDisplaySize);
                }
            }
            if (drawn) photoDisplayRendered = true;
            // Salinan SD sudah ada: lepas buffer agar heap tidak terfragmentasi untuk TLS/BLE.
            if (drawn && photoDisplayOnSd) {
                free(photoDisplayData);
                photoDisplayData = NULL;
                photoDisplaySize = 0;
                photoDisplayUid = "";
                photoDisplaySid = "";
                photoDisplayOnSd = false;
                photoDisplayRendered = false;
                photoDisplayCachePending = false;
            }
        }
        xSemaphoreGive(photoSyncMutex);
    }
    if (drawn) return true;
    String paths[5] = {
        "/foto/" + photoCacheBaseName(uid, sidHint) + ".jpg",
        "/foto/" + photoCacheUidBaseName(uid) + ".jpg",
        "/foto/" + hexUid + ".jpg",
        "/foto/" + decUid + ".jpg",
        "/foto/" + uid + ".jpg"
    };
    bool invalidJpeg = false;
    bool sdChecked = !sdCardMounted;

    // Tunggu SD singkat saja agar layar dan tap tidak tertahan; layar mencoba lagi bila SD sibuk.
    if (sdCardMounted && takeSd(pdMS_TO_TICKS(300)) == pdTRUE) {
        sdChecked = true;
        for (uint8_t i = 0; i < 5 && !drawn; ++i) {
            File photo = SD.open(paths[i], FILE_READ);
            if (!photo) continue;
            size_t size = photo.size();
            uint8_t signature[2] = {};
            bool valid = size > 100 && size <= 60000 &&
                photo.read(signature, sizeof(signature)) == sizeof(signature) &&
                signature[0] == 0xFF && signature[1] == 0xD8 &&
                photo.seek(size - sizeof(signature)) &&
                photo.read(signature, sizeof(signature)) == sizeof(signature) &&
                signature[0] == 0xFF && signature[1] == 0xD9;
            photo.close();
            if (!valid) {
                if (size > 100) {
                    SD.remove(paths[i]);
                    invalidJpeg = true;
                }
                continue;
            }

            uint16_t sourceW = 0, sourceH = 0;
            if (TJpgDec.getFsJpgSize(&sourceW, &sourceH, paths[i], SD) != JDR_OK ||
                sourceW == 0 || sourceH == 0) {
                SD.remove(paths[i]);
                invalidJpeg = true;
                continue;
            }
            int32_t renderX, renderY;
            if (prepareJpegRender(sourceW, sourceH, boxX, boxY, boxW, boxH, renderX, renderY)) {
                drawn = TJpgDec.drawFsJpg(renderX, renderY, paths[i], SD) == JDR_OK;
                Serial.printf("[PHOTO] SD image rendered uid=%s result=%d bytes=%u\n",
                    uid.c_str(), drawn ? 1 : 0, (unsigned int)size);
                if (!drawn) {
                    SD.remove(paths[i]);
                    invalidJpeg = true;
                }
            }
        }
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    }
    // Unduh hanya bila foto belum ada di RAM/SD; tap kartu tetap memicu pembaruan dari VPS.
    if ((!drawn && sdChecked) || invalidJpeg) requestPhotoSync(uid, sidHint);
    else if (!drawn) Serial.printf("[PHOTO] SD busy; retry draw uid=%s\n", uid.c_str());
    return drawn;
}

// Cek murah (tanpa SD) apakah foto UID ini sudah siap di buffer RAM.
bool photoReadyInRam(const String &uid) {
    bool ready = false;
    String cleanUid = normalizeRfidUid(uid);
    if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        ready = photoDisplayData && photoDisplaySize > 100 && photoDisplayUid.equalsIgnoreCase(cleanUid);
        xSemaphoreGive(photoSyncMutex);
    }
    return ready;
}

// VPS sudah menjawab 404 untuk foto UID ini.
bool photoKnownMissing(const String &uid) {
    bool missing = false;
    String cleanUid = normalizeRfidUid(uid);
    if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
        missing = photoMissingUid.equalsIgnoreCase(cleanUid);
        xSemaphoreGive(photoSyncMutex);
    }
    return missing;
}

// Kenali nama event yang berasal dari tap kartu.
bool isTapEventName(String event) {
    event.toUpperCase();
    return event.indexOf("SUPERVISOR_LOCK_IN") != -1 ||
            event.indexOf("SUPERVISOR_EXTRA_LOCK_IN") != -1 ||
            event.indexOf("SUPERVISOR_LOG_OUT") != -1 ||
            event.indexOf("SUPERVISOR_EXTRA_LOG_OUT") != -1 ||
            event.indexOf("MECHANIC_LOG_IN") != -1 ||
            event.indexOf("MECHANIC_LOG_OUT") != -1 ||
            event.indexOf("REFUEL_START") != -1 ||
            event.indexOf("REFUEL_END") != -1 ||
            event.indexOf("MECHANIC_FORCED_OUT") != -1 ||
            event.indexOf("SUPERVISOR_FORCED_OUT") != -1 ||
            event.indexOf("SUPERVISOR_TAKEOVER") != -1;
}

// Kenali variasi nama peran pengawas.
bool checkIsSupervisorRole(String role) {
    String r = role; r.toUpperCase(); r.trim();
    return (r.indexOf("PENGAWAS") != -1 || 
            r.indexOf("SUPERVISOR") != -1 || 
            r.indexOf("SPV") != -1 || 
            r.indexOf("K3") != -1 || 
            r.indexOf("ADMIN") != -1);
}

// Periksa apakah personel antrean adalah pengawas.
bool isQueueSupervisor(int index) {
    return index >= 0 && index <= safetyQueue.topIndex &&
            checkIsSupervisorRole(safetyQueue.workers[index].role);
}

// Hitung mekanik yang sedang masuk antrean.
int countQueueMechanics() {
    int count = 0;
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (!isQueueSupervisor(i)) count++;
    }
    return count;
}

// Hitung pengawas yang sedang masuk antrean.
int countQueueSupervisors() {
    int count = 0;
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (isQueueSupervisor(i)) count++;
    }
    return count;
}

int countTeamMembers(uint8_t team) {
    int count = 0;
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (safetyQueue.workers[i].team == team) count++;
    }
    return count;
}

int countTeamMechanics(uint8_t team) {
    int count = 0;
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (safetyQueue.workers[i].team == team && !isQueueSupervisor(i)) count++;
    }
    return count;
}

// Pengawas tim adalah pengawas pertama yang tercatat pada tim tersebut.
int teamLeadIndex(uint8_t team) {
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (safetyQueue.workers[i].team == team && isQueueSupervisor(i)) return i;
    }
    return -1;
}

// Mekanik tim yang paling akhir tap masuk, untuk foto di layar tapping masuk.
int lastTeamMechanicIndex(uint8_t team) {
    for (int i = safetyQueue.topIndex; i >= 0; i--) {
        if (safetyQueue.workers[i].team == team && !isQueueSupervisor(i)) return i;
    }
    return -1;
}

int activeTeamCount() {
    int count = 0;
    for (uint8_t t = 0; t < MAX_WORKERS; t++) {
        if (countTeamMembers(t) > 0) count++;
    }
    return count;
}

// Setiap tim butuh satu pengawas, jadi nomor tim tidak pernah melebihi MAX_WORKERS.
int findFreeTeam() {
    for (uint8_t t = 0; t < MAX_WORKERS; t++) {
        if (countTeamMembers(t) == 0) return t;
    }
    return -1;
}

// Urutan pekerjaan mengikuti urutan pengawasnya tap masuk.
int activeTeamAt(int position) {
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        uint8_t team = safetyQueue.workers[i].team;
        if (teamLeadIndex(team) == i && position-- == 0) return team;
    }
    return -1;
}

int teamOrderNumber(uint8_t team) {
    int lead = teamLeadIndex(team);
    int number = 0;
    for (int i = 0; i <= lead; i++) {
        if (teamLeadIndex(safetyQueue.workers[i].team) == i) number++;
    }
    return lead >= 0 ? number : team + 1;
}

String jobLabel(uint8_t team) {
    int lead = teamLeadIndex(team);
    return "PEKERJAAN " + String(teamOrderNumber(team)) + " (" +
        (lead >= 0 ? safetyQueue.workers[lead].name : String("-")) + ")";
}

// Pastikan activeTeam menunjuk pekerjaan yang masih ada (mis. setelah pekerjaan lain selesai).
void ensureActiveTeam() {
    if (countTeamMembers(activeTeam) == 0 && safetyQueue.topIndex >= 0) {
        activeTeam = safetyQueue.workers[0].team;
    }
}

// DAFTAR PERSONEL berisi personel pekerjaan activeTeam.
int workerListCount() {
    return countTeamMembers(activeTeam);
}

int workerListQueueIndex(int position) {
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (safetyQueue.workers[i].team == activeTeam && position-- == 0) return i;
    }
    return -1;
}

// UID tersimpan dapat berformat heksadesimal atau desimal (data offline lama).
bool uidMatches(const String &stored, const String &uid) {
    return stored.length() > 0 && (stored.equalsIgnoreCase(uid) ||
        stored.equalsIgnoreCase(hexToDecStringPadded(uid)) ||
        stored.equalsIgnoreCase(hexToDecStringUnpadded(uid)));
}

int freeQueueSlots() {
    return MAX_WORKERS - (safetyQueue.topIndex + 1);
}

// Batas atas target mekanik tim aktif: yang sudah masuk + slot antrean yang tersisa.
int maxTeamMechanicTarget() {
    return countTeamMechanics(activeTeam) + freeQueueSlots();
}

// Pengawas utama = personel indeks 0 (pengawas tim paling awal yang masih di unit).
void syncMainSupervisor() {
    if (safetyQueue.topIndex < 0) return;
    supervisorUID = safetyQueue.workers[0].uid;
    supervisorName = safetyQueue.workers[0].name;
    supervisorRole = safetyQueue.workers[0].role;
}

// Normalisasi UID sebelum pencarian atau penyimpanan.
String normalizeRfidUid(String uid) {
    uid.trim(); uid.replace(" ", ""); uid.replace(":", ""); uid.replace("-", ""); uid.toUpperCase();
    return uid;
}

// Samakan variasi penulisan peran personel.
String normalizeUserRole(String role) {
    role.trim(); role.replace("\r", ""); role.replace("\n", ""); role.toUpperCase();
    if (checkIsSupervisorRole(role)) return "PENGAWAS";
    if (role.indexOf("FUEL") != -1 || role.indexOf("BBM") != -1) return "FUELMAN";
    return "MEKANIK";
}

// Kenali peran petugas pengisian bahan bakar.
bool isFuelmanRole(const String &role) {
    String r = role; r.trim(); r.toUpperCase();
    return (r.indexOf("FUEL") != -1 || r.indexOf("BBM") != -1);
}

const char *const GEO_MECHANIC_MACS[] = { "" };
const uint32_t GEO_TAG_TIMEOUT_MS = 25000;
const uint32_t GEO_WARNING_DELAY_MS = 3000;
// HTTPS pauses the scanner; keep health valid across one TLS request.
const uint32_t GEO_SCANNER_STALE_MS = 30000;
// Muat iTag seluruh personel plus beberapa iTag asing di sekitar; overflow membuat status BLE tidak valid.
const uint8_t GEO_MAX_TAGS = MAX_WORKERS + 14;
static_assert(MAX_WORKERS + 14 <= 255, "GEO_MAX_TAGS harus muat di uint8_t");
// Tag hilang bila tidak terlihat selama 30 detik pemindaian aktif; jeda HTTPS tidak ikut dihitung.
// iTag murah memancar tiap 1-3 detik dan kadang terlewat, jadi batas pendek membuat tag berkedip.
const uint32_t GEO_TAG_SCAN_TIMEOUT_MS = 30000;
// Saat tap kartu, iTag terdeteksi yang belum dipakai otomatis diikat ke personel itu untuk sesi ini.
const uint32_t GEO_BIND_WINDOW_MS = 30000;
// MAC disimpan 6 byte (urutan tampilan, byte tertinggi dulu), bukan teks 18 byte: 64 tag x 2 salinan
// hemat 2 KB heap agar BLE tetap bisa init dengan kapasitas 50 personel.
struct GeoTag { uint8_t mac[6]; int8_t rssi; uint32_t seen; uint32_t seenScanMs; };
static_assert(sizeof(GeoTag) == 16, "GeoTag harus tetap 16 byte");
GeoTag geoTags[GEO_MAX_TAGS] = {};

// Teks MAC "AA:BB:CC:DD:EE:FF" (format worker.bleMac dan backend) dari 6 byte GeoTag.
void geoMacText(const uint8_t mac[6], char out[18]) {
    snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

// Ubah teks MAC "AA:BB:CC:DD:EE:FF" (besar/kecil huruf bebas) menjadi 6 byte; false bila format tidak
// valid. Parser manual: sscanf menambah ~11 KB flash dan memakan stack loop yang hanya 8 KB.
bool geoParseMac(const char *text, uint8_t out[6]) {
    if (!text) return false;
    for (uint8_t i = 0; i < 6; ++i) {
        uint8_t value = 0;
        for (uint8_t k = 0; k < 2; ++k) {
            char c = *text++;
            uint8_t nibble;
            if (c >= '0' && c <= '9') nibble = c - '0';
            else if (c >= 'A' && c <= 'F') nibble = c - 'A' + 10;
            else if (c >= 'a' && c <= 'f') nibble = c - 'a' + 10;
            else return false;
            value = (uint8_t)((value << 4) | nibble);
        }
        out[i] = value;
        if (i < 5 && *text++ != ':') return false;
    }
    return true;
}
uint8_t geoTagCount = 0;
portMUX_TYPE geoMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t geoScanHeartbeat = 0, geoOverflowSeen = 0;
bool geoScanCompleted = false, geoOverflow = false;
uint32_t geoAdvertisements = 0, geoTagAdvertisements = 0;
uint32_t geoActiveScanTotalMs = 0;
// Snapshot nomor BLE per personel untuk layar dan laporan backend (dilindungi geoMux).
// UID kartu RD6300 selalu 10 karakter heksadesimal (sama dengan NetworkJob.uid[16]); rssi 1 byte.
struct GeoSlotSnap { char mac[18]; char sid[12]; char uid[16]; int8_t rssi; bool present; bool pending; };
GeoSlotSnap geoSlotSnap[MAX_WORKERS] = {};
uint8_t geoSlotSnapCount = 0;
volatile uint32_t geoSnapVersion = 0;
int geoUnknownCount = 0, geoUntaggedCount = 0;
// Selama ada personel yang baru tap dan iTag-nya belum terikat, HTTPS latar ditunda agar BLE terus memindai.
volatile bool bleBindingActive = false;
TaskHandle_t geoTaskHandle = NULL;
volatile bool bleScannerRestartedForTls = false;
int geoCount = 0, geoTapCount = 0;
bool geoHealthy = false, geoWarning = false;
bool geoPending = false;
uint32_t geoPendingSince = 0;
uint32_t geoLastPaint = 0;
bool geoBannerWasVisible = false;

void deinitBleForTls() {
    if (geoTaskHandle != NULL) {
        TaskHandle_t scanner = geoTaskHandle;
        geoTaskHandle = NULL;
        vTaskDelete(scanner);
        vTaskDelay(pdMS_TO_TICKS(10));
        Serial.println("[BLE] Scanner task stopped for HTTPS heap");
    }
    if (bleStackInitialized) {
        NimBLEDevice::deinit(true);
        bleStackInitialized = false;
        Serial.println("[BLE] Host paused for HTTPS heap");
    }
}

void resumeBleScannerAfterTls() {
    if (geoTaskHandle != NULL || bleHalted) return;
    bleScannerRestartedForTls = true;
    if (xTaskCreatePinnedToCore(geoScanTask, "BLEConfirm", 6144,
            NULL, 1, &geoTaskHandle, 0) != pdPASS) {
        geoTaskHandle = NULL;
        bleScannerRestartedForTls = false;
        Serial.println("[BLE] Failed to restart scanner after HTTPS");
    }
}

// Batasi alamat BLE ke format MAC yang valid.
bool geoAllowedMac(const char *mac) {
    bool configured = false;
    for (const char *allowed : GEO_MECHANIC_MACS) {
        if (!allowed[0]) continue;
        configured = true;
        if (strcasecmp(mac, allowed) == 0) return true;
    }
    return !configured;
}

bool advertisedNameContains(const NimBLEAdvertisedDevice *device, const char *needle) {
    const auto &payload = device->getPayload();
    const size_t needleLength = strlen(needle);
    if (needleLength == 0) return false;

    for (size_t offset = 0; offset < payload.size();) {
        const uint8_t fieldLength = payload[offset];
        if (fieldLength == 0) break;
        if (static_cast<size_t>(fieldLength) + 1 > payload.size() - offset) break;

        const uint8_t fieldType = payload[offset + 1];
        if ((fieldType == 0x08 || fieldType == 0x09) && fieldLength > 1) {
            const size_t nameStart = offset + 2;
            const size_t nameLength = fieldLength - 1;
            for (size_t start = 0; start + needleLength <= nameLength; ++start) {
                size_t index = 0;
                while (index < needleLength &&
                    toupper(payload[nameStart + start + index]) == toupper(needle[index])) {
                    ++index;
                }
                if (index == needleLength) return true;
            }
        }
        offset += static_cast<size_t>(fieldLength) + 1;
    }
    return false;
}

class GeoAdvertCallbacks : public NimBLEScanCallbacks {
    void onResult(const NimBLEAdvertisedDevice *device) override {
        if (!device) return;
        portENTER_CRITICAL(&geoMux);
        ++geoAdvertisements;
        portEXIT_CRITICAL(&geoMux);

        const uint8_t *address = device->getAddress().getVal();
        const uint8_t macBytes[6] = { address[5], address[4], address[3], address[2], address[1], address[0] };
        char mac[18];
        geoMacText(macBytes, mac);
        if (!geoAllowedMac(mac)) return;
        if (advertisedNameContains(device, "WATCH") || advertisedNameContains(device, "HAYLOU") ||
            advertisedNameContains(device, "BAND") || advertisedNameContains(device, "BUDS") ||
            advertisedNameContains(device, "PHONE")) return;
        bool itag = (device->haveServiceUUID() &&
            (device->isAdvertisingService(NimBLEUUID((uint16_t)0x1802)) ||
                device->isAdvertisingService(NimBLEUUID((uint16_t)0xFFE0)))) ||
            advertisedNameContains(device, "ITAG") || advertisedNameContains(device, "ISEARCH");

        uint32_t now = millis();
        const int8_t rssi = (int8_t)constrain(device->getRSSI(), -128, 127);
        portENTER_CRITICAL(&geoMux);
        if (itag) ++geoTagAdvertisements;
        for (uint8_t i = 0; i < geoTagCount; ++i) {
            if (memcmp(macBytes, geoTags[i].mac, sizeof(macBytes)) == 0) {
                geoTags[i].seen = now; geoTags[i].rssi = rssi;
                geoTags[i].seenScanMs = geoActiveScanTotalMs;
                portEXIT_CRITICAL(&geoMux); return;
            }
        }
        if (itag) {
            if (geoTagCount < GEO_MAX_TAGS) {
                memcpy(geoTags[geoTagCount].mac, macBytes, sizeof(macBytes));
                geoTags[geoTagCount].rssi = rssi;
                geoTags[geoTagCount].seenScanMs = geoActiveScanTotalMs;
                geoTags[geoTagCount++].seen = now;
            } else { geoOverflow = true; geoOverflowSeen = now; }
        }
        portEXIT_CRITICAL(&geoMux);
    }
};

// Pindai tag BLE pada task terpisah.
void geoScanTask(void *unused) {
    if (!bleScannerRestartedForTls) vTaskDelay(pdMS_TO_TICKS(1500));
    bleScannerRestartedForTls = false;
    static GeoAdvertCallbacks callbacks;
    for (;;) {
        uint32_t scanStart = millis();
        uint32_t activeScanMs = 0;
        while (activeScanMs < 2000) {
            if (!bleStackInitialized) {
                // Tunggu burst HTTPS selesai; deinit/init beruntun memecah heap.
                if (uint32_t(millis() - lastNetworkIoReleasedAt) < BLE_RESUME_QUIET_MS ||
                    networkIoRequestPending()) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                // NimBLEDevice::init() menunggu sync tanpa batas; jangan mulai saat heap tidak cukup.
                uint32_t freeHeap = ESP.getFreeHeap();
                uint32_t largestBlock = ESP.getMaxAllocHeap();
                if (freeHeap < BLE_INIT_MIN_FREE_HEAP || largestBlock < BLE_INIT_MIN_BLOCK) {
                    static uint32_t lastLowHeapLog = 0;
                    if (uint32_t(millis() - lastLowHeapLog) >= 10000) {
                        lastLowHeapLog = millis();
                        Serial.printf("[BLE] Init postponed: heap free=%u largest=%u\n",
                            (unsigned int)freeHeap, (unsigned int)largestBlock);
                    }
                    vTaskDelay(pdMS_TO_TICKS(1000));
                    continue;
                }
            }
            SemaphoreHandle_t ioMutex = networkIoMutex;
            if (networkIoRequestPending() || !ioMutex ||
                xSemaphoreTake(ioMutex, pdMS_TO_TICKS(100)) != pdTRUE) {
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            if (networkIoRequestPending()) {
                xSemaphoreGive(ioMutex);
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            setNetworkIoOwner("BLE scan");
            if (!bleStackInitialized) {
                setNetworkIoOwner("BLE init");
                uint32_t initFree = ESP.getFreeHeap();
                uint32_t initLargest = ESP.getMaxAllocHeap();
                bleInitStartedAt = millis();
                bleInitInProgress = true;
                bool initialized = NimBLEDevice::init("ELOTO_iTag_Confirm");
                bleInitInProgress = false;
                if (!initialized) {
                    xSemaphoreGive(ioMutex);
                    Serial.printf("[BLE] Init failed free=%u largest=%u; retrying later\n",
                        (unsigned int)initFree, (unsigned int)initLargest);
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }
                Serial.printf("[BLE] Scanner started init_ms=%lu free_before=%u largest_before=%u free_after=%u\n",
                    (unsigned long)(millis() - bleInitStartedAt), (unsigned int)initFree,
                    (unsigned int)initLargest, (unsigned int)ESP.getFreeHeap());
                setNetworkIoOwner("BLE scan");
                NimBLEScan *scan = NimBLEDevice::getScan();
                // Refresh known tags on repeated advertisements so presence does not expire.
                scan->setScanCallbacks(&callbacks, true);
                scan->setActiveScan(true);
                // Window = interval: radio mendengar 100% selama slice scan (Wi-Fi sedang diam karena mutex).
                scan->setInterval(160);
                scan->setWindow(160);
                scan->setMaxResults(0);
                bleStackInitialized = true;
            }
            NimBLEScan *scan = NimBLEDevice::getScan();
            uint32_t sliceStartedAt = millis();
            // Bounded scan: blocking getResults() waits forever if the scan-end
            // event is lost (Wi-Fi coex), which would hold networkIoMutex forever.
            bool sliceScanned = scan->start(250, false, true);
            if (sliceScanned) {
                while (scan->isScanning() && uint32_t(millis() - sliceStartedAt) < 1000) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
                if (scan->isScanning()) {
                    scan->stop();
                    Serial.println("[BLE] Scan slice timed out; stopped");
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            uint32_t sliceMs = uint32_t(millis() - sliceStartedAt);
            activeScanMs += sliceMs;
            scan->clearResults();
            xSemaphoreGive(ioMutex);
            // Mark progress per slice so TLS pauses do not reset scanner health.
            if (sliceScanned) {
                portENTER_CRITICAL(&geoMux);
                geoScanHeartbeat = millis(); geoScanCompleted = true;
                geoActiveScanTotalMs += sliceMs;
                portEXIT_CRITICAL(&geoMux);
            }
            vTaskDelay(pdMS_TO_TICKS(1));
        }
        uint32_t now = millis();
        portENTER_CRITICAL(&geoMux);
        for (uint8_t i = 0; i < geoTagCount;) {
            if (uint32_t(geoActiveScanTotalMs - geoTags[i].seenScanMs) > GEO_TAG_SCAN_TIMEOUT_MS) {
                geoTags[i] = geoTags[--geoTagCount];
            } else ++i;
        }
        if (geoOverflow && uint32_t(now - geoOverflowSeen) > GEO_TAG_TIMEOUT_MS)
            geoOverflow = false;
        portEXIT_CRITICAL(&geoMux);

        static uint32_t lastDiagnosticsAt = 0;
        if (uint32_t(now - lastDiagnosticsAt) >= 10000) {
            uint32_t advertisements;
            uint32_t tagAdvertisements;
            uint8_t tagCount;
            portENTER_CRITICAL(&geoMux);
            advertisements = geoAdvertisements;
            tagAdvertisements = geoTagAdvertisements;
            tagCount = geoTagCount;
            geoAdvertisements = 0;
            geoTagAdvertisements = 0;
            portEXIT_CRITICAL(&geoMux);
            Serial.printf("[BLE] scan window adverts=%lu itag_candidates=%lu tags=%u scan_ms=%lu heap=%u\n",
                (unsigned long)advertisements, (unsigned long)tagAdvertisements,
                tagCount, (unsigned long)activeScanMs, (unsigned int)ESP.getFreeHeap());
            bleTaskStackFree = (int32_t)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t));
            lastDiagnosticsAt = now;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

// Flag HEAP_DEBUG=1 (config SD): tiap 10 detik cetak heap bebas, blok terbesar, heap terendah sejak
// menyala, sisa stack tiap task, dan status BLE, untuk mengukur margin heap langsung di alat.
void serviceHeapDebug() {
    static uint32_t lastAt = 0;
    if (!heapDebugEnabled || uint32_t(millis() - lastAt) < 10000) return;
    lastAt = millis();
    auto stackFree = [](TaskHandle_t task) -> int {
        return task ? (int)(uxTaskGetStackHighWaterMark(task) * sizeof(StackType_t)) : -1;
    };
    Serial.printf("[HEAP] free=%u largest=%u min=%u | stack_free loop=%d net=%d photo=%d ble=%d | "
        "ble init=%d halted=%d need_free=%u need_block=%u\n",
        (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap(), (unsigned int)ESP.getMinFreeHeap(),
        (int)(uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t)),  // NULL = task loop sendiri
        stackFree(networkTaskHandle), stackFree(photoSyncTaskHandle), (int)bleTaskStackFree,
        bleStackInitialized ? 1 : 0, bleHalted ? 1 : 0,
        (unsigned int)BLE_INIT_MIN_FREE_HEAP, (unsigned int)BLE_INIT_MIN_BLOCK);
}

// Hitung tag mekanik yang terdeteksi.
int geoMechanicsTapped() {
    int total = 0;
    for (int i = 0; i <= safetyQueue.topIndex; ++i) {
        if (!isQueueSupervisor(i) && !isFuelmanRole(safetyQueue.workers[i].role)) ++total;
    }
    return total;
}

// Cek apakah MAC sudah terikat ke personel di antrean.
bool geoMacBoundInQueue(const char *mac) {
    for (int i = 0; i <= safetyQueue.topIndex; ++i) {
        if (safetyQueue.workers[i].bleMac[0] && strcasecmp(safetyQueue.workers[i].bleMac, mac) == 0) return true;
    }
    return false;
}

// Perbarui status geofence dari hasil pemindaian BLE.
void serviceGeofence() {
    uint32_t now = millis();
    int count; uint32_t heartbeat; bool completed, overflow;
    // Static: hanya dipanggil dari loop(); array besar tidak muat aman di stack loop 8 KB.
    static GeoTag tags[GEO_MAX_TAGS];
    portENTER_CRITICAL(&geoMux);
    count = geoTagCount; heartbeat = geoScanHeartbeat;
    completed = geoScanCompleted; overflow = geoOverflow;
    memcpy(tags, geoTags, sizeof(GeoTag) * count);
    portEXIT_CRITICAL(&geoMux);

    bool healthy = completed && !overflow && uint32_t(now - heartbeat) <= GEO_SCANNER_STALE_MS;
    int taps = geoMechanicsTapped();

    // Status "sudah terikat ke personel" per tag dihitung sekali (teks MAC hanya dibuat di sini).
    static bool tagBound[GEO_MAX_TAGS];
    for (int t = 0; t < count; ++t) {
        char text[18];
        geoMacText(tags[t].mac, text);
        tagBound[t] = geoMacBoundInQueue(text);
    }

    // Nomor BLE = urutan tap. iTag terkuat yang belum dipakai langsung diikat ke personel yang tap,
    // tanpa syarat jarak. Personel "TANPA iTAG" otomatis mendapat iTag baru yang muncul selama sesi.
    bool queueChanged = false;
    bool boundThisPass = false;
    for (int i = 0; i <= safetyQueue.topIndex; ++i) {
        WorkerInfo &worker = safetyQueue.workers[i];
        if (worker.bleMac[0] || boundThisPass) continue;
        bool lateBinding = worker.bleBindSince == 0;
        if (lateBinding && !isSessionActive) continue;
        if (!lateBinding && uint32_t(now - worker.bleBindSince) > GEO_BIND_WINDOW_MS) {
            worker.bleBindSince = 0;
            queueChanged = true;
            Serial.printf("[BLE] BLE %d %s: iTag tidak ditemukan saat tap\n", i + 1, worker.name.c_str());
            logAuditAsync("BLE_TAG_NOT_FOUND", worker.uid);
            continue;
        }
        int best = -1;
        for (int t = 0; t < count; ++t) {
            if (tagBound[t]) continue;
            if (best < 0 || tags[t].rssi > tags[best].rssi) best = t;
        }
        if (best >= 0) {
            geoMacText(tags[best].mac, worker.bleMac);
            tagBound[best] = true;
            worker.bleBindSince = 0;
            queueChanged = true;
            boundThisPass = true;
            Serial.printf("[BLE] BLE %d %s terikat ke iTag %s rssi=%d%s\n",
                i + 1, worker.name.c_str(), worker.bleMac, tags[best].rssi, lateBinding ? " (susulan)" : "");
            logAuditAsync("BLE_TAG_BOUND", worker.uid);
        }
    }
    if (queueChanged) saveSessionToSD();

    // Hanya status ringkas per personel yang disimpan di sini; uid/sid/mac disalin dari antrean
    // langsung ke geoSlotSnap saat ada perubahan, jadi tidak perlu buffer slot 3 KB.
    static bool slotPresent[MAX_WORKERS];
    static int8_t slotRssi[MAX_WORKERS];
    uint8_t slotCount = 0;
    int untagged = 0;
    bool anyPending = false;
    uint32_t signature = 2166136261UL;
    auto mix = [&signature](const char *text) {
        for (; *text; ++text) signature = (signature ^ (uint8_t)*text) * 16777619UL;
        signature = (signature ^ 0xFF) * 16777619UL;
    };
    for (int i = 0; i <= safetyQueue.topIndex && slotCount < MAX_WORKERS; ++i, ++slotCount) {
        const WorkerInfo &worker = safetyQueue.workers[i];
        bool pending = !worker.bleMac[0] && worker.bleBindSince != 0;
        bool present = false;
        int rssi = 0;
        if (pending) anyPending = true;
        if (worker.bleMac[0]) {
            uint8_t workerMac[6];
            if (geoParseMac(worker.bleMac, workerMac)) {
                for (int t = 0; t < count; ++t) {
                    if (memcmp(tags[t].mac, workerMac, sizeof(workerMac)) == 0) { present = true; rssi = tags[t].rssi; break; }
                }
            }
        } else if (!pending) {
            ++untagged;
        }
        slotPresent[i] = present;
        slotRssi[i] = (int8_t)constrain(rssi, -128, 127);
        mix(worker.uid.c_str()); mix(worker.bleMac); mix(present ? "1" : "0"); mix(pending ? "P" : "-");
    }
    int unknown = 0;
    for (int t = 0; t < count; ++t) {
        if (tagBound[t]) continue;
        ++unknown;
        char text[18];
        geoMacText(tags[t].mac, text);
        mix(text);
    }
    mix(healthy ? "H" : "U");

    static uint32_t lastSignature = 0;
    if (signature != lastSignature) {
        lastSignature = signature;
        // Salinan string singkat tanpa alokasi, setara memcpy snapshot lama di bawah kunci yang sama.
        portENTER_CRITICAL(&geoMux);
        for (uint8_t i = 0; i < slotCount; ++i) {
            const WorkerInfo &worker = safetyQueue.workers[i];
            GeoSlotSnap &slot = geoSlotSnap[i];
            strlcpy(slot.mac, worker.bleMac, sizeof(slot.mac));
            strlcpy(slot.sid, worker.sid.c_str(), sizeof(slot.sid));
            strlcpy(slot.uid, worker.uid.c_str(), sizeof(slot.uid));
            slot.pending = !worker.bleMac[0] && worker.bleBindSince != 0;
            slot.present = slotPresent[i];
            slot.rssi = slotRssi[i];
        }
        geoSlotSnapCount = slotCount;
        ++geoSnapVersion;
        portEXIT_CRITICAL(&geoMux);
        if (currentState == STATE_GEOFENCE) needsRedraw = true;
    }

    // Peringatan: setiap iTag yang tidak terikat ke tap mana pun, tanpa toleransi untuk personel tanpa iTag.
    bool excess = isSessionActive && healthy && !anyPending && unknown > 0;
    if (excess) {
        if (!geoPending) { geoPending = true; geoPendingSince = now; }
    } else geoPending = false;
    bool warning = excess && uint32_t(now - geoPendingSince) >= GEO_WARNING_DELAY_MS;

    if (warning != geoWarning) {
        logAuditAsync(warning ? "BLE_COUNT_WARNING" : "BLE_WARNING_ENDED", "SYSTEM");
    }

    if ((count != geoCount || taps != geoTapCount || healthy != geoHealthy) && currentState == STATE_GEOFENCE) {
        needsRedraw = true;
    }
    if (healthy != geoHealthy && isSessionActive) {
        needsRedraw = true;
    }
    geoCount = count; geoTapCount = taps; geoHealthy = healthy; geoWarning = warning;
    geoUnknownCount = unknown; geoUntaggedCount = untagged;
    bleBindingActive = anyPending;
}

// Kirim nomor BLE per personel dan tag terdeteksi ke backend.
// Setiap HTTPS menjeda BLE, jadi kirim saat ada perubahan atau sebagai heartbeat berkala.
void reportBlePresence() {
    static uint32_t lastSentAt = 0;
    static uint32_t lastSentVersion = 0;
    static bool sentOnce = false;
    static bool retryPending = false;
    if (WiFi.status() != WL_CONNECTED || ESP.getFreeHeap() < 30000) return;

    uint32_t now = millis();
    uint32_t version = geoSnapVersion;
    uint32_t heartbeatMs = isSessionActive ? 15000 : 60000;
    bool changed = !sentOnce || retryPending || version != lastSentVersion;
    if (!(changed && uint32_t(now - lastSentAt) >= 3000) && uint32_t(now - lastSentAt) < heartbeatMs) return;
    if (bleBindingActive && uint32_t(now - lastSentAt) < heartbeatMs) return;

    // Salinan di heap sementara: stack NetworkTask disisakan untuk TLS, dan array static akan
    // memakan heap permanen. Semua dilepas sebelum HTTPS dimulai.
    struct MacBytes { uint8_t v[6]; };
    String payload;
    uint8_t slotCount, tagCount;
    {
        std::unique_ptr<GeoSlotSnap[]> slots(new (std::nothrow) GeoSlotSnap[MAX_WORKERS]);
        std::unique_ptr<MacBytes[]> macs(new (std::nothrow) MacBytes[GEO_MAX_TAGS]);
        if (!slots || !macs) return;  // heap sempit: coba lagi pada panggilan berikutnya
        portENTER_CRITICAL(&geoMux);
        slotCount = geoSlotSnapCount;
        memcpy(slots.get(), geoSlotSnap, sizeof(GeoSlotSnap) * slotCount);
        tagCount = geoTagCount;
        for (uint8_t i = 0; i < tagCount; ++i) memcpy(macs[i].v, geoTags[i].mac, sizeof(macs[i].v));
        portEXIT_CRITICAL(&geoMux);

        lastSentAt = now;
        lastSentVersion = version;
        sentOnce = true;
        retryPending = false;

        DynamicJsonDocument doc(3072);
        doc["id_box"] = getDeviceId();
        doc["scan_ok"] = geoHealthy;
        JsonArray tags = doc.createNestedArray("ble_tags");
        for (uint8_t i = 0; i < tagCount; ++i) {
            char text[18];
            geoMacText(macs[i].v, text);
            tags.add(String(text));  // String selalu disalin ArduinoJson; buffer text dipakai ulang
        }
        JsonArray slotArray = doc.createNestedArray("ble_slots");
        for (uint8_t i = 0; i < slotCount; ++i) {
            JsonObject slot = slotArray.createNestedObject();
            slot["slot"] = i + 1;
            slot["sid"] = (const char *)slots[i].sid;
            slot["uid"] = (const char *)slots[i].uid;
            if (slots[i].mac[0]) slot["mac"] = (const char *)slots[i].mac;
            else slot["mac"] = nullptr;
            slot["present"] = slots[i].present;
            slot["pending"] = slots[i].pending;
            if (slots[i].present) slot["rssi"] = (int)slots[i].rssi;
        }
        serializeJson(doc, payload);
    }

    ServerHttpClient http;
    if (!http.begin(getApiUrl("loto/presence"))) {
        Serial.printf("[BLE_PRESENCE] Deferred tags=%u reason=http_begin_failed\n", (unsigned int)tagCount);
        retryPending = true;  // jaringan sibuk: coba lagi 3 detik kemudian
        return;
    }
    http.addHeader("Content-Type", "application/json");
    http.addHeader("X-Device-Id", getDeviceId());
    http.setTimeout(2500);
    int httpCode = http.POST(payload);
    Serial.printf("[BLE_PRESENCE] POST tags=%u slots=%u => HTTP %d\n",
        (unsigned int)tagCount, (unsigned int)slotCount, httpCode);
    if (httpCode != HTTP_CODE_OK) {
        String response = http.getString();
        if (response.length() > 160) response = response.substring(0, 160);
        Serial.printf("[BLE_PRESENCE] Response: %s\n", response.c_str());
    }
    http.end();
}

// Gambar halaman informasi geofence: status iTag per nomor BLE (urutan tap).
void drawGeofencePage() {
    tft.fillRect(10, 86, 460, 182, ELOTO_BG);

    tft.setTextDatum(MC_DATUM); setStoryFont(12);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString("KONFIRMASI GEOFENCE / BLE", 240, 72);

    // Hanya 5 baris yang tampil; salin seperlunya agar stack loop tidak terbebani.
    const uint8_t MAX_ROWS = 5;
    GeoSlotSnap slots[MAX_ROWS];
    uint8_t slotCount;
    portENTER_CRITICAL(&geoMux);
    slotCount = geoSlotSnapCount;
    memcpy(slots, geoSlotSnap, sizeof(GeoSlotSnap) * min<uint8_t>(slotCount, MAX_ROWS));
    portEXIT_CRITICAL(&geoMux);

    setStoryFont(9);
    if (slotCount == 0) {
        tft.setTextColor(ELOTO_MUTED, ELOTO_BG);
        tft.drawString("BELUM ADA PERSONEL TAP", 240, 150);
    }
    tft.setTextDatum(TL_DATUM);
    for (uint8_t i = 0; i < slotCount && i < MAX_ROWS; ++i) {
        int16_t rowY = 92 + i * 26;
        String status;
        uint16_t statusColor = ELOTO_HEADER;
        if (slots[i].pending) status = "MENCARI iTAG";
        else if (!slots[i].mac[0]) status = "TANPA iTAG";
        else if (!geoHealthy) { status = "MEMINDAI..."; statusColor = ELOTO_MUTED; }
        else if (slots[i].present) { status = "TERDETEKSI"; statusColor = ELOTO_TEXT; }
        else status = "TIDAK TERDETEKSI";
        String name = (i <= safetyQueue.topIndex) ? safetyQueue.workers[i].name : String(slots[i].sid);
        drawTextFit("BLE " + String(i + 1), 22, rowY, 56, ELOTO_HEADER, ELOTO_BG, 9);
        drawTextFit(name, 84, rowY, 206, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit(status, 300, rowY, 160, statusColor, ELOTO_BG, 9);
    }
    tft.setTextDatum(MC_DATUM);
    if (slotCount > MAX_ROWS) {
        tft.setTextColor(ELOTO_MUTED, ELOTO_BG);
        tft.drawString("+" + String(slotCount - MAX_ROWS) + " PERSONEL LAIN", 240, 228);
    }
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    String summary = !geoHealthy ? "BLE BELUM SIAP / DATA TIDAK VALID" :
        geoUnknownCount > 0 ? "iTAG TANPA TAP KARTU: " + String(geoUnknownCount) :
        geoUntaggedCount > 0 ? "PERLU VERIFIKASI: " + String(geoUntaggedCount) + " TANPA iTAG" :
        "SEMUA iTAG SESUAI TAP KARTU";
    tft.drawString(summary, 240, 254);
    drawTftFooterSingle("KEMBALI");
}

// Tampilkan peringatan ketidakcocokan geofence.
void drawGeofenceWarning() {
    bool visible = isSessionActive && (geoWarning || !geoHealthy) && currentState != STATE_GEOFENCE;
    if (!visible) {
        if (geoBannerWasVisible) { 
            forceFullRedraw = true; needsRedraw = true; 
        }
        geoBannerWasVisible = false; return;
    }
    
    static int lastWarnCount = -1;
    static int lastWarnTap = -1;
    static bool lastWarnHealthy = true;

    if (!geoBannerWasVisible || lastWarnCount != geoUnknownCount || lastWarnTap != geoTapCount || lastWarnHealthy != geoHealthy) {
        geoBannerWasVisible = true;
        lastWarnCount = geoUnknownCount; lastWarnTap = geoTapCount; lastWarnHealthy = geoHealthy;

        tft.fillRect(10, 246, 460, 23, ELOTO_HEADER);
        tft.setTextDatum(MC_DATUM); setStoryFont(9);
        tft.setTextColor(ELOTO_BG, ELOTO_HEADER);
        String text = !geoHealthy ? "BLE TIDAK VALID - PERIKSA PERSONEL" :
            "WARNING: " + String(geoUnknownCount) + " iTAG TANPA TAP KARTU";
        tft.drawString(text, 240, 257);
    }
}

// Satu pemilik UART: task init/recovery, lalu feedGPS di task loop.
// Tunggu jawaban akhir; jeda saja tidak membuktikan SIM808 menerima perintah.
bool kirimPerintahAT(const char* perintah, unsigned long tunggu) {
    for (int i = 0; i < 1024 && gpsSerial.available(); ++i) gpsSerial.read();
    gpsAtResponse = "";
    String line;
    gpsSerial.println(perintah);
    unsigned long mulai = millis();
    while (millis() - mulai < tunggu) {
        while (gpsSerial.available()) {
            char c = gpsSerial.read();
            ++gpsByteCount;
            gpsLastByteMillis = millis();
            if (gpsAtResponse.length() < 512) gpsAtResponse += c;
            if (c == '\n') {
                line.trim();
                if (line == "OK") {
                    Serial.printf("[GPS AT] %s -> OK\n", perintah);
                    return true;
                }
                if (line == "ERROR" || line.startsWith("+CME ERROR")) {
                    Serial.printf("[GPS AT] %s -> %s\n", perintah, line.c_str());
                    return false;
                }
                line = "";
            } else if (line.length() < 256) {
                line += c;
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    Serial.printf("[GPS AT] %s -> TIMEOUT bytes=%u baud=%lu; periksa daya/UART RX16 TX17\n",
        perintah, (unsigned)gpsAtResponse.length(), gpsUartBaud);
    return false;
}

// Inisialisasi modem GPS dan konfigurasi dasarnya.
void initGpsModule() {
    delay(200); // Coba segera; retry AT tetap menoleransi SIM808 yang baru dinyalakan.
    bool responsive = false;
    for (uint8_t attempt = 1; attempt <= 5; ++attempt) {
        if (kirimPerintahAT("AT", 500)) {
            responsive = true;
            break;
        }
        delay(100);
    }
    if (!responsive) {
        // SIM808 bisa tersimpan pada baud tetap lain. Ubah hanya baud ESP32,
        // tanpa AT+IPR/AT&W agar konfigurasi modem tidak ditulis ulang.
        const unsigned long candidates[] = {115200, 57600, 38400, 19200, 4800, 2400, 1200, 230400, 460800, 9600};
        const unsigned long previousBaud = gpsUartBaud;
        for (unsigned long candidate : candidates) {
            if (candidate == previousBaud) continue;
            gpsUartBaud = candidate;
            gpsSerial.updateBaudRate(candidate);
            delay(40);
            Serial.printf("[GPS] Mencoba UART baud=%lu\n", candidate);
            for (uint8_t attempt = 0; attempt < 2; ++attempt) {
                if (kirimPerintahAT("AT", 600)) {
                    responsive = true;
                    break;
                }
                delay(100);
            }
            if (responsive) break;
        }
        if (!responsive) {
            gpsUartBaud = previousBaud;
            gpsSerial.updateBaudRate(previousBaud);
        }
    }
    if (!responsive) {
        Serial.println("[GPS] SIM808 tidak menjawab di baud 1200-460800; periksa port UART AT, GND, daya/PWRKEY");
        return;
    }
    Serial.printf("[GPS] Komunikasi SIM808 terkonfirmasi baud=%lu\n", gpsUartBaud);
    kirimPerintahAT("ATE0", 1000);
    kirimPerintahAT("AT+CSCLK=0", 1000);
    kirimPerintahAT("AT+CGNSTST=0", 1000);
    kirimPerintahAT("AT+CGNSURC=0", 1000);
    if (!kirimPerintahAT("AT+CGNSPWR?", 1000)) return;
    String powerResponse = gpsAtResponse;
    powerResponse.replace(" ", "");
    if (powerResponse.indexOf("+CGNSPWR:0") >= 0) {
        if (!kirimPerintahAT("AT+CGNSPWR=1", 2000)) return;
        if (!kirimPerintahAT("AT+CGNSPWR?", 1000)) return;
        powerResponse = gpsAtResponse;
        powerResponse.replace(" ", "");
    } else if (powerResponse.indexOf("+CGNSPWR:1") >= 0) {
        Serial.println("[GPS] GNSS sudah ON; lanjutkan pencarian tanpa mengulang aktivasi daya");
    }
    if (powerResponse.indexOf("+CGNSPWR:1") < 0) {
        Serial.println("[GPS] GNSS power belum ON; cek suplai SIM808");
        return;
    }
    kirimPerintahAT("AT+CGNSSEQ=\"RMC\"", 1000);
    // SIMCom CGNSCMD meneruskan perintah MTK ke GNSS. OK hanya mengonfirmasi
    // pengiriman, bukan ACK mesin GNSS; kegagalan opsi ini tidak menghalangi polling.
    if (kirimPerintahAT("AT+CGNSCMD=0,\"$PMTK220,1000*1F\"", 1000)) {
        Serial.println("[GPS] Permintaan interval GNSS 1 Hz diteruskan; verifikasi dari waktu navigasi");
    } else {
        Serial.println("[GPS] Opsi interval GNSS ditolak; lanjutkan dengan konfigurasi receiver yang ada");
    }
    // Jangan mematikan daya/cold-start hanya karena belum mendapat fix.
    // SBAS bukan syarat penerimaan GPS; gunakan konfigurasi navigasi standar SIM808.
    Serial.println("[GPS] SIM808 siap, GNSS power ON; menunggu posisi satelit");
    gpsLastPollMillis = millis() - GPS_POLL_INTERVAL;
}

// Pulihkan koneksi GPS tanpa menghentikan loop utama.
void gpsRecoveryTask(void *pvParameters) {
    initGpsModule();
    gpsPollState = GPS_POLL_IDLE;
    gpsResponseBuffer = "";
    gpsLastPollMillis = millis() - GPS_POLL_INTERVAL;
    gpsRecoveryRunning = false;
    vTaskDelete(NULL);
}

// Cadangan bila NTP diblokir jaringan (mis. hotspot HP): set jam sistem dari waktu UTC GNSS
// (field ke-3 +CGNSINF: yyyyMMddhhmmss.sss). Tanpa jam yang benar, semua HTTPS ditahan.
void setClockFromGps(const String &utc) {
    if (utc.length() < 14) return;
    int y = utc.substring(0, 4).toInt(), mo = utc.substring(4, 6).toInt(), d = utc.substring(6, 8).toInt();
    int h = utc.substring(8, 10).toInt(), mi = utc.substring(10, 12).toInt(), s = utc.substring(12, 14).toInt();
    if (y < 2026 || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || s > 60) return;
    // Hari sejak 1970-01-01 (algoritma days_from_civil), bebas pengaruh zona waktu.
    long yy = y - (mo <= 2 ? 1 : 0);
    long era = yy / 400;
    long yoe = yy - era * 400;
    long doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long days = era * 146097L + doe - 719468L;
    time_t epoch = (time_t)days * 86400 + h * 3600 + mi * 60 + s;
    if (epoch < 1792121297) return;
    struct timeval tv = { epoch, 0 };
    settimeofday(&tv, nullptr);
    Serial.printf("[TIME] Clock set from GPS epoch=%ld (NTP belum tersedia)\n", (long)epoch);
}

// Posisi terakhir tetap disimpan, tetapi tidak boleh dilaporkan sebagai fix terkini.
void invalidateGpsFix() {
    if (xSemaphoreTake(gpsMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        gpsHasFix = false;
        gpsIsLocked = false;
        firstGpsFixSent = false;
        if (!gpsSearchTracking) {
            gpsSearchTracking = true;
            gpsSearchStartedAt = millis();
        }
        xSemaphoreGive(gpsMutex);
    }
}

// Uraikan koordinat dan status dari respons GPS.
void parseGpsResponse(const String &response) {
    eloto::GpsNavigationReading reading;
    if (!eloto::parseGpsNavigation(response.c_str(), reading)) {
        Serial.println("[GPS] Respons CGNSINF rusak/tidak lengkap; posisi tidak diperbarui");
        return;
    }
    unsigned long now = millis();
    ++gpsSentenceCount;
    gpsLastValidResponseMillis = now;
    gpsConsecutivePollFailures = 0;
    gpsPowerOffDetected = !reading.running;
    gpsHdop = reading.hdop;
    gpsHdopValid = reading.hdopValid;
    gpsSatellitesInView = reading.satellitesVisible;
    gpsSatellitesUsed = reading.satellitesUsed;
    gpsSatellitesVisibleValid = reading.satellitesVisibleValid;
    gpsSatellitesUsedValid = reading.satellitesUsedValid;
    gpsCn0Max = reading.cn0Max;
    gpsCn0Valid = reading.cn0Valid;

    if (!reading.fix) {
        invalidateGpsFix();
        if (gpsDebugPrintMillis == 0 || now - gpsDebugPrintMillis >= 10000) {
            gpsDebugPrintMillis = now;
            char hdopText[12], cn0Text[12];
            if (gpsHdopValid) snprintf(hdopText, sizeof(hdopText), "%.2f", gpsHdop);
            else snprintf(hdopText, sizeof(hdopText), "NA");
            if (gpsCn0Valid) snprintf(cn0Text, sizeof(cn0Text), "%u", gpsCn0Max);
            else snprintf(cn0Text, sizeof(cn0Text), "NA");
            Serial.printf("[GPS] Acquiring fix status=%s sats_used=%u sats_view=%u hdop=%s power=%u cn0_max_dbhz=%s used_valid=%u view_valid=%u search_s=%lu\n",
                reading.running ? "NO_FIX" : "POWER_OFF", gpsSatellitesUsed,
                gpsSatellitesInView, hdopText, reading.running ? 1 : 0, cn0Text,
                gpsSatellitesUsedValid ? 1 : 0, gpsSatellitesVisibleValid ? 1 : 0,
                (unsigned long)(now - gpsSearchStartedAt) / 1000);
            int begin = response.indexOf("+CGNSINF:");
            int end = response.indexOf('\n', begin);
            Serial.printf("[GPS RAW] %.*s\n", end - begin, response.c_str() + begin);
        }
        return;
    }

    bool wasLocked = gpsIsLocked;
    if (xSemaphoreTake(gpsMutex, pdMS_TO_TICKS(50)) != pdTRUE) return;
    String utc(reading.utc.c_str());
    if (utc != gpsLastFixUtc) {
        gpsLastFixUtc = utc;
        gpsLastFixMillis = now;
    }
    if (now - gpsLastFixMillis >= GPS_FIX_MAX_AGE) {
        gpsHasFix = false;
        gpsIsLocked = false;
        firstGpsFixSent = false;
        xSemaphoreGive(gpsMutex);
        Serial.println("[GPS] Waktu GNSS tidak bergerak; fix lama ditolak");
        return;
    }
    currentLatitude = reading.latitude;
    currentLongitude = reading.longitude;
    gpsHasFix = true;
    gpsIsLocked = gpsSatellitesUsed >= MIN_SATELLITES_LOCKED &&
        gpsHdopValid && gpsSatellitesUsedValid && gpsHdop <= HDOP_ACCURACY_THRESHOLD;
    bool searchCompleted = gpsSearchTracking;
    unsigned long searchDuration = now - gpsSearchStartedAt;
    gpsSearchTracking = false;
    xSemaphoreGive(gpsMutex);

    if (searchCompleted) Serial.printf("[GPS] Fix didapat setelah pemantauan pencarian %lu detik\n",
        searchDuration / 1000);
    if (!systemClockReady()) setClockFromGps(String(reading.utc.c_str()));
    bool positionChanged = fabs(currentLatitude - gpsLastSerialLatitude) > 0.00001 ||
                            fabs(currentLongitude - gpsLastSerialLongitude) > 0.00001;
    if (positionChanged || now - gpsLastSerialReportMillis >= 5000) {
        Serial.printf("[GPS] FIX latitude=%.6f longitude=%.6f sats_used=%u sats_view=%u hdop=%.2f\n",
            currentLatitude, currentLongitude, gpsSatellitesUsed, gpsSatellitesInView, gpsHdop);
        gpsLastSerialLatitude = currentLatitude;
        gpsLastSerialLongitude = currentLongitude;
        gpsLastSerialReportMillis = now;
    }
    if (!firstGpsFixSent) {
        firstGpsFixSent = true;
        logAuditAsync("GPS_FIX_LOCKED", "SYSTEM");
    }
    if (gpsIsLocked && !wasLocked) {
        Serial.println("[GPS] Posisi akurat; pembacaan tetap berlanjut setiap 1 detik");
        logAuditAsync("GPS_ACCURATE_LOCKED", "SYSTEM");
    }
}

// Baca data serial GPS dan perbarui status lokasi.
void feedGPS() {
    unsigned long now = millis();
    if (gpsHasFix && now - gpsLastFixMillis >= GPS_FIX_MAX_AGE) {
        invalidateGpsFix();
        Serial.println("[GPS] Fix kedaluwarsa; koordinat lama hanya riwayat");
    }
    if (!gpsInitDone || gpsRecoveryRunning) return;
    unsigned long currentInterval = gpsIsLocked ? GPS_LOCKED_INTERVAL : GPS_POLL_INTERVAL;
    if (gpsPollState == GPS_POLL_IDLE) {
        if (now - gpsLastPollMillis >= currentInterval) {
            // Buang jawaban akhir/URC lama sebelum memulai transaksi baru.
            for (int i = 0; i < 1024 && gpsSerial.available(); ++i) gpsSerial.read();
            gpsLastPollMillis = now;
            gpsSerial.println("AT+CGNSINF");
            gpsResponseBuffer = "";
            gpsPollStartMillis = now;
            gpsPollState = GPS_POLL_WAITING;
        }
    } else {
        // Habiskan RX yang sudah tersedia sebelum memutuskan timeout. Batas 64 byte
        // dulu memotong respons valid jika rendering/HTTP menahan loop >1,2 detik.
        int bytesRead = 0;
        while (gpsSerial.available() && bytesRead < 1024) {
            char c = gpsSerial.read();
            if (gpsResponseBuffer.length() < 512) gpsResponseBuffer += c;
            ++gpsByteCount;
            gpsLastByteMillis = now;
            ++bytesRead;
        }
        int infIdx = gpsResponseBuffer.indexOf("+CGNSINF:");
        bool barisLengkap = infIdx >= 0 && gpsResponseBuffer.indexOf('\n', infIdx) > infIdx;
        bool timeout = now - gpsPollStartMillis >= GPS_POLL_TIMEOUT;
        bool error = gpsResponseBuffer.indexOf("ERROR") >= 0;
        if (barisLengkap || timeout || error) {
            uint32_t previousSentences = gpsSentenceCount;
            if (barisLengkap) parseGpsResponse(gpsResponseBuffer);
            else Serial.printf("[GPS] CGNSINF %s bytes=%u\n", error ? "ERROR" : "TIMEOUT",
                (unsigned)gpsResponseBuffer.length());
            if (gpsSentenceCount == previousSentences && gpsConsecutivePollFailures < 255)
                ++gpsConsecutivePollFailures;
            gpsPollState = GPS_POLL_IDLE;
        }
    }
    now = millis();
    unsigned long responseAt = gpsSentenceCount ? gpsLastValidResponseMillis : gpsCommunicationStartedAt;
    if ((gpsPowerOffDetected || (gpsConsecutivePollFailures >= 2 &&
            now - responseAt >= GPS_NO_RESPONSE_RECOVERY)) &&
        (!gpsRecoveryAttempted || now - gpsLastRecoveryMillis >= GPS_RECOVERY_COOLDOWN)) {
        gpsRecoveryRunning = true; // Serahkan UART kepada task recovery sebelum task dijalankan.
        gpsRecoveryAttempted = true;
        gpsLastRecoveryMillis = now;
        gpsPollState = GPS_POLL_IDLE;
        gpsPowerOffDetected = false;
        Serial.println("[GPS] Memulihkan komunikasi/daya GNSS; tanpa restart ESP32 atau cold-start");
        if (xTaskCreatePinnedToCore(gpsRecoveryTask, "GPSRecover", 4096,
                NULL, 1, NULL, 0) != pdPASS) {
            gpsRecoveryRunning = false;
            Serial.println("[GPS] Task recovery gagal dibuat; akan dicoba ulang setelah cooldown");
        }
    }
}

// Bersihkan byte tertunda dari pembaca RFID.
void clearRfidBuffer() {
    unsigned long t = millis();
    while (rd6300Serial.available() > 0 && millis() - t < 40) {
        rd6300Serial.read();
    }
    rd6300ByteCount   = 0;
    rd6300LastByteTime = 0;
    memset(rd6300ByteBuffer, 0, RD6300_BUFFER_SIZE);
}

// Pastikan UID hanya berisi heksadesimal yang valid.
bool isValidRfidUID(const String &uid) {
    int len = uid.length();
    if (len != 10) return false;
    for (size_t i = 0; i < len; i++) {
        char c = uid.charAt(i);
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')))
            return false;
    }
    if (uid == "00000000" || uid == "0000000000" ||
        uid == "FFFFFFFF" || uid == "FFFFFFFFFF") return false;
    return true;
}

// Verifikasi checksum frame RDM6300.
bool validateRDM6300Checksum(const String &frame) {
    if (frame.length() != 12) return false;
    for (size_t i = 0; i < frame.length(); i++) {
        char c = frame.charAt(i);
        if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    }
    uint8_t checksum = 0;
    for (int i = 0; i < 10; i += 2) {
        char hexPair[3] = { frame.charAt(i), frame.charAt(i+1), ' ' };
        checksum ^= (uint8_t)strtoul(hexPair, NULL, 16);
    }
    char expectedHex[3] = { frame.charAt(10), frame.charAt(11), ' ' };
    uint8_t expectedChecksum = (uint8_t)strtoul(expectedHex, NULL, 16);
    return (checksum == expectedChecksum);
}

// Ambil UID hanya dari frame RFID lengkap dan valid.
String extractRfidCardID() {
    if (rd6300ByteCount == 0) return "";
    
    int stxPos = -1, etxPos = -1;
    for (int i = 0; i < (int)rd6300ByteCount; i++) {
        if (rd6300ByteBuffer[i] == 0x02) { stxPos = i; break; }
    }
    if (stxPos >= 0) {
        for (int i = stxPos + 1; i < (int)rd6300ByteCount; i++) {
            if (rd6300ByteBuffer[i] == 0x03) { etxPos = i; break; }
        }
    }
    if (stxPos >= 0 && etxPos > stxPos) {
        String frame = "";
        for (int i = stxPos + 1; i < etxPos; i++) {
            char c = (char)rd6300ByteBuffer[i];
            if (c != '\r' && c != '\n') frame += c;
        }
        frame.trim(); frame.toUpperCase();
        if (frame.length() == 12 && validateRDM6300Checksum(frame)) {
            String uid = frame.substring(0, 10);
            if (isValidRfidUID(uid)) return uid;
        }
    }

    // Bersihkan buffer serial noise tanpa membuat ghost card UID palsu
    rd6300ByteCount = 0;

    return "";
}

// Baca serial RFID dan kembalikan UID kartu baru.
String checkRfidSensor() {
    while (rd6300Serial.available() > 0) {
        uint8_t data = rd6300Serial.read();
        rd6300LastByteTime = millis();

        // 1. Deteksi awal frame RDM6300 (STX = 0x02)
        if (data == 0x02) {
            rd6300ByteBuffer[0] = 0x02;
            rd6300ByteCount = 1;
            continue;
        }

        // 2. Kumpulkan byte isi frame jika sudah diawali 0x02
        if (rd6300ByteCount > 0 && rd6300ByteCount < RD6300_BUFFER_SIZE) {
            rd6300ByteBuffer[rd6300ByteCount++] = data;

            // Jika akhir frame (ETX = 0x03) terdeteksi dan panjang pas 14 byte
            if (data == 0x03 && rd6300ByteCount >= 14) {
                String uid = extractRfidCardID();
                rd6300ByteCount = 0;
                if (uid.length() > 0) {
                    return uid;
                }
            }
        }
    }

    // 3. Timeout aman (150 ms): Hanya reset buffer jika transmisi terputus di tengah jalan
    if (rd6300ByteCount > 0 && (millis() - rd6300LastByteTime > 150)) {
        rd6300ByteCount = 0;
    }
    return "";
}

// Ubah state firmware ke nama yang dipahami API.
String stateToString(SystemState s) {
    switch (s) {
        case STATE_BOOT_IP: return "BOOT_IP";
        case STATE_IDLE: return "IDLE_READY";
        case STATE_START_CONFIRM: return "START_CONFIRM";
        case STATE_WAIT_SPV_IN: return "WAIT_SPV";
        case STATE_SET_MEKANIK_COUNT: return "SET_QUOTA";
        case STATE_MEKANIK_IN: return "MEK_IN";
        case STATE_LOTO_LOCKED_ACTIVE: return "LOCKED_ACTIVE";
        case STATE_CHOOSE_ACTION: return "CHOOSE_ACT";
        case STATE_MEKANIK_OUT: return "MEK_OUT";
        case STATE_WAIT_SPV_OUT: return "SPV_OUT";
        case STATE_SPV_OUT_CONFIRM: return "SPV_OUT_CONFIRM";
        case STATE_MAINTENANCE_DONE: return "MAINT_DONE";
        case STATE_REGISTER_RFID: return "REGISTER";
        case STATE_WORKER_LIST: return "WORKER_LIST";
        case STATE_WORKER_DETAIL: return "WORKER_DETAIL";
        case STATE_RFID_DETECTED: return "RFID_DETECTED";
        case STATE_RFID_VALID: return "RFID_VALID";
        case STATE_MENU: return "MENU";
        case STATE_GEOFENCE: return "GEOFENCE";
        case STATE_EVENT_LOG: return "EVENT_LOG";
        case STATE_LOGOUT_DENIED: return "LOGOUT_DENIED";
        case STATE_STACK_STATUS: return "STACK_STATUS";
        case STATE_SERVER_OFFLINE: return "SERVER_OFFLINE";
        case STATE_SYSTEM_ERROR: return "SYSTEM_ERROR";
        case STATE_INITIALIZING: return "INITIALIZING";
        case STATE_CONNECTING: return "CONNECTING";
        case STATE_SHOW_IP: return "SHOW_IP";
        case STATE_SYSTEM_READY: return "SYSTEM_READY";
        case STATE_COUNTDOWN: return "COUNTDOWN";
        case STATE_SUPERVISOR_VALID: return "SUPERVISOR_VALID";
        case STATE_MECHANIC_VALID: return "MECHANIC_VALID";
        case STATE_ALL_WORKERS_REGISTERED: return "ALL_WORKERS_REGISTERED";
        case STATE_LOGOUT_SUCCESS: return "LOGOUT_SUCCESS";
        case STATE_ALL_WORKERS_OUT: return "ALL_WORKERS_OUT";
        case STATE_UNLOCKING: return "UNLOCKING";
        case STATE_SYSTEM_READY_FINAL: return "SYSTEM_READY_FINAL";
        case STATE_WELCOME: return "WELCOME";
        case STATE_JOB_LIST: return "JOB_LIST";
        case STATE_SESSION_LOCKED: return "SESSION_LOCKED";
        default: return "UNKNOWN";
    }
}

// Buzzer cepat dan tegas (80 ms) - bebas lag
// Bunyi tanda operasi berhasil.
void buzzSuccess() {
    digitalWrite(PIN_BUZZER, HIGH); delay(80);
    digitalWrite(PIN_BUZZER, LOW); 
}

// Bunyi tanda operasi ditolak atau gagal.
void buzzFailed() {
    digitalWrite(PIN_BUZZER, HIGH); delay(60);
    digitalWrite(PIN_BUZZER, LOW);  delay(40);
    digitalWrite(PIN_BUZZER, HIGH); delay(60);
    digitalWrite(PIN_BUZZER, LOW);
}

// Bunyi pendek untuk perpindahan pilihan.
void buzzTick() {
    digitalWrite(PIN_BUZZER, HIGH); delay(15);
    digitalWrite(PIN_BUZZER, LOW);
}

// Bunyi hitung mundur sesuai sisa waktu.
void countdownBeep(int detik) {
    digitalWrite(PIN_BUZZER, HIGH);
    delay(detik <= 3 ? 300 : 60); // Angka 3, 2, 1 bunyi lebih panjang (300 ms)
    digitalWrite(PIN_BUZZER, LOW);
}

// Bersihkan area konten utama TFT.
void clearMainScreenArea() {
    tft.fillRect(0, 42, 480, 228, ELOTO_BG);
    tft.drawRoundRect(8, 49, 464, 212, 6, TFT_DARKGREY);
}

// Gambar aksen pada sudut panel TFT.
void drawCornerAccents(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t color) {
    int16_t len = 20;
    tft.drawFastHLine(x, y, len, color);
    tft.drawFastVLine(x, y, len, color);
    tft.drawFastHLine(x + w - len, y, len, color);
    tft.drawFastVLine(x + w - 1, y, len, color);
    tft.drawFastHLine(x, y + h - 1, len, color);
    tft.drawFastVLine(x, y + h - len, len, color);
    tft.drawFastHLine(x + w - len, y + h - 1, len, color);
    tft.drawFastVLine(x + w - 1, y + h - len, len, color);
}

// Gambar garis dekoratif horizontal.
void drawDecorativeLine(int16_t y, uint16_t color) {
    tft.drawFastHLine(60, y, 360, color);
    tft.fillCircle(240, y, 3, color);
    tft.fillCircle(60, y, 2, color);
    tft.fillCircle(420, y, 2, color);
}

// Tampilkan hasil tap kartu beserta foto personel.
void displayCardNotification(String uid, String name, String role, String statusMsg, bool isSuccess) {
    tft.fillRoundRect(14, 54, 452, 204, 8, ELOTO_BG);
    tft.drawRoundRect(14, 54, 452, 204, 8, ELOTO_HEADER);

    tft.fillRect(180, 70, 280, 160, ELOTO_BG);

    tft.setTextDatum(MC_DATUM);
    setStoryFont(12);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString(statusMsg, 240, 72);

    tft.fillRect(25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
    tft.drawRect(25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_TEXT);
    bool photoShown = drawPhotoFromAPI(uid, 25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, lastScannedSID);
    if (!photoShown) {
        drawPhotoPending(25, 91, PHOTO_FRAME_SIZE);
    }

    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    drawTextFit(name, 190, 106, 260, ELOTO_HEADER, ELOTO_BG, 9);

    drawTextFit("SID      : " + formatSid(lastScannedSID), 190, 142, 260, ELOTO_TEXT, ELOTO_BG, 9);
    drawTextFit("JABATAN  : " + role, 190, 174, 260, ELOTO_TEXT, ELOTO_BG, 9);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString("BERHASIL TERVERIFIKASI", 190, 206);
    drawTftFooter("", "");
    
    uint32_t displayDuration = isSuccess ? NOTIFICATION_SUCCESS_DURATION : NOTIFICATION_ERROR_DURATION;
    // Foto belum ada di RAM/SD tapi online: tahan notifikasi sampai foto dari VPS masuk.
    bool waitingPhoto = !photoShown && WiFi.status() == WL_CONNECTED && !photoKnownMissing(uid);
    if (waitingPhoto && displayDuration < NOTIFICATION_PHOTO_WAIT_MS) displayDuration = NOTIFICATION_PHOTO_WAIT_MS;
    unsigned long startNotify = millis();
    while (millis() - startNotify < displayDuration) {
        server.handleClient();
        feedGPS();
        serviceHeaderTick();
        if (notificationCardInterrupt(uid)) break;
        if (millis() - startNotify > 200 && readADKeypadRaw() != KEY_NONE) break;
        if (waitingPhoto && photoKnownMissing(uid)) {
            waitingPhoto = false;
            displayDuration = isSuccess ? NOTIFICATION_SUCCESS_DURATION : NOTIFICATION_ERROR_DURATION;
        }
        static uint32_t lastSdRetryAt = 0;
        if (!photoShown && uint32_t(millis() - lastSdRetryAt) >= 300) {
            lastSdRetryAt = millis();
            photoShown = drawPhotoFromAPI(uid, 25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, lastScannedSID);
            if (photoShown) {
                waitingPhoto = false;
                uint32_t elapsed = millis() - startNotify;
                uint32_t minimum = isSuccess ? NOTIFICATION_SUCCESS_DURATION : NOTIFICATION_ERROR_DURATION;
                uint32_t untilShown = elapsed + NOTIFICATION_PHOTO_SHOW_MS;
                displayDuration = untilShown > minimum ? untilShown : minimum;
            }
        }
        if (waitingPhoto && photoReadyInRam(uid)) {
            waitingPhoto = false;
            photoShown = drawPhotoFromAPI(uid, 25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, lastScannedSID);
            uint32_t elapsed = millis() - startNotify;
            uint32_t minimum = isSuccess ? NOTIFICATION_SUCCESS_DURATION : NOTIFICATION_ERROR_DURATION;
            uint32_t untilShown = elapsed + NOTIFICATION_PHOTO_SHOW_MS;
            displayDuration = untilShown > minimum ? untilShown : minimum;
        }
        delay(5);
    }
    if (pendingRfidUid.length() == 0) clearRfidBuffer();
    digitalWrite(PIN_BUZZER, LOW);
    // Cooldown tetap aktif agar tidak berulang membaca kartu
    lastRenderedState = STATE_SYSTEM_ERROR;
    needsRedraw = true;
}

// Tampilkan alasan tap kartu ditolak atau belum terverifikasi.
void displayErrorCardPopup(String uid, String title, String name, String role, String sid, String bottomHint) {
    tft.fillRoundRect(14, 54, 452, 204, 8, ELOTO_BG);
    tft.drawRoundRect(14, 54, 452, 204, 8, ELOTO_HEADER);

    tft.fillRect(180, 70, 280, 160, ELOTO_BG);

    tft.setTextDatum(MC_DATUM);
    setStoryFont(12);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString(title, 240, 72);

    if (name.length() > 0 && name != "UNKNOWN" && name != "Tidak Terdaftar") {
        int16_t photoX = 25;
        int16_t photoY = 92;
        int16_t photoSize = 100;
        tft.fillRect(photoX, photoY, photoSize, photoSize, ELOTO_BG);
        tft.drawRect(photoX, photoY, photoSize, photoSize, ELOTO_TEXT);
        drawSinglePersonIcon(photoX + (photoSize / 2), photoY + (photoSize / 2), 1.5, ELOTO_HEADER, false);

        tft.setTextDatum(TL_DATUM);
        drawTextFit("NAMA    : " + name, 138, 104, 310, ELOTO_HEADER, ELOTO_BG, 9);
        drawTextFit("JABATAN : " + role, 138, 136, 310, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit("SID     : " + formatSid(sid), 138, 168, 310, ELOTO_TEXT, ELOTO_BG, 9);

        setStoryFont(9);
        tft.setTextDatum(MC_DATUM);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        tft.drawString(bottomHint, 240, 228);
    } else {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        tft.drawString("KARTU TIDAK TERDAFTAR", 240, 110);

        if (uid.length() > 0) {
            tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
            setStoryFont(9);
            tft.drawString("RFID UID: " + uid, 240, 145);
        }

        setStoryFont(9);
        tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
        tft.drawString(bottomHint, 240, 190);
    }
    
    drawTftFooter("", "");
    unsigned long startNotify = millis();
    while (millis() - startNotify < NOTIFICATION_ERROR_DURATION) {
        server.handleClient();
        feedGPS();
        serviceHeaderTick();
        if (notificationCardInterrupt(uid)) break;
        if (millis() - startNotify > 200 && readADKeypadRaw() != KEY_NONE) break;
        delay(5);
    }
    if (pendingRfidUid.length() == 0) clearRfidBuffer();
    digitalWrite(PIN_BUZZER, LOW);
    lastRenderedState = STATE_SYSTEM_ERROR;
    needsRedraw = true;
}

// Peringatan singkat yang bukan dari tap kartu (mis. pilihan menu ditolak).
void displayMenuWarning(const String &title, const String &hint) {
    tft.fillRoundRect(14, 54, 452, 204, 8, ELOTO_BG);
    tft.drawRoundRect(14, 54, 452, 204, 8, ELOTO_HEADER);
    tft.setTextDatum(MC_DATUM);
    setStoryFont(12);
    tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
    tft.drawString(title, 240, 115);
    setStoryFont(9);
    tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
    tft.drawString(hint, 240, 170);
    drawTftFooter("", "");
    unsigned long startNotify = millis();
    while (millis() - startNotify < NOTIFICATION_ERROR_DURATION) {
        server.handleClient();
        feedGPS();
        serviceHeaderTick();
        if (millis() - startNotify > 200 && readADKeypadRaw() != KEY_NONE) break;
        delay(5);
    }
    digitalWrite(PIN_BUZZER, LOW);
    lastRenderedState = STATE_SYSTEM_ERROR;
    needsRedraw = true;
}

// Detik menyala pada siklus daya ini.
uint32_t powerOnSeconds() {
    return powerOnBaseS + millis() / 1000;
}

// Format lama menyala untuk layar: jam:menit:detik, mis. "07:05:32".
String formatPowerOnTime(uint32_t seconds) {
    return twoDigits(seconds / 3600) + ":" + twoDigits((seconds / 60) % 60) + ":" + twoDigits(seconds % 60);
}

// Saat boot: tentukan apakah daya sempat putus. Bila ya, siklus sebelumnya ditutup dan disimpan
// sebagai "nyala terakhir"; bila tidak, lama menyala dilanjutkan.
void initPowerOnTime() {
    esp_reset_reason_t reason = esp_reset_reason();
    Preferences prefs;
    if (!prefs.begin("eloto_pwr", false)) {
        Serial.println("[POWER] NVS unavailable; power-on time not recorded");
        return;
    }
    uint32_t previousTotal = prefs.getUInt("base", 0) + prefs.getUInt("up", 0);
    bool brownoutSeen = prefs.getUChar("bo", 0) != 0;
    bool samePowerCycle = reason == ESP_RST_SW || reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
        reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT || reason == ESP_RST_BROWNOUT;
    if (samePowerCycle) {
        powerOnBaseS = previousTotal;
        if (reason == ESP_RST_BROWNOUT) brownoutSeen = true;
    } else {
        if (prefs.isKey("up")) {
            prefs.putUInt("last", previousTotal);
            prefs.putUChar("lastbo", brownoutSeen ? 1 : 0);
        }
        powerOnBaseS = 0;
        brownoutSeen = false;
    }
    prefs.putUInt("base", powerOnBaseS);
    prefs.putUInt("up", 0);
    prefs.putUChar("bo", brownoutSeen ? 1 : 0);
    lastPowerCycleKnown = prefs.isKey("last");
    lastPowerCycleS = prefs.getUInt("last", 0);
    lastPowerCycleBrownout = prefs.getUChar("lastbo", 0) != 0;
    prefs.end();
    Serial.printf("[POWER] reset_reason=%d continue=%d on_base=%lus last_cycle=%lus brownout=%d\n",
        (int)reason, samePowerCycle, (unsigned long)powerOnBaseS,
        (unsigned long)lastPowerCycleS, lastPowerCycleBrownout);
}

// Simpan lama menyala tiap menit; saat daya putus, nilai terakhir menjadi lama nyala siklus ini.
void servicePowerCheckpoint() {
    static uint32_t lastCheckpointAt = 0;
    static bool checkpointStarted = false;
    if (checkpointStarted && millis() - lastCheckpointAt < POWER_CHECKPOINT_MS) return;
    checkpointStarted = true;
    lastCheckpointAt = millis();
    Preferences prefs;
    if (!prefs.begin("eloto_pwr", false)) return;
    prefs.putUInt("up", millis() / 1000);
    prefs.end();
}

// Status pengisian BBM disimpan di NVS, terpisah dari sesi LOTO, agar tap keluar tetap dikenali
// setelah sesi LOTO selesai atau box restart.
void saveRefuelState() {
    Preferences prefs;
    if (!prefs.begin("eloto_fuel", false)) {
        Serial.println("[REFUEL] NVS unavailable; refueling state not saved");
        return;
    }
    prefs.putString("uid", activeFuelmanUID);
    prefs.putString("name", activeFuelmanName);
    prefs.end();
}

void loadRefuelState() {
    Preferences prefs;
    if (!prefs.begin("eloto_fuel", false)) return;
    // Tanpa key "uid" (belum pernah disimpan firmware ini) status dari session.json dipakai.
    if (prefs.isKey("uid")) {
        activeFuelmanUID = prefs.getString("uid", "");
        activeFuelmanName = prefs.getString("name", "");
    }
    prefs.end();
    activeFuelmanSinceKnown = false;
    if (activeFuelmanUID.length() > 0) {
        Serial.printf("[REFUEL] Restored active refueling uid=%s name=%s\n",
            activeFuelmanUID.c_str(), activeFuelmanName.c_str());
    }
}

// Tap petugas BBM, tanpa perlu pengawas: tap pertama = masuk (REFUEL_START), tap kedua kartu
// yang sama = keluar (REFUEL_END). Tap keluar sebelum REFUEL_MIN_TAP_OUT_MS dan kartu BBM lain
// selama pengisian masih aktif ditolak, sehingga tap ganda tidak membuat data masuk/keluar palsu.
bool handleFuelmanTap(const String &uid, WorkerInfo &card) {
    if (!isFuelmanRole(card.role)) return false;

    bool refuelingActive = activeFuelmanUID.length() > 0;
    bool refuelingEnded = refuelingActive && activeFuelmanUID.equalsIgnoreCase(uid);
    if (refuelingActive && !refuelingEnded) {
        buzzFailed();
        Serial.printf("[REFUEL] Rejected uid=%s: refueling still active uid=%s\n",
            uid.c_str(), activeFuelmanUID.c_str());
        displayErrorCardPopup(uid, "PENGISIAN BBM AKTIF", card.name, "PETUGAS BBM", card.sid,
            "MASIH DIPAKAI: " + activeFuelmanName.substring(0, 18));
        return true;
    }
    if (refuelingEnded && activeFuelmanSinceKnown) {
        uint32_t elapsed = millis() - activeFuelmanSinceMs;
        if (elapsed < REFUEL_MIN_TAP_OUT_MS) {
            uint32_t waitSeconds = (REFUEL_MIN_TAP_OUT_MS - elapsed + 999) / 1000;
            buzzFailed();
            Serial.printf("[REFUEL] Tap out too soon uid=%s elapsed_ms=%lu\n", uid.c_str(), (unsigned long)elapsed);
            displayErrorCardPopup(uid, "SUDAH TAP MASUK", card.name, "PETUGAS BBM", card.sid,
                "TAP KELUAR BISA " + String(waitSeconds) + " DETIK LAGI");
            return true;
        }
    }

    uint32_t durationMinutes = 0;
    bool durationKnown = refuelingEnded && activeFuelmanSinceKnown;
    if (durationKnown) durationMinutes = (millis() - activeFuelmanSinceMs) / 60000;

    buzzSuccess();
    if (refuelingEnded) {
        logAuditAsync("REFUEL_END", uid);
        activeFuelmanUID = "";
        activeFuelmanName = "";
        activeFuelmanSinceKnown = false;
    } else {
        activeFuelmanUID = uid;
        activeFuelmanName = card.name;
        activeFuelmanSinceMs = millis();
        activeFuelmanSinceKnown = true;
        logAuditAsync("REFUEL_START", uid);
    }
    saveRefuelState();
    Serial.printf("[REFUEL] %s uid=%s\n", refuelingEnded ? "Tap out (REFUEL_END)" : "Tap in (REFUEL_START)", uid.c_str());

    tft.fillRoundRect(14, 54, 452, 204, 8, ELOTO_BG);
    tft.drawRoundRect(14, 54, 452, 204, 8, TFT_GREEN);
    tft.fillRect(180, 70, 280, 160, ELOTO_BG);

    tft.setTextDatum(MC_DATUM);
    setStoryFont(12);
    tft.setTextColor(TFT_GREEN, ELOTO_BG);
    tft.drawString(refuelingEnded ? "PENGISIAN SELESAI" : "PENGISIAN BBM", 240, 72);

    tft.fillRect(25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
    tft.drawRect(25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, TFT_GREEN);
    if (!drawPhotoFromAPI(uid, 25, 91, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, card.sid)) {
        drawPhotoPending(25, 91, PHOTO_FRAME_SIZE, TFT_GREEN);
    }

    tft.setTextDatum(TL_DATUM);
    setStoryFont(9);
    tft.setTextColor(TFT_GREEN, ELOTO_BG);
    drawTextFit(card.name, 190, 106, 260, TFT_GREEN, ELOTO_BG, 9);
    tft.setTextColor(TFT_WHITE, ELOTO_BG);
    drawTextFit("SID      : " + formatSid(card.sid), 190, 138, 260, TFT_WHITE, ELOTO_BG, 9);
    drawTextFit("JABATAN  : PETUGAS BBM", 190, 166, 260, TFT_WHITE, ELOTO_BG, 9);
    String statusText = refuelingEnded
        ? (durationKnown ? "STATUS   : KELUAR (" + String(durationMinutes) + " MENIT)" : "STATUS   : KELUAR / SELESAI")
        : "STATUS   : MASUK / PENGISIAN";
    drawTextFit(statusText, 190, 194, 260, TFT_GREEN, ELOTO_BG, 9);

    drawTftFooter("", "");

    unsigned long startNotify = millis();
    while (millis() - startNotify < 1200) {
        server.handleClient();
        feedGPS();
        serviceHeaderTick();
        if (notificationCardInterrupt(uid)) break;
        delay(5);
    }
    if (pendingRfidUid.length() == 0) clearRfidBuffer();
    digitalWrite(PIN_BUZZER, LOW);
    lastRenderedState = STATE_SYSTEM_ERROR;
    needsRedraw = true;
    saveSessionToSD();
    return true;
}

// Pulihkan antrean bila susunan personel tidak konsisten.
void sanitizeQueueDeadlock() {
    if (safetyQueue.topIndex < 0) return;
    bool changed = false;
    for (int i = 1; i <= safetyQueue.topIndex; i++) {
        String uid = normalizeRfidUid(safetyQueue.workers[i].uid);
        bool duplicate = uid.length() == 0;
        for (int j = 0; j < i && !duplicate; j++) {
            duplicate = uid.equalsIgnoreCase(normalizeRfidUid(safetyQueue.workers[j].uid));
        }
        if (duplicate) {
            for (int j = i; j < safetyQueue.topIndex; j++) {
                safetyQueue.workers[j] = safetyQueue.workers[j + 1];
            }
            safetyQueue.workers[safetyQueue.topIndex] = WorkerInfo();
            safetyQueue.topIndex--;
            i--;
            changed = true;
        }
    }
    if (changed) rebuildCachedQueueString();
}

// Bangun ulang ringkasan antrean untuk tampilan.
void rebuildCachedQueueString() {
    cachedQueueList = "";
    cachedQueueList.reserve(512);
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        String displayedRole = safetyQueue.workers[i].role;
        displayedRole.toUpperCase();
        if (checkIsSupervisorRole(displayedRole) || (i == 0 && safetyQueue.workers[i].uid.equalsIgnoreCase(supervisorUID))) {
            displayedRole = "PENGAWAS";
        } else if (displayedRole.indexOf("FUEL") != -1 || displayedRole.indexOf("BBM") != -1) {
            displayedRole = "FUELMAN";
        } else {
            displayedRole = "MEKANIK";
        }
        cachedQueueList += "[" + displayedRole + " T" + String(safetyQueue.workers[i].team + 1) + "] " +
            safetyQueue.workers[i].name;
        if (i < safetyQueue.topIndex) cachedQueueList += " - ";
    }
}

// Baca penanda sesi di NVS: jumlah personel (0 = tidak ada sesi berisi personel) dan UID pengawas.
void readNvsSessionMarker() {
    nvsSessionCount = 0;
    nvsLeadUid = "";
    Preferences prefs;
    if (prefs.begin("eloto_ses", true)) { // Gagal = namespace belum ada = belum pernah ada sesi.
        nvsSessionCount = prefs.getUChar("n", 0);
        if (prefs.isKey("u")) nvsLeadUid = prefs.getString("u", "");
        prefs.end();
    }
    nvsSessionKnown = true;
}

// Catat penanda sesi di NVS; hanya menulis bila nilainya berubah (hemat siklus flash).
void writeNvsSessionMarker(uint8_t count, const String &leadUid) {
    if (nvsSessionKnown && count == nvsSessionCount && leadUid == nvsLeadUid) return;
    Preferences prefs;
    if (!prefs.begin("eloto_ses", false)) {
        Serial.println("[SESSION] NVS tidak bisa dibuka; penanda sesi tidak diperbarui");
        return;
    }
    bool countOk = prefs.putUChar("n", count) == sizeof(uint8_t);
    bool leadOk = leadUid.length() == 0 ? (!prefs.isKey("u") || prefs.remove("u"))
                                        : prefs.putString("u", leadUid) == leadUid.length();
    prefs.end();
    if (countOk && leadOk) {
        nvsSessionCount = count;
        nvsLeadUid = leadUid;
        nvsSessionKnown = true;
    } else {
        nvsSessionKnown = false; // Paksa tulis ulang pada simpan berikutnya.
        Serial.println("[SESSION] Gagal menulis penanda sesi ke NVS");
    }
}

// Simpan sesi cepat tanpa membaca ulang seluruh JSON (anti-lag)
// Simpan status sesi dan antrean ke kartu SD.
// Bila gagal (SD sibuk/memori habis), loop() mengulang lewat sessionSavePending.
void saveSessionToSD() {
    // Selama kunci pemulihan, isi RAM belum lengkap: jangan timpa session.json maupun NVS.
    if (sessionRecoveryLock) return;
    // NVS dulu: tetap tercatat walau SD tidak ada atau gagal ditulis.
    writeNvsSessionMarker((uint8_t)max(0, (int)safetyQueue.topIndex + 1),
        safetyQueue.topIndex >= 0 ? normalizeRfidUid(safetyQueue.workers[0].uid) : String());
    if (!sdCardMounted || sdMutex == NULL) return;
    bool saved = false;
    if (takeSd(pdMS_TO_TICKS(150)) == pdTRUE) {
        const char *active = "/session.json";
        const char *temporary = "/session.json.tmp";
        const char *backup = "/session.json.bak";
        if (recoverSdFile(active, temporary, backup)) {
            File sessionFile = SD.open(temporary, FILE_WRITE);
            if (sessionFile) {
                // Sekitar 256 byte per personel; menyesuaikan isi antrean agar heap tidak terpakai sia-sia.
                DynamicJsonDocument doc(1024 + (safetyQueue.topIndex + 1) * 256);
                doc["state"]               = (int)((currentState == STATE_GEOFENCE ||
                    currentState == STATE_JOB_LIST) ? STATE_MENU : currentState);
                doc["spv_uid"]             = supervisorUID;
                doc["spv_sid"]             = safetyQueue.topIndex >= 0 ? safetyQueue.workers[0].sid : "-----";
                doc["spv_name"]            = supervisorName;
                doc["spv_role"]            = supervisorRole;
                doc["target_count"]        = targetMekanikCount;
                doc["top_index"]           = safetyQueue.topIndex;
                doc["is_session_active"]   = isSessionActive;
                doc["session_elapsed_ms"]  = isSessionActive ? (millis() - sessionStartTime) : 0;
                doc["is_adding_from_menu"] = isAddingFromMenu;
                doc["worker_list_from_menu"] = workerListFromMenu;
                doc["selected_worker_idx"] = selectedWorkerIndex;
                doc["selected_menu_idx"]   = selectedMenuIndex;
                doc["selected_footer"]     = selectedFooterAction;
                doc["mekanik_display"]     = lastMekanikDisplayCount;
                doc["mekanik_init_out"]    = initialMekanikOutCount;
                doc["fuelman_uid"]         = activeFuelmanUID;
                doc["fuelman_name"]        = activeFuelmanName;
                doc["last_scanned_uid"]    = lastScannedUID;
                doc["last_scanned_sid"]    = lastScannedSID;
                doc["active_team"]         = activeTeam;
                doc["is_adding_team"]      = isAddingTeam;

                if (hasValidGpsFix()) {
                    doc["last_lat"] = currentLatitude;
                    doc["last_lon"] = currentLongitude;
                }

                JsonArray q = doc.createNestedArray("queue");
                for (int i = 0; i <= safetyQueue.topIndex; i++) {
                    JsonObject obj = q.createNestedObject();
                    obj["uid"]  = safetyQueue.workers[i].uid;
                    obj["sid"]  = safetyQueue.workers[i].sid;
                    obj["name"] = safetyQueue.workers[i].name;
                    obj["role"] = safetyQueue.workers[i].role;
                    obj["ble_mac"] = (const char *)safetyQueue.workers[i].bleMac;
                    obj["team"] = safetyQueue.workers[i].team;
                }
                if (doc.overflowed()) {
                    sessionFile.close();
                    SD.remove(temporary);
                } else {
                    size_t expected = measureJson(doc);
                    size_t written = serializeJson(doc, sessionFile);
                    sessionFile.flush();
                    sessionFile.close();

                    bool valid = (expected > 0 && written == expected);
                    if (valid) saved = commitSdFile(active, temporary, backup);
                }
            }
        }
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    }
    if (!saved && !sessionSavePending) {
        Serial.printf("[SESSION] Sesi TIDAK tersimpan personel=%d heap=%u; diulang tiap %lu ms\n",
            (int)safetyQueue.topIndex + 1, (unsigned int)ESP.getFreeHeap(), SESSION_SAVE_RETRY_MS);
    } else if (saved && sessionSavePending) {
        Serial.printf("[SESSION] Sesi tersimpan ulang personel=%d\n", (int)safetyQueue.topIndex + 1);
    }
    sessionSavePending = !saved;
}

// Hapus berkas sesi tersimpan dari kartu SD.
void clearSessionFromSD() {
    if (sessionRecoveryLock) return;
    writeNvsSessionMarker(0, String());
    sessionSavePending = false; // Sesi lama ditutup; jangan tulis ulang lewat retry.
    if (!sdCardMounted || sdMutex == NULL) return;
    if (takeSd(pdMS_TO_TICKS(150)) == pdTRUE) {
        bool backupCleared = !SD.exists("/session.json.bak") || SD.remove("/session.json.bak");
        bool temporaryCleared = !SD.exists("/session.json.tmp") || SD.remove("/session.json.tmp");
        if (backupCleared && temporaryCleared) {
            SD.remove("/session.json");
        }
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    }
}

// Pulihkan sesi dan antrean dari kartu SD.
bool loadSessionFromSD() {
    if (!sdCardMounted || sdMutex == NULL) return false;
    bool success = false;

    if (takeSd(pdMS_TO_TICKS(200)) == pdTRUE) {
        recoverSdFile("/session.json", "/session.json.tmp", "/session.json.bak");
        if (SD.exists("/session.json")) {
            File sessionFile = SD.open("/session.json", FILE_READ);
            if (sessionFile) {
                DynamicJsonDocument doc(1024 + MAX_WORKERS * 256);
                DeserializationError err = deserializeJson(doc, sessionFile);
                sessionFile.close();

                if (!err) {
                    int stateInt = doc["state"] | STATE_IDLE;
                    JsonArray q = doc["queue"].as<JsonArray>();
                    bool validQueue = !q.isNull() && q.size() <= MAX_WORKERS &&
                                        stateInt >= STATE_BOOT_IP && stateInt <= STATE_WELCOME;
                    for (JsonVariant item : q) {
                        if (!item.is<JsonObject>() || item["uid"].as<String>().length() == 0) {
                            validQueue = false;
                            break;
                        }
                    }
                    if (validQueue && q.size() > 0 &&
                        !checkIsSupervisorRole(q[0]["role"].as<String>())) validQueue = false;
                    
                    if (validQueue) {
                        currentState = (SystemState)stateInt;

                        supervisorUID      = doc["spv_uid"].as<String>();
                        String savedSupervisorSid = doc["spv_sid"] | "-----";
                        supervisorName     = doc["spv_name"].as<String>();
                        supervisorRole     = doc["spv_role"].as<String>();
                        targetMekanikCount = doc["target_count"] | 0;
                        safetyQueue.topIndex = (int)q.size() - 1;
                        
                        isAddingFromMenu   = doc["is_adding_from_menu"] | false;
                        workerListFromMenu = doc["worker_list_from_menu"] | false;
                        selectedWorkerIndex = doc["selected_worker_idx"] | 0;
                        selectedMenuIndex  = doc["selected_menu_idx"] | 0;
                        selectedFooterAction = doc["selected_footer"] | 0;
                        lastMekanikDisplayCount = doc["mekanik_display"] | -99;
                        initialMekanikOutCount  = doc["mekanik_init_out"] | -1;
                        activeFuelmanUID   = doc["fuelman_uid"] | "";
                        activeFuelmanName  = doc["fuelman_name"] | "";
                        lastScannedUID     = doc["last_scanned_uid"] | "---";
                        lastScannedSID     = doc["last_scanned_sid"] | "-----";
                        // Sesi format lama tanpa tim dipulihkan sebagai satu tim.
                        activeTeam         = constrain((int)(doc["active_team"] | 0), 0, MAX_WORKERS - 1);
                        isAddingTeam       = doc["is_adding_team"] | false;

                        int idx = 0;
                        for (JsonObject obj : q) {
                            if (idx < MAX_WORKERS) {
                                safetyQueue.workers[idx].uid  = obj["uid"].as<String>();
                                safetyQueue.workers[idx].sid  = obj["sid"] | (idx == 0 ? savedSupervisorSid : "-----");
                                safetyQueue.workers[idx].name = obj["name"].as<String>();
                                safetyQueue.workers[idx].role = obj["role"].as<String>();
                                strlcpy(safetyQueue.workers[idx].bleMac, obj["ble_mac"] | "",
                                    sizeof(safetyQueue.workers[idx].bleMac));
                                // 1 iTag hanya untuk 1 SID per sesi: buang duplikat dari file sesi yang rusak.
                                for (int prev = 0; prev < idx && safetyQueue.workers[idx].bleMac[0]; ++prev) {
                                    if (strcasecmp(safetyQueue.workers[prev].bleMac, safetyQueue.workers[idx].bleMac) == 0)
                                        safetyQueue.workers[idx].bleMac[0] = '\0';
                                }
                                safetyQueue.workers[idx].bleBindSince = 0;
                                safetyQueue.workers[idx].team = constrain((int)(obj["team"] | 0), 0, MAX_WORKERS - 1);
                                idx++;
                            }
                        }
                        sanitizeQueueDeadlock();
                        ensureActiveTeam();
                        if (currentState == STATE_MEKANIK_OUT && countTeamMembers(activeTeam) <= 1) {
                            currentState = STATE_WAIT_SPV_OUT;
                        }
                        syncMainSupervisor();
                        rebuildCachedQueueString();
                        targetMekanikCount = constrain((int)targetMekanikCount, 0, maxTeamMechanicTarget());
                        selectedWorkerIndex = constrain((int)selectedWorkerIndex, 0, max(0, (int)safetyQueue.topIndex));
                        selectedMenuIndex = constrain((int)selectedMenuIndex, 0, MENU_ITEM_COUNT - 1);
                        selectedFooterAction = constrain((int)selectedFooterAction, 0, currentState == STATE_WORKER_LIST ? 2 : 1);

                        bool savedSessionActive = doc["is_session_active"] | false;
                        unsigned long savedElapsed = doc["session_elapsed_ms"] | 0UL;

                        bool sessionStateSaved = stateInt >= STATE_WAIT_SPV_IN && stateInt <= STATE_ALL_WORKERS_OUT;
                        if (savedSessionActive && sessionStateSaved) {
                            isSessionActive = true;
                            sessionStartTime = millis() - savedElapsed;
                        } else if (safetyQueue.topIndex >= 0) {
                            // Personel masih tercatat di dalam unit: jangan kembali ke layar awal
                            // yang dapat membuka relay tanpa tapping keluar.
                            isSessionActive = true;
                            sessionStartTime = millis() - savedElapsed;
                            currentState = STATE_MENU;
                            selectedFooterAction = 0;
                        } else {
                            isSessionActive = false;
                            sessionStartTime = 0;
                            currentState = STATE_WELCOME; // Jangan biarkan boot terjebak di offline jika sesi lama sudah selesai
                            selectedFooterAction = 1;
                        }

                        if (doc.containsKey("last_lat") && doc.containsKey("last_lon")) {
                            double savedLat = doc["last_lat"] | 0.0;
                            double savedLon = doc["last_lon"] | 0.0;
                            if (savedLat != 0.0 && savedLon != 0.0) {
                                currentLatitude = savedLat;
                                currentLongitude = savedLon;
                            }
                        }
                        success = true;
                    } 
                } 
            } 
        } 
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    } 
    return success;
}

// Muat daftar personel SD ke cache RAM.
void loadUsersToRAM() {
    if (!sdCardMounted || sdMutex == NULL) return;
    if (takeSd(pdMS_TO_TICKS(200)) == pdTRUE) {
        bool usersReady = recoverSdFile("/users.csv", "/users.csv.tmp", "/users.csv.bak");
        if (usersReady && !SD.exists("/users.csv")) ramUserCount = 0;
        if (usersReady && SD.exists("/users.csv")) {
            File userFile = SD.open("/users.csv", FILE_READ);
            if (userFile) {
                ramUserCount = 0;
                while (userFile.available() && ramUserCount < MAX_RAM_USERS) {
                    String line = userFile.readStringUntil('\n');
                    line.trim();
                    if (line.length() > 0) {
                        int p1 = line.indexOf(',');
                        int p2 = line.indexOf(',', p1 + 1);
                        int p3 = line.indexOf(',', p2 + 1);

                        if (p1 != -1 && p2 != -1 && p3 != -1) {
                            ramUserCache[ramUserCount].uid  = line.substring(0, p1);
                            ramUserCache[ramUserCount].name = line.substring(p1 + 1, p2);
                            ramUserCache[ramUserCount].role = line.substring(p2 + 1, p3);
                            int p4 = line.indexOf(',', p3 + 1);
                            ramUserCache[ramUserCount].sid = (p4 != -1) ? line.substring(p4 + 1) : "";
                            ramUserCache[ramUserCount].sid.trim();
                            ramUserCache[ramUserCount].isSpv = checkIsSupervisorRole(ramUserCache[ramUserCount].role);
                            ramUserCache[ramUserCount].isRegistered = true;
                            ramUserCache[ramUserCount].isAssigned = true;
                            ramUserCount++;
                        }
                    }
                }
                userFile.close();
            }
        }
        sdUserCount = ramUserCount;
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    }
}

// Tambahkan personel terverifikasi ke antrean LOTO.
bool pushQueue(String uid, String sid, String name, String role, uint8_t team) {
    if (safetyQueue.topIndex >= MAX_WORKERS - 1) return false;
    
    String normalized = normalizeRfidUid(uid);
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        if (normalizeRfidUid(safetyQueue.workers[i].uid) == normalized) {
            return false;
        }
    }

    safetyQueue.topIndex++;
    WorkerInfo &entry = safetyQueue.workers[safetyQueue.topIndex];
    entry.uid = uid;
    entry.sid = sid;
    entry.name = name;
    entry.role = normalizeUserRole(role);
    entry.isSpv = checkIsSupervisorRole(entry.role);
    entry.isRegistered = true;
    entry.bleMac[0] = '\0';
    entry.bleBindSince = millis();
    entry.team = team < MAX_WORKERS ? team : 0;

    int maxMechanics = maxTeamMechanicTarget();
    if (targetMekanikCount > maxMechanics) targetMekanikCount = maxMechanics;
    rebuildCachedQueueString();
    saveSessionToSD();
    forceFullRedraw = true;
    needsRedraw = true;
    return true;
}

// Geser antrean tanpa menyimpan. Pemanggil wajib rebuildCachedQueueString() lalu saveSessionToSD().
void dropQueueEntryAt(int index) {
    if (index < 0 || index > safetyQueue.topIndex) return;
    for (int i = index; i < safetyQueue.topIndex; i++) {
        safetyQueue.workers[i] = safetyQueue.workers[i + 1];
    }
    safetyQueue.workers[safetyQueue.topIndex].uid = "";
    safetyQueue.workers[safetyQueue.topIndex].name = "";
    safetyQueue.workers[safetyQueue.topIndex].role = "";
    safetyQueue.workers[safetyQueue.topIndex].bleMac[0] = '\0';
    safetyQueue.workers[safetyQueue.topIndex].bleBindSince = 0;
    safetyQueue.workers[safetyQueue.topIndex].team = 0;
    safetyQueue.topIndex--;
}

// Hapus personel tertentu dari antrean LOTO.
void removeQueueAt(int index) {
    if (index < 0 || index > safetyQueue.topIndex) return;
    dropQueueEntryAt(index);
    rebuildCachedQueueString();
    saveSessionToSD();
    forceFullRedraw = true;
    needsRedraw = true;
}

// Cari posisi personel berdasarkan UID kartu.
int findWorkerIndex(String uid) {
    String cleanUid = uid;
    cleanUid.trim();
    cleanUid.toUpperCase();
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        String wUid = safetyQueue.workers[i].uid;
        wUid.trim();
        wUid.toUpperCase();
        if (wUid.equalsIgnoreCase(cleanUid)) return i;
    }
    return -1;
}

// Sinkronkan personel backend ke RAM dan SD.
// Lengkapi cache foto SD untuk SEMUA personel di users.csv (tanpa batas 50), di luar sesi LOTO.
// Foto yang gagal diunduh otomatis dicoba lagi di putaran berikutnya.
void servicePhotoBackfill() {
    static uint32_t cursor = 0;
    static uint32_t nextAt = 0;
    static uint16_t queuedThisPass = 0;
    uint32_t now = millis();
    if (int32_t(now - nextAt) < 0) return;
    nextAt = now + 3000;
    if (!sdCardMounted || WiFi.status() != WL_CONNECTED || server_host.length() == 0) return;
    if (isSessionActive || bleBindingActive || relayPulseActive) return;
    if (!photoSyncQueue || uxQueueMessagesWaiting(photoSyncQueue) > 0 || ESP.getFreeHeap() < 30000) return;

    const uint8_t BATCH = 16;
    String uids[BATCH], sids[BATCH];
    uint32_t lineEnds[BATCH];
    uint8_t lineCount = 0;
    bool reachedEnd = false;
    bool fileOpened = false;
    if (takeSd(pdMS_TO_TICKS(100)) != pdTRUE) return;
    File users = SD.open("/users.csv", FILE_READ);
    if (users) {
        fileOpened = true;
        if (cursor > users.size()) cursor = 0;
        users.seek(cursor);
        while (users.available() && lineCount < BATCH) {
            String line = users.readStringUntil('\n');
            line.trim();
            int first = line.indexOf(',');
            int last = line.lastIndexOf(',');
            if (first <= 0) continue;
            uids[lineCount] = line.substring(0, first);
            sids[lineCount] = last > first ? line.substring(last + 1) : "";
            sids[lineCount].trim();
            lineEnds[lineCount++] = users.position();
        }
        reachedEnd = !users.available();
        if (lineCount == 0) cursor = users.position();
        users.close();
    }
    digitalWrite(SD_CS_PIN, HIGH);
    giveSd();
    if (!fileOpened) { nextAt = now + 60000; return; }

    for (uint8_t i = 0; i < lineCount; ++i) {
        if (hasCachedPhotoOnSD(uids[i], sids[i])) continue;
        requestPhotoSync(uids[i], sids[i], true);
        cursor = lineEnds[i];
        ++queuedThisPass;
        return;
    }
    if (lineCount) cursor = lineEnds[lineCount - 1];
    if (reachedEnd) {
        Serial.printf("[PHOTO_BACKFILL] Pass complete queued=%u\n", (unsigned int)queuedThisPass);
        cursor = 0;
        // Ada foto yang baru diantrekan: cek ulang 1 menit lagi; semua lengkap: cek tiap 10 menit.
        nextAt = now + (queuedThisPass ? 60000 : 600000);
        queuedThisPass = 0;
    }
}

bool syncDatabaseToSDCard(bool syncPhotos) {
    if (!sdCardMounted || WiFi.status() != WL_CONNECTED || sdMutex == NULL ||
        ESP.getFreeHeap() < 30000) return false;

    ServerHttpClient http;
    http.begin(getApiUrl("users"));
    http.addHeader("User-Agent", "ESP32-E-LOTO/5.0");
    http.addHeader("X-Device-Id", getDeviceId());
    http.setTimeout(2000);

    char photoJobUids[MAX_RAM_USERS][16] = {};
    char photoJobSids[MAX_RAM_USERS][52] = {};
    uint8_t photoJobCount = 0;
    int syncCount = 0;
    bool usersCommitted = false;
    bool retainedEmpty = false;
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
        DynamicJsonDocument doc(12288);
        DeserializationError err = deserializeJson(doc, http.getStream());
        JsonArray arr = !err && doc["success"] == true && doc["data"].is<JsonArray>()
            ? doc["data"].as<JsonArray>() : JsonArray();
        
        if (!err && !arr.isNull()) {
            bool synced = false;
            if (takeSd(pdMS_TO_TICKS(500)) == pdTRUE) {
                const char *active = "/users.csv";
                const char *temporary = "/users.csv.tmp";
                const char *backup = "/users.csv.bak";
                if (arr.size() == 0 && SD.exists(active)) {
                    synced = true;
                    retainedEmpty = true;
                } else if (recoverSdFile(active, temporary, backup)) {
                    File userFile = SD.open(temporary, FILE_WRITE);
                    if (userFile) {
                        bool writeOk = true;
                        size_t expectedBytes = 0;
                        for (JsonObject u : arr) {
                            String uid = "";
                            if (u.containsKey("rfidUid") && !u["rfidUid"].isNull()) uid = u["rfidUid"].as<String>();
                            else if (u.containsKey("rfid_uid") && !u["rfid_uid"].isNull()) uid = u["rfid_uid"].as<String>();
                            uid.trim(); uid.toUpperCase();
                            String name = u.containsKey("nama") ? u["nama"].as<String>() : "UNKNOWN";
                            String role = u.containsKey("role") ? u["role"].as<String>() : "MEKANIK";
                            name.replace(",", " ");
                            role.replace(",", " ");
                            role.toUpperCase();
                            bool isSpv = checkIsSupervisorRole(role);

                            if (uid != "" && uid != "NULL") {
                                String sid = u.containsKey("sid") ? u["sid"].as<String>() : "";
                                sid.trim();
                                String line = uid + "," + name + "," + role + "," + String(isSpv ? 1 : 0) + "," + sid;
                                if (userFile.print(line) != line.length() || userFile.write('\n') != 1) {
                                    writeOk = false;
                                    break;
                                }
                                expectedBytes += line.length() + 1;
                                syncCount++;
                                if (syncPhotos && photoJobCount < MAX_RAM_USERS && (u["has_photo"] | true)) {
                                    uid.toCharArray(photoJobUids[photoJobCount], sizeof(photoJobUids[0]));
                                    sid.toCharArray(photoJobSids[photoJobCount], sizeof(photoJobSids[0]));
                                    photoJobCount++;
                                }
                            }
                        }
                        userFile.flush();
                        userFile.close();

                        File verifyFile = SD.open(temporary, FILE_READ);
                        bool valid = writeOk && verifyFile && verifyFile.size() == expectedBytes;
                        if (verifyFile) verifyFile.close();
                        if (valid) synced = commitSdFile(active, temporary, backup);
                    }
                }
                digitalWrite(SD_CS_PIN, HIGH);
                giveSd();
            }
            if (!synced) {
                http.end();
                return false;
            }
            if (retainedEmpty) {
                Serial.println("[SD_SYNC] Empty user list; retaining existing SD cache");
            } else {
                loadUsersToRAM();
                sdUserCount = syncCount;
                usersCommitted = true;
            }
        } else if (err) {
            Serial.printf("[SD_SYNC] JSON parse failed: %s\n", err.c_str());
        } else {
            Serial.println("[SD_SYNC] Invalid user response; retaining existing cache");
        }
    }
    http.end();
    if (!usersCommitted) {
        if (WiFi.status() == WL_CONNECTED) sdSyncOk = retainedEmpty;
        return retainedEmpty;
    }
    sdSyncOk = true;
    lastUserSyncOkAt = millis();
    if (syncPhotos) {
        uint8_t queuedPhotos = 0;
        for (uint8_t i = 0; i < photoJobCount; ++i) {
            // Hanya unduh foto yang belum ada di SD; foto terbaru tetap diambil saat kartu di-tap.
            if (hasCachedPhotoOnSD(photoJobUids[i], photoJobSids[i])) continue;
            requestPhotoSync(photoJobUids[i], photoJobSids[i], true);
            ++queuedPhotos;
        }
        Serial.printf("[SD_SYNC] Photo prefetch queued=%u of %u\n", queuedPhotos, photoJobCount);
    }
    Serial.printf("[SD_SYNC] Cached %d users; photo candidates=%u\n", syncCount, photoJobCount);
    return true;
}

// Jalankan permintaan sinkronisasi dashboard dan akui setelah cache SD berhasil.
bool pollSyncUsersCommand() {
    if (WiFi.status() != WL_CONNECTED || server_host.length() == 0) return false;
    String base = getApiUrl("commands/") + getDeviceIdPath();
    ServerHttpClient http;
    http.setTimeout(2500);
    http.begin(base + "/pending");
    http.addHeader("X-Device-Id", getDeviceId());
    int code = http.GET();
    DynamicJsonDocument response(512);
    bool responseValid = false;
    if (code == HTTP_CODE_OK) {
        DeserializationError error = deserializeJson(response, http.getStream());
        responseValid = !error && response["success"] == true &&
            String(response["data"]["pending_cmd"] | "") == "SYNC_USERS";
    }
    http.end();
    if (!responseValid) return false;

    String commandId = response["data"]["id"] | "";
    String parameter = response["data"]["cmd_param"] | "";
    // Perintah dari dashboard (kartu baru/diubah) ikut mengunduh foto yang belum ada di SD.
    if (commandId.length() == 0 || parameter.length() != 0 || !syncDatabaseToSDCard(true)) return false;

    DynamicJsonDocument body(128);
    body["commandId"] = commandId;
    String payload;
    serializeJson(body, payload);
    http.begin(base + "/clear");
    http.addHeader("X-Device-Id", getDeviceId());
    http.addHeader("Content-Type", "application/json");
    code = http.PATCH(payload);
    http.end();
    Serial.printf("[SD_SYNC] Dashboard command %s id=%s\n",
        code == HTTP_CODE_OK ? "completed" : "acknowledgement failed", commandId.c_str());
    return code == HTTP_CODE_OK;
}

// Cari personel berdasarkan UID di berkas SD.
WorkerInfo searchUserFromSDCard(String uid) {
    WorkerInfo card;
    card.uid = uid;
    card.sid = "-----";
    card.name = "UNKNOWN";
    card.role = "MEKANIK";
    card.isSpv = false;
    card.isRegistered = false;
    card.isAssigned = true;
    
    if (!sdCardMounted || sdMutex == NULL) {
        card.lookupUnavailable = true;
        return card;
    }
    
    if (takeSd(pdMS_TO_TICKS(500)) == pdTRUE) {
        File userFile = SD.open("/users.csv", FILE_READ);
        if (userFile) {
            while (userFile.available()) {
                String line = userFile.readStringUntil('\n'); line.trim();
                if (line.length() > 0) {
                    int p1 = line.indexOf(','); int p2 = line.indexOf(',', p1 + 1); int p3 = line.indexOf(',', p2 + 1);
                    if (p1 != -1 && p2 != -1 && p3 != -1) {
                        String fileUid  = line.substring(0, p1);
                        String fileName = line.substring(p1 + 1, p2);
                        String fileRole = line.substring(p2 + 1, p3);
                        if (fileUid.equalsIgnoreCase(uid)) {
                            card.name = fileName;
                            card.role = fileRole;
                            int p4 = line.indexOf(',', p3 + 1);
                            if (p4 != -1) card.sid = line.substring(p4 + 1);
                            else card.sid = "";
                            card.sid.trim();
                            card.isSpv = checkIsSupervisorRole(fileRole);
                            card.isRegistered = (fileName != "UNKNOWN" && fileName != "Tidak Terdaftar");
                            userFile.close();
                            digitalWrite(SD_CS_PIN, HIGH);
                            giveSd();
                            return card;
                        }
                    }
                }
            }
            userFile.close();
        } else {
            card.lookupUnavailable = true;
            Serial.println("[RFID] Offline users.csv is missing or unreadable");
        }
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();
    } else {
        card.lookupUnavailable = true;
        Serial.println("[RFID] Offline SD lookup could not acquire SPI/SD lock");
    }
    return card;
}

// Simpan event yang belum terkirim agar dapat dicoba ulang.
// Format baris: id,event,uid,lat,lon,epoch,millis,boot. Waktu kejadian ikut disimpan agar
// riwayat di dashboard memakai jam tap asli, bukan jam saat jaringan kembali.
bool saveOfflineLogToSDCard(String event, String uid, const String &eventId,
        uint32_t eventEpoch, uint32_t eventMs, uint32_t maxWaitMs) {
    if (!sdCardMounted || sdMutex == NULL) {
        Serial.printf("[TELEMETRY] Offline save failed event=%s uid=%s reason=sd_unavailable\n",
            event.c_str(), uid.c_str());
        return false;
    }
    if (eventMs == 0) eventMs = millis();
    // Jam baru sinkron setelah event terjadi (boot yang sama): hitung mundur dari sekarang.
    if (eventEpoch == 0 && systemClockReady()) {
        eventEpoch = (uint32_t)time(nullptr) - uint32_t(millis() - eventMs) / 1000;
    }
    String latitude = hasValidGpsFix() ? String(currentLatitude, 6) : "";
    String longitude = hasValidGpsFix() ? String(currentLongitude, 6) : "";
    String stableId = eventId.length() > 0 ? eventId :
                        "off-" + String(millis()) + "-" + String(random(0x7fffffff), HEX);
    String record = stableId + "," + event + "," + uid + "," + latitude + "," + longitude + "," +
        (eventEpoch ? String(eventEpoch) : String("")) + "," + String(eventMs) + "," +
        String(offlineBootId, HEX);

    // SD bisa sedang dipakai layar foto atau dikunci selama relay aktif: coba lagi selama batas waktu.
    // Ulangi hanya bila belum ada byte yang ditulis, agar tidak muncul baris ganda/terpotong.
    uint32_t startedAt = millis();
    const char *reason = "sd_busy";
    uint8_t fileFailures = 0;
    for (;;) {
        if (takeSd(pdMS_TO_TICKS(150)) == pdTRUE) {
            File logFile = SD.open("/offline_logs.csv", FILE_APPEND);
            bool opened = static_cast<bool>(logFile);
            size_t written = 0;
            if (opened) {
                written = logFile.println(record);
                logFile.close();
            }
            digitalWrite(SD_CS_PIN, HIGH);
            giveSd();
            if (written == record.length() + 2) return true;
            if (written > 0) {
                Serial.printf("[TELEMETRY] Offline save incomplete event=%s uid=%s written=%u\n",
                    event.c_str(), uid.c_str(), (unsigned int)written);
                return false;
            }
            reason = opened ? "write_failed" : "open_failed";
            // Kartu bermasalah (bukan sekadar sibuk): jangan tahan task jaringan terlalu lama.
            if (++fileFailures >= 3) break;
        }
        if (uint32_t(millis() - startedAt) + 100 >= maxWaitMs) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    Serial.printf("[TELEMETRY] Offline save failed event=%s uid=%s reason=%s waited_ms=%lu\n",
        event.c_str(), uid.c_str(), reason, (unsigned long)(millis() - startedAt));
    return false;
}

// Buang bagian awal antrean offline yang sudah terkirim; baris baru di akhir berkas tetap aman.
bool dropOfflineLogPrefix(size_t consumedBytes) {
    const char *active = "/offline_logs.csv";
    const char *temporary = "/offline_logs.csv.tmp";
    const char *backup = "/offline_logs.csv.bak";
    if (consumedBytes == 0) return true;
    if (takeSd(pdMS_TO_TICKS(500)) != pdTRUE) return false;
    bool committed = false;
    File source = SD.open(active, FILE_READ);
    if (source) {
        size_t total = source.size();
        if (consumedBytes >= total) {
            source.close();
            committed = SD.remove(active);
        } else if (source.seek(consumedBytes)) {
            File pending = SD.open(temporary, FILE_WRITE);
            if (pending) {
                uint8_t chunk[256];
                size_t copied = 0;
                bool ok = true;
                while (source.available()) {
                    int count = source.read(chunk, sizeof(chunk));
                    if (count <= 0) { ok = false; break; }
                    if (pending.write(chunk, count) != (size_t)count) { ok = false; break; }
                    copied += count;
                }
                pending.flush();
                pending.close();
                source.close();
                File verify = SD.open(temporary, FILE_READ);
                ok = ok && verify && verify.size() == copied && copied == total - consumedBytes;
                if (verify) verify.close();
                committed = ok && commitSdFile(active, temporary, backup);
                if (!committed && SD.exists(temporary)) SD.remove(temporary);
            } else {
                source.close();
            }
        } else {
            source.close();
        }
    }
    digitalWrite(SD_CS_PIN, HIGH);
    giveSd();
    if (!committed) Serial.println("[TELEMETRY] Offline log trim failed; record will be retried");
    return committed;
}

// Kirim ulang antrean event offline ke backend.
// Berkas hanya dibuka singkat untuk membaca satu baris; tidak ada berkas terbuka selama HTTPS.
void uploadOfflineLogsSDCard() {
    const char *active = "/offline_logs.csv";
    const char *temporary = "/offline_logs.csv.tmp";
    const char *backup = "/offline_logs.csv.bak";

    for (uint8_t sent = 0; sent < 3; ++sent) {
        if (!sdCardMounted || WiFi.status() != WL_CONNECTED || sdMutex == NULL) return;
        if (ESP.getFreeHeap() < 30000) return;
        if (takeSd(pdMS_TO_TICKS(300)) != pdTRUE) return;

        String line;
        size_t consumedBytes = 0;
        bool readOk = true;
        bool hasRecord = false;
        if (recoverSdFile(active, temporary, backup) && SD.exists(active)) {
            File logFile = SD.open(active, FILE_READ);
            if (logFile) {
                while (!hasRecord && logFile.available()) {
                    line = "";
                    line.reserve(256);
                    size_t lineLength = 0;
                    bool lineOverflow = false;
                    while (logFile.available()) {
                        int nextByte = logFile.read();
                        if (nextByte < 0) {
                            readOk = false;
                            break;
                        }
                        ++consumedBytes;
                        if (nextByte == '\n') break;
                        if (lineLength < 512) line += (char)nextByte;
                        else lineOverflow = true;
                        ++lineLength;
                    }
                    if (!readOk) break;
                    if (lineOverflow) {
                        Serial.printf("[TELEMETRY] Dropped oversized offline log line bytes=%u\n",
                            (unsigned int)lineLength);
                        continue;
                    }
                    line.trim();
                    if (line.length() > 0) hasRecord = true;
                }
                logFile.close();
            }
        }
        digitalWrite(SD_CS_PIN, HIGH);
        giveSd();

        if (!readOk) {
            Serial.println("[TELEMETRY] Offline log read failed; will retry");
            return;
        }
        if (!hasRecord) {
            // Hanya baris kosong/rusak yang tersisa.
            dropOfflineLogPrefix(consumedBytes);
            return;
        }

        int p1 = line.indexOf(',');
        int p2 = p1 >= 0 ? line.indexOf(',', p1 + 1) : -1;
        int p3 = p2 >= 0 ? line.indexOf(',', p2 + 1) : -1;
        if (p1 <= 0 || p2 <= p1 + 1) {
            Serial.printf("[TELEMETRY] Dropped malformed offline log line: %s\n", line.c_str());
            if (!dropOfflineLogPrefix(consumedBytes)) return;
            continue;
        }
        String eventId = line.substring(0, p1);
        String event = line.substring(p1 + 1, p2);
        String uid = line.substring(p2 + 1, p3 >= 0 ? p3 : line.length());
        int p4 = p3 >= 0 ? line.indexOf(',', p3 + 1) : -1;
        String latitude = p3 >= 0 ? line.substring(p3 + 1, p4 >= 0 ? p4 : line.length()) : "";
        int p5 = p4 >= 0 ? line.indexOf(',', p4 + 1) : -1;
        String longitude = p4 >= 0 ? line.substring(p4 + 1, p5 >= 0 ? p5 : line.length()) : "";
        uid.trim(); latitude.trim(); longitude.trim();

        // Format baru menambah epoch,millis,boot. Baris lama tanpa waktu tetap dikirim seperti dulu
        // (backend memakai waktu terima).
        uint32_t occurredAt = 0;
        int p6 = p5 >= 0 ? line.indexOf(',', p5 + 1) : -1;
        int p7 = p6 >= 0 ? line.indexOf(',', p6 + 1) : -1;
        if (p7 > p6 && p6 > p5 && p5 > p4) {
            String epochText = line.substring(p5 + 1, p6);
            String msText = line.substring(p6 + 1, p7);
            String bootText = line.substring(p7 + 1);
            epochText.trim(); msText.trim(); bootText.trim();
            uint32_t savedEpoch = strtoul(epochText.c_str(), nullptr, 10);
            uint32_t savedMs = strtoul(msText.c_str(), nullptr, 10);
            uint32_t savedBoot = strtoul(bootText.c_str(), nullptr, 16);
            // Batas sama dengan systemClockReady(): epoch di bawahnya berarti jam belum benar.
            if (savedEpoch >= 1792121297UL) {
                occurredAt = savedEpoch;
            } else if (msText.length() > 0 && bootText.length() > 0 &&
                       savedBoot == offlineBootId && systemClockReady()) {
                occurredAt = (uint32_t)time(nullptr) - uint32_t(millis() - savedMs) / 1000;
            }
        }

        bool legacyId = eventId.length() > 0;
        for (size_t i = 0; i < eventId.length(); i++) {
            if (eventId[i] < '0' || eventId[i] > '9') legacyId = false;
        }
        if (legacyId) {
            uint32_t hash = 2166136261UL;
            for (size_t i = 0; i < line.length(); i++) {
                hash = (hash ^ (uint8_t)line[i]) * 16777619UL;
            }
            eventId = "legacy-" + getDeviceId() + "-" + String(hash, HEX);
        }

        DynamicJsonDocument doc(512);
        doc["event_id"] = eventId;
        doc["id_box"] = getDeviceId();
        doc["event"] = event;
        doc["uid"] = uid;
        doc["last_uid"] = uid;
        doc["is_tap"] = isTapEventName(event);
        doc["is_register_scan"] = event.indexOf("REGISTER_NEW_CARD") != -1;
        doc["is_online"] = true;
        doc["replay"] = true;
        if (occurredAt) doc["occurred_at"] = occurredAt;
        // Firmware ini memasangkan tap BBM masuk/keluar, jadi backend boleh membentuk riwayat BBM dari replay.
        doc["refuel_toggle"] = true;
        if (latitude.length() > 0 && longitude.length() > 0) {
            doc["lat"] = latitude.toDouble();
            doc["lon"] = longitude.toDouble();
            doc["lng"] = longitude.toDouble();
            doc["gps_fix"] = true;
        }
        if (doc.overflowed()) {
            Serial.printf("[TELEMETRY] Dropped offline log too large event=%s\n", event.c_str());
            if (!dropOfflineLogPrefix(consumedBytes)) return;
            continue;
        }

        String payload; serializeJson(doc, payload);
        int httpCode = -1;
        {
            ServerHttpClient http;
            if (!http.begin(getApiUrl("boxes/") + getDeviceIdPath() + "/telemetry")) return;
            http.addHeader("Content-Type", "application/json");
            http.addHeader("X-Device-Id", getDeviceId());
            http.setTimeout(3000);
            httpCode = http.POST(payload);
            http.end();
        }
        Serial.printf("[TELEMETRY] Offline replay event=%s uid=%s occurred_at=%lu => HTTP %d\n",
            event.c_str(), uid.c_str(), (unsigned long)occurredAt, httpCode);

        // Hanya isi record yang ditolak (400 format, 413 terlalu besar, 422 tidak valid) yang dibuang agar antrean
        // tidak macet. 401/403/404 berarti pengaturan (device_id belum terdaftar di dashboard, URL server salah):
        // record tetap di SD dan dikirim ulang setelah pengaturan dibetulkan, jadi tap offline tidak hilang.
        bool permanentReject = httpCode == 400 || httpCode == 413 || httpCode == 422;
        if (httpCode == 401 || httpCode == 403 || httpCode == 404) {
            static uint32_t lastConfigWarnAt = 0;
            if (lastConfigWarnAt == 0 || uint32_t(millis() - lastConfigWarnAt) >= 60000) {
                lastConfigWarnAt = millis();
                Serial.printf("[TELEMETRY] Offline replay ditahan HTTP %d: pastikan box %s terdaftar di dashboard; "
                    "data tetap di SD\n", httpCode, getDeviceId().c_str());
            }
        }
        if ((httpCode >= 200 && httpCode < 300) || permanentReject) {
            if (permanentReject) {
                Serial.printf("[TELEMETRY] Offline record rejected permanently HTTP %d event=%s\n",
                    httpCode, event.c_str());
            }
            if (!dropOfflineLogPrefix(consumedBytes)) return;
            continue;
        }
        return;
    }
}

// Simpan hasil baca SD di RAM agar tap offline berikutnya tidak perlu membuka file lagi.
void cacheUserInRAM(const WorkerInfo &card) {
    for (int i = 0; i < ramUserCount; ++i) {
        if (ramUserCache[i].uid.equalsIgnoreCase(card.uid)) {
            ramUserCache[i] = card;
            return;
        }
    }
    if (ramUserCount < MAX_RAM_USERS) ramUserCache[ramUserCount++] = card;
}

bool deviceHasNetwork() {
    return WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0";
}

// Online selalu verifikasi ke database; cache lokal hanya aktif saat backend tidak tersedia.
WorkerInfo fetchCardDataAPI(String uid) {
    WorkerInfo card;
    card.uid = normalizeRfidUid(uid);
    card.sid = "-----";
    card.name = "UNKNOWN";
    card.role = "MEKANIK";
    card.isAssigned = true;

    String decPadded = hexToDecStringPadded(card.uid);
    String decUnpadded = hexToDecStringUnpadded(card.uid);
    bool wifiConnected = deviceHasNetwork();
    bool backendConfigured = server_host.length() > 0;
    bool backendConfirmedMissing = false;
    bool lookupUnavailable = false;
    bool offlineFallbackAllowed = !wifiConnected;

    if (wifiConnected && !backendConfigured) {
        discoverServer();
        backendConfigured = server_host.length() > 0;
        if (!backendConfigured) lookupUnavailable = true;
    }

    if (wifiConnected && backendConfigured) {
        if (ESP.getFreeHeap() <= MIN_HEAP_TO_VERIFY_CARD) {
            lookupUnavailable = true;
            offlineFallbackAllowed = true;
            Serial.printf("[RFID] Backend lookup skipped due to low heap=%lu\n",
                (unsigned long)ESP.getFreeHeap());
        } else {
            ServerHttpClient http;
            http.setTimeout(3000);
            DynamicJsonDocument requestDoc(256);
            requestDoc["rfid_uid"] = card.uid;
            String requestBody;
            serializeJson(requestDoc, requestBody);
            String lookupUid = card.uid;
            String responseBody;
            int httpCode = -1;
            for (uint8_t attempt = 0; attempt < 2; ++attempt) {
                if (!http.begin(getApiUrl("users/check-card"))) {
                    lookupUnavailable = true;
                    offlineFallbackAllowed = true;
                    break;
                }
                http.addHeader("Content-Type", "application/json");
                http.addHeader("X-Device-Id", getDeviceId());
                String body;
                if (attempt == 0) {
                    httpCode = http.POST(requestBody);
                } else {
                    DynamicJsonDocument lookupDoc(256);
                    lookupDoc["rfid_uid"] = lookupUid;
                    serializeJson(lookupDoc, body);
                    httpCode = http.POST(body);
                }
                responseBody = http.getString();
                Serial.printf("[RFID] Online card lookup uid=%s HTTP=%d\n", lookupUid.c_str(), httpCode);
                if (httpCode < 0) {
                    char tlsError[160] = {};
                    int tlsErrorCode = http.lastSecureError(tlsError, sizeof(tlsError));
                    Serial.printf("[RFID] TLS error=%d detail=%s epoch=%ld rssi=%d heap=%u\n",
                        tlsErrorCode, tlsError, (long)time(nullptr), WiFi.RSSI(),
                        (unsigned int)ESP.getFreeHeap());
                }
                http.end();

                DynamicJsonDocument doc(2048);
                DeserializationError error = deserializeJson(doc, responseBody);
                if (httpCode == HTTP_CODE_OK && !error &&
                    doc["success"] == true && doc["is_valid"] == true &&
                    doc["data"].is<JsonObject>()) {
                    JsonObject userData = doc["data"].as<JsonObject>();
                    String apiName = userData["nama"] | "UNKNOWN";
                    apiName.trim();
                    if (apiName.length() > 0 && !apiName.equalsIgnoreCase("UNKNOWN") &&
                        !apiName.equalsIgnoreCase("NOT_FOUND")) {
                        card.sid = userData["sid"] | "";
                        card.sid.trim();
                        card.name = apiName;
                        card.role = normalizeUserRole(userData["role"] | "MEKANIK");
                        card.isSpv = checkIsSupervisorRole(card.role);
                        card.isRegistered = true;
                        card.offlineFallbackAllowed = false;
                        Serial.printf("[RFID] Verified uid=%s sid=%s role=%s\n",
                            card.uid.c_str(), card.sid.c_str(), card.role.c_str());
                        bool cacheNeedsSync = !sdCardMounted;
                        if (sdCardMounted) {
                            WorkerInfo cachedCard = searchUserFromSDCard(card.uid);
                            cacheNeedsSync = !cachedCard.isRegistered ||
                                !cachedCard.sid.equalsIgnoreCase(card.sid) ||
                                !cachedCard.name.equalsIgnoreCase(card.name) ||
                                !cachedCard.role.equalsIgnoreCase(card.role);
                        }
                        if (cacheNeedsSync) {
                            registeredUserSyncPending = true;
                            Serial.printf("[SD_SYNC] Verified backend user uid=%s queued for SD cache\n",
                                card.uid.c_str());
                        }
                        if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                            photoDisplayRequestedUid = normalizeRfidUid(card.uid);
                            xSemaphoreGive(photoSyncMutex);
                        }
                        requestPhotoSync(card.uid, card.sid);
                        break;
                    }
                    lookupUnavailable = true;
                    break;
                }

                bool explicitNotFound = !error && doc["success"] == false &&
                    doc["is_valid"] == false;
                if ((httpCode == HTTP_CODE_NOT_FOUND || httpCode == HTTP_CODE_OK) && explicitNotFound) {
                    if (attempt == 0 && decPadded.length() > 0 &&
                        !decPadded.equalsIgnoreCase(card.uid)) {
                        lookupUid = decPadded;
                        continue;
                    }
                    backendConfirmedMissing = true;
                    break;
                }

                if (httpCode < 0 || httpCode >= 500) {
                    lookupUnavailable = true;
                    offlineFallbackAllowed = true;
                } else {
                    lookupUnavailable = true;
                    Serial.printf("[RFID] Backend responded HTTP %d; refusing local cache fallback\n", httpCode);
                    if (httpCode == HTTP_CODE_NOT_FOUND) {
                        Serial.printf("[RFID] Backend returned non-contract HTTP 404 uid=%s\n", lookupUid.c_str());
                    }
                }
                break;
            }
            http.end();
        }
    } else if (!wifiConnected) {
        offlineFallbackAllowed = true;
    }

    if (!card.isRegistered && offlineFallbackAllowed && !backendConfirmedMissing) {
        for (int i = 0; i < ramUserCount; ++i) {
            if (ramUserCache[i].uid.equalsIgnoreCase(card.uid) ||
                ramUserCache[i].uid.equalsIgnoreCase(decPadded) ||
                ramUserCache[i].uid.equalsIgnoreCase(decUnpadded)) {
                card = ramUserCache[i];
                card.uid = normalizeRfidUid(uid);
                card.isSpv = checkIsSupervisorRole(card.role);
                card.lookupUnavailable = false;
                card.offlineFallbackAllowed = true;
                return card;
            }
        }

        if (sdCardMounted) {
            card = searchUserFromSDCard(normalizeRfidUid(uid));
            if (!card.isRegistered) card = searchUserFromSDCard(decPadded);
            if (!card.isRegistered) card = searchUserFromSDCard(decUnpadded);
            if (card.isRegistered) {
                card.uid = normalizeRfidUid(uid);
                card.offlineFallbackAllowed = true;
                cacheUserInRAM(card);
                Serial.printf("[RFID] Offline SD verification uid=%s\n", card.uid.c_str());
                return card;
            }
        }
    }

    card.offlineFallbackAllowed = offlineFallbackAllowed;
    if (!card.isRegistered && !backendConfirmedMissing) {
        card.lookupUnavailable = lookupUnavailable || card.lookupUnavailable;
    }
    return card;
}

// Tap cepat: kartu yang ada di daftar personel hasil sinkron VPS (<= 5 menit) diproses tanpa
// menunggu HTTPS. Kartu tak dikenal atau cache yang basi tetap diverifikasi ke backend.
WorkerInfo lookupCardForTap(String uid) {
    String cleanUid = normalizeRfidUid(uid);
    // Kartu yang sudah dikenal langsung diterima dari cache lokal (sinkron tiap 60 detik + perintah dashboard),
    // agar tap tidak menunggu HTTPS. Backend hanya dipakai untuk kartu yang belum ada di cache.
    {
        String decPadded = hexToDecStringPadded(cleanUid);
        String decUnpadded = hexToDecStringUnpadded(cleanUid);
        for (int i = 0; i < ramUserCount; ++i) {
            if (ramUserCache[i].uid.equalsIgnoreCase(cleanUid) ||
                ramUserCache[i].uid.equalsIgnoreCase(decPadded) ||
                ramUserCache[i].uid.equalsIgnoreCase(decUnpadded)) {
                WorkerInfo card = ramUserCache[i];
                card.uid = cleanUid;
                card.sid.trim();
                card.role = normalizeUserRole(card.role);
                card.isSpv = checkIsSupervisorRole(card.role);
                card.isRegistered = true;
                card.lookupUnavailable = false;
                card.offlineFallbackAllowed = false;
                Serial.printf("[RFID] Fast cache verification uid=%s sid=%s role=%s sync_age_ms=%lu\n",
                    card.uid.c_str(), card.sid.c_str(), card.role.c_str(),
                    (unsigned long)(millis() - lastUserSyncOkAt));
                if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    photoDisplayRequestedUid = cleanUid;
                    xSemaphoreGive(photoSyncMutex);
                }
                return card;
            }
        }
    }
    if (sdCardMounted) {
        WorkerInfo sdCard = searchUserFromSDCard(cleanUid);
        if (sdCard.isRegistered) {
            sdCard.uid = cleanUid;
            sdCard.role = normalizeUserRole(sdCard.role);
            sdCard.isSpv = checkIsSupervisorRole(sdCard.role);
            sdCard.lookupUnavailable = false;
            sdCard.offlineFallbackAllowed = false;
            Serial.printf("[RFID] SD cache verification uid=%s sid=%s role=%s\n",
                sdCard.uid.c_str(), sdCard.sid.c_str(), sdCard.role.c_str());
            if (photoSyncMutex && xSemaphoreTake(photoSyncMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                photoDisplayRequestedUid = cleanUid;
                xSemaphoreGive(photoSyncMutex);
            }
            return sdCard;
        }
    }
    return fetchCardDataAPI(uid);
}

// Kirim telemetri dan jalankan sinkronisasi jaringan.
void networkTaskCore0(void * pvParameters) {
    unsigned long lastWifiCheckTask = 0;
    unsigned long lastHeartbeatTask = 0;
    unsigned long lastDbSyncTask    = 0;
    unsigned long lastBlePresenceTask = 0;
    unsigned long lastBackendDiscoveryTask = 0;
    unsigned long lastOfflineUploadTask = 0;
    unsigned long lastCommandPollTask = 0;
    unsigned long lastReconnectAttempt = 0;
    bool wasWifiConnected = (WiFi.status() == WL_CONNECTED);
    uint8_t heartbeatFailCount = 0;         
    bool initialHeartbeatSent = false;      
    uint32_t lastNtpRequestAt = 0;
    bool ntpRequestStarted = false;
    bool ntpReadyLogged = false;

    for (;;) {
        if (WiFi.status() == WL_CONNECTED) {
            if (!systemClockReady() && (!ntpRequestStarted ||
                uint32_t(millis() - lastNtpRequestAt) >= 60000)) {
                configTime(0, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
                lastNtpRequestAt = millis();
                ntpRequestStarted = true;
                Serial.println("[TIME] NTP synchronization requested");
            } else if (systemClockReady() && !ntpReadyLogged) {
                ntpReadyLogged = true;
                Serial.printf("[TIME] Clock synchronized epoch=%ld\n", (long)time(nullptr));
            }
        }

        NetworkJob job;
        if (xQueueReceive(networkQueue, &job, pdMS_TO_TICKS(50)) == pdTRUE) {
            
            while(relayPulseActive) {
                vTaskDelay(pdMS_TO_TICKS(100)); 
            }

            if (WiFi.status() == WL_CONNECTED && server_host.length() == 0) discoverServer();
            if (WiFi.status() == WL_CONNECTED && server_host.length() > 0 &&
                ESP.getFreeHeap() >= MIN_HEAP_TO_POST_TELEMETRY) {
                String url = getApiUrl("boxes/") + getDeviceIdPath() + "/telemetry";
                ServerHttpClient http;
                http.begin(url, 20000);
                http.addHeader("User-Agent", "ESP32-E-LOTO/5.0");
                http.addHeader("Content-Type", "application/json");
                http.addHeader("X-Device-Id", getDeviceId());
                http.setTimeout(3000);

                // Kapasitas mengikuti jumlah personel (antrean membawa field team per orang).
                DynamicJsonDocument doc(1536 + (safetyQueue.topIndex + 1) * 192);
                String eventId = String(job.event) + "-" + String(job.uid) + "-" + String(millis()) + "-" + String(random(1000, 9999));
                doc["event_id"]       = eventId;
                doc["id_box"]         = getDeviceId(); doc["event"] = String(job.event);
                doc["last_uid"]       = String(job.uid); doc["uid"] = String(job.uid);
                doc["is_tap"]         = isTapEventName(String(job.event));
                doc["is_register_scan"] = String(job.event).indexOf("REGISTER_NEW_CARD") != -1;
                doc["ip"]             = WiFi.localIP().toString(); doc["ssid"] = WiFi.SSID();
                
                double snapLat = 0; double snapLon = 0; bool snapFix = false;
                if (xSemaphoreTake(gpsMutex, pdMS_TO_TICKS(20)) == pdTRUE) {
                    snapLat = currentLatitude;
                    snapLon = currentLongitude;
                    snapFix = hasValidGpsFix();
                    xSemaphoreGive(gpsMutex);
                }
                if (snapFix) {
                    doc["lat"] = snapLat;
                    doc["lon"] = snapLon;
                    doc["lng"] = snapLon;
                } else {
                    doc["lat"] = nullptr;
                    doc["lon"] = nullptr;
                    doc["lng"] = nullptr;
                }
                doc["gps_fix"]        = snapFix; doc["state"] = stateToString(currentState);
                doc["sd_card_ok"]     = sdCardMounted;
                doc["sd_sync_ok"]     = sdSyncOk;
                doc["sd_user_count"]  = sdUserCount;
                doc["ble_scan_ok"]    = geoHealthy;
                doc["ble_tag_count"]  = geoCount;
                doc["mechanics_tapped"] = countQueueMechanics();
                doc["session_active"] = isSessionActive;
                doc["session_elapsed_ms"] = isSessionActive ? uint32_t(millis() - sessionStartTime) : 0;
                String lcd0; String lcd1;
                getLcdText(lcd0, lcd1);
                doc["lcd0"] = lcd0; doc["lcd1"] = lcd1;
                doc["relay_open"]     = relayOpen; doc["supervisor_uid"] = supervisorUID;
                doc["active_fuelman"] = activeFuelmanUID; doc["uptime_ms"] = millis(); doc["is_online"] = 1;

                JsonArray q = doc.createNestedArray("queue");
                for (int i = 0; i <= safetyQueue.topIndex; i++) {
                    JsonObject o = q.createNestedObject();
                    o["uid"]  = safetyQueue.workers[i].uid; o["name"] = safetyQueue.workers[i].name; o["role"] = safetyQueue.workers[i].role;
                    o["team"] = safetyQueue.workers[i].team + 1;
                }
                doc["teams"] = activeTeamCount();
                if (doc.overflowed()) Serial.println("[TELEMETRY] JSON penuh; sebagian data antrean terpotong");
                String jsonPayload; serializeJson(doc, jsonPayload);
                int httpCode = http.POST(jsonPayload);
                Serial.printf("[TELEMETRY] POST %s event=%s uid=%s => HTTP %d\n", url.c_str(), job.event, job.uid, httpCode);
                if (httpCode < 0) {
                    char secureError[160] = {};
                    int secureErrorCode = http.lastSecureError(secureError, sizeof(secureError));
                    unsigned int stackFreeBytes = uxTaskGetStackHighWaterMark(NULL) * sizeof(StackType_t);
                    Serial.printf("[TELEMETRY] TLS error=%d detail=%s epoch=%ld rssi=%d heap=%u largest=%u stackfree=%u\n",
                        secureErrorCode, secureError, (long)time(nullptr), WiFi.RSSI(),
                        (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap(), stackFreeBytes);
                }
                http.end();

                if (httpCode >= 200 && httpCode < 300) {
                    heartbeatFailCount = 0;
                } else {
                    heartbeatFailCount++;
                    saveOfflineLogToSDCard(String(job.event), String(job.uid), eventId,
                        job.epoch, job.eventMs, OFFLINE_LOG_SAVE_WAIT_MS);
                    if (heartbeatFailCount >= 3 && String(job.event) == "HEARTBEAT_SYNC") {
                        heartbeatFailCount = 0;
                        server_host = "";
                        discoverServer();
                    }
                }
            } else if (WiFi.status() != WL_CONNECTED) {
                saveOfflineLogToSDCard(String(job.event), String(job.uid), String(),
                    job.epoch, job.eventMs, OFFLINE_LOG_SAVE_WAIT_MS);
                heartbeatFailCount++;
            } else {
                if (WiFi.status() == WL_CONNECTED) {
                    Serial.printf("[TELEMETRY] Deferred event=%s wifi=%d backend=%d free_heap=%u required=%u\n",
                        job.event, WiFi.status(), server_host.length() > 0,
                        (unsigned int)ESP.getFreeHeap(), (unsigned int)MIN_HEAP_TO_POST_TELEMETRY);
                }
                saveOfflineLogToSDCard(String(job.event), String(job.uid), String(),
                    job.epoch, job.eventMs, OFFLINE_LOG_SAVE_WAIT_MS);
            }
        }

        if (WiFi.status() == WL_CONNECTED && server_host.length() == 0 &&
            millis() - lastBackendDiscoveryTask >= 15000 && ESP.getFreeHeap() > 25000) {
            lastBackendDiscoveryTask = millis();
            Serial.println("[NET] Mengulang pencarian backend");
            discoverServer();
        }

        if (WiFi.status() == WL_CONNECTED && server_host.length() > 0 && sdCardMounted &&
            millis() - lastOfflineUploadTask >= 5000 && ESP.getFreeHeap() > 30000) {
            lastOfflineUploadTask = millis();
            uploadOfflineLogsSDCard();
        }
        if (WiFi.status() == WL_CONNECTED && server_host.length() > 0 &&
            millis() - lastCommandPollTask >= (isSessionActive ? COMMAND_POLL_SESSION_INTERVAL_MS : COMMAND_POLL_INTERVAL_MS) &&
            ESP.getFreeHeap() > 30000) {
            lastCommandPollTask = millis();
            if (pollSyncUsersCommand()) lastDbSyncTask = millis();
        }
        servicePhotoBackfill();

        static unsigned long lastRegisteredSyncAttempt = 0;
        if (registeredUserSyncPending && WiFi.status() == WL_CONNECTED &&
            server_host.length() > 0 && sdCardMounted && ESP.getFreeHeap() > 30000 &&
            millis() - lastRegisteredSyncAttempt >= 3000) {
            lastRegisteredSyncAttempt = millis();
            if (syncDatabaseToSDCard(false)) {
                registeredUserSyncPending = false;
                lastDbSyncTask = millis();
                Serial.println("[SD_SYNC] Backend-verified user cache updated");
            }
        }

        if (millis() - lastBlePresenceTask >= 1000) {
            lastBlePresenceTask = millis();
            reportBlePresence();
        }

        if (millis() - lastWifiCheckTask >= 1000) {
            lastWifiCheckTask = millis();
            const bool wifiHasIp = WiFi.status() == WL_CONNECTED &&
                WiFi.localIP().toString() != "0.0.0.0";
            if (!wifiHasIp) {
                wasWifiConnected = false;
                if (millis() - lastReconnectAttempt >= WIFI_PROFILE_TIMEOUT_MS &&
                    millis() - wifiAttemptStartedAt >= WIFI_PROFILE_TIMEOUT_MS) {
                    lastReconnectAttempt = millis();
                    tryConnectBestWifi();
                }
            } else if (!wasWifiConnected) {
                wasWifiConnected = true;
                lastOfflineUploadTask = millis();
                discoverServer();
                logAuditAsync("HEARTBEAT_SYNC", lastScannedUID);
                initialHeartbeatSent = true;
                lastHeartbeatTask = millis();
            } else if ((startupSyncPending ||
                        millis() - lastDbSyncTask >= PERSONNEL_SYNC_INTERVAL_MS) &&
                        ESP.getFreeHeap() > 30000 && uxQueueMessagesWaiting(networkQueue) == 0) {
                static unsigned long lastPhotoPrefetch = 0;
                bool prefetchPhotos = startupSyncPending || lastPhotoPrefetch == 0 ||
                    millis() - lastPhotoPrefetch >= PHOTO_PREFETCH_INTERVAL_MS;
                lastDbSyncTask = millis();
                if (syncDatabaseToSDCard(prefetchPhotos) && prefetchPhotos) lastPhotoPrefetch = millis();
                startupSyncPending = false;
            }
        }

        if (!initialHeartbeatSent) {
            if (millis() > 10000) {
                initialHeartbeatSent = true;
                lastHeartbeatTask = millis();
                if (WiFi.status() == WL_CONNECTED) {
                    logAuditAsync("HEARTBEAT_SYNC", lastScannedUID);
                }
            }
        } else if (millis() - lastHeartbeatTask > 30000) {
            lastHeartbeatTask = millis();
            if (WiFi.status() == WL_CONNECTED) {
                logAuditAsync("HEARTBEAT_SYNC", lastScannedUID);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }
}

// Antrekan event agar pengiriman jaringan tidak menahan tap.
void logAuditAsync(String event, String uid) {
    NetworkJob job; memset(&job, 0, sizeof(NetworkJob));
    event.toCharArray(job.event, sizeof(job.event));
    uid.toCharArray(job.uid, sizeof(job.uid));
    job.eventMs = millis();
    job.epoch = systemClockReady() ? (uint32_t)time(nullptr) : 0;
    if (networkQueue == NULL || xQueueSend(networkQueue, &job, 0) != pdTRUE) {
        if (isTapEventName(event)) {
            Serial.printf("[TELEMETRY] Queue failed event=%s uid=%s queue_ready=%d\n",
                event.c_str(), uid.c_str(), networkQueue != NULL);
        }
        saveOfflineLogToSDCard(event, uid, String(), job.epoch, job.eventMs);
    } else if (isTapEventName(event)) {
        Serial.printf("[TELEMETRY] Queued tap event=%s uid=%s\n", event.c_str(), uid.c_str());
    }
    
    AuditEntry &slot = auditRing[auditHead];
    slot.event = event; slot.uid = uid; slot.ok = true; slot.ts = millis();
    bool auditGpsFix = hasValidGpsFix();
    slot.lat = auditGpsFix ? currentLatitude : 0; slot.lon = auditGpsFix ? currentLongitude : 0;
    auditHead = (auditHead + 1) % AUDIT_RING_SIZE; auditCount++;
}

// Akhiri pekerjaan activeTeam setelah mekaniknya habis. Pengawas pekerjaan terakhir di unit
// masuk ke otorisasi akhir (relay dibuka setelah LANJUT); selain itu pekerjaan ditutup tanpa relay.
void completeTeamSupervisorExit(int lead, const String &uid, const WorkerInfo &card, const char *statusOverride) {
    if (safetyQueue.topIndex == 0) {
        // Pengawas pekerjaan terakhir di unit: otorisasi akhir sebelum relay dibuka.
        buzzSuccess();
        logAuditAsync("SUPERVISOR_LOG_OUT", uid);
        displayCardNotification(card.uid, card.name, "PENGAWAS",
            statusOverride ? String(statusOverride) : String("PENGAWAS KELUAR"), true);
        supervisorUID = card.uid;
        supervisorName = card.name;
        supervisorRole = card.role;
        lastScannedSID = card.sid;
        selectedFooterAction = 1;
        currentState = STATE_SPV_OUT_CONFIRM;
        return;
    }
    // Pekerjaan lain masih di dalam: tutup pekerjaan ini tanpa membuka relay. SUPERVISOR_LOG_OUT
    // menutup sesi backend, jadi pengawas ini dicatat sebagai pengawas tambahan.
    WorkerInfo leavingUser = safetyQueue.workers[lead];
    removeQueueAt(lead);
    syncMainSupervisor();
    buzzSuccess();
    logAuditAsync("SUPERVISOR_EXTRA_LOG_OUT", uid);
    logAuditAsync("TEAM_CLOSED", uid);
    displayCardNotification(uid, leavingUser.name, "PENGAWAS",
        statusOverride ? String(statusOverride) : String("PEKERJAAN SELESAI"), true);
    // Masih >1 pekerjaan: DAFTAR PEKERJAAN; tinggal satu: langsung daftar personelnya.
    openSessionHome();
}

// Reset paksa disetujui: keluarkan semua personel pekerjaan activeTeam selain pengawasnya.
// Bila takeover, pengawas pekerjaan itu (kartunya tidak ada) diganti pengawas lain yang menyetujui.
// Relay tidak dibuka di sini; tetap lewat konfirmasi akhir pengawas (LANJUT).
void approveForcedExit(const String &uid, const WorkerInfo &card, bool takeover) {
    forceExitArmed = false;
    ensureActiveTeam();
    uint8_t team = activeTeam;
    if (teamLeadIndex(team) < 0) {
        buzzFailed();
        return;
    }
    logAuditAsync("FORCE_EXIT_APPROVED", uid);
    // Keluarkan semua sekaligus lalu simpan sekali di bawah; simpan per orang membuat 50 personel
    // menahan layar beberapa detik. Bila daya putus di tengah, sesi lama tetap utuh (sisi aman).
    int forcedCount = 0;
    for (int i = safetyQueue.topIndex; i >= 0; i--) {
        if (safetyQueue.workers[i].team != team || i == teamLeadIndex(team)) continue;
        logAuditAsync(isQueueSupervisor(i) ? "SUPERVISOR_FORCED_OUT" : "MECHANIC_FORCED_OUT",
            safetyQueue.workers[i].uid);
        dropQueueEntryAt(i);
        forcedCount++;
    }
    if (forcedCount > 0) {
        rebuildCachedQueueString();
        forceFullRedraw = true;
        needsRedraw = true;
    }
    int lead = teamLeadIndex(team);
    WorkerInfo approver = card;
    if (takeover) {
        logAuditAsync("SUPERVISOR_FORCED_OUT", safetyQueue.workers[lead].uid);
        logAuditAsync("SUPERVISOR_TAKEOVER", uid);
        WorkerInfo &leadEntry = safetyQueue.workers[lead];
        leadEntry = WorkerInfo();
        leadEntry.uid = uid;
        leadEntry.sid = card.sid;
        leadEntry.name = card.name;
        leadEntry.role = "PENGAWAS";
        leadEntry.isSpv = true;
        leadEntry.isRegistered = true;
        leadEntry.team = team;
        approver.role = "PENGAWAS";
        rebuildCachedQueueString();
    }
    syncMainSupervisor();
    saveSessionToSD();
    Serial.printf("[LOTO] Reset paksa disetujui uid=%s pekerjaan=%u ambil_alih=%d personel_dikeluarkan=%d\n",
        uid.c_str(), (unsigned int)team + 1, takeover ? 1 : 0, forcedCount);
    String status = forcedCount > 0 ? String(forcedCount) + " PERSONEL DIRESET" : String("PENGAWAS DIAMBIL ALIH");
    completeTeamSupervisorExit(lead, uid, approver, status.c_str());
}

// Masuk kunci pemulihan: NVS mencatat personel di unit tetapi SD tidak memulihkan semuanya.
// Tombol dinonaktifkan dan relay tidak bisa dibuka; hanya kartu pengawas yang dapat membuka.
void enterSessionRecoveryLock(const char *reason, uint8_t expected, uint8_t found) {
    sessionRecoveryLock = true;
    recoveryReason = reason;
    recoveryExpectedCount = expected;
    recoveryFoundCount = found;
    forceExitArmed = false;
    currentState = STATE_SESSION_LOCKED;
    forceFullRedraw = true;
    needsRedraw = true;
    Serial.printf("[SESSION] KUNCI PEMULIHAN: %s tercatat=%u terbaca=%u\n",
        reason, (unsigned int)expected, (unsigned int)found);
    logAuditAsync("SESSION_RECOVERY_LOCKED", "SYSTEM");
}

// SD terbaca lagi saat terkunci: muat ulang sesi; kunci dibuka hanya bila datanya lengkap.
void retryLockedSessionLoad() {
    if (!sessionRecoveryLock || !sdCardMounted) return;
    bool loaded = loadSessionFromSD();
    uint8_t found = (uint8_t)max(0, (int)safetyQueue.topIndex + 1);
    if (loaded && found >= recoveryExpectedCount) {
        sessionRecoveryLock = false;
        ensureActiveTeam();
        Serial.printf("[SESSION] Sesi pulih setelah SD terbaca lagi personel=%u\n", (unsigned int)found);
        logAuditAsync("SESSION_RECOVERED", "SYSTEM");
        forceFullRedraw = true;
        needsRedraw = true;
        return;
    }
    // loadSessionFromSD() mungkin sudah mengganti state; kembalikan ke layar terkunci.
    const char *reason = loaded ? "DATA SESI TIDAK LENGKAP" : "DATA SESI RUSAK / HILANG";
    bool changed = currentState != STATE_SESSION_LOCKED || found != recoveryFoundCount ||
        strcmp(reason, recoveryReason) != 0;
    recoveryFoundCount = found;
    recoveryReason = reason;
    currentState = STATE_SESSION_LOCKED;
    if (changed) {
        forceFullRedraw = true;
        needsRedraw = true;
    }
}

// Simpan session.json lama sebagai bukti sebelum sesi berikutnya menimpanya.
void preserveLostSessionFile() {
    if (!sdCardMounted || sdMutex == NULL) return;
    if (takeSd(pdMS_TO_TICKS(300)) != pdTRUE) return;
    if (SD.exists("/session.json")) {
        if (SD.exists("/session.lost")) SD.remove("/session.lost");
        bool renamed = SD.rename("/session.json", "/session.lost");
        Serial.printf("[SESSION] Salinan sesi lama ke /session.lost: %s\n", renamed ? "OK" : "GAGAL");
    }
    digitalWrite(SD_CS_PIN, HIGH);
    giveSd();
}

// Pengawas membuka kunci pemulihan setelah memeriksa fisik unit.
void overrideSessionRecovery(const String &uid, const WorkerInfo &card) {
    Serial.printf("[SESSION] Kunci pemulihan dibuka pengawas uid=%s alasan=%s tercatat=%u terbaca=%u\n",
        uid.c_str(), recoveryReason, (unsigned int)recoveryExpectedCount, (unsigned int)recoveryFoundCount);
    preserveLostSessionFile();
    sessionRecoveryLock = false;
    logAuditAsync("SESSION_RECOVERY_OVERRIDE", uid);
    if (safetyQueue.topIndex >= 0) {
        // Sebagian personel terbaca: sesi dilanjutkan dan mereka tetap wajib tapping keluar.
        isSessionActive = true;
        if (sessionStartTime == 0) sessionStartTime = millis();
        ensureActiveTeam();
        syncMainSupervisor();
        rebuildCachedQueueString();
        selectedMenuIndex = 0;
        currentState = STATE_MENU;
    } else {
        supervisorUID = ""; supervisorName = ""; supervisorRole = "";
        isSessionActive = false;
        sessionStartTime = 0;
        targetMekanikCount = 0;
        resetTeams();
        selectedFooterAction = 1;
        currentState = STATE_WELCOME;
    }
    saveSessionToSD();
    buzzSuccess();
    displayCardNotification(card.uid, card.name, "PENGAWAS", "KUNCI SESI DIBUKA", true);
    forceFullRedraw = true;
    needsRedraw = true;
}

// Proses hasil tap sesuai state dan hak personel.
void processRfidLogic(String uid) {
    uid = normalizeRfidUid(uid);
    String previousScannedUID = lastScannedUID;
    String previousScannedSID = lastScannedSID;
    lastScannedUID = uid;
    SystemState operationalState = currentState;
    // Pengawas & mekanik hanya bisa tap di layar tapping masuk/keluar. Refueling bisa di semua layar.
    bool lotoTapScreen = operationalState == STATE_WAIT_SPV_IN || operationalState == STATE_MEKANIK_IN ||
        operationalState == STATE_MEKANIK_OUT || operationalState == STATE_WAIT_SPV_OUT ||
        operationalState == STATE_SESSION_LOCKED;
    stateBeforeNotification = operationalState;
    
    // Verifikasi kartu existing ke backend online atau ke SD saat offline.
    if (operationalState == STATE_REGISTER_RFID) {
        WorkerInfo existingCard = fetchCardDataAPI(uid);
        if (existingCard.isRegistered && isFuelmanRole(existingCard.role)) {
            if (handleFuelmanTap(uid, existingCard)) return;
        }
        if (existingCard.isRegistered) {
            buzzFailed();
            logAuditAsync("REGISTER_CARD_ALREADY_EXISTS", uid);
            regHasCard = true;
            regLastUID = uid;
            regLastStatus = "STATUS: SUDAH TERDAFTAR!";
            regLastSuccess = false;
        } else if (existingCard.lookupUnavailable) {
            buzzFailed();
            displayErrorCardPopup(uid, "SERVER TIDAK SIAP", "", "", "", "KARTU BELUM DAPAT DIVERIFIKASI");
            return;
        } else {
            buzzSuccess();
            logAuditAsync("REGISTER_NEW_CARD", uid);
            regHasCard = true;
            regLastUID = uid;
            regLastStatus = "STATUS: REGISTRASI OK";
            regLastSuccess = true;
        }
        forceFullRedraw = true;
        needsRedraw = true;
        return;
    }
    
    int workerIdx = findWorkerIndex(uid);
    WorkerInfo card = lookupCardForTap(uid);

    if (!card.isRegistered && card.offlineFallbackAllowed) {
        if (workerIdx != -1) {
            card = safetyQueue.workers[workerIdx];
            card.isRegistered = true;
            card.offlineFallbackAllowed = true;
        } else if (supervisorUID != "" &&
                   (supervisorUID.equalsIgnoreCase(uid) ||
                    supervisorUID.equalsIgnoreCase(hexToDecStringPadded(uid)) ||
                    supervisorUID.equalsIgnoreCase(hexToDecStringUnpadded(uid)))) {
            card.uid = uid;
            card.name = supervisorName;
            card.role = supervisorRole;
            card.sid = lastScannedSID;
            card.isSpv = true;
            card.isRegistered = true;
            card.offlineFallbackAllowed = true;
        }
    }

    // Kunci pemulihan: kartu pengawas utama dikenali dari UID di NVS walau SD dan server tidak ada.
    if (operationalState == STATE_SESSION_LOCKED && !card.isRegistered &&
            nvsLeadUid.length() > 0 && uidMatches(nvsLeadUid, uid)) {
        card.uid = uid;
        if (card.name.length() == 0 || card.name.equalsIgnoreCase("UNKNOWN")) card.name = "PENGAWAS SESI";
        card.role = "PENGAWAS";
        card.isSpv = true;
        card.isRegistered = true;
        card.lookupUnavailable = false;
    }

    if (!card.isRegistered && card.lookupUnavailable) {
        if (!lotoTapScreen) {
            lastScannedUID = previousScannedUID;
            return;
        }
        buzzFailed();
        displayErrorCardPopup(uid, "SERVER TIDAK SIAP", "", "", "", "KARTU BELUM DAPAT DIVERIFIKASI");
        return;
    }
    
    lastScannedSID = card.sid;
    Serial.printf("[RFID] Verified tap candidate uid=%s sid=%s role=%s state=%s queue_index=%d\n",
        card.uid.c_str(), card.sid.c_str(), card.role.c_str(),
        stateToString(operationalState).c_str(), workerIdx);
    
    if (handleFuelmanTap(uid, card)) return;

    if (!lotoTapScreen) {
        Serial.printf("[RFID] Ignored tap outside LOTO tap screens state=%s uid=%s role=%s\n",
            stateToString(operationalState).c_str(), uid.c_str(), card.role.c_str());
        lastScannedUID = previousScannedUID;
        lastScannedSID = previousScannedSID;
        return;
    }

    if (!card.isRegistered || card.name == "UNKNOWN" || card.name == "Tidak Terdaftar") {
        buzzFailed();
        logAuditAsync("SCAN_REJECTED_UNREGISTERED", uid);
        displayErrorCardPopup(uid, "AKSES DITOLAK", "", "", "", "KARTU TIDAK TERDAFTAR");
        return;
    }

    if (operationalState == STATE_WAIT_SPV_IN || operationalState == STATE_MEKANIK_IN) {
        if (workerIdx != -1) {
            buzzFailed();
            logAuditAsync("SCAN_REJECTED_DUPLICATE", uid);
            displayErrorCardPopup(uid, "DUPLIKASI AKSES", card.name, card.role, card.sid, "KARTU SUDAH TERDAFTAR MASUK");
            return;
        }
    }
    
    // Pengawas pekerjaan terpilih yang mekaniknya sudah habis: tap di layar keluar
    // diproses sebagai pengawas keluar.
    ensureActiveTeam();
    if (operationalState == STATE_MEKANIK_OUT && workerIdx >= 0 &&
            workerIdx == teamLeadIndex(activeTeam) && countTeamMembers(activeTeam) == 1) {
        operationalState = STATE_WAIT_SPV_OUT;
    }

    // Kartu pengawas terdaftar (PENGAWAS/SUPERVISOR/SPV/K3) untuk override yang butuh otorisasi.
    bool supervisorCard = card.isRegistered && (card.isSpv || checkIsSupervisorRole(card.role));

    switch (operationalState) {
        case STATE_SESSION_LOCKED:
            if (supervisorCard) {
                overrideSessionRecovery(uid, card);
            } else {
                buzzFailed();
                displayErrorCardPopup(uid, "BUKAN PENGAWAS", card.name, card.role, card.sid, "TAP KARTU PENGAWAS");
            }
            break;

        case STATE_WAIT_SPV_IN:
            if (card.isSpv || checkIsSupervisorRole(card.role)) {
                // Setiap pengawas yang tap masuk membuka tim baru. Hanya pengawas pertama di
                // unit yang membuka sesi backend; berikutnya dicatat sebagai pengawas tambahan.
                bool firstSupervisor = safetyQueue.topIndex < 0;
                int team = findFreeTeam();
                if (team < 0 || !pushQueue(uid, card.sid, card.name, "PENGAWAS", (uint8_t)team)) {
                    buzzFailed();
                    displayErrorCardPopup(uid, "ANTREAN PENUH", card.name, card.role, card.sid, "BATAS PERSONEL SUDAH TERCAPAI");
                    break;
                }
                activeTeam = (uint8_t)team;
                syncMainSupervisor();
                buzzSuccess();
                if (firstSupervisor) {
                    // Kawat sling sudah dipasang saat hitung mundur sebelum layar tap ini.
                    logAuditAsync("SUPERVISOR_LOCK_IN", uid);
                } else {
                    logAuditAsync("SUPERVISOR_EXTRA_LOCK_IN", uid);
                }
                selectedFooterAction = 1;
                currentState = STATE_SUPERVISOR_VALID;
                forceFullRedraw = true;
                needsRedraw = true;
            } else {
                buzzFailed();
                displayErrorCardPopup(uid, "BUKAN PENGAWAS", card.name, card.role, card.sid, "TEMPELKAN KARTU PENGAWAS");
            }
            break;

        case STATE_MEKANIK_IN:
            if (card.isSpv || checkIsSupervisorRole(card.role)) {
                buzzFailed();
                displayErrorCardPopup(uid, "BUKAN MEKANIK", card.name, card.role, card.sid, "TEMPELKAN KARTU MEKANIK");
            } else {
                if (!pushQueue(uid, card.sid, card.name, "MEKANIK", activeTeam)) {
                    buzzFailed();
                    displayErrorCardPopup(uid, "ANTREAN PENUH", card.name, card.role, card.sid, "BATAS PERSONEL SUDAH TERCAPAI");
                    break;
                }
                buzzSuccess();
                logAuditAsync("MECHANIC_LOG_IN", uid);

                if (countTeamMechanics(activeTeam) >= targetMekanikCount) {
                    displayCardNotification(uid, card.name, "MEKANIK", "SEMUA MEKANIK VERIFIED", true);
                    selectedFooterAction = 1;
                    currentState = STATE_ALL_WORKERS_REGISTERED;
                } else {
                    displayCardNotification(uid, card.name, "MEKANIK", "MEKANIK MASUK", true);
                    currentState = STATE_MEKANIK_IN;
                }
            }
            break;

        case STATE_MEKANIK_OUT: {
            if (forceExitArmed && workerIdx == -1 && supervisorCard) {
                // Kartu pengawas pekerjaan ini tidak ada: pengawas lain menyetujui dan mengambil alih.
                approveForcedExit(uid, card, true);
                break;
            }
            if (workerIdx == -1) {
                buzzFailed();
                displayErrorCardPopup(uid, "TIDAK DITEMUKAN", card.name, card.role, card.sid, "PERSONEL BELUM MASUK UNIT");
                break;
            }
            ensureActiveTeam();
            // Hanya personel pekerjaan yang dipilih di DAFTAR PEKERJAAN yang dapat keluar di sini.
            uint8_t team = safetyQueue.workers[workerIdx].team;
            if (team != activeTeam) {
                buzzFailed();
                displayErrorCardPopup(uid, "BEDA PEKERJAAN", card.name, card.role, card.sid,
                    "PILIH PEKERJAANNYA DI DAFTAR PEKERJAAN");
                break;
            }
            int othersInTeam = countTeamMembers(team) - 1;
            if (forceExitArmed && workerIdx == teamLeadIndex(team)) {
                approveForcedExit(uid, card, false);
                break;
            }
            if (workerIdx == teamLeadIndex(team)) {
                // Pengawas yang sendirian sudah dialihkan ke WAIT_SPV_OUT sebelum switch.
                buzzFailed();
                displayErrorCardPopup(uid, "MEKANIK BELUM KELUAR", card.name, card.role, card.sid,
                    "MASIH " + String(othersInTeam) + " MEKANIK DI DALAM");
                break;
            }
            // Mekanik keluar dengan urutan bebas di dalam pekerjaannya.
            WorkerInfo leavingUser = safetyQueue.workers[workerIdx];
            bool leavingSupervisor = isQueueSupervisor(workerIdx);
            removeQueueAt(workerIdx);
            syncMainSupervisor();
            buzzSuccess();
            logAuditAsync(leavingSupervisor ? "SUPERVISOR_EXTRA_LOG_OUT" : "MECHANIC_LOG_OUT", uid);
            String status = "KELUAR BERHASIL";
            if (countTeamMembers(team) <= 1) {
                currentState = STATE_WAIT_SPV_OUT;
                status = "TAP KARTU PENGAWAS";
            } else {
                currentState = STATE_MEKANIK_OUT;
            }
            displayCardNotification(uid, leavingUser.name, leavingSupervisor ? "PENGAWAS" : "MEKANIK", status, true);
            break;
        }

        case STATE_WAIT_SPV_OUT: {
            ensureActiveTeam();
            int lead = teamLeadIndex(activeTeam);
            if (forceExitArmed && lead >= 0 && workerIdx == -1 && supervisorCard) {
                // Kartu pengawas pekerjaan ini hilang/terbawa: pengawas lain mengambil alih otorisasi akhir.
                approveForcedExit(uid, card, true);
                break;
            }
            if (lead < 0 || !uidMatches(safetyQueue.workers[lead].uid, uid)) {
                buzzFailed();
                displayErrorCardPopup(uid, "BUKAN PENGAWAS", card.name, card.role, card.sid,
                    lead >= 0 ? "TAP KARTU " + safetyQueue.workers[lead].name : String("TEMPELKAN KARTU PENGAWAS"));
                break;
            }
            if (countTeamMembers(activeTeam) > 1) {
                buzzFailed();
                displayErrorCardPopup(uid, "MEKANIK BELUM KELUAR", card.name, card.role, card.sid,
                    "MASIH " + String(countTeamMembers(activeTeam) - 1) + " MEKANIK DI DALAM");
                break;
            }
            completeTeamSupervisorExit(lead, uid, card, nullptr);
            break;
        }

        default: 
            buzzFailed(); 
            break;
    }
    digitalWrite(PIN_BUZZER, LOW);
    saveSessionToSD();
    needsRedraw = true;
}

// Mulai koneksi ke profil Wi-Fi berikutnya.
bool tryConnectBestWifi() {
    if (WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0") return true;
    if (wifiProfileCount == 0) {
        Serial.println("[WIFI] No valid profile. Configure WIFI_1_SSID/WIFI_1_PASS on SD or valid compiled credentials.");
        return false;
    }

    const uint8_t profileIndex = nextWifiProfile;
    nextWifiProfile = (nextWifiProfile + 1) % wifiProfileCount;
    wifi_ssid = wifiProfiles[profileIndex].ssid;
    wifi_password = wifiProfiles[profileIndex].password;
    wifiAttemptProfile = profileIndex;
    wifiAttemptStartedAt = millis();

    WiFi.disconnect(false, false);
    delay(100);
    Serial.printf("[WIFI] Connecting profile %u/%u SSID=%s (2.4 GHz only)\n",
        profileIndex + 1, wifiProfileCount, wifi_ssid.c_str());
    WiFi.begin(wifi_ssid.c_str(), wifi_password.c_str());
    return true;
}

// Pastikan host merespons sebagai backend box ini.
bool verifyServerEndpoint() {
    if (WiFi.status() != WL_CONNECTED || server_host.length() == 0) return false;
    ServerHttpClient http;
    String url = getApiUrl("boxes/") + getDeviceIdPath() + "/device-handshake";
    http.begin(url);
    http.addHeader("X-Device-Id", getDeviceId());
    http.setTimeout(2500);
    int code = http.GET();
    bool verified = false;
    if (code == HTTP_CODE_OK) {
        DynamicJsonDocument response(768);
        DeserializationError error = deserializeJson(response, http.getStream());
        verified = !error && String(response["data"]["contract"] | "") == "eloto-device-v1" &&
            String(response["data"]["id_box"] | "") == getDeviceId();
    }
    Serial.printf("[SERVER] Handshake %s => HTTP %d verified=%s\n",
        url.c_str(), code, verified ? "yes" : "no");
    if (code < 0) {
        char secureError[160] = {};
        int secureErrorCode = http.lastSecureError(secureError, sizeof(secureError));
        Serial.printf("[SERVER] TLS error=%d detail=%s epoch=%ld rssi=%d heap=%u largest=%u\n",
            secureErrorCode, secureError, (long)time(nullptr), WiFi.RSSI(),
            (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap());
    }
    http.end();
    return verified;
}

// Temukan alamat backend dan verifikasi handshake perangkat.
bool discoverServer() {
    static unsigned long lastDiscoveryAttempt = 0;
    if (WiFi.status() != WL_CONNECTED) return false;
    if (server_host.length() == 0 && lastDiscoveryAttempt != 0 &&
        millis() - lastDiscoveryAttempt < 15000) return false;
    lastDiscoveryAttempt = millis();
    if (server_host.length() == 0) server_host = eloto::DEFAULT_SERVER_BASE;
    if (server_host.length() > 0 && verifyServerEndpoint()) return true;
    Serial.println("[SERVER] VPS handshake failed; local discovery is disabled");
    return false;
}

// Hubungkan Wi-Fi dan tampilkan hasil koneksi.
void connectWiFiRoutine() {
    currentState = STATE_CONNECTING;
    forceFullRedraw = true;
    drawScreen();

    // Jika belum memanggil koneksi atau sedang tidak tersambung, inisiasi koneksi
    if (WiFi.status() != WL_CONNECTED) {
        if (!tryConnectBestWifi()) {
            buzzFailed();
            selectedFooterAction = 1;
            currentState = STATE_SERVER_OFFLINE;
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }

    unsigned long startConn = millis();
    unsigned long lastScreenUpdate = 0;
    bool ipAssigned = false;

    // Batas waktu tunggu maksimal dipercepat menjadi 6 detik agar tidak membuat pengguna menunggu lama
    while (millis() - startConn < 12000) { // Beri waktu 12 detik agar negosiasi IP DHCP berhasil online
        server.handleClient();
        feedGPS();

        if (WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0") {
            ipAssigned = true;
            break;
        }

        if (millis() - lastScreenUpdate > 300) {
            lastScreenUpdate = millis();
            needsRedraw = true;
            drawScreen();
        }
        delay(10);
    }

    if (ipAssigned) {
        buzzSuccess();
        Serial.printf("[WIFI] Terhubung SSID=%s IP=%s gateway=%s\n",
            WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str());
        selectedFooterAction = 1;
        currentState = STATE_SHOW_IP;
        logAuditAsync("WIFI_CONNECTED", WiFi.localIP().toString());
        startupSyncPending = true;
    } else {
        Serial.printf("[WIFI] No IP after 12s: status=%d profile=%u/%u target=%s RSSI=%d\n",
            WiFi.status(), wifiAttemptProfile + 1, wifiProfileCount,
            wifi_ssid.c_str(), WiFi.RSSI());
        Serial.println("[WIFI] Check exact SSID/password, WPA2, hotspot 2.4 GHz compatibility mode, and that SSID broadcast is enabled.");
        buzzFailed();
        selectedFooterAction = 1;
        currentState = STATE_SERVER_OFFLINE;
    }
    forceFullRedraw = true;
    needsRedraw = true;
}

// Jalankan pilihan tombol footer sesuai layar aktif.
// Hitung mundur 10 detik saat relay terbuka; server & GPS tetap dilayani.
void runRelayCountdown(bool exitMode) {
    exitCountdownActive = exitMode;
    for (int detik = 10; detik >= 1; detik--) {
        currentState = STATE_COUNTDOWN;
        notificationMessage = String(detik);
        needsRedraw = true;
        drawScreen();
        countdownBeep(detik);
        unsigned long startTick = millis();
        unsigned long waitDuration = (detik <= 3) ? 700 : 940;
        while (millis() - startTick < waitDuration) {
            server.handleClient();
            feedGPS();
            serviceHeaderTick();  // jam header tetap berjalan selama hitung mundur
            vTaskDelay(pdMS_TO_TICKS(15));
        }
    }
    exitCountdownActive = false;
}

void resetTeams() {
    activeTeam = 0;
    isAddingTeam = false;
}

// Buka relay pemasangan (hitung mundur 10 detik) untuk memasang kawat sling.
// Dipanggil saat LANJUT ditekan pada unit kosong, sebelum pengawas pertama tapping masuk.
void openInstallRelay() {
    relayOpen = true;
    saveSessionToSD();
    delay(50);
    relayPulseActive = true;
    digitalWrite(PIN_RELAY, HIGH);

    runRelayCountdown(false);

    digitalWrite(PIN_RELAY, LOW);
    relayOpen = false;
    delay(500);
    relayPulseActive = false;
    clearRfidBuffer();
}

// Relay awal hanya untuk unit kosong. Personel yang masih tercatat (mis. sesi
// dipulihkan dari SD) wajib tapping keluar dulu; layar kembali ke menu sesi.
bool refuseRelayWhilePersonnelInside() {
    if (safetyQueue.topIndex < 0) return false;
    buzzFailed();
    logAuditAsync("RELAY_REFUSED_PERSONNEL_INSIDE", "SYSTEM");
    displayMenuWarning("RELAY TIDAK DIBUKA", "MASIH ADA PERSONEL DI DALAM UNIT");
    isSessionActive = true;
    if (sessionStartTime == 0) sessionStartTime = millis();
    currentState = STATE_MENU;
    forceFullRedraw = true;
    needsRedraw = true;
    return true;
}

// Lanjutkan TAMBAH MEKANIK ke tim activeTeam.
void startAddMechanicsToActiveTeam() {
    isAddingFromMenu = true;
    targetMekanikCount = countTeamMechanics(activeTeam);
    currentState = STATE_SET_MEKANIK_COUNT;
    forceFullRedraw = true;
    needsRedraw = true;
}

void openJobList() {
    selectedJobListIndex = 0;
    currentState = STATE_JOB_LIST;
    forceFullRedraw = true;
    needsRedraw = true;
}

// Tapping keluar untuk pekerjaan activeTeam: mekanik dulu, lalu pengawasnya.
void beginTeamExit() {
    ensureActiveTeam();
    initialMekanikOutCount = max(0, countTeamMembers(activeTeam) - 1);
    currentState = countTeamMembers(activeTeam) > 1 ? STATE_MEKANIK_OUT : STATE_WAIT_SPV_OUT;
    forceFullRedraw = true;
    needsRedraw = true;
}

void openWorkerList() {
    ensureActiveTeam();
    workerListFromMenu = true;
    selectedWorkerIndex = 0;
    currentState = STATE_WORKER_LIST;
    forceFullRedraw = true;
    needsRedraw = true;
}

// Layar sebelum MENU LOTO: daftar personel seperti dulu, atau DAFTAR PEKERJAAN bila
// ada lebih dari satu pekerjaan di unit.
void openSessionHome() {
    homeBackState = STATE_MENU;
    if (activeTeamCount() > 1) openJobList();
    else openWorkerList();
}

// Setelah tapping masuk selesai: satu pekerjaan tetap ke daftar personel seperti dulu,
// lebih dari satu pekerjaan langsung ke DAFTAR PEKERJAAN.
void openHomeAfterTapIn() {
    bool fromMenu = isAddingFromMenu;
    homeBackState = currentState;  // SET_MEKANIK_COUNT atau ALL_WORKERS_REGISTERED
    homeBackFromMenu = fromMenu;
    homeBackTeam = activeTeam;
    isAddingFromMenu = false;
    if (activeTeamCount() > 1) {
        openJobList();
        return;
    }
    workerListFromMenu = fromMenu;
    selectedWorkerIndex = 0;
    currentState = STATE_WORKER_LIST;
}

// KEMBALI dari beranda sesi: mundur ke layar sebelum beranda dibuka.
void goBackFromSessionHome() {
    SystemState target = homeBackState;
    homeBackState = STATE_MENU;
    if (target == STATE_SET_MEKANIK_COUNT || target == STATE_ALL_WORKERS_REGISTERED) {
        if (teamLeadIndex(homeBackTeam) < 0) {
            target = STATE_MENU;  // pekerjaan itu sudah tidak ada
        } else {
            activeTeam = homeBackTeam;
            isAddingFromMenu = homeBackFromMenu;
        }
    }
    currentState = target;
}

// KEMBALI dari DAFTAR PERSONEL: ke DAFTAR PEKERJAAN bila ada beberapa pekerjaan (daftar ini dibuka
// dari sana), selain itu selalu ke SEMUA MEKANIK MASUK pekerjaan tersebut.
void goBackFromWorkerList() {
    if (activeTeamCount() > 1) {
        openJobList();
        return;
    }
    bool freshTapIn = homeBackState == STATE_SET_MEKANIK_COUNT || homeBackState == STATE_ALL_WORKERS_REGISTERED;
    uint8_t team = freshTapIn ? homeBackTeam : activeTeam;
    homeBackState = STATE_MENU;
    if (teamLeadIndex(team) < 0) {
        currentState = STATE_MENU;
        return;
    }
    activeTeam = team;
    if (freshTapIn) {
        isAddingFromMenu = homeBackFromMenu;
    } else {
        // Dibuka dari MENU (sesi sudah berjalan): diperlakukan seperti TAMBAH MEKANIK dari menu,
        // sehingga KEMBALI berikutnya berhenti di MENU dan tidak membatalkan pengawas yang sudah masuk.
        isAddingFromMenu = true;
        targetMekanikCount = countTeamMechanics(activeTeam);
    }
    currentState = STATE_ALL_WORKERS_REGISTERED;
}

void executeFooterChoice() {
    if (currentState == STATE_WELCOME) {
        if (selectedFooterAction == 0) {
            // Langsung berpindah ke Mode Registrasi Kartu seketika tanpa delay WiFi
            buzzTick();
            currentState = STATE_REGISTER_RFID;
            regHasCard = false;  
            logAuditAsync("ENTER_REGISTER_MODE", "ADMIN");
        } else {
            // Cek apakah Wi-Fi SUDAH berhasil terhubung di latar belakang
            if (WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0") {
                // Jaringan sudah siap! Langsung lompat seketika ke STATE_SHOW_IP tanpa jeda (0 ms)
                buzzSuccess();
                Serial.printf("[WIFI] Terhubung SSID=%s IP=%s gateway=%s\n",
                    WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str());
                selectedFooterAction = 1;
                currentState = STATE_SHOW_IP;
                logAuditAsync("WIFI_CONNECTED", WiFi.localIP().toString());
                startupSyncPending = true; // Core 0 akan otomatis menangani discoverServer dan sync di latar belakang
                forceFullRedraw = true;
                needsRedraw = true;
                return;
            } else {
                // Jika ditekan sangat cepat sebelum Wi-Fi selesai, tunggu singkat dengan batas timeout
                connectWiFiRoutine();
                return;
            }
        }
    } else if (currentState == STATE_SERVER_OFFLINE) {
        if (selectedFooterAction == 0) {
            connectWiFiRoutine();
            return;
        } else {
            if (refuseRelayWhilePersonnelInside()) return;
            buzzSuccess();
            selectedFooterAction = 1;
            logAuditAsync("OFFLINE_MODE_START", "---");
            sessionStartBackState = STATE_SERVER_OFFLINE;

            isSessionActive = true;
            sessionStartTime = millis();
            // Hitung mundur pemasangan kawat sling dulu, baru pengawas tapping masuk.
            openInstallRelay();

            isAddingFromMenu = false;
            workerListFromMenu = false;
            resetTeams();
            currentState = STATE_WAIT_SPV_IN;
            startupSyncPending = true;
        }
    } else if (currentState == STATE_SHOW_IP) {
        if (selectedFooterAction == 0) {
            buzzTick();
            currentState = STATE_WELCOME; // KEMBALI ke Selamat Datang
        } else {
            currentState = STATE_SYSTEM_READY;
        }
    } else if (currentState == STATE_SYSTEM_READY) {
        if (selectedFooterAction == 0) {
            currentState = (WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0") ? STATE_SHOW_IP : STATE_WELCOME;
        } else {
            if (refuseRelayWhilePersonnelInside()) return;
            buzzSuccess();
            logAuditAsync("LOCK_INITIALIZED", "---");
            sessionStartBackState = STATE_SYSTEM_READY;

            isSessionActive = true;
            sessionStartTime = millis();
            // Hitung mundur pemasangan kawat sling dulu, baru pengawas tapping masuk.
            openInstallRelay();

            isAddingFromMenu = false;
            workerListFromMenu = false;
            resetTeams();
            currentState = STATE_WAIT_SPV_IN;
            startupSyncPending = true;
        }
    } else if (currentState == STATE_START_CONFIRM) {
        if (selectedFooterAction == 0) currentState = STATE_IDLE;
        else currentState = STATE_WAIT_SPV_IN;
    } else if (currentState == STATE_SUPERVISOR_VALID) {
        if (selectedFooterAction == 0) {
            // Batalkan hanya pengawas yang baru tap dan timnya masih kosong. Personel yang
            // sudah masuk wajib tapping keluar dengan kartunya sendiri.
            int top = safetyQueue.topIndex;
            bool cancelled = false;
            if (top >= 0 && isQueueSupervisor(top)) {
                if (countTeamMembers(safetyQueue.workers[top].team) == 1) {
                    logAuditAsync("SUPERVISOR_TAP_CANCELLED", safetyQueue.workers[top].uid);
                    removeQueueAt(top);
                    cancelled = true;
                }
            }
            if (safetyQueue.topIndex < 0) {
                supervisorUID = ""; supervisorName = ""; supervisorRole = "";
                lastScannedSID = "-----";
            } else {
                syncMainSupervisor();
            }
            if (cancelled) {
                // Mundur ke layar tap pengawas; status TAMBAH PEKERJAAN dipertahankan sehingga
                // KEMBALI berikutnya dari sana kembali ke MENU.
                currentState = STATE_WAIT_SPV_IN;
            } else {
                bool returnToMenu = isAddingFromMenu || isAddingTeam || safetyQueue.topIndex >= 0;
                currentState = returnToMenu ? STATE_MENU : STATE_WAIT_SPV_IN;
                isAddingFromMenu = false;
                isAddingTeam = false;
            }
            saveSessionToSD();
        } else {
            isAddingTeam = false;
            targetMekanikCount = 0;
            saveSessionToSD();
            currentState = STATE_SET_MEKANIK_COUNT;
        }
    } else if (currentState == STATE_SET_MEKANIK_COUNT) {
        if (selectedFooterAction == 0) {
            // Tim baru yang belum berisi mekanik kembali ke konfirmasi pengawas; selain itu ke menu.
            if (!isAddingFromMenu && countTeamMembers(activeTeam) == 1 && teamLeadIndex(activeTeam) >= 0) {
                currentState = STATE_SUPERVISOR_VALID;
            } else {
                currentState = STATE_MENU;
            }
            isAddingFromMenu = false;
        } else {
            int mekanikDiDalam = countTeamMechanics(activeTeam);
            if (targetMekanikCount <= mekanikDiDalam) {
                openHomeAfterTapIn();
            } else {
                currentState = STATE_MEKANIK_IN;
                lastMekanikDisplayCount = -99;
            }
            saveSessionToSD();
            logAuditAsync("SET_MEKANIK_TARGET", String(targetMekanikCount));
        }
    } else if (currentState == STATE_ALL_WORKERS_REGISTERED) {
        if (selectedFooterAction == 0) {
            // Tidak menghapus mekanik yang sudah tap masuk; keluar hanya lewat tapping kartu.
            currentState = STATE_SET_MEKANIK_COUNT;
        } else {
            openHomeAfterTapIn();
        }
    } else if (currentState == STATE_WORKER_LIST) {
        if (selectedFooterAction == 0) {
            goBackFromWorkerList();
        } else if (selectedFooterAction == 1) {
            currentState = STATE_WORKER_DETAIL;
        } else if (selectedFooterAction == 2) {
            currentState = STATE_MENU;
        }
    } else if (currentState == STATE_WORKER_DETAIL) {
        if (selectedFooterAction == 0) {
            currentState = STATE_WORKER_LIST;
        } else {
            if (selectedWorkerIndex + 1 < workerListCount()) {
                selectedWorkerIndex++;
            } else {
                currentState = STATE_WORKER_LIST;
            }
        }
    } else if (currentState == STATE_JOB_LIST) {
        int team = activeTeamAt(selectedJobListIndex);
        if (selectedFooterAction == 0) {
            goBackFromSessionHome();
        } else if (team < 0) {
            currentState = STATE_MENU;
        } else {
            activeTeam = (uint8_t)team;
            openWorkerList();
        }
    } else if (currentState == STATE_SPV_OUT_CONFIRM) {
        if (selectedFooterAction == 0) {
            currentState = STATE_WAIT_SPV_OUT;
        } else {
            relayPulseActive = true;
            digitalWrite(PIN_RELAY, HIGH); 
            relayOpen = true;
            delay(500); 

            runRelayCountdown(true);

            digitalWrite(PIN_RELAY, LOW); 
            relayOpen = false; 
            delay(500);
            relayPulseActive = false;

            currentState = STATE_MAINTENANCE_DONE;
            needsRedraw = true;
            drawScreen();
            delay(1000);
            
            supervisorUID = ""; supervisorName = ""; supervisorRole = "";
            lastScannedUID = "---"; lastScannedSID = "-----";
            // Pengisian BBM tidak terikat sesi LOTO: tetap aktif sampai petugas BBM tap keluar.
            safetyQueue.topIndex = -1; targetMekanikCount = 0; isAddingFromMenu = false; workerListFromMenu = false;
            resetTeams();
            clearSessionFromSD();

            isSessionActive = false;
            sessionStartTime = 0;

            logAuditAsync("SESSION_CLOSED_NORMAL", "SYSTEM");
            currentState = STATE_WELCOME;
        }
    }
    
    if (currentState != lastRenderedState) {
        forceFullRedraw = true;
    }
    needsRedraw = true;
}

// Jalankan aksi tombol singkat atau tekan lama.
void executeSystemAction(uint8_t activeKey, bool isHoldAction) {
    if (activeKey == KEY_NONE) return;
    // Kunci pemulihan: semua tombol nonaktif, hanya kartu pengawas yang dapat membuka.
    if (currentState == STATE_SESSION_LOCKED) return;
    if (currentState == STATE_GEOFENCE) {
        if (!isHoldAction && (activeKey == KEY_4 || activeKey == KEY_5)) {
            currentState = STATE_MENU; forceFullRedraw = true; needsRedraw = true;
        }
        return;
    }
    
    if (isHoldAction) {
        if (currentState == STATE_BOOT_IP || currentState == STATE_IDLE) {
            if (activeKey == KEY_5) {
                buzzSuccess(); currentState = STATE_REGISTER_RFID;
                logAuditAsync("ENTER_REGISTER_MODE", "ADMIN");
            } 
            else if (activeKey == KEY_4) {
                // Reset admin hanya untuk unit kosong. Sesi berisi personel ditangani reset paksa
                // dan kunci pemulihan (keduanya butuh kartu pengawas).
                if (safetyQueue.topIndex >= 0 || sessionRecoveryLock) {
                    buzzFailed();
                    logAuditAsync("HARD_RESET_REFUSED_PERSONNEL_INSIDE", "ADMIN");
                } else {
                    buzzSuccess(); clearSessionFromSD();
                    supervisorUID = ""; supervisorName = ""; supervisorRole = "";
                    // Reset admin juga menutup pengisian BBM yang masih aktif di dashboard.
                    if (activeFuelmanUID.length() > 0) logAuditAsync("REFUEL_END", activeFuelmanUID);
                    activeFuelmanUID = ""; activeFuelmanName = ""; activeFuelmanSinceKnown = false;
                    saveRefuelState();
                    safetyQueue.topIndex = -1; targetMekanikCount = 0; workerListFromMenu = false; currentState = STATE_BOOT_IP;
                    resetTeams();
                    isSessionActive = false; sessionStartTime = 0;
                    logAuditAsync("HARDWARE_HARD_RESET", "ADMIN");
                }
            }
        }
        else if (currentState == STATE_REGISTER_RFID && activeKey == KEY_5) {
            buzzSuccess(); currentState = STATE_WELCOME;
            regHasCard = false;
            logAuditAsync("EXIT_REGISTER_MODE", "ADMIN");
        }
        else if (activeKey == KEY_5 && !forceExitArmed &&
                 (currentState == STATE_MEKANIK_OUT || currentState == STATE_WAIT_SPV_OUT)) {
            ensureActiveTeam();
            int lead = teamLeadIndex(activeTeam);
            if (lead >= 0 && (currentState == STATE_WAIT_SPV_OUT || countTeamMembers(activeTeam) > 1)) {
                // Siapkan reset paksa; baru dieksekusi setelah kartu pengawas di-tap.
                buzzSuccess();
                forceExitArmed = true;
                forceExitArmedAt = millis();
                forceExitArmedState = currentState;
                logAuditAsync("FORCE_EXIT_ARMED", safetyQueue.workers[lead].uid);
            }
        }
        forceFullRedraw = true;
        needsRedraw = true; clearRfidBuffer(); return;
    }

    // Pada STATE_WELCOME, navigasi tombol kiri/kanan diproses di hasFooterChoice():
    // Tombol Kiri (KEY_4) memindahkan sorot merah ke 'DAFTAR KARTU'
    // Tombol Kanan (KEY_1) memindahkan sorot merah ke 'LANJUT'
    // Tombol OK (KEY_5) mengeksekusi pilihan yang disorot merah tersebut

    if (currentState == STATE_REGISTER_RFID) {
        if (activeKey == KEY_5 || activeKey == KEY_4) {
            buzzTick();
            currentState = STATE_WELCOME;
            regHasCard = false;  
            logAuditAsync("EXIT_REGISTER_MODE", "ADMIN");
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }

    if (currentState == STATE_WAIT_SPV_IN) {
        if (activeKey == KEY_5 || activeKey == KEY_4) {
            buzzTick();
            bool returnToMenu = isAddingFromMenu || isAddingTeam || safetyQueue.topIndex >= 0;
            // Sesi baru mundur ke layar yang memulainya: SISTEM SIAP (online) atau SERVER OFFLINE.
            currentState = returnToMenu ? STATE_MENU : sessionStartBackState;
            isAddingFromMenu = false;
            isAddingTeam = false;

            if (!returnToMenu) {
                isSessionActive = false;
                sessionStartTime = 0;
            }
            
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    else if (currentState == STATE_MEKANIK_IN) {
        if (activeKey == KEY_5 || activeKey == KEY_4) {
            buzzTick();
            currentState = STATE_SET_MEKANIK_COUNT; 
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    else if (currentState == STATE_MEKANIK_OUT) {
        if (activeKey == KEY_5 || activeKey == KEY_4) {
            buzzTick();
            if (forceExitArmed) {
                // BATAL reset paksa; tetap di layar tapping keluar.
                forceExitArmed = false;
                logAuditAsync("FORCE_EXIT_CANCELLED", supervisorUID);
            } else {
                currentState = STATE_MENU;
            }
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    else if (currentState == STATE_WAIT_SPV_OUT) {
        if (activeKey == KEY_5 || activeKey == KEY_4) {
            buzzTick();
            if (forceExitArmed) {
                // BATAL reset paksa; tetap di layar tapping keluar.
                forceExitArmed = false;
                logAuditAsync("FORCE_EXIT_CANCELLED", supervisorUID);
            } else {
                currentState = STATE_MENU;
            }
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    
    if (currentState == STATE_WORKER_LIST) {
        if (activeKey == KEY_3) {
            if (selectedWorkerIndex > 0) {
                selectedWorkerIndex--; buzzTick(); needsRedraw = true;
            }
            return;
        } else if (activeKey == KEY_2) {
            if (selectedWorkerIndex + 1 < workerListCount()) {
                selectedWorkerIndex++; buzzTick(); needsRedraw = true;
            }
            return;
        } else if (activeKey == KEY_4) {
            if (selectedFooterAction > 0) {
                selectedFooterAction--;
                buzzTick();
                drawTftFooterTriple("KEMBALI", "PILIH", "LANJUT");
            }
            return;
        } else if (activeKey == KEY_1) {
            if (selectedFooterAction < 2) {
                selectedFooterAction++;
                buzzTick();
                drawTftFooterTriple("KEMBALI", "PILIH", "LANJUT");
            }
            return;
        } else if (activeKey == KEY_5) {
            buzzTick();
            if (selectedFooterAction == 0) {
                goBackFromWorkerList();
            } else if (selectedFooterAction == 1) {
                currentState = STATE_WORKER_DETAIL;
            } else if (selectedFooterAction == 2) {
                currentState = STATE_MENU;
            }
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    
    if (currentState == STATE_WORKER_DETAIL) {
        if (activeKey == KEY_4 || activeKey == KEY_1) {
            uint8_t newAction = (activeKey == KEY_4) ? 0 : 1;
            if (selectedFooterAction != newAction) {
                selectedFooterAction = newAction;
                buzzTick();
                drawTftFooter("KEMBALI", "LANJUT");
            }
            return;
        } else if (activeKey == KEY_5) {
            buzzTick();
            if (selectedFooterAction == 0) {
                currentState = STATE_WORKER_LIST;
                forceFullRedraw = true;  
            } else {
                if (selectedWorkerIndex + 1 < workerListCount()) {
                    selectedWorkerIndex++;
                } else {
                    currentState = STATE_WORKER_LIST;
                    forceFullRedraw = true;  
                }
            }
            needsRedraw = true;
            return;
        }
    }
    
    if (currentState == STATE_MENU) {
        if (activeKey == KEY_3) { 
            if (selectedMenuIndex > 0) {
                selectedMenuIndex--; buzzTick(); needsRedraw = true;
            }
            return;
        } else if (activeKey == KEY_2) { 
            if (selectedMenuIndex < MENU_ITEM_COUNT - 1) {
                selectedMenuIndex++; buzzTick(); needsRedraw = true;
            }
            return;
        } else if (activeKey == KEY_4) { 
            buzzTick();
            openSessionHome();
            return;
        } else if (activeKey == KEY_5) { 
            buzzTick();
            if (selectedMenuIndex == 0) {
                beginTeamExit();
            } else if (selectedMenuIndex == 1) {
                // Pekerjaan baru: alurnya sama dengan tapping pertama (pengawas, jumlah, mekanik).
                if (freeQueueSlots() <= 0) {
                    buzzFailed();
                    displayMenuWarning("TIDAK BISA MENAMBAH", "BATAS PERSONEL SUDAH TERCAPAI");
                    return;
                }
                isAddingFromMenu = false;
                isAddingTeam = true;
                currentState = STATE_WAIT_SPV_IN;
            } else if (selectedMenuIndex == 2) {
                if (freeQueueSlots() <= 0 || safetyQueue.topIndex < 0) {
                    buzzFailed();
                    displayMenuWarning("TIDAK BISA MENAMBAH", safetyQueue.topIndex < 0 ?
                        "BELUM ADA PEKERJAAN DI UNIT" : "BATAS PERSONEL SUDAH TERCAPAI");
                    return;
                }
                ensureActiveTeam();
                startAddMechanicsToActiveTeam();
            } else if (selectedMenuIndex == 3) {
                currentState = STATE_GEOFENCE;
            } else if (selectedMenuIndex == 4) {
                openSessionHome();
            }
            forceFullRedraw = true;
            needsRedraw = true;
            return;
        }
    }
    
    if (hasFooterChoice()) {
        if (currentState == STATE_SET_MEKANIK_COUNT) {
            if (activeKey == KEY_3) {
                buzzTick();
                if (targetMekanikCount < maxTeamMechanicTarget()) targetMekanikCount++;
                needsRedraw = true;
                return;
            } else if (activeKey == KEY_2) {
                buzzTick();
                // Target tidak boleh di bawah mekanik pekerjaan yang sudah tap masuk.
                int minCount = countTeamMechanics(activeTeam);
                if (targetMekanikCount > minCount) targetMekanikCount--;
                needsRedraw = true;
                return;
            }
        }

        if (currentState == STATE_JOB_LIST) {
            if (activeKey == KEY_3) {
                if (selectedJobListIndex > 0) { selectedJobListIndex--; buzzTick(); needsRedraw = true; }
                return;
            } else if (activeKey == KEY_2) {
                if (selectedJobListIndex + 1 < activeTeamCount()) { selectedJobListIndex++; buzzTick(); needsRedraw = true; }
                return;
            }
        }

        if (activeKey == KEY_4 || activeKey == KEY_1) {
            uint8_t newAction = (activeKey == KEY_4) ? 0 : 1;
            if (selectedFooterAction != newAction) {
                selectedFooterAction = newAction;
                buzzTick();
                if (currentState == STATE_WELCOME) {
                    drawTftFooter("DAFTAR KARTU", "LANJUT");
                } else if (currentState == STATE_BOOT_IP) {
                    drawTftFooter("OFFLINE", "ONLINE");
                } else if (currentState == STATE_SERVER_OFFLINE) {
                    drawTftFooter("COBA LAGI", "MODE OFFLINE");
                } else if (currentState == STATE_WORKER_LIST) {
                    drawTftFooterTriple("KEMBALI", "PILIH", "LANJUT");
                } else if (currentState == STATE_JOB_LIST) {
                    drawTftFooter("KEMBALI", "PILIH");
                } else {
                    drawTftFooter("KEMBALI", "LANJUT");
                }
            }
            return;
        }
        
        if (activeKey == KEY_5) {
            buzzTick(); 
            executeFooterChoice();  
            return;
        }
    }
}

// Gambar ulang layar sesuai state sistem.
// Isi bingkai foto selama foto diunduh; layar digambar ulang otomatis saat foto siap.
void drawPhotoPending(int16_t boxX, int16_t boxY, uint16_t boxSize, uint16_t color) {
    int16_t centerX = boxX + boxSize / 2;
    int16_t centerY = boxY + boxSize / 2;
    bool online = WiFi.status() == WL_CONNECTED;
    drawSinglePersonIcon(centerX, online ? centerY - 10 : centerY,
        boxSize >= 140 ? 2.0f : 1.6f, color, false);
    if (online) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(9);
        tft.setTextColor(ELOTO_MUTED, ELOTO_BG);
        tft.drawString("MEMUAT FOTO", centerX, boxY + boxSize - 16);
    }
}

void drawScreen() {
    needsRedraw = false;
    bool stateChanged = (currentState != lastRenderedState);
    bool workerIndexChanged = (currentState == STATE_WORKER_DETAIL && selectedWorkerIndex != lastRenderedWorkerIndex);
    
    if (stateChanged || workerIndexChanged || forceFullRedraw) {
        forceFullRedraw = false;
        photoAlreadyDrawn = false;
        
        if (stateChanged) {
            if (currentState == STATE_WELCOME) {
                selectedFooterAction = 1; // Default: LANJUT aktif (Siap ditekan langsung)!
            } else if (currentState == STATE_BOOT_IP || currentState == STATE_SERVER_OFFLINE ||
                currentState == STATE_SYSTEM_READY || currentState == STATE_SUPERVISOR_VALID ||
                currentState == STATE_ALL_WORKERS_REGISTERED || currentState == STATE_SPV_OUT_CONFIRM ||
                currentState == STATE_WORKER_LIST || currentState == STATE_JOB_LIST) {
                selectedFooterAction = 1;
            } else {
                selectedFooterAction = 0;
            }
        }
        
        tft.fillRect(0, 42, 480, 228, TFT_BLACK); 
        drawTftHeader();
        tft.drawRoundRect(8, 49, 464, 212, 6, TFT_DARKGREY);
    }
    
    if (!stateChanged && currentState == STATE_COUNTDOWN) {
        tft.fillRect(185, 130, 110, 60, ELOTO_BG);
    } else if (!stateChanged && currentState == STATE_UNLOCKING) {
        tft.fillRect(185, 120, 110, 60, TFT_BLACK);
    }
    
    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);

    if (currentState == STATE_WELCOME) {
        drawCornerAccents(15, 55, 450, 208, ELOTO_DARK_RED);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(24);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("E-LOTO", 240, 82);
        drawDecorativeLine(108, ELOTO_DARK_RED);
        setStoryFont(18);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("SELAMAT DATANG", 240, 130);
        setStoryFont(9);
        tft.setTextColor(ELOTO_DARK_RED, TFT_BLACK);
        tft.drawString("SISTEM LOTO KESELAMATAN KERJA", 240, 165);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("LOCKOUT / TAGOUT", 240, 195);
        drawDecorativeLine(220, ELOTO_DARK_RED);
        if (lastPowerCycleKnown) {
            // Lama nyala siklus daya sebelumnya = ketahanan baterai terakhir.
            uint32_t lastMinutes = lastPowerCycleS / 60;
            String lastPowerText = "NYALA TERAKHIR " + String(lastMinutes / 60) + "j " + twoDigits(lastMinutes % 60) + "m" +
                (lastPowerCycleBrownout ? " (BATERAI LEMAH)" : " (DAYA PUTUS)");
            tft.setTextDatum(MC_DATUM);
            drawTextFit(lastPowerText, 240, 240, 440, TFT_LIGHTGREY, TFT_BLACK, 9);
        }
        drawTftFooter("DAFTAR KARTU", "LANJUT");
    }
    else if (currentState == STATE_BOOT_IP) {
        drawCornerAccents(15, 55, 450, 208, ELOTO_DARK_RED);
        tft.setTextDatum(MC_DATUM);
        drawGearIcon(240, 150, TFT_LIGHTGREY);
        setStoryFont(18);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("E-LOTO", 240, 85);
        drawDecorativeLine(105, ELOTO_DARK_RED);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("MEMULAI SISTEM...", 240, 115);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("Mohon tunggu sebentar", 240, 200);
        drawTftFooter("", "");
    }
    else if (currentState == STATE_CONNECTING) {
        tft.setTextDatum(MC_DATUM);
        drawWifiIcon(105, 156, TFT_LIGHTGREY);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("CONNECTING WIFI", 240, 72);
        drawDecorativeLine(95, ELOTO_DARK_RED);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.setTextDatum(TL_DATUM);
        tft.drawString("NAMA WIFI", 215, 115);
        tft.fillRect(215, 130, 250, 40, TFT_BLACK);
        tft.fillRect(215, 195, 250, 25, TFT_BLACK);
        setStoryFont(12);
        if (WiFi.status() == WL_CONNECTED) {
            drawTextFit(WiFi.SSID(), 215, 148, 250, TFT_WHITE, TFT_BLACK, 12);
        } else {
            drawTextFit("MENCARI SINYAL...", 215, 148, 250, TFT_LIGHTGREY, TFT_BLACK, 12);
        }
        setStoryFont(12);
        tft.drawString("STATUS", 215, 185);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        String statusTxt = "MEMINDAI...";
        if(WiFi.status() == WL_CONNECTED) {
            statusTxt = (WiFi.localIP().toString() == "0.0.0.0") ? "MENDAPAT IP..." : "TERHUBUNG";
        }
        tft.drawString(statusTxt, 215, 213);
        drawTftFooter("", "");
    } 
    else if (currentState == STATE_SERVER_OFFLINE) {
        bool wifiConfigured = wifi_ssid.length() > 0 && !wifi_ssid.startsWith("ISI_");
        drawCornerAccents(15, 55, 450, 208, ELOTO_DARK_RED);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, TFT_BLACK);
        tft.drawString(wifiConfigured ? "JARINGAN TIDAK DITEMUKAN" : "WIFI BELUM DIATUR", 240, 75);
        drawDecorativeLine(95, ELOTO_DARK_RED);
        drawWifiIcon(240, 130, TFT_LIGHTGREY);
        setStoryFont(9);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(wifiConfigured ? "WIFI GAGAL TERHUBUNG" : "ISI SSID DI KODE", 240, 175);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString(wifiConfigured ? "PILIH COBA LAGI ATAU MODE OFFLINE" : "PASANG SD ATAU PILIH MODE OFFLINE", 240, 210);
        drawTftFooter("COBA LAGI", "MODE OFFLINE");
    }
    else if (currentState == STATE_SHOW_IP) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_GREEN, TFT_BLACK);
        tft.drawString("NETWORK CONNECTED", 240, 82);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("WIFI", 240, 112);
        drawTextFit(WiFi.SSID(), 240, 142, 400, TFT_CYAN, TFT_BLACK, 12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("IP ADDRESS", 240, 170);
        setStoryFont(18);
        tft.setTextColor(TFT_CYAN, TFT_BLACK);
        tft.drawString(WiFi.localIP().toString(), 240, 210);
        drawDecorativeLine(240, ELOTO_DARK_RED);
        drawTftFooter("KEMBALI", "LANJUT");
    } 
    else if (currentState == STATE_SYSTEM_READY || currentState == STATE_SYSTEM_READY_FINAL) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(18);
        tft.setTextColor(TFT_GREEN, TFT_BLACK);
        tft.drawString("SYSTEM READY", 240, 85);
        drawDecorativeLine(108, ELOTO_DARK_RED);
        tft.setTextDatum(TL_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("SIAPKAN TALI SLING UNTUK", 20, 130);
        tft.drawString("MENGUNCI", 20, 160);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.setTextDatum(MC_DATUM);
        tft.drawString("Tekan LANJUT, lalu tap kartu pengawas", 240, 220);
        drawTftFooter("KEMBALI", "LANJUT");
    } 
    else if (currentState == STATE_COUNTDOWN) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString(exitCountdownActive ? "PENUTUPAN PROSES" : "PERSIAPAN", 240, 72);
        setStoryFont(12);
        if (exitCountdownActive) {
            tft.drawString("CABUT TALI SLING SEKARANG", 240, 105);
            tft.drawString("GEMBOK AKAN MENGUNCI", 240, 132);
        } else {
            tft.drawString("PASANG TALI SLING PADA", 240, 105);
            tft.drawString("LOBANG IN", 240, 132);
        }
        setStoryFont(24);
        tft.setTextColor(TFT_WHITE, ELOTO_BG);
        tft.drawString(notificationMessage, 240, 165);
        setStoryFont(18);
        tft.drawString("DETIK", 240, 218);
        drawTftFooter("", "");
    } 
    else if (currentState == STATE_WAIT_SPV_IN) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString(isAddingTeam ? "TAMBAH PEKERJAAN" : "TAPPING MASUK", 240, 75);
        drawRfidIcon(240, 145, TFT_WHITE);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("SILAHKAN TAP KARTU PENGAWAS", 240, 215);
        drawTftFooterSingle("KEMBALI");
    } 
    else if (currentState == STATE_SUPERVISOR_VALID) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        tft.drawString("SUPERVISOR VALID", 240, 70);
        tft.fillRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
        tft.drawRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, TFT_WHITE);
        tft.setTextDatum(TL_DATUM);
        setStoryFont(9);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        String spvNameDisp = (safetyQueue.topIndex >= 0) ? safetyQueue.workers[safetyQueue.topIndex].name : (supervisorName.length() > 0 ? supervisorName : "PENGAWAS");
        String spvSidDisp  = (safetyQueue.topIndex >= 0) ? safetyQueue.workers[safetyQueue.topIndex].sid : lastScannedSID;
        String spvUidDisp  = (safetyQueue.topIndex >= 0) ? safetyQueue.workers[safetyQueue.topIndex].uid : supervisorUID;
        drawTextFit(spvNameDisp, 190, 112, 260, ELOTO_HEADER, ELOTO_BG, 9);
        tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
        drawTextFit("SID      : " + formatSid(spvSidDisp), 190, 148, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit("JABATAN  : PENGAWAS", 190, 180, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTftFooter("KEMBALI", "LANJUT");
        if (!photoAlreadyDrawn) {
            photoAlreadyDrawn = drawPhotoFromAPI(spvUidDisp, 20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, spvSidDisp);
            if (!photoAlreadyDrawn) drawPhotoPending(20, 92, PHOTO_FRAME_SIZE);
        }
    } 
    else if (currentState == STATE_SET_MEKANIK_COUNT) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("JUMLAH MEKANIK", 240, 72);
        if (activeTeamCount() > 1) {
            tft.setTextDatum(MC_DATUM);
            drawTextFit(jobLabel(activeTeam), 240, 98, 440, ELOTO_MUTED, TFT_BLACK, 9);
        }
        drawArrowIcon(112, 158, TFT_GREEN, true);
        drawArrowIcon(368, 158, TFT_RED, false);
        tft.fillRect(160, 115, 160, 60, TFT_BLACK);
        setStoryFont(24);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(twoDigits(targetMekanikCount), 240, 145);
        setStoryFont(18);
        tft.drawString("ORANG", 240, 205);
        drawTftFooter("KEMBALI", "LANJUT");
    } 
    else if (currentState == STATE_MEKANIK_IN) {
        int mekanikMasuk = countTeamMechanics(activeTeam);
        int sisaMekanik  = targetMekanikCount - mekanikMasuk;
        if (sisaMekanik < 0) sisaMekanik = 0;
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("TAPPING MASUK", 240, 75);
        int lastWorkerIndex = lastTeamMechanicIndex(activeTeam);
        if (lastWorkerIndex >= 0 && !isQueueSupervisor(lastWorkerIndex)) {
            WorkerInfo &lastWorker = safetyQueue.workers[lastWorkerIndex];
            tft.fillRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
            tft.drawRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, TFT_WHITE);
            photoAlreadyDrawn = drawPhotoFromAPI(lastWorker.uid, 20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, lastWorker.sid);
            if (!photoAlreadyDrawn) drawPhotoPending(20, 92, PHOTO_FRAME_SIZE);
            tft.setTextDatum(TL_DATUM);
            setStoryFont(9);
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            drawTextFit(lastWorker.name, 190, 112, 260, TFT_WHITE, TFT_BLACK, 9);
            drawTextFit("SID: " + formatSid(lastWorker.sid), 190, 145, 260, TFT_LIGHTGREY, TFT_BLACK, 9);
            tft.setTextDatum(TL_DATUM);
            setStoryFont(9);
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            drawTextFit("MENUNGGU " + String(sisaMekanik) + " MEKANIK", 190, 182, 260, TFT_WHITE, TFT_BLACK, 9);
            drawTextFit("SILAHKAN TAP KARTU", 190, 212, 260, TFT_LIGHTGREY, TFT_BLACK, 9);
        } else {
            drawRfidIcon(240, 145, TFT_WHITE);
            tft.fillRect(40, 180, 400, 30, TFT_BLACK);
            setStoryFont(12);
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            tft.drawString("MENUNGGU " + String(sisaMekanik) + " MEKANIK", 240, 195);
            setStoryFont(9);
            tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            tft.drawString("SILAHKAN TAP KARTU MEKANIK", 240, 225);
        }
        drawTftFooterSingle("KEMBALI");
    } 
    else if (currentState == STATE_ALL_WORKERS_REGISTERED) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_GREEN, TFT_BLACK);
        tft.drawString("SEMUA MEKANIK MASUK", 240, 72);
        int totalMekanik = countTeamMechanics(activeTeam);
        tft.fillRect(20, 92, 440, 90, ELOTO_BG);
        drawMechanicIconRow(240, 138, totalMekanik);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("TOTAL: " + String(totalMekanik) + " MEKANIK TERDAFTAR", 240, 198);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("SIAP MEMULAI PEKERJAAN", 240, 226);
        drawTftFooter("KEMBALI", "LANJUT");
    }
    else if (currentState == STATE_WORKER_LIST) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        ensureActiveTeam();
        int totalPersonel = workerListCount();
        if (activeTeamCount() > 1) {
            drawTextFit(jobLabel(activeTeam) + " (" + String(totalPersonel) + ")", 240, 68, 440,
                TFT_YELLOW, TFT_BLACK, 12);
        } else {
            tft.drawString("DAFTAR PERSONAL (" + String(totalPersonel) + ")", 240, 68);
        }
        tft.setTextDatum(TL_DATUM);
        const int MAX_VISIBLE = 5;
        int startIdx = 0;
        if (selectedWorkerIndex >= MAX_VISIBLE) {
            startIdx = selectedWorkerIndex - MAX_VISIBLE + 1;
        }
        int endIdx = min(startIdx + MAX_VISIBLE - 1, totalPersonel - 1);
        for (int pos = startIdx; pos <= endIdx; pos++) {
            int i = workerListQueueIndex(pos);
            if (i < 0) break;
            bool selected = (pos == selectedWorkerIndex);
            int displayRow = pos - startIdx;
            int rowY = 96 + displayRow * 27;
            String role = safetyQueue.workers[i].role;
            if (selected) {
                tft.fillRoundRect(14, rowY, 452, 24, 4, ELOTO_HEADER);
            } else {
                tft.fillRoundRect(14, rowY, 452, 24, 4, ELOTO_BG);
            }
            setStoryFont(9);
            uint16_t nameColor = selected ? ELOTO_BG : ELOTO_TEXT;
            uint16_t roleColor = selected ? ELOTO_BG : ELOTO_MUTED;
            uint16_t rowBgColor = selected ? ELOTO_HEADER : ELOTO_BG;
            String prefix = String(pos + 1) + ". ";
            drawTextFit(prefix + safetyQueue.workers[i].name, 22, rowY + 4, 290, nameColor, rowBgColor, 9);
            drawTextFit(role, 340, rowY + 4, 115, roleColor, rowBgColor, 9);
        }
        drawHintBox("TEKAN PILIH UNTUK BUKA DETAIL");
        drawTftFooterTriple("KEMBALI", "PILIH", "LANJUT");
    } 
    else if (currentState == STATE_WORKER_DETAIL && workerListCount() > 0) {
        int totalWorkers = workerListCount();
        int safeIndex = constrain((int)selectedWorkerIndex, 0, totalWorkers - 1);
        WorkerInfo &worker = safetyQueue.workers[workerListQueueIndex(safeIndex)];
        bool isFirstDraw = (lastRenderedState != STATE_WORKER_DETAIL) || forceFullRedraw;
        if (isFirstDraw) {
            tft.fillRoundRect(14, 54, 452, 204, 6, ELOTO_BG);
            tft.drawRoundRect(14, 54, 452, 204, 6, ELOTO_DARK_RED);
        }
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        String titleWithPos = "DETAIL PERSONEL (" + String(safeIndex + 1) + " / " + String(totalWorkers) + ")";
        tft.drawString(titleWithPos, 240, 70);
        tft.fillRect(20, 88, 270, 150, ELOTO_BG);
        tft.setTextDatum(TL_DATUM);
        setStoryFont(9);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        drawTextFit(worker.name, 26, 110, 260, ELOTO_HEADER, ELOTO_BG, 9);
        tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
        drawTextFit("SID      : " + formatSid(worker.sid), 26, 150, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit("JABATAN  : " + worker.role, 26, 186, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTftFooter("KEMBALI", "LANJUT");
        if (!photoAlreadyDrawn) {
            tft.fillRect(296, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
            tft.drawRect(296, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_TEXT);
            photoAlreadyDrawn = drawPhotoFromAPI(worker.uid, 296, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, worker.sid);
            if (!photoAlreadyDrawn) drawPhotoPending(296, 92, PHOTO_FRAME_SIZE);
        }
        lastRenderedWorkerIndex = safeIndex;
    } 
    else if (currentState == STATE_GEOFENCE) {
        drawGeofencePage();
    }
    else if (currentState == STATE_MENU) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        if (activeTeamCount() > 1) {
            ensureActiveTeam();
            drawTextFit("MENU " + jobLabel(activeTeam), 240, 68, 440, ELOTO_HEADER, ELOTO_BG, 12);
        } else {
            tft.drawString("PILIHAN MENU LOTO", 240, 68);
        }
        const char *menuItems[MENU_ITEM_COUNT] = {
            "1. KELUAR / SELESAI MAINTENANCE",
            "2. TAMBAH PEKERJAAN",
            "3. TAMBAH MEKANIK",
            "4. KONFIRMASI GEOFENCE / BLE",
            "5. KEMBALI"
        };
        tft.setTextDatum(TL_DATUM);
        for (uint8_t i = 0; i < MENU_ITEM_COUNT; i++) {
            bool selected = (i == selectedMenuIndex);
            int rowY = 96 + i * 32;
            if (selected) {
                tft.fillRoundRect(14, rowY, 452, 28, 4, ELOTO_HEADER);
            } else {
                tft.fillRoundRect(14, rowY, 452, 28, 4, ELOTO_BG);
            }
            setStoryFont(9);
            uint16_t textColor = selected ? ELOTO_BG : ELOTO_TEXT;
            uint16_t bgColor   = selected ? ELOTO_HEADER : ELOTO_BG;
            tft.setTextColor(textColor, bgColor);
            tft.drawString(menuItems[i], 24, rowY + 6);
        }
        drawTftFooterSingle("");
    }
    else if (currentState == STATE_JOB_LIST) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        tft.drawString("DAFTAR PEKERJAAN (" + String(activeTeamCount()) + ")", 240, 68);
        int count = activeTeamCount();
        if (selectedJobListIndex >= count) selectedJobListIndex = max(0, count - 1);
        const int MAX_VISIBLE = 5;
        int startIdx = selectedJobListIndex >= MAX_VISIBLE ? selectedJobListIndex - MAX_VISIBLE + 1 : 0;
        int endIdx = min(startIdx + MAX_VISIBLE - 1, count - 1);
        tft.setTextDatum(TL_DATUM);
        for (int pos = startIdx; pos <= endIdx; pos++) {
            int team = activeTeamAt(pos);
            if (team < 0) break;
            bool selected = pos == selectedJobListIndex;
            int rowY = 96 + (pos - startIdx) * 27;
            uint16_t textColor = selected ? ELOTO_BG : ELOTO_TEXT;
            uint16_t mutedColor = selected ? ELOTO_BG : ELOTO_MUTED;
            uint16_t bgColor   = selected ? ELOTO_HEADER : ELOTO_BG;
            tft.fillRoundRect(14, rowY, 452, 24, 4, bgColor);
            drawTextFit(jobLabel((uint8_t)team), 22, rowY + 4, 330, textColor, bgColor, 9);
            drawTextFit(String(countTeamMembers((uint8_t)team)) + " ORANG", 370, rowY + 4, 90, mutedColor, bgColor, 9);
        }
        drawHintBox("PILIH PEKERJAAN UNTUK LIHAT PERSONEL");
        drawTftFooter("KEMBALI", "PILIH");
    }
    else if (currentState == STATE_MEKANIK_OUT && forceExitArmed) {
        ensureActiveTeam();
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("RESET PAKSA KELUAR", 240, 72);
        if (activeTeamCount() > 1) {
            drawTextFit(jobLabel(activeTeam), 240, 98, 440, ELOTO_MUTED, TFT_BLACK, 9);
        }
        drawRfidIcon(240, 140, TFT_RED);
        drawTextFit("MASIH " + String(max(0, countTeamMembers(activeTeam) - 1)) + " PERSONEL TERCATAT",
            240, 182, 440, TFT_WHITE, TFT_BLACK, 12);
        setStoryFont(9);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("PASTIKAN SEMUA SUDAH DI LUAR UNIT", 240, 210);
        drawTextFit("TAP KARTU PENGAWAS - BATAL 30 DTK", 240, 236, 440, TFT_LIGHTGREY, TFT_BLACK, 9);
        drawTftFooterSingle("BATAL");
    }
    else if (currentState == STATE_WAIT_SPV_OUT && forceExitArmed) {
        ensureActiveTeam();
        int lead = teamLeadIndex(activeTeam);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("AMBIL ALIH PENGAWAS", 240, 72);
        if (activeTeamCount() > 1) {
            drawTextFit(jobLabel(activeTeam), 240, 98, 440, ELOTO_MUTED, TFT_BLACK, 9);
        }
        drawRfidIcon(240, 140, TFT_RED);
        drawTextFit("PENGAWAS: " + (lead >= 0 ? safetyQueue.workers[lead].name : String("-")),
            240, 182, 440, TFT_WHITE, TFT_BLACK, 12);
        setStoryFont(9);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("HANYA BILA KARTU PENGAWAS TIDAK ADA", 240, 210);
        drawTextFit("TAP KARTU PENGAWAS LAIN - BATAL 30 DTK", 240, 236, 440, TFT_LIGHTGREY, TFT_BLACK, 9);
        drawTftFooterSingle("BATAL");
    }
    else if (currentState == STATE_SESSION_LOCKED) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("SESI TIDAK DAPAT DIPULIHKAN", 240, 72);
        drawTextFit(String(recoveryReason), 240, 102, 440, TFT_RED, TFT_BLACK, 9);
        drawTextFit("TERCATAT " + String(recoveryExpectedCount) + " PERSONEL, TERBACA " +
            String(recoveryFoundCount), 240, 140, 440, TFT_WHITE, TFT_BLACK, 12);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("RELAY DIKUNCI. PERIKSA FISIK UNIT,", 240, 182);
        tft.drawString("PASTIKAN TIDAK ADA ORANG DI DALAM,", 240, 206);
        tft.setTextColor(TFT_RED, TFT_BLACK);
        tft.drawString("LALU TAP KARTU PENGAWAS", 240, 232);
        drawTftFooterSingle("");
    }
    else if (currentState == STATE_MEKANIK_OUT) {
        ensureActiveTeam();
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("TAPPING KELUAR", 240, 75);
        if (activeTeamCount() > 1) {
            tft.setTextDatum(MC_DATUM);
            drawTextFit(jobLabel(activeTeam), 240, 98, 440, ELOTO_MUTED, TFT_BLACK, 9);
        }
        drawRfidIcon(240, 140, TFT_WHITE);
        int remainingMechanics = max(0, countTeamMembers(activeTeam) - 1);
        String countText = "SISA: " + String(remainingMechanics) + " MEKANIK";
        tft.fillRect(40, 180, 400, 30, TFT_BLACK);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(countText, 240, 195);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("TAP KARTU MEKANIK (URUTAN BEBAS)", 240, 225);
        drawTftFooterSingle("KEMBALI");
    }
    else if (currentState == STATE_WAIT_SPV_OUT) {
        ensureActiveTeam();
        bool lastJob = activeTeamCount() <= 1;
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString(lastJob ? "OTORISASI AKHIR PENGAWAS" : "PENGAWAS KELUAR", 240, 75);
        if (!lastJob) {
            tft.setTextDatum(MC_DATUM);
            drawTextFit(jobLabel(activeTeam), 240, 98, 440, ELOTO_MUTED, TFT_BLACK, 9);
        }
        drawRfidIcon(240, 140, TFT_WHITE);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(lastJob ? "PERSONEL LAIN SUDAH KELUAR" : "MEKANIK PEKERJAAN INI SUDAH KELUAR", 240, 195);
        setStoryFont(9);
        tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
        tft.drawString("SILAHKAN TAP KARTU PENGAWAS", 240, 225);
        drawTftFooterSingle("KEMBALI");
    }
    else if (currentState == STATE_SPV_OUT_CONFIRM) {
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        tft.drawString("SUPERVISOR VALID", 240, 70);
        tft.fillRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, ELOTO_BG);
        tft.drawRect(20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, TFT_WHITE);
        tft.setTextDatum(TL_DATUM);
        setStoryFont(9);
        tft.setTextColor(ELOTO_HEADER, ELOTO_BG);
        drawTextFit(supervisorName, 190, 112, 260, ELOTO_HEADER, ELOTO_BG, 9);
        tft.setTextColor(ELOTO_TEXT, ELOTO_BG);
        drawTextFit("SID      : " + formatSid(lastScannedSID), 190, 148, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit("JABATAN  : PENGAWAS", 190, 180, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTextFit("STATUS   : KONFIRMASI SELESAI", 190, 212, 260, ELOTO_TEXT, ELOTO_BG, 9);
        drawTftFooter("KEMBALI", "LANJUT");
        if (!photoAlreadyDrawn) {
            photoAlreadyDrawn = drawPhotoFromAPI(supervisorUID, 20, 92, PHOTO_FRAME_SIZE, PHOTO_FRAME_SIZE, lastScannedSID);
            if (!photoAlreadyDrawn) drawPhotoPending(20, 92, PHOTO_FRAME_SIZE);
        }
    }
    else if (currentState == STATE_MAINTENANCE_DONE) {
        drawCornerAccents(15, 55, 450, 208, ELOTO_DARK_RED);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(18);
        tft.setTextColor(TFT_GREEN, TFT_BLACK);
        tft.drawString("MAINTENANCE SELESAI", 240, 90);
        drawDecorativeLine(115, ELOTO_DARK_RED);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString("SEMUA PROSES LOTO SUDAH", 240, 140);
        tft.drawString("BERHASIL DITUTUP", 240, 170);
        setStoryFont(9);
        tft.setTextColor(ELOTO_DARK_RED, TFT_BLACK);
        tft.drawString("UNIT AMAN DIGUNAKAN", 240, 220);
        drawTftFooter("", "");
    }
    else if (currentState == STATE_REGISTER_RFID) {
        drawCornerAccents(15, 55, 450, 208, ELOTO_DARK_RED);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString("MODE REGISTRASI KARTU", 240, 75);
        drawDecorativeLine(95, ELOTO_DARK_RED);

        tft.fillRect(15, 100, 450, 160, TFT_BLACK); 

        if (regHasCard) {
            // Tampilan kartu berhasil / terdaftar: TANPA FOTO (Sesuai instruksi)
            tft.drawRoundRect(40, 105, 400, 115, 6, regLastSuccess ? TFT_GREEN : TFT_RED);

            // 1. Status Registrasi
            tft.setTextDatum(MC_DATUM);
            setStoryFont(12);
            tft.setTextColor(regLastSuccess ? TFT_GREEN : TFT_RED, TFT_BLACK);
            tft.drawString(regLastStatus, 240, 130);

            // 2. UID Kartu
            setStoryFont(12);
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            tft.drawString("UID : " + regLastUID, 240, 165);

            // 3. Petunjuk Lanjutan
            setStoryFont(9);
            tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            tft.drawString(regLastSuccess ? "TAP KARTU BERIKUTNYA ATAU KEMBALI" : "KARTU SUDAH TERDAFTAR - TAP KARTU LAIN", 240, 200);
        } else {
            // Tampilan Standby saat menunggu kartu di-tap
            drawRfidIcon(240, 140, TFT_WHITE);
            setStoryFont(12);
            tft.setTextColor(TFT_WHITE, TFT_BLACK);
            tft.drawString("SILAHKAN TAP KARTUNYA", 240, 200);
            drawDecorativeLine(220, ELOTO_DARK_RED);
            setStoryFont(9);
            tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
            tft.drawString("KARTU AKAN MUNCUL DI DASHBOARD", 240, 240);
        }
        drawTftFooterSingle("KEMBALI");
    }
    else {
        String lcd0; String lcd1;
        getLcdText(lcd0, lcd1);
        tft.setTextDatum(MC_DATUM);
        setStoryFont(12);
        tft.setTextColor(TFT_YELLOW, TFT_BLACK);
        tft.drawString(lcd0, 240, 110);
        setStoryFont(12);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.drawString(lcd1, 240, 160);
        drawTftFooter("", "");
    }
    lastRenderedState = currentState;
}

// Sajikan snapshot status perangkat melalui HTTP.
void handleStatus() {
    server.sendHeader("Access-Control-Allow-Origin", "*");
    server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
    server.sendHeader("Access-Control-Allow-Headers", "*");
    
    DynamicJsonDocument doc(1536 + (safetyQueue.topIndex + 1) * 192);
    String lcd0; String lcd1;
    getLcdText(lcd0, lcd1);
    doc["lcd0"] = lcd0;
    doc["lcd1"] = lcd1;
    doc["id_box"] = getDeviceId(); doc["state"] = stateToString(currentState);
    doc["supervisor_uid"] = supervisorUID; doc["active_fuelman"] = activeFuelmanUID;
    doc["last_uid"] = lastScannedUID; doc["relay_open"] = relayOpen;
    
    bool liveGpsFix = hasValidGpsFix();
    if (liveGpsFix) {
        doc["lat"] = currentLatitude;
        doc["lon"] = currentLongitude;
        doc["lng"] = currentLongitude;
    } else {
        doc["lat"] = nullptr;
        doc["lon"] = nullptr;
        doc["lng"] = nullptr;
    }
    
    doc["gps_fix"] = liveGpsFix; doc["wifi_connected"] = (WiFi.status() == WL_CONNECTED);
    doc["gps_bytes"] = gpsByteCount;
    doc["gps_uart_baud"] = gpsUartBaud;
    doc["gps_sentences"] = gpsSentenceCount;
    doc["gps_satellites_visible"] = gpsSatellitesInView;
    doc["gps_satellites_used"] = gpsSatellitesUsed;
    doc["gps_hdop"] = gpsHdop;
    doc["gps_hdop_valid"] = gpsHdopValid;
    doc["gps_satellites_visible_valid"] = gpsSatellitesVisibleValid;
    doc["gps_satellites_used_valid"] = gpsSatellitesUsedValid;
    doc["gps_cn0_max_dbhz"] = gpsCn0Max;
    doc["gps_cn0_valid"] = gpsCn0Valid;
    doc["gps_search_elapsed_ms"] = gpsSearchTracking ? (millis() - gpsSearchStartedAt) : 0;
    doc["gps_last_byte_ms"] = gpsLastByteMillis;
    doc["gps_last_fix_ms"] = gpsLastFixMillis;
    doc["gps_respon_valid"] = gpsSentenceCount;
    doc["sd_card_ok"] = sdCardMounted;
    doc["sd_sync_ok"] = sdSyncOk;
    doc["sd_user_count"] = sdUserCount;
    doc["ble_count"] = geoCount;
    doc["ble_tag_count"] = geoCount;
    doc["mechanics_tapped"] = countQueueMechanics();
    doc["ble_scan_ok"] = geoHealthy;
    doc["ble_healthy"] = geoHealthy;
    doc["ble_count_warning"] = geoWarning;
    doc["ble_is_connection_count"] = false;
    doc["session_active"] = isSessionActive;
    doc["session_elapsed_ms"] = isSessionActive ? uint32_t(millis() - sessionStartTime) : 0;
    doc["uptime_ms"] = millis(); doc["is_online"] = (WiFi.status() == WL_CONNECTED) ? 1 : 0;
    
    JsonArray q = doc.createNestedArray("queue");
    for (int i = 0; i <= safetyQueue.topIndex; i++) {
        JsonObject o = q.createNestedObject();
        o["uid"]  = safetyQueue.workers[i].uid; o["name"] = safetyQueue.workers[i].name; o["role"] = safetyQueue.workers[i].role;
        o["team"] = safetyQueue.workers[i].team + 1;
    }
    doc["teams"] = activeTeamCount();
    String json; serializeJson(doc, json); server.send(200, "application/json", json);
}

// Jawab permintaan preflight browser untuk status.
void handleOptions() { 
    server.sendHeader("Access-Control-Allow-Origin", "*"); 
    server.sendHeader("Access-Control-Allow-Methods", "GET, OPTIONS"); 
    server.send(204); 
}

// Balas endpoint perangkat yang tidak dikenal.
void handleNotFound() { 
    server.sendHeader("Access-Control-Allow-Origin", "*"); 
    server.send(404, "text/plain", "Not found"); 
}

// Siapkan perangkat keras, jaringan, dan task firmware.
void setup() {
    Serial.begin(115200);
    delay(50);
    {
        // Nomor boot di NVS; esp_random() sebelum Wi-Fi/BLE aktif belum tentu berbeda tiap boot.
        Preferences bootPrefs;
        if (bootPrefs.begin("eloto_boot", false)) {
            offlineBootId = bootPrefs.getUInt("count", 0) + 1;
            bootPrefs.putUInt("count", offlineBootId);
            bootPrefs.end();
        } else {
            offlineBootId = esp_random() | 0x80000000UL;
        }
    }
    initPowerOnTime();
    pinMode(TFT_CS_PIN, OUTPUT);
    digitalWrite(TFT_CS_PIN, HIGH);
    pinMode(SD_CS_PIN, OUTPUT);
    digitalWrite(SD_CS_PIN, HIGH);
    pinMode(TOUCH_CS_PIN, OUTPUT);
    digitalWrite(TOUCH_CS_PIN, HIGH);

    pinMode(SPI_MISO_PIN, INPUT_PULLUP);
    delay(300);

    spiBusMutex = xSemaphoreCreateRecursiveMutex();
    sdMutex = xSemaphoreCreateMutex();
    photoSyncMutex = xSemaphoreCreateMutex();
    gpsMutex = xSemaphoreCreateMutex();
    networkIoMutex = xSemaphoreCreateMutex();
    networkQueue = xQueueCreate(NETWORK_QUEUE_DEPTH, sizeof(NetworkJob));
    if (!spiBusMutex || !sdMutex || !gpsMutex || !networkIoMutex || !networkQueue) {
        while (true) delay(1000);
    }

    Serial.println("[BUILD] ELOTO_FIXED GPS_SIM808_DIAG_V3 MULTI_JOB_V2");
    gpsSerial.setRxBufferSize(1024);
    gpsSerial.begin(9600, SERIAL_8N1, PIN_GPS_RX, PIN_GPS_TX);
    gpsCommunicationStartedAt = millis();
    gpsInitStarted = xTaskCreatePinnedToCore(gpsInitTask, "GPSInit", 4096,
        NULL, 1, NULL, 0) == pdPASS;

    if (initializeSDCard()) {
        sdCardMounted = true;
        loadConfigFromSD();
        loadUsersToRAM();
        sdSyncOk = sdUserCount > 0;
    } else {
        sdCardMounted = false;
        loadConfigFromSD();
    }
    setupBatteryMonitor();

    tft.init();
    tft.setRotation(1);
    tft.setSwapBytes(true);
    tft.fillScreen(TFT_BLACK);

    tft.setTextColor(ELOTO_TEXT);
    tft.setTextDatum(MC_DATUM);
    setStoryFont(12);
    tft.drawString("MEMULAI SISTEM...", 240, 160);

    digitalWrite(TFT_CS_PIN, HIGH);
    digitalWrite(TOUCH_CS_PIN, HIGH);
    digitalWrite(SD_CS_PIN, HIGH);
    delay(50);

    TJpgDec.setJpgScale(1);
    TJpgDec.setCallback(tft_output);
    
    rd6300Serial.end();
    delay(100);
    rd6300Serial.setRxBufferSize(2048);
    rd6300Serial.begin(9600, SERIAL_8N1, RD6300_RX_PIN, RD6300_TX_PIN);
    delay(500);
    while (rd6300Serial.available()) {
        rd6300Serial.read();
    }
    
    pinMode(PIN_RELAY, OUTPUT);
    pinMode(PIN_BUZZER, OUTPUT);
    digitalWrite(PIN_RELAY, LOW);
    digitalWrite(PIN_BUZZER, LOW);
    relayOpen = false;

    digitalWrite(PIN_BUZZER, HIGH); delay(80);
    digitalWrite(PIN_BUZZER, LOW);  delay(60);
    digitalWrite(PIN_BUZZER, HIGH); delay(80);
    digitalWrite(PIN_BUZZER, LOW);
    pinMode(PIN_AD_KEY, INPUT);
    // Rentang ADC penuh 0-4095 (~0-3.1 V) agar pita tegangan keypad sesuai batas di readADKeypadRaw.
    analogReadResolution(12);
    analogSetPinAttenuation(PIN_AD_KEY, ADC_11db);

    WiFi.mode(WIFI_STA); 
    WiFi.setSleep(false);        // Mode tidur dimatikan agar negosiasi koneksi & IP 2x lebih cepat
    WiFi.setAutoReconnect(true); // Otomatis menyambung ulang jika terputus
    server.on("/status", HTTP_GET, handleStatus);
    server.on("/status", HTTP_OPTIONS, handleOptions);
    server.onNotFound(handleNotFound); 
    server.begin();
    
    photoSyncQueue = xQueueCreate(MAX_RAM_USERS, sizeof(PhotoSyncJob));
    if (!photoSyncMutex || !photoSyncQueue ||
        xTaskCreatePinnedToCore(photoSyncTask, "PhotoSync", 8192, NULL, 1, &photoSyncTaskHandle, 0) != pdPASS) {
        Serial.println("[PHOTO_SYNC] Background photo cache unavailable");
        photoSyncQueue = NULL;
        photoSyncTaskHandle = NULL;
    }
    if (xTaskCreatePinnedToCore(networkTaskCore0, "NetworkTask", 14336, NULL, 1, &networkTaskHandle, 0) != pdPASS) {
        networkTaskHandle = NULL;
    }
    Serial.printf("[HEAP] boot selesai free=%u largest=%u min=%u ble_min_free=%u debug=%d\n",
        (unsigned int)ESP.getFreeHeap(), (unsigned int)ESP.getMaxAllocHeap(), (unsigned int)ESP.getMinFreeHeap(),
        (unsigned int)BLE_INIT_MIN_FREE_HEAP, heapDebugEnabled ? 1 : 0);
    logAuditAsync("SYS_INIT", "SYSTEM");
    clearMainScreenArea();
    
    readNvsSessionMarker();
    bool sessionRestored = sdCardMounted && loadSessionFromSD();
    uint8_t restoredCount = sessionRestored ? (uint8_t)max(0, (int)safetyQueue.topIndex + 1) : 0;
    Serial.printf("[SESSION] Boot: NVS tercatat=%u SD terbaca=%u sd_ok=%d\n",
        (unsigned int)nvsSessionCount, (unsigned int)restoredCount, sdCardMounted ? 1 : 0);
    if (nvsSessionCount > 0 && restoredCount < nvsSessionCount) {
        // Fail-safe: personel tercatat di unit tetapi SD tidak memulihkan semuanya.
        // Jangan mulai sesi baru (relay bisa terbuka saat orang masih di dalam).
        WiFi.setAutoReconnect(true);
        tryConnectBestWifi();
        enterSessionRecoveryLock(!sdCardMounted ? "KARTU SD TIDAK TERBACA" :
            (sessionRestored ? "DATA SESI TIDAK LENGKAP" : "DATA SESI RUSAK / HILANG"),
            nvsSessionCount, restoredCount);
    } else if (sessionRestored) {
        buzzSuccess();
        tryConnectBestWifi();
    } else {
        // Otomatis langsung mencari dan menghubungkan jaringan di latar belakang saat dinyalakan (Non-Blocking)
        WiFi.setAutoReconnect(true);
        tryConnectBestWifi();
        currentState = STATE_WELCOME;
        selectedFooterAction = 1; // Default sorot tombol LANJUT
    }
    loadRefuelState();

    if (xTaskCreatePinnedToCore(geoScanTask, "BLEConfirm", 6144,
            NULL, 1, &geoTaskHandle, 0) != pdPASS) {
        geoTaskHandle = NULL;
    }
    forceFullRedraw = true;
    lastRenderedState = STATE_SYSTEM_ERROR;
    needsRedraw = true;
}

// Jalankan layanan input, tampilan, GPS, dan status.
// Pulihkan jaringan bila NimBLE macet saat init (library menunggu sync tanpa batas waktu).
void serviceBleInitWatchdog() {
    static uint32_t haltedAt = 0;
    if (bleInitInProgress && !bleHalted &&
        uint32_t(millis() - bleInitStartedAt) > BLE_INIT_HANG_MS) {
        TaskHandle_t scanner = geoTaskHandle;
        if (scanner != NULL) {
            geoTaskHandle = NULL;
            vTaskDelete(scanner);
        }
        bleInitInProgress = false;
        bleHalted = true;
        haltedAt = millis();
        // Task yang dihapus masih memegang mutex lama; pakai mutex baru agar HTTPS berjalan lagi.
        SemaphoreHandle_t fresh = xSemaphoreCreateMutex();
        if (fresh) networkIoMutex = fresh;
        Serial.printf("[BLE] Init hung >%lu ms; scanner halted and network lock recovered heap=%u largest=%u\n",
            (unsigned long)BLE_INIT_HANG_MS, (unsigned int)ESP.getFreeHeap(),
            (unsigned int)ESP.getMaxAllocHeap());
        logAuditAsync("BLE_INIT_HUNG", "SYSTEM");
    }
    // Stack BLE hanya pulih lewat restart; lakukan saat tidak ada sesi LOTO aktif.
    if (bleHalted && !isSessionActive && !relayOpen &&
        (networkQueue == NULL || uxQueueMessagesWaiting(networkQueue) == 0) &&
        uint32_t(millis() - haltedAt) > 15000) {
        Serial.println("[BLE] Restarting device to recover BLE stack (no active LOTO session)");
        delay(200);
        ESP.restart();
    }
}

// Baca kartu RFID dan proses tap. Dipanggil di awal dan akhir loop agar tap tidak menunggu layar.
void serviceRfidInput() {
    // Semua layar menerima kartu (refueling di mana saja); processRfidLogic membatasi pengawas/mekanik.
    bool rfidInputEnabled = currentState != STATE_COUNTDOWN && currentState != STATE_MAINTENANCE_DONE;

    // Pembacaan RFID dengan Debounce & Cooldown Anti-Spam
    String authUID = checkRfidSensor();
    if (pendingRfidUid.length() > 0) {
        // Kartu berbeda yang ditempel saat notifikasi: proses langsung tanpa menunggu kartu dilepas.
        authUID = pendingRfidUid;
        pendingRfidUid = "";
        rfidTapArmed = true;
    }
    if (authUID != "") {
        lastRfidFrameMillis = millis();
        if (!rfidTapArmed) return;
        rfidTapArmed = false;
        if (!rfidInputEnabled) {
            // Abaikan tap jika berada di luar menu tapping (misal: di layar Selamat Datang)
            return;
        } else {
            unsigned long now = millis();
            bool sameCard = authUID.equalsIgnoreCase(lastScannedRfidUID);

            // The removal gap blocks repeats; keep only a brief debounce for different cards.
            if (!sameCard && (now - lastScanTime < 100)) {
                return;
            }

            lastScannedRfidUID = authUID;
            lastScanTime = now;

            uint32_t tapStartedAt = millis();
            processRfidLogic(authUID);
            Serial.printf("[RFID] Tap handled uid=%s in %lu ms\n", authUID.c_str(),
                (unsigned long)(millis() - tapStartedAt));
            if (pendingRfidUid.length() == 0) clearRfidBuffer();
        }
    } else if (!rfidTapArmed && millis() - lastRfidFrameMillis >= RFID_REMOVAL_GAP_MS) {
        rfidTapArmed = true;
    }
}

// Pembaruan header tiap detik (jam sesi / lama menyala, baterai, ikon status) dan animasi pengisian baterai.
// Dipanggil dari loop() dan dari layar yang menunggu di tempat (hitung mundur relay, notifikasi kartu), karena
// selama layar itu tampil loop() tidak berjalan dan jam header ikut berhenti lalu meloncat setelahnya.
void serviceHeaderTick() {
    if (millis() - lastClockUpdateMillis >= 1000) {
        lastClockUpdateMillis = millis();
        updateHeaderClock();
        serviceBattery();
        serviceHeapDebug();
        bool wifiNow = WiFi.status() == WL_CONNECTED && WiFi.localIP().toString() != "0.0.0.0";
        bool gpsNow = hasValidGpsFix();
        bool sdNow = sdCardMounted;
        bool bleNow = geoHealthy && (geoCount > 0);
        // Peringatan baterai lemah (<= 20%, tidak sedang mengisi) membuat isi baterai berkedip tiap detik.
        bool batteryBlink = batteryPercent >= 0 && batteryPercent <= 20 && !batteryCharging;
        batteryLowBlinkOn = batteryBlink ? !batteryLowBlinkOn : true;

        static bool lastGpsState = false;
        static bool lastSdState = false;
        static bool lastWifiState = false;
        static bool lastBleState = false;
        static bool lastBleHealthy = false;
        static int lastGeoCount = -1;
        static int lastBatteryPercent = -2;
        static bool lastCharging = false;

        if (gpsNow != lastGpsState || sdNow != lastSdState || wifiNow != lastWifiState || bleNow != lastBleState || geoHealthy != lastBleHealthy || geoCount != lastGeoCount ||
            batteryPercent != lastBatteryPercent || batteryCharging != lastCharging || batteryBlink) {
            lastGpsState = gpsNow; lastSdState = sdNow; lastWifiState = wifiNow; lastBleState = bleNow; lastGeoCount = geoCount;
            lastBleHealthy = geoHealthy;
            lastBatteryPercent = batteryPercent; lastCharging = batteryCharging;
            drawHeaderStatus();
        }
    }

    // Animasi isi baterai saat charger tercolok (gaya charger ponsel): hanya ikon baterai yang digambar ulang.
    static uint32_t lastChargeAnimAt = 0;
    if (batteryCharging) {
        if (millis() - lastChargeAnimAt >= BATTERY_CHARGE_ANIM_MS) {
            lastChargeAnimAt = millis();
            batteryChargeAnimFrame = (batteryChargeAnimFrame + 1) % (BATTERY_CHARGE_ANIM_STEPS + 1);
            drawBatteryIndicator(HEADER_RIGHT_EDGE, batteryPercent, true, false);
            restoreHeaderTextStyle();
        }
    } else {
        batteryChargeAnimFrame = 0;
    }
}

void loop() {
    serviceRfidInput();
    serviceBleInitWatchdog();
    if (!gpsInitStarted) {
        gpsInitStarted = true;
        if (xTaskCreatePinnedToCore(gpsInitTask, "GPSInit", 4096,
                NULL, 1, NULL, 0) != pdPASS) {
            gpsInitStarted = false;
        }
    }
    server.handleClient();
    feedGPS();
    serviceGeofence();
    servicePowerCheckpoint();

    // Auto-Online Recovery: Jika di layar offline tapi jaringan WiFi sudah siap/terhubung, otomatis beralih ke Mode Online
    static unsigned long lastBackendRecoveryAttempt = 0;
    if (currentState == STATE_SERVER_OFFLINE && WiFi.status() == WL_CONNECTED &&
        WiFi.localIP().toString() != "0.0.0.0" && millis() - lastBackendRecoveryAttempt >= 15000) {
        lastBackendRecoveryAttempt = millis();
        buzzSuccess();
        Serial.printf("[WIFI] Wi-Fi sudah terhubung, pulihkan tampilan IP=%s\n", WiFi.localIP().toString().c_str());
        selectedFooterAction = 1;
        currentState = STATE_SHOW_IP;
        logAuditAsync("WIFI_CONNECTED", WiFi.localIP().toString());
        startupSyncPending = true;
        forceFullRedraw = true;
        needsRedraw = true;
    }

    // Reset paksa batal bila waktu habis atau layar sudah berpindah.
    if (forceExitArmed && (currentState != forceExitArmedState ||
            millis() - forceExitArmedAt >= FORCE_EXIT_TIMEOUT_MS)) {
        forceExitArmed = false;
        if (currentState == forceExitArmedState) logAuditAsync("FORCE_EXIT_TIMEOUT", supervisorUID);
        forceFullRedraw = true;
        needsRedraw = true;
    }

    // Terkunci padahal SD terpasang (mis. SD sibuk saat boot): coba muat ulang sesi berkala.
    static unsigned long lastRecoveryRetry = 0;
    if (sessionRecoveryLock && sdCardMounted && millis() - lastRecoveryRetry >= 10000) {
        lastRecoveryRetry = millis();
        retryLockedSessionLoad();
    }

    // Ulangi simpan sesi yang gagal (SD sibuk / memori habis).
    static unsigned long lastSessionSaveRetry = 0;
    if (sessionSavePending && sdCardMounted && millis() - lastSessionSaveRetry >= SESSION_SAVE_RETRY_MS) {
        lastSessionSaveRetry = millis();
        saveSessionToSD();
    }

    static unsigned long lastSdRecheck = 0;
    if (!sdCardMounted && millis() - lastSdRecheck > 30000) {
        lastSdRecheck = millis();
        bool mounted = false;
        if (sdMutex != NULL && takeSd(pdMS_TO_TICKS(500)) == pdTRUE) {
            mounted = initializeSDCard();
            if (mounted) {
                sdCardMounted = true;
            }
            digitalWrite(SD_CS_PIN, HIGH);
            giveSd();
        }
        if (mounted) {
            loadUsersToRAM();
            buzzSuccess();
            retryLockedSessionLoad();
        }
    }
    
    serviceHeaderTick();
    
    static uint32_t lastPhotoRetryAt = 0;
    bool photoScreen = currentState == STATE_SUPERVISOR_VALID ||
        currentState == STATE_MEKANIK_IN || currentState == STATE_ALL_WORKERS_REGISTERED ||
        currentState == STATE_WORKER_DETAIL || currentState == STATE_SPV_OUT_CONFIRM;
    if (photoScreen && !photoAlreadyDrawn &&
        uint32_t(millis() - lastPhotoRetryAt) >= PHOTO_SYNC_RETRY_MS) {
        lastPhotoRetryAt = millis();
        needsRedraw = true;
    }

    if (needsRedraw) {
        drawScreen();
        drawGeofenceWarning();
        geoLastPaint = millis();
    } else if (uint32_t(millis() - geoLastPaint) >= 500) {
        drawGeofenceWarning();
        geoLastPaint = millis();
    }

    // Pembacaan tombol responsif langsung tanpa delay
    static uint8_t activeKeyRegistered = KEY_NONE;
    static unsigned long pressStartTimestamp = 0;
    static bool holdActionExecuted = false;
    uint8_t currentDebouncedKey = getDebouncedKey();
    
    bool hasLongPress = (
        (currentState == STATE_BOOT_IP || currentState == STATE_IDLE) &&
        (currentDebouncedKey == KEY_4 || currentDebouncedKey == KEY_5)
    ) || (currentState == STATE_REGISTER_RFID && currentDebouncedKey == KEY_5)
      || ((currentState == STATE_MEKANIK_OUT || currentState == STATE_WAIT_SPV_OUT) &&
          currentDebouncedKey == KEY_5);

    if (currentDebouncedKey != KEY_NONE) {
        if (activeKeyRegistered == KEY_NONE) {
            activeKeyRegistered = currentDebouncedKey;
            pressStartTimestamp = millis();
            holdActionExecuted = false;

            digitalWrite(PIN_BUZZER, HIGH); delay(15); digitalWrite(PIN_BUZZER, LOW);

            if (!hasLongPress) {
                executeSystemAction(activeKeyRegistered, false);
                holdActionExecuted = true; 
            }
        } else if (activeKeyRegistered == currentDebouncedKey) {
            if (!holdActionExecuted && (millis() - pressStartTimestamp >= 3000)) {
                executeSystemAction(activeKeyRegistered, true);
                holdActionExecuted = true;
            }
        }
    } else {
        if (activeKeyRegistered != KEY_NONE) {
            if (!holdActionExecuted && (millis() - pressStartTimestamp >= 35)) {
                executeSystemAction(activeKeyRegistered, false);
            }
            activeKeyRegistered = KEY_NONE;
            holdActionExecuted = false;
        }
    }
    
    serviceRfidInput();
}

// Susun dua baris status untuk LCD atau telemetri.
void getLcdText(String &lcd0, String &lcd1) {
    lcd0 = "SISTEM READY";
    lcd1 = "TEKAN 1 UTK MULAI";

    if (currentState == STATE_WELCOME) {
        lcd0 = "SELAMAT DATANG";
        lcd1 = "PILIH DAFTAR ATAU LANJUT";
    } else if (currentState == STATE_BOOT_IP) {
        lcd0 = "E-LOTO";
        lcd1 = "MEMULAI SISTEM...";
    } else if (currentState == STATE_SYSTEM_READY || currentState == STATE_SYSTEM_READY_FINAL) {
        lcd0 = "SYSTEM READY";
        lcd1 = "SIAPKAN TALI SLING";
    } else if (currentState == STATE_COUNTDOWN && exitCountdownActive) {
        lcd0 = "PENUTUPAN PROSES";
        lcd1 = "KEMBALI STANDBY";
    } else if (currentState == STATE_CONNECTING) {
        lcd0 = "CONNECTING WIFI";
        lcd1 = WiFi.status() == WL_CONNECTED ? "TERHUBUNG" : "MENCARI SINYAL...";
    } else if (currentState == STATE_SERVER_OFFLINE) {
        lcd0 = "JARINGAN TIDAK DITEMUKAN";
        lcd1 = "WIFI GAGAL TERHUBUNG";
    } else if (currentState == STATE_SHOW_IP) {
        lcd0 = "IP ADDRESS";
        lcd1 = WiFi.localIP().toString();
    } else if (currentState == STATE_WAIT_SPV_IN) {
        lcd0 = isAddingTeam ? "TAMBAH PEKERJAAN" : "TAPPING MASUK";
        lcd1 = "TAP KARTU PENGAWAS";
    } else if (currentState == STATE_MEKANIK_IN) {
        lcd0 = "TAPPING MASUK";
        lcd1 = "TAP KARTU MEKANIK";
    } else if (currentState == STATE_JOB_LIST) {
        lcd0 = "DAFTAR PEKERJAAN";
        lcd1 = String(activeTeamCount()) + " PEKERJAAN AKTIF";
    } else if (currentState == STATE_WAIT_SPV_OUT) {
        lcd0 = "OTORISASI AKHIR";
        lcd1 = "TAP KARTU PENGAWAS";
    } else if (currentState == STATE_MAINTENANCE_DONE) {
        lcd0 = "MAINTENANCE SELESAI";
        lcd1 = "UNIT AMAN DIGUNAKAN";
    } else if (currentState == STATE_SUPERVISOR_VALID) {
        lcd0 = "SUPERVISOR VALID";
        lcd1 = "LANJUTKAN PROSES";
    } else if (currentState == STATE_SET_MEKANIK_COUNT) {
        lcd0 = "JUMLAH MEKANIK";
        lcd1 = String(targetMekanikCount) + " ORANG";
    } else if (currentState == STATE_ALL_WORKERS_REGISTERED) {
        lcd0 = "SEMUA MEKANIK MASUK";
        lcd1 = "SIAP MEMULAI PEKERJAAN";
    } else if (currentState == STATE_WORKER_LIST) {
        lcd0 = "DAFTAR PERSONAL";
        lcd1 = "PILIH ATAU LANJUT";
    } else if (currentState == STATE_WORKER_DETAIL) {
        lcd0 = "DETAIL PERSONEL";
        lcd1 = "TEKAN OK UNTUK LANJUT";
    } else if (currentState == STATE_MENU) {
        lcd0 = "PILIHAN MENU LOTO";
        lcd1 = "TEKAN OK UNTUK MEMILIH";
    } else if (currentState == STATE_MEKANIK_OUT) {
        lcd0 = "TAPPING KELUAR";
        lcd1 = "TAP KARTU MEKANIK";
    } else if (currentState == STATE_SPV_OUT_CONFIRM) {
        lcd0 = "SUPERVISOR VALID";
        lcd1 = "KONFIRMASI SELESAI";
    } else if (currentState == STATE_REGISTER_RFID) {
        lcd0 = "MODE REGISTRASI";
        lcd1 = "TAP KARTU RFID";
    } else if (currentState == STATE_UNLOCKING) {
        lcd0 = "MEMBUKA GEMBOK...";
        lcd1 = "LEPASKAN TALI SLING LOTO";
    } else if (currentState == STATE_SESSION_LOCKED) {
        lcd0 = "SESI TERKUNCI";
        lcd1 = "TAP KARTU PENGAWAS";
    }   
}
