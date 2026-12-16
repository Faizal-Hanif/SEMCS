#include <PZEM004Tv30.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <ArduinoOTA.h>
#include <Preferences.h>
#include <time.h>
#include <sys/time.h>
#include <esp_task_wdt.h>
#include <Firebase_ESP_Client.h>
#include "addons/TokenHelper.h"
#include "secrets.h"

#define FIRMWARE_VERSI "2.1.0"

// ============================================================
// PZEM-004T
// ============================================================
// Bus 2 (Serial2): PZEM TX -> ESP32 GPIO16, PZEM RX -> ESP32 GPIO17
// Bus 1 (Serial1): PZEM TX -> ESP32 GPIO18, PZEM RX -> ESP32 GPIO19
// PZEM addresses are not hardcoded: every bus is scanned at startup.

// Startup scan range. Each empty address costs ~0.1-0.2 s per bus, so keep the
// range small; use the 'f' command for a full 0x01-0xF7 scan.
#define SCAN_ADDR_MIN 0x01
#define SCAN_ADDR_MAX 0x04  // only 0x01-0x04 map to Kamar 1-4
#define FULL_SCAN_ADDR_MAX 0xF7

// 0xF8 = general/broadcast address, every PZEM answers it.
// Only valid when exactly ONE PZEM is connected to that bus.
#define PZEM_GENERAL_ADDR 0xF8

#define MAX_PZEM 8
#define READ_INTERVAL_MS 2000
#define RESCAN_INTERVAL_MS 30000  // retry scan while no PZEM is found
#define RESCAN_HILANG_MS 120000   // coba lagi kamar yang hilang saat scan (v2.0.2)
#define SCAN_PERCOBAAN 3          // percobaan per alamat saat scan

struct Bus {
  HardwareSerial *port;
  int rxPin;
  int txPin;
  const char *name;
};

Bus buses[] = {
  {&Serial2, 16, 17, "Bus 2"},
  {&Serial1, 18, 19, "Bus 1"},
};
const int JUMLAH_BUS = sizeof(buses) / sizeof(buses[0]);

struct PzemData {
  float voltage;
  float current;
  float power;
  float energy;
  float frequency;
  float pf;
  bool valid;
};

struct PzemDevice {
  PZEM004Tv30 *pzem;
  const Bus *bus;
  uint8_t addr;
  PzemData data;  // latest reading, usable elsewhere (relay logic, display, etc.)
};

PzemDevice devices[MAX_PZEM];
int jumlahPzem = 0;

// ============================================================
// Relay 4 channel 30 A (SLA-05VDC-SL-C), jumper S1-S4 = HIGH
// ============================================================
//   CH1 -> GPIO27 (Kamar 1), CH2 -> GPIO26 (Kamar 2)
//   CH3 -> GPIO25 (Kamar 3), CH4 -> GPIO33 (Kamar 4)
// Kamar disambung lewat COM-NC:
//   relay LEPAS (pin LOW)  -> COM-NC tersambung -> listrik kamar NYALA
//   relay AKTIF (pin HIGH) -> COM-NC terputus   -> listrik kamar PUTUS

// Jumper modul di HIGH: pin HIGH = relay aktif.
#define RELAY_ACTIVE_LOW false

const int relayPins[] = {27, 26, 25, 33};
const int JUMLAH_RELAY = sizeof(relayPins) / sizeof(relayPins[0]);
bool relayAktif[JUMLAH_RELAY];

// ============================================================
// Ambang daya (threshold) per kamar
// ============================================================
// Daya kamar melebihi ambang selama AMBANG_DURASI_MS berturut-turut
// -> relay AKTIF (listrik kamar PUTUS). Nyalakan lagi lewat dashboard.
// ambang <= 0 berarti nonaktif. Nilai disimpan di NVS agar tetap berlaku
// walau ESP32 restart tanpa internet.
#define AMBANG_DURASI_MS 10000

float ambangWatt[JUMLAH_RELAY];
unsigned long lewatAmbangSejak[JUMLAH_RELAY];

// ============================================================
// Penyimpanan NVS (Preferences)
// ============================================================
// "relay"  : bitmask relay aktif, dipulihkan saat boot supaya restart
//            tidak menyalakan kamar yang sengaja diputus pemilik
// "ambang" : 4 float ambang daya
// "alasan" : alasan restart terakhir yang diminta firmware sendiri
// "boot"   : hitungan boot
Preferences prefs;
uint32_t bootCount = 0;
String alasanRestartTerakhir;

// ============================================================
// Firebase Realtime Database
// ============================================================
// /semcs/kamar/k1..k4           : data PZEM live (ditulis ESP32), 0x0N = Kamar N
// /semcs/kendali/listrik/k1..k4 : true = listrik NYALA (dashboard & ESP32)
// /semcs/kendali/ambang/k1..k4  : ambang daya watt, 0 = nonaktif (dashboard)
// /semcs/riwayat/kN/YYYYMMDDHH  : snapshot tiap jam (ditulis ESP32)
// /semcs/log/{push}             : catatan perubahan relay (ditulis ESP32)
// /semcs/perangkat              : status ESP32 (terakhirOnline, ip, versi, ...)

#define WIFI_PORTAL_TIMEOUT_S 300
#define WIFI_RETRY_INTERVAL_MS 15000

WiFiManager wm;

#define FB_ROOT "/semcs"
#define FIREBASE_PUSH_INTERVAL_MS 5000
#define FIREBASE_RETRY_INTERVAL_MS 15000

FirebaseData fbdo;
FirebaseData fbStream;
FirebaseAuth fbAuth;
FirebaseConfig fbConfig;
bool streamAktif = false;
unsigned long lastKirimOk = 0;  // millis() of the last successful data upload
String errorKirimTerakhir = "-";

// Stream callback runs in another task: only set flags here, apply in loop()
volatile bool perintahCloudAda[JUMLAH_RELAY];
volatile bool perintahCloudListrik[JUMLAH_RELAY];
volatile bool perintahAmbangAda[JUMLAH_RELAY];
volatile float perintahAmbangNilai[JUMLAH_RELAY];

volatile bool perluKirimListrik = false;  // relay changed locally -> sync to Firebase

// Jadwal harian per kamar (v2.1.0): /semcs/kendali/jadwal/kN {aktif, mati:"HH:MM", nyala:"HH:MM"}
// mati/nyala disimpan sebagai menit sejak 00:00 WIB, -1 = tidak diatur.
struct Jadwal {
  bool aktif;
  int16_t mati;
  int16_t nyala;
};
Jadwal jadwal[JUMLAH_RELAY];
volatile bool perluMuatJadwal = false;  // stream: /kendali/jadwal berubah -> muat ulang di loop()
int menitJadwalTerakhir = -1;

// ============================================================
// Self-heal / watchdog
// ============================================================
// Task watchdog: loop() wajib lapor tiap < WDT_TIMEOUT_MS, kalau tidak
// ESP32 reset sendiri (hang di library / stack WiFi).
// Self-heal: kondisi "tersambung tapi tidak bisa kirim" lebih dari batas
// waktu -> restart terkontrol (relay dipulihkan dari NVS).
#define WDT_TIMEOUT_MS 60000
#define KIRIM_MACET_MAX_MS (3UL * 60 * 1000)      // WiFi OK, Firebase ready, tapi kirim gagal terus
#define LOGIN_MACET_MAX_MS (10UL * 60 * 1000)     // WiFi OK tapi Firebase tidak pernah ready
#define WIFI_PUTUS_MAX_MS (15UL * 60 * 1000)      // WiFi putus terus tanpa portal setup

// ============================================================
// Waktu (NTP) & riwayat per jam
// ============================================================
#define NTP_GMT_OFFSET_S (7 * 3600)  // WIB
#define WAKTU_VALID_MIN 1700000000   // epoch 2023-11; di bawah ini jam belum sinkron

struct AkumJam {
  double jumlahDaya;
  float dayaMaks;
  uint32_t sampel;
};
AkumJam akum[JUMLAH_RELAY];
int jamTerakhir = -1;
struct RiwayatTertunda {
  bool ada;
  char kunci[12];
  float energi, dayaRata, dayaMaks;
  uint32_t sampel;
};
RiwayatTertunda riwayatTertunda[JUMLAH_RELAY];
bool adaRiwayatTertunda = false;  // minimal satu kamar belum terkirim

// ============================================================
// Log perubahan relay (antrian kecil, dikirim saat Firebase siap)
// ============================================================
struct LogEntri {
  uint8_t kamar;      // 1..4
  bool listrik;       // kondisi listrik sesudah perubahan
  const char *sumber; // "dashboard", "ambang", "jadwal", "serial"
  float daya;
  float ambang;
  double eksekusiMs;  // epoch ms (NTP) saat relay digerakkan, 0 bila jam belum sinkron (uji latensi)
};
#define LOG_MAX 8
LogEntri logAntrian[LOG_MAX];
int logJumlah = 0;

// OTA
bool otaBerjalan = false;
bool otaSiap = false;

// ============================================================
// Helper waktu
// ============================================================

bool waktuValid() {
  return time(nullptr) > WAKTU_VALID_MIN;
}

String waktuLokal() {
  if (!waktuValid()) return "(belum sinkron)";
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
  return String(buf);
}

// ============================================================
// NVS functions
// ============================================================

void simpanRelayKeNvs() {
  uint8_t mask = 0;
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    if (relayAktif[i]) mask |= (1 << i);
  }
  prefs.putUChar("relay", mask);
}

void simpanAmbangKeNvs() {
  prefs.putBytes("ambang", ambangWatt, sizeof(ambangWatt));
}

void muatDariNvs() {
  prefs.begin("semcs", false);
  bootCount = prefs.getUInt("boot", 0) + 1;
  prefs.putUInt("boot", bootCount);
  alasanRestartTerakhir = prefs.getString("alasan", "-");
  prefs.putString("alasan", "-");

  uint8_t mask = prefs.getUChar("relay", 0);
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    relayAktif[i] = mask & (1 << i);
  }

  if (prefs.getBytesLength("ambang") == sizeof(ambangWatt)) {
    prefs.getBytes("ambang", ambangWatt, sizeof(ambangWatt));
  } else {
    for (int i = 0; i < JUMLAH_RELAY; i++) ambangWatt[i] = 0;
  }

  if (prefs.getBytesLength("jadwal") == sizeof(jadwal)) {
    prefs.getBytes("jadwal", jadwal, sizeof(jadwal));
  } else {
    for (int i = 0; i < JUMLAH_RELAY; i++) jadwal[i] = {false, -1, -1};
  }
}

// Epoch dalam milidetik dari jam NTP; 0 bila belum sinkron
double epochMs() {
  if (!waktuValid()) return 0;
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (double)tv.tv_sec * 1000.0 + tv.tv_usec / 1000.0;
}

void restartTerkontrol(const char *alasan) {
  Serial.printf("\n!!! RESTART: %s\n", alasan);
  prefs.putString("alasan", alasan);
  simpanRelayKeNvs();
  delay(200);
  ESP.restart();
}

// ============================================================
// PZEM functions
// ============================================================

// Coba hubungi PZEM di satu alamat beberapa kali. Satu balasan yang hilang saat
// boot dulu membuat kamar itu offline sampai restart berikutnya (v2.0.2).
// Jeda > 200 ms agar pustaka benar-benar mengirim ulang (cache UPDATE_TIME).
PZEM004Tv30 *cobaPzem(Bus &bus, uint8_t addr, int percobaan) {
  PZEM004Tv30 *pzem = new PZEM004Tv30(*bus.port, bus.rxPin, bus.txPin, addr);
  for (int n = 0; n < percobaan; n++) {
    while (bus.port->available()) bus.port->read();
    if (!isnan(pzem->voltage())) return pzem;
    delay(250);
  }
  delete pzem;
  return nullptr;
}

bool adaPzemAlamat(uint8_t addr) {
  for (int i = 0; i < jumlahPzem; i++) {
    if (devices[i].addr == addr) return true;
  }
  return false;
}

// Cari lagi alamat kamar yang belum ada di daftar, tanpa mengganggu yang sudah ada.
void scanKamarHilang() {
  for (int addr = 1; addr <= JUMLAH_RELAY; addr++) {
    if (adaPzemAlamat(addr) || jumlahPzem >= MAX_PZEM) continue;
    for (int b = 0; b < JUMLAH_BUS; b++) {
      esp_task_wdt_reset();
      PZEM004Tv30 *pzem = cobaPzem(buses[b], addr, 2);
      if (pzem == nullptr) continue;
      devices[jumlahPzem] = {pzem, &buses[b], (uint8_t)addr, {}};
      jumlahPzem++;
      Serial.println("Kamar " + String(addr) + " ditemukan lagi di " + buses[b].name);
      break;
    }
  }
}

void scanSemuaBus(int addrMax) {
  for (int i = 0; i < jumlahPzem; i++) {
    delete devices[i].pzem;
  }
  jumlahPzem = 0;

  for (int b = 0; b < JUMLAH_BUS; b++) {
    Bus &bus = buses[b];
    Serial.printf("Scan %s (alamat 0x%02X - 0x%02X)...\n", bus.name, SCAN_ADDR_MIN, addrMax);

    for (int addr = SCAN_ADDR_MIN; addr <= addrMax; addr++) {
      esp_task_wdt_reset();  // full scan takes ~1 minute
      PZEM004Tv30 *pzem = cobaPzem(bus, addr, addr <= SCAN_ADDR_MAX ? SCAN_PERCOBAAN : 1);
      if (pzem == nullptr) continue;

      if (jumlahPzem >= MAX_PZEM) {
        Serial.printf("  PZEM 0x%02X dilewati, MAX_PZEM (%d) penuh\n", addr, MAX_PZEM);
        delete pzem;
        continue;
      }

      devices[jumlahPzem] = {pzem, &bus, (uint8_t)addr, {}};
      jumlahPzem++;
      Serial.printf("  Ditemukan PZEM di 0x%02X\n", addr);
    }
  }

  Serial.printf("Total %d PZEM ditemukan\n\n", jumlahPzem);
}

// Read the address of the single PZEM on each bus via the general address
void cekAlamatTiapBus() {
  Serial.println("\n--- Cek alamat (hanya valid jika 1 PZEM per bus) ---");
  for (int b = 0; b < JUMLAH_BUS; b++) {
    Bus &bus = buses[b];
    PZEM004Tv30 pzem(*bus.port, bus.rxPin, bus.txPin, PZEM_GENERAL_ADDR);
    uint8_t addr = pzem.readAddress(true);  // true = read from device, not cache
    Serial.printf("%s: alamat PZEM 0x%02X%s\n", bus.name, addr,
                  addr == 0 ? " (tidak ada jawaban)" : "");
  }
  Serial.println();
}

PzemData bacaPzem(PZEM004Tv30 &pzem) {
  PzemData d;
  d.voltage   = pzem.voltage();
  d.current   = pzem.current();
  d.power     = pzem.power();
  d.energy    = pzem.energy();
  d.frequency = pzem.frequency();
  d.pf        = pzem.pf();
  d.valid = !(isnan(d.voltage) || isnan(d.current) || isnan(d.power) ||
              isnan(d.energy) || isnan(d.frequency) || isnan(d.pf));
  return d;
}

// PZEM alamat 0x0N = Kamar N. nullptr jika tidak ada / belum terbaca valid.
const PzemDevice *pzemKamar(int kamar) {
  for (int i = 0; i < jumlahPzem; i++) {
    if (devices[i].addr == kamar && devices[i].data.valid) return &devices[i];
  }
  return nullptr;
}

void printPzem(const PzemDevice &dev) {
  Serial.printf("=== %s - PZEM 0x%02X ===\n", dev.bus->name, dev.addr);

  if (!dev.data.valid) {
    Serial.println("Gagal membaca data dari PZEM");
    return;
  }

  Serial.printf("Tegangan : %.1f V\n", dev.data.voltage);
  Serial.printf("Arus     : %.3f A\n", dev.data.current);
  Serial.printf("Daya     : %.1f W\n", dev.data.power);
  Serial.printf("Energi   : %.3f kWh\n", dev.data.energy);
  Serial.printf("Frekuensi: %.1f Hz\n", dev.data.frequency);
  Serial.printf("PF       : %.2f\n", dev.data.pf);
}

void tugasPzem() {
  static unsigned long lastRead = 0;
  static unsigned long lastScan = 0;

  if (jumlahPzem == 0) {
    // A rescan blocks for seconds, which freezes the WiFi setup portal
    if (wm.getConfigPortalActive()) return;

    if (millis() - lastScan >= RESCAN_INTERVAL_MS) {
      lastScan = millis();
      Serial.println("Tidak ada PZEM, scan ulang...");
      scanSemuaBus(SCAN_ADDR_MAX);
    }
    return;
  }

  // Kamar yang terlewat saat scan dicoba lagi berkala (v2.0.2)
  static unsigned long lastScanHilang = 0;
  if (jumlahPzem < JUMLAH_RELAY && !wm.getConfigPortalActive() &&
      millis() - lastScanHilang >= RESCAN_HILANG_MS) {
    lastScanHilang = millis();
    scanKamarHilang();
  }

  if (millis() - lastRead < READ_INTERVAL_MS) return;
  lastRead = millis();

  for (int i = 0; i < jumlahPzem; i++) {
    // Buang sisa balasan lama di buffer RX. Dua PZEM berbagi satu bus; bila satu
    // balasan datang terlambat (> timeout pustaka), balasan itu terbaca sebagai
    // jawaban PZEM berikutnya dan data kamar tertukar terus-menerus (v2.0.1).
    while (devices[i].bus->port->available()) devices[i].bus->port->read();
    devices[i].data = bacaPzem(*devices[i].pzem);
    printPzem(devices[i]);
    delay(50);
  }
  Serial.println();

  akumulasiRiwayat();
  cekAmbang();
  cekJadwal();
}

// ============================================================
// Relay functions
// ============================================================

void setRelay(int i, bool aktif) {
  relayAktif[i] = aktif;
  digitalWrite(relayPins[i], (aktif ^ RELAY_ACTIVE_LOW) ? HIGH : LOW);
  Serial.printf("CH%d (GPIO%d): relay %s -> listrik Kamar %d %s\n",
                i + 1, relayPins[i],
                aktif ? "AKTIF" : "LEPAS",
                i + 1,
                aktif ? "PUTUS" : "NYALA");
  lewatAmbangSejak[i] = 0;
}

void setSemua(bool aktif) {
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    setRelay(i, aktif);
  }
}

void tesRelayBerurutan() {
  Serial.println("\n--- Tes relay berurutan ---");
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    setRelay(i, true);
    delay(1000);
    esp_task_wdt_reset();
    setRelay(i, false);
    delay(500);
  }

  Serial.println("--- Semua relay AKTIF ---");
  setSemua(true);
  delay(2000);
  esp_task_wdt_reset();
  Serial.println("--- Semua relay LEPAS ---");
  setSemua(false);
  Serial.println();
}

// Perubahan relay yang disengaja (bukan tes): simpan ke NVS, sinkron, catat log
void ubahListrik(int i, bool nyala, const char *sumber) {
  bool aktif = !nyala;  // listrik NYALA = relay LEPAS
  if (aktif == relayAktif[i]) return;

  Serial.printf("[%s] ", sumber);
  setRelay(i, aktif);
  simpanRelayKeNvs();
  perluKirimListrik = true;

  const PzemDevice *dev = pzemKamar(i + 1);
  if (logJumlah < LOG_MAX) {
    logAntrian[logJumlah++] = {(uint8_t)(i + 1), nyala, sumber,
                               dev ? dev->data.power : 0, ambangWatt[i], epochMs()};
  }
}

// ============================================================
// Ambang daya (threshold)
// ============================================================

void cekAmbang() {
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    const PzemDevice *dev = pzemKamar(i + 1);
    if (dev == nullptr || ambangWatt[i] <= 0 || relayAktif[i]) {
      lewatAmbangSejak[i] = 0;
      continue;
    }

    if (dev->data.power <= ambangWatt[i]) {
      lewatAmbangSejak[i] = 0;
      continue;
    }

    if (lewatAmbangSejak[i] == 0) {
      lewatAmbangSejak[i] = millis();
      Serial.printf("Kamar %d: daya %.1f W > ambang %.0f W, hitung mundur %d detik\n",
                    i + 1, dev->data.power, ambangWatt[i], AMBANG_DURASI_MS / 1000);
    } else if (millis() - lewatAmbangSejak[i] >= AMBANG_DURASI_MS) {
      Serial.printf("Kamar %d: daya %.1f W melebihi ambang %.0f W selama %d detik\n",
                    i + 1, dev->data.power, ambangWatt[i], AMBANG_DURASI_MS / 1000);
      ubahListrik(i, false, "ambang");
    }
  }
}

void terapkanAmbangCloud() {
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    if (!perintahAmbangAda[i]) continue;
    perintahAmbangAda[i] = false;

    float nilai = perintahAmbangNilai[i];
    if (nilai < 0) nilai = 0;
    if (nilai == ambangWatt[i]) continue;

    ambangWatt[i] = nilai;
    lewatAmbangSejak[i] = 0;
    simpanAmbangKeNvs();
    if (nilai > 0) {
      Serial.printf("[Dashboard] Ambang Kamar %d: %.0f W\n", i + 1, nilai);
    } else {
      Serial.printf("[Dashboard] Ambang Kamar %d: nonaktif\n", i + 1);
    }
  }
}

// ============================================================
// Riwayat per jam
// ============================================================

// Dipanggil tiap pembacaan PZEM: rata-rata & puncak daya per kamar,
// dan saat jam berganti siapkan snapshot untuk jam yang baru lewat.
void akumulasiRiwayat() {
  if (!waktuValid()) return;

  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);

  if (jamTerakhir == -1) {
    jamTerakhir = t.tm_hour;  // boot di tengah jam: mulai akumulasi dari sini
  } else if (t.tm_hour != jamTerakhir) {
    jamTerakhir = t.tm_hour;
    siapkanRiwayat(now);
  }

  for (int i = 0; i < JUMLAH_RELAY; i++) {
    const PzemDevice *dev = pzemKamar(i + 1);
    if (dev == nullptr) continue;
    akum[i].jumlahDaya += dev->data.power;
    akum[i].sampel++;
    if (dev->data.power > akum[i].dayaMaks) akum[i].dayaMaks = dev->data.power;
  }
}

// Snapshot jam yang baru selesai. Kunci = jam yang berakhir (YYYYMMDDHH);
// "energi" = kWh PZEM di akhir jam itu, selisih antar kunci = konsumsi per jam.
void siapkanRiwayat(time_t now) {
  time_t jamLalu = now - 3600;
  struct tm t;
  localtime_r(&jamLalu, &t);
  char kunci[12];
  strftime(kunci, sizeof(kunci), "%Y%m%d%H", &t);

  if (adaRiwayatTertunda) {
    Serial.println("Riwayat jam sebelumnya belum terkirim, ditimpa");
  }
  adaRiwayatTertunda = false;

  for (int i = 0; i < JUMLAH_RELAY; i++) {
    const PzemDevice *dev = pzemKamar(i + 1);
    RiwayatTertunda &r = riwayatTertunda[i];
    r.ada = false;
    if (dev != nullptr && akum[i].sampel > 0) {
      strlcpy(r.kunci, kunci, sizeof(r.kunci));
      r.energi = dev->data.energy;
      r.dayaRata = (float)(akum[i].jumlahDaya / akum[i].sampel);
      r.dayaMaks = akum[i].dayaMaks;
      r.sampel = akum[i].sampel;
      r.ada = true;
      adaRiwayatTertunda = true;
    }
    akum[i] = {0, 0, 0};
  }

  if (adaRiwayatTertunda) Serial.printf("Riwayat jam %s siap dikirim\n", kunci);
}

// Satu PUT per kamar ke /riwayat/kN/<jam>. Versi lama memakai satu PATCH di
// /riwayat, tetapi PATCH mengganti seluruh anak kN sehingga jam-jam sebelumnya
// ikut terhapus dan hanya jam terakhir yang tersisa (v2.0.1).
void kirimRiwayat() {
  bool sisa = false;
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    RiwayatTertunda &r = riwayatTertunda[i];
    if (!r.ada) continue;
    FirebaseJson json;
    json.set("energi", r.energi);
    json.set("dayaRata", r.dayaRata);
    json.set("dayaMaks", r.dayaMaks);
    json.set("sampel", (int)r.sampel);
    String path = String(FB_ROOT "/riwayat/k") + String(i + 1) + "/" + r.kunci;
    if (Firebase.RTDB.setJSON(&fbdo, path.c_str(), &json)) {
      r.ada = false;
      Serial.printf("Riwayat k%d jam %s terkirim\n", i + 1, r.kunci);
    } else {
      sisa = true;
      Serial.printf("Gagal kirim riwayat k%d: %s\n", i + 1, fbdo.errorReason().c_str());
    }
  }
  adaRiwayatTertunda = sisa;
}

// ============================================================
// WiFi functions (WiFiManager)
// ============================================================
// Tanpa WiFi tersimpan / gagal tersambung, ESP32 membuka hotspot setup.
// Sambungkan HP ke hotspot itu, lalu pilih WiFi di halaman 192.168.4.1.

void printInfoPortal() {
  Serial.printf("Portal WiFi aktif: sambungkan HP ke hotspot \"%s\" (password \"%s\"),\n",
                WIFI_SETUP_AP_NAME, WIFI_SETUP_AP_PASSWORD);
  Serial.printf("lalu buka http://192.168.4.1 (portal tutup otomatis setelah %d detik)\n",
                WIFI_PORTAL_TIMEOUT_S);
}

void mulaiWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(OTA_HOSTNAME);
  wm.setConfigPortalBlocking(false);  // PZEM & relay keep running while portal is open
  wm.setConfigPortalTimeout(WIFI_PORTAL_TIMEOUT_S);
  wm.setConnectTimeout(20);

  Serial.println("Menyambung ke WiFi tersimpan...");
  if (!wm.autoConnect(WIFI_SETUP_AP_NAME, WIFI_SETUP_AP_PASSWORD)) {
    printInfoPortal();
  }
}

void bukaPortalWiFi() {
  if (wm.getConfigPortalActive()) {
    Serial.println("Portal WiFi sudah aktif");
    return;
  }
  wm.startConfigPortal(WIFI_SETUP_AP_NAME, WIFI_SETUP_AP_PASSWORD);
  printInfoPortal();
}

void lupakanWiFi() {
  Serial.println("Menghapus WiFi tersimpan, ESP32 restart...");
  wm.resetSettings();
  delay(500);
  ESP.restart();
}

void infoKoneksi() {
  Serial.println("\n--- Info koneksi ---");
  Serial.printf("Firmware      : v%s, boot ke-%u, restart terakhir: %s\n",
                FIRMWARE_VERSI, bootCount, alasanRestartTerakhir.c_str());
  Serial.printf("Waktu         : %s\n", waktuLokal().c_str());
  Serial.printf("Portal setup  : %s\n", wm.getConfigPortalActive() ? "AKTIF (hotspot " WIFI_SETUP_AP_NAME ")" : "tidak aktif");
  Serial.printf("WiFi tersimpan: %s\n", wm.getWiFiIsSaved() ? wm.getWiFiSSID().c_str() : "(belum ada)");

  for (int i = 0; i < JUMLAH_RELAY; i++) {
    if (ambangWatt[i] > 0) {
      Serial.printf("Kamar %d       : listrik %s, ambang %.0f W\n", i + 1,
                    relayAktif[i] ? "PUTUS" : "NYALA", ambangWatt[i]);
    } else {
      Serial.printf("Kamar %d       : listrik %s, ambang nonaktif\n", i + 1,
                    relayAktif[i] ? "PUTUS" : "NYALA");
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("WiFi          : TIDAK tersambung (status %d)\n\n", WiFi.status());
    return;
  }

  Serial.printf("WiFi          : tersambung ke \"%s\", sinyal %d dBm\n", WiFi.SSID().c_str(), WiFi.RSSI());
  Serial.printf("IP / gateway  : %s / %s\n", WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str());
  Serial.printf("OTA           : %s (host %s.local)\n", otaSiap ? "siap" : "belum siap", OTA_HOSTNAME);

  IPAddress ip;
  bool dnsOk = WiFi.hostByName("identitytoolkit.googleapis.com", ip);
  Serial.printf("DNS Google    : %s\n", dnsOk ? ip.toString().c_str() : "GAGAL (tidak ada internet / DNS)");

  if (dnsOk) {
    WiFiClient client;
    bool tcpOk = client.connect(ip, 443, 5000);
    client.stop();
    Serial.printf("Akses internet: %s\n", tcpOk ? "OK" : "GAGAL (koneksi ke server diblokir)");
  }

  Serial.printf("Firebase      : stream %s, token %s\n",
                streamAktif ? "aktif" : "belum aktif",
                !streamAktif ? "-" : Firebase.ready() ? "OK" : "belum siap");
  if (lastKirimOk == 0) {
    Serial.println("Kirim data    : belum pernah berhasil");
  } else {
    Serial.printf("Kirim data    : terakhir berhasil %lu detik lalu\n", (millis() - lastKirimOk) / 1000);
  }
  Serial.printf("Error terakhir: %s\n", errorKirimTerakhir.c_str());
  Serial.printf("Riwayat       : %s, log antre %d\n",
                adaRiwayatTertunda ? "ada yang belum terkirim" : "tidak ada tunggakan", logJumlah);
  Serial.printf("Free heap     : %u byte\n\n", ESP.getFreeHeap());
}

void tugasWiFi() {
  static unsigned long lastRetry = 0;
  static unsigned long putusSejak = 0;

  wm.process();

  if (WiFi.status() == WL_CONNECTED) {
    putusSejak = 0;
    if (!otaSiap) mulaiOTA();
    ArduinoOTA.handle();
    return;
  }

  if (wm.getConfigPortalActive()) {
    putusSejak = 0;
    return;
  }

  // Saved WiFi temporarily down (e.g. router restart): keep retrying
  if (millis() - lastRetry >= WIFI_RETRY_INTERVAL_MS) {
    lastRetry = millis();
    WiFi.reconnect();
  }

  // Terlalu lama putus padahal WiFi tersimpan: kemungkinan stack WiFi macet
  if (putusSejak == 0) putusSejak = millis();
  if (wm.getWiFiIsSaved() && millis() - putusSejak >= WIFI_PUTUS_MAX_MS) {
    restartTerkontrol("WiFi putus > 15 menit");
  }
}

// ============================================================
// OTA (update firmware lewat WiFi, tanpa buka box)
// ============================================================
// Arduino IDE: Tools -> Port -> pilih "semcs at <ip>" (Network port),
// lalu Upload seperti biasa; masukkan OTA_PASSWORD saat diminta.
// Butuh partisi dengan OTA, mis. "No FS 4MB (2MB APP x2)".

void mulaiOTA() {
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);

  ArduinoOTA.onStart([]() {
    otaBerjalan = true;
    simpanRelayKeNvs();
    Serial.println("\nOTA mulai, relay tetap di kondisi terakhir...");
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    esp_task_wdt_reset();  // handle() blocks during upload
    static unsigned int lastPct = 100;
    unsigned int pct = progress * 100 / total;
    if (pct != lastPct && pct % 10 == 0) {
      lastPct = pct;
      Serial.printf("OTA %u%%\n", pct);
    }
  });
  ArduinoOTA.onEnd([]() {
    Serial.println("OTA selesai, restart...");
    prefs.putString("alasan", "update OTA");
  });
  ArduinoOTA.onError([](ota_error_t err) {
    otaBerjalan = false;
    Serial.printf("OTA gagal, kode %u\n", err);
  });

  ArduinoOTA.begin();
  otaSiap = true;
  Serial.printf("OTA siap: host %s.local, IP %s\n", OTA_HOSTNAME, WiFi.localIP().toString().c_str());
}

// ============================================================
// Firebase functions
// ============================================================

// Quieter than TokenHelper's callback: only report login success / errors
void tokenCallback(TokenInfo info) {
  if (info.status == token_status_ready) {
    Serial.println("Firebase login berhasil");
  } else if (info.status == token_status_error) {
    Serial.printf("Firebase login gagal (%d): %s\n", info.error.code, info.error.message.c_str());
  }
}

void mulaiFirebase() {
  fbConfig.api_key = FIREBASE_API_KEY;
  fbConfig.database_url = FIREBASE_DATABASE_URL;
  fbAuth.user.email = FIREBASE_USER_EMAIL;
  fbAuth.user.password = FIREBASE_USER_PASSWORD;
  fbConfig.token_status_callback = tokenCallback;

  Firebase.reconnectWiFi(false);  // reconnect handled by tugasWiFi()
  Firebase.begin(&fbConfig, &fbAuth);
}

bool tipeAngka(const String &tipe) {
  return tipe == "int" || tipe == "float" || tipe == "double";
}

// json berisi {k1:..., k4:...} untuk listrik (bool) atau ambang (angka)
void ambilDariJson(FirebaseJson *json, const String &prefix, bool untukListrik) {
  FirebaseJsonData hasil;
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    String key = prefix + "k" + String(i + 1);
    if (!json->get(hasil, key)) continue;

    if (untukListrik && hasil.type == "boolean") {
      perintahCloudListrik[i] = hasil.boolValue;
      perintahCloudAda[i] = true;
    } else if (!untukListrik && tipeAngka(hasil.type)) {
      perintahAmbangNilai[i] = (float)hasil.doubleValue;
      perintahAmbangAda[i] = true;
    }
  }
}

// ============================================================
// Jadwal harian (v2.1.0)
// ============================================================

// "HH:MM" -> menit sejak 00:00, -1 bila tidak valid
int16_t parseJam(const String &s) {
  int p = s.indexOf(':');
  if (p < 1) return -1;
  int h = s.substring(0, p).toInt();
  int m = s.substring(p + 1).toInt();
  if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return (int16_t)(h * 60 + m);
}

// Baca /semcs/kendali/jadwal sekali, simpan ke RAM + NVS
void muatJadwal() {
  perluMuatJadwal = false;
  if (!Firebase.RTDB.getJSON(&fbdo, FB_ROOT "/kendali/jadwal")) {
    Serial.println("Gagal muat jadwal: " + fbdo.errorReason());
    return;
  }
  FirebaseJson &json = fbdo.jsonObject();
  FirebaseJsonData d;
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    String k = "k" + String(i + 1) + "/";
    Jadwal j = {false, -1, -1};
    if (json.get(d, k + "aktif") && d.type == "boolean") j.aktif = d.boolValue;
    if (json.get(d, k + "mati") && d.type == "string") j.mati = parseJam(d.stringValue);
    if (json.get(d, k + "nyala") && d.type == "string") j.nyala = parseJam(d.stringValue);
    jadwal[i] = j;
    Serial.println("Jadwal Kamar " + String(i + 1) + ": " + (j.aktif ? "aktif" : "nonaktif") +
                   ", mati " + String(j.mati) + ", nyala " + String(j.nyala) + " (menit)");
  }
  prefs.putBytes("jadwal", jadwal, sizeof(jadwal));
}

// Tiap pergantian menit: cocokkan jam sekarang dengan jadwal tiap kamar
void cekJadwal() {
  if (!waktuValid()) return;
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  int menit = t.tm_hour * 60 + t.tm_min;
  if (menit == menitJadwalTerakhir) return;
  menitJadwalTerakhir = menit;

  for (int i = 0; i < JUMLAH_RELAY; i++) {
    const Jadwal &j = jadwal[i];
    if (!j.aktif || j.mati == j.nyala) continue;
    if (j.mati == menit) ubahListrik(i, false, "jadwal");
    else if (j.nyala == menit) ubahListrik(i, true, "jadwal");
  }
}

void streamCallback(FirebaseStream data) {
  String path = data.dataPath();   // relatif terhadap /semcs/kendali
  String tipe = data.dataType();

  if (tipe == "null") {
    // /semcs/kendali belum ada: publikasikan kondisi relay saat ini
    if (path == "/" || path == "/listrik") perluKirimListrik = true;
    return;
  }

  if (tipe == "json") {
    FirebaseJson *json = data.to<FirebaseJson *>();
    if (path == "/") {
      ambilDariJson(json, "listrik/", true);
      ambilDariJson(json, "ambang/", false);
      perluMuatJadwal = true;
    } else if (path.startsWith("/jadwal")) {
      perluMuatJadwal = true;
    } else if (path == "/listrik") {
      ambilDariJson(json, "", true);
    } else if (path == "/ambang") {
      ambilDariJson(json, "", false);
    }
    return;
  }

  if (path.startsWith("/jadwal")) { perluMuatJadwal = true; return; }

  // Satu kunci: /listrik/kN (boolean) atau /ambang/kN (angka)
  int i = -1;
  bool listrik = false;
  if (path.startsWith("/listrik/k")) { i = path.substring(10).toInt() - 1; listrik = true; }
  else if (path.startsWith("/ambang/k")) { i = path.substring(9).toInt() - 1; }
  if (i < 0 || i >= JUMLAH_RELAY) return;

  if (listrik && tipe == "boolean") {
    perintahCloudListrik[i] = data.to<bool>();
    perintahCloudAda[i] = true;
  } else if (!listrik && tipeAngka(tipe)) {
    perintahAmbangNilai[i] = tipe == "int" ? (float)data.to<int>() : data.to<float>();
    perintahAmbangAda[i] = true;
  }
}

void streamTimeoutCallback(bool timeout) {
  if (timeout) Serial.println("Firebase stream timeout, menyambung ulang...");
}

void terapkanPerintahCloud() {
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    if (!perintahCloudAda[i]) continue;
    perintahCloudAda[i] = false;
    ubahListrik(i, perintahCloudListrik[i], "dashboard");
  }
}

void kirimStatusListrik() {
  FirebaseJson json;
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    json.set("k" + String(i + 1), !relayAktif[i]);
  }
  if (Firebase.RTDB.updateNode(&fbdo, FB_ROOT "/kendali/listrik", &json)) {
    perluKirimListrik = false;
  } else {
    Serial.printf("Gagal kirim status listrik: %s\n", fbdo.errorReason().c_str());
  }
}

void kirimLog() {
  if (logJumlah == 0) return;
  LogEntri &e = logAntrian[0];

  FirebaseJson json;
  json.set("waktu/.sv", "timestamp");
  json.set("kamar", e.kamar);
  json.set("listrik", e.listrik);
  json.set("sumber", e.sumber);
  json.set("daya", e.daya);
  json.set("ambang", e.ambang);
  json.set("eksekusi", e.eksekusiMs);

  if (Firebase.RTDB.pushJSON(&fbdo, FB_ROOT "/log", &json)) {
    for (int i = 1; i < logJumlah; i++) logAntrian[i - 1] = logAntrian[i];
    logJumlah--;
  } else {
    Serial.printf("Gagal kirim log: %s\n", fbdo.errorReason().c_str());
  }
}

void kirimDataPzem() {
  FirebaseJson json;

  for (int kamar = 1; kamar <= JUMLAH_RELAY; kamar++) {
    String k = "kamar/k" + String(kamar) + "/";
    const PzemDevice *dev = pzemKamar(kamar);

    // NaN can't go into JSON, so only send values from a valid reading
    json.set(k + "online", dev != nullptr);
    if (dev == nullptr) continue;

    json.set(k + "bus", dev->bus->name);
    json.set(k + "tegangan", dev->data.voltage);
    json.set(k + "arus", dev->data.current);
    json.set(k + "daya", dev->data.power);
    json.set(k + "energi", dev->data.energy);
    json.set(k + "frekuensi", dev->data.frequency);
    json.set(k + "pf", dev->data.pf);
  }

  json.set("perangkat/terakhirOnline/.sv", "timestamp");
  json.set("perangkat/ip", WiFi.localIP().toString());
  json.set("perangkat/versi", FIRMWARE_VERSI);
  json.set("perangkat/boot", (int)bootCount);
  json.set("perangkat/alasanRestart", alasanRestartTerakhir);
  json.set("perangkat/rssi", WiFi.RSSI());
  json.set("perangkat/heap", (int)ESP.getFreeHeap());
  json.set("perangkat/jamSinkron", waktuValid());
  json.set("perangkat/uptimeDetik", (int)(millis() / 1000));

  if (Firebase.RTDB.updateNode(&fbdo, FB_ROOT, &json)) {
    lastKirimOk = millis();
  } else {
    errorKirimTerakhir = fbdo.errorReason();
    Serial.printf("Gagal kirim data PZEM: %s\n", errorKirimTerakhir.c_str());
  }
}

void tugasFirebase() {
  static unsigned long lastPush = 0;
  static bool wifiTersambung = false;
  static unsigned long wifiSejak = 0;

  bool sekarangTersambung = WiFi.status() == WL_CONNECTED;
  if (sekarangTersambung != wifiTersambung) {
    wifiTersambung = sekarangTersambung;
    if (wifiTersambung) {
      wifiSejak = millis();
      Serial.printf("WiFi tersambung, IP: %s\n", WiFi.localIP().toString().c_str());
      configTime(NTP_GMT_OFFSET_S, 0, "pool.ntp.org", "time.google.com", "id.pool.ntp.org");
    } else {
      Serial.println("WiFi terputus, relay tetap di kondisi terakhir");
    }
  }

  // No internet while the setup portal is open; Firebase calls would only block it
  if (wm.getConfigPortalActive() || !wifiTersambung || otaBerjalan) return;

  static bool firebaseDimulai = false;
  if (!firebaseDimulai) {
    firebaseDimulai = true;
    Serial.println("Login ke Firebase...");
    mulaiFirebase();
  }

  // Until the first login succeeds, retry every FIREBASE_RETRY_INTERVAL_MS
  // instead of every loop (avoids flooding Serial and blocking PZEM/relay)
  static bool pernahSiap = false;
  static unsigned long lastAttempt = 0;
  if (!pernahSiap) {
    if (millis() - wifiSejak >= LOGIN_MACET_MAX_MS) {
      restartTerkontrol("Firebase tidak siap > 10 menit");
    }
    if (lastAttempt != 0 && millis() - lastAttempt < FIREBASE_RETRY_INTERVAL_MS) return;
    lastAttempt = millis();
  }

  if (!Firebase.ready()) return;  // also refreshes the auth token
  pernahSiap = true;

  if (!streamAktif) {
    if (Firebase.RTDB.beginStream(&fbStream, FB_ROOT "/kendali")) {
      Firebase.RTDB.setStreamCallback(&fbStream, streamCallback, streamTimeoutCallback);
      streamAktif = true;
      Serial.println("Firebase tersambung, menunggu perintah dari dashboard");
    } else {
      Serial.printf("Gagal mulai stream: %s\n", fbStream.errorReason().c_str());
    }
  }

  terapkanPerintahCloud();
  terapkanAmbangCloud();
  if (perluMuatJadwal) muatJadwal();

  if (perluKirimListrik) kirimStatusListrik();
  if (logJumlah > 0) kirimLog();  // segera, agar stempel waktu log tidak menunggu siklus 5 s

  if (millis() - lastPush >= FIREBASE_PUSH_INTERVAL_MS) {
    lastPush = millis();
    kirimDataPzem();
    if (adaRiwayatTertunda) kirimRiwayat();
    kirimLog();

    // Self-heal: WiFi & token OK tapi kirim gagal terus
    if (lastKirimOk != 0 && millis() - lastKirimOk >= KIRIM_MACET_MAX_MS) {
      restartTerkontrol("Kirim Firebase gagal > 3 menit");
    }
  }
}

// ============================================================
// Serial Monitor commands (115200 baud)
// ============================================================

void printBantuan() {
  Serial.println("Perintah Serial Monitor:");
  Serial.println("  1-4 : toggle listrik kamar itu");
  Serial.println("  a   : semua kamar PUTUS");
  Serial.println("  o   : semua kamar NYALA");
  Serial.println("  s   : tes relay berurutan");
  Serial.println("  r   : scan ulang PZEM (0x01 - 0x04)");
  Serial.println("  f   : scan penuh PZEM (0x01 - 0xF7, sekitar 1 menit)");
  Serial.println("  g   : cek alamat via 0xF8 (hanya 1 PZEM per bus)");
  Serial.println("  w   : buka portal WiFi (ganti WiFi lewat HP)");
  Serial.println("  x   : hapus WiFi tersimpan lalu restart");
  Serial.println("  i   : info & tes koneksi WiFi/internet/Firebase");
  Serial.println("  b   : restart ESP32");
  Serial.println("  h   : tampilkan bantuan ini");
  Serial.println();
}

void tugasSerial() {
  if (!Serial.available()) return;

  char c = Serial.read();
  if (c == '\n' || c == '\r' || c == ' ') return;   // abaikan akhir baris

  if (c >= '1' && c <= '0' + JUMLAH_RELAY) {
    int i = c - '1';
    ubahListrik(i, relayAktif[i], "serial");  // relay aktif -> nyalakan, dan sebaliknya
    return;
  }

  switch (tolower(c)) {
    case 'a': for (int i = 0; i < JUMLAH_RELAY; i++) ubahListrik(i, false, "serial"); break;
    case 'o': for (int i = 0; i < JUMLAH_RELAY; i++) ubahListrik(i, true, "serial"); break;
    case 's': {
      bool sebelum[JUMLAH_RELAY];
      for (int i = 0; i < JUMLAH_RELAY; i++) sebelum[i] = relayAktif[i];
      tesRelayBerurutan();
      for (int i = 0; i < JUMLAH_RELAY; i++) setRelay(i, sebelum[i]);  // kembalikan kondisi
      break;
    }
    case 'r': scanSemuaBus(SCAN_ADDR_MAX); break;
    case 'f': scanSemuaBus(FULL_SCAN_ADDR_MAX); break;
    case 'g': cekAlamatTiapBus(); break;
    case 'w': bukaPortalWiFi(); break;
    case 'x': lupakanWiFi(); break;
    case 'i': infoKoneksi(); break;
    case 'b': restartTerkontrol("perintah serial"); break;
    case 'h': printBantuan(); break;
    default:  Serial.printf("Perintah '%c' tidak dikenal, ketik h untuk bantuan\n", c);
  }
}

// ============================================================

void mulaiWatchdog() {
  esp_task_wdt_config_t cfg = {
    .timeout_ms = WDT_TIMEOUT_MS,
    .idle_core_mask = 0,   // hanya loop() yang dipantau
    .trigger_panic = true, // timeout -> reset
  };
  // Core Arduino sudah meng-init TWDT (5 s, idle core 0); atur ulang
  if (esp_task_wdt_reconfigure(&cfg) != ESP_OK) esp_task_wdt_init(&cfg);
  esp_task_wdt_add(NULL);  // daftarkan loopTask
}

void setup() {
  // Pulihkan kondisi relay dari NVS lalu set level pin SEBELUM jadi OUTPUT,
  // supaya kamar yang sengaja diputus tidak menyala sesaat ketika boot
  muatDariNvs();
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    digitalWrite(relayPins[i], (relayAktif[i] ^ RELAY_ACTIVE_LOW) ? HIGH : LOW);
    pinMode(relayPins[i], OUTPUT);
  }

  Serial.begin(115200);
  delay(1000);
  Serial.printf("\nSEMCS v%s, boot ke-%u, restart terakhir: %s\n\n",
                FIRMWARE_VERSI, bootCount, alasanRestartTerakhir.c_str());
  for (int i = 0; i < JUMLAH_RELAY; i++) {
    if (relayAktif[i]) Serial.printf("Kamar %d dipulihkan: PUTUS\n", i + 1);
  }
  printBantuan();
  mulaiWiFi();
  scanSemuaBus(SCAN_ADDR_MAX);
  mulaiWatchdog();  // setelah bagian setup yang memang lama (WiFi, scan)
  // Firebase is started from tugasFirebase() once WiFi is connected:
  // Firebase.begin() without WiFi blocks setup (and the setup portal)
}

void loop() {
  esp_task_wdt_reset();
  tugasSerial();
  tugasWiFi();
  if (otaBerjalan) return;  // jangan ganggu update firmware
  tugasFirebase();
  tugasPzem();
}
