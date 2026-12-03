/***************************************************************************************
  IoT HIDROPONIK NFT PAKCOY  -  ESP32 DevKit 30 pin  -  Web + MQTT
  ---------------------------------------------------------------------------------------
  SENSOR   : TDS (analog), pH (analog, PH-4502C), jarak ultrasonik (volume reservoir),
             suhu air DS18B20, kelembapan udara DHT22
  AKTUATOR : 2 pompa AC (relay)  : sirkulasi reservoir -> pipa NFT, air baku -> reservoir
             4 pompa dosing 12 V : nutrisi A, nutrisi B, pH up, pH down (MOSFET)
             1 motor pengaduk 12 V di reservoir (MOSFET)
             1 servo penaik/penurun probe pH
  WEB      : data dikirim tiap 10 detik (dan segera saat keluaran berubah) lewat topic MQTT
             .../telemetry; perintah diterima langsung lewat subscribe topic .../cmd (push,
             bukan polling), status online/offline device lewat Last Will topic .../status

  LIBRARY (Arduino IDE > Library Manager):
    - OneWire                    (Paul Stoffregen)
    - DallasTemperature          (Miles Burton)
    - DHT sensor library + Adafruit Unified Sensor (Adafruit)
    - ESP32Servo                 (Kevin Harrington / John K. Bennett)
    - PubSubClient                (Nick O'Leary)   <- WAJIB di-install, untuk MQTT
    (WiFi, WiFiClientSecure, Preferences sudah bawaan paket board esp32)
  BOARD   : "ESP32 Dev Module"  (paket board "esp32" by Espressif Systems)

  LOGIKA (ringkas):
    TDS < 1050 ppm        -> dosing nutrisi A+B bertahap (pulsa) sampai TDS >= 1150 ppm
    TDS > 1150 (+toleransi)-> pompa air baku menambah air sampai TDS <= 1150 ppm
                              (hanya bila volume < 20 L; bila penuh -> alarm)
    Volume < 15 L         -> pompa air baku ON, OFF saat volume >= 20 L
    pH < 6,5              -> pH up sampai pH >= 6,75
    pH > 7,0              -> pH down sampai pH <= 6,75
    Suhu air & kelembapan -> hanya dipantau

  NOMOR RELAY DI WEB:
    1 sirkulasi NFT | 2 pH up | 3 pH down | 4 nutrisi A+B | 5 air baku | 6 pengaduk
  Menyalakan/mematikan relay dari web otomatis memindahkan alat ke mode MANUAL.
  Mode MANUAL bertahan sampai dikembalikan ke OTOMATIS; selama itu isi ulang & dosing otomatis berhenti.

  UJI PERTAMA: MQTT_ALLOW_COMMANDS = 0 (web hanya memantau). Ubah ke 1 setelah bacaan sensor sudah benar.

  Catatan: semua angka desimal pada KODE memakai titik (aturan C++), di komentar memakai koma.
***************************************************************************************/

// ====================== 1. WIFI & MQTT (ISI DATA KAMU) =================================
// ---- Jaringan / IoT ----
#define IOT_ENABLED          1      // 0 = tanpa WiFi/MQTT (kontrol lokal saja)
#define MQTT_USE_TLS         1     // 1 = TLS (port 8883). Catatan: sertifikat server TIDAK diverifikasi
#define MQTT_ALLOW_COMMANDS  0      // 0 = web hanya memantau | 1 = web boleh mengontrol (perintah via MQTT)

#include <WiFi.h>
#if MQTT_USE_TLS
#include <WiFiClientSecure.h>
#endif
#define MQTT_MAX_PACKET_SIZE 1024   // harus di-define SEBELUM #include <PubSubClient.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <DHT.h>
#include <ESP32Servo.h>

const char*    WIFI_SSID  = "RBK Lt 4";                 // hotspot/WiFi 2,4 GHz
const char*    WIFI_PASS  = "";
const char*    MQTT_HOST  = "d9b9bcfe.ala.asia-southeast1.emqxsl.com";          // ganti ke broker milikmu
#define        MQTT_PORT  1883                            // 8883 bila MQTT_USE_TLS = 1
const char*    MQTT_USER  = "hidroponikESP32";                            // kosong = tanpa login (mode baca-saja di sisi broker)
const char*    MQTT_PASS  = "hidroponiksaiksaik";
const char*    DEVICE_ID  = "hidro-pakcoy-01";             // harus unik; dipakai juga sebagai MQTT client ID & topic

const uint32_t TELEMETRY_MS    = 10000UL;  // jarak kirim data
const uint32_t COMMAND_POLL_MS = 3000UL;   // jarak "detak" mqtt.loop()/keep-alive di netTask

// ====================== 2. PIN (ESP32 DevKit 30 pin) ==================================
// Sensor analog -> wajib ADC1 (GPIO 32-39) karena ADC2 bentrok dengan WiFi
const uint8_t PIN_TDS      = 34;  // ADC1_CH6, input-only  <- AO sensor TDS
const uint8_t PIN_PH       = 35;  // ADC1_CH7, input-only  <- Po PH-4502C lewat divider 10k/15k
// Sensor digital
const uint8_t PIN_US_TRIG  = 25;  // -> TRIG ultrasonik
const uint8_t PIN_US_ECHO  = 26;  // <- ECHO ultrasonik lewat divider 2k2/3k3
const uint8_t PIN_DS18B20  = 4;   // <-> DQ DS18B20 + pull-up 4k7 ke 3V3
const uint8_t PIN_DHT      = 27;  // <-> DATA DHT22 + pull-up 10k ke 3V3
// Aktuator AC (modul relay 2 kanal, aktif LOW)
const uint8_t PIN_RLY_SIRKULASI = 16;  // IN1 -> pompa AC reservoir (sirkulasi ke pipa NFT)
const uint8_t PIN_RLY_AIRBAKU   = 17;  // IN2 -> pompa AC air baku (isi reservoir)
// Aktuator DC 12 V (driver MOSFET logic-level, aktif HIGH)
const uint8_t PIN_DOS_NUT_A = 21;  // pompa dosing nutrisi A
const uint8_t PIN_DOS_NUT_B = 22;  // pompa dosing nutrisi B
const uint8_t PIN_DOS_PH_UP = 23;  // pompa dosing pH up
const uint8_t PIN_DOS_PH_DN = 19;  // pompa dosing pH down
const uint8_t PIN_MIXER     = 32;  // motor pengaduk reservoir
// Servo
const uint8_t PIN_SERVO_PH  = 18;  // sinyal servo penaik/penurun probe pH

const bool RELAY_ACTIVE_LOW = true;   // sebagian besar modul relay 5 V aktif LOW

// ====================== 3. PARAMETER (SESUAIKAN) ======================================
// --- Reservoir 40 x 25 x 30 cm (P x L x T) ---
const float RES_PANJANG_CM     = 40.0;
const float RES_LEBAR_CM       = 25.0;   // alas 40 x 25 = 1000 cm2  ->  1 cm tinggi air = 1,0 liter
const float SENSOR_KE_DASAR_CM = 30.0;   // jarak muka sensor ultrasonik ke dasar reservoir
const float US_OFFSET_CM       = 0.0;    // koreksi hasil kalibrasi jarak (cm)

// --- Batas volume (liter) ---
const float VOL_MIN_L          = 15.0;   // < 15 L  -> pompa air baku ON
const float VOL_MAX_L          = 20.0;   // >= 20 L -> pompa air baku OFF
const float VOL_KERING_L       = 5.0;    // < 5 L   -> pompa sirkulasi, pengaduk & dosing dimatikan (anti dry-run)
const float VOL_KERING_PULIH_L = 7.0;    // aktif lagi saat >= 7 L

// --- TDS (ppm) ---
// Set point TDS & pH di bawah hanya nilai AWAL. Bila diubah dari web, nilai baru disimpan di ESP32
// dan dipakai terus (mengalahkan angka di sini).
float TDS_MIN        = 1050.0;     // di bawah ini dosing nutrisi mulai
float TDS_IDEAL      = 1150.0;     // target; dosing berhenti di sini
float TDS_TOL_ATAS   = 25.0;       // dilusi mulai bila TDS > 1150 + 25 (cegah bolak-balik); 0 = persis > 1150
const float TDS_FAKTOR_KAL = 1.0;        // faktor kalibrasi terhadap TDS meter referensi

// --- pH ---
float PH_MIN   = 6.5;              // di bawah ini -> pH up
float PH_MAX   = 7.0;              // di atas ini  -> pH down
float PH_IDEAL = 6.75;             // target
// Kalibrasi 2 titik pada tegangan di PIN ESP32 (setelah divider), satuan mV:
const float PH_MV_PH7 = 1500.0;          // mV saat probe di larutan buffer pH 7,00   (GANTI hasil kalibrasi)
const float PH_MV_PH4 = 1818.0;          // mV saat probe di larutan buffer pH 4,00   (GANTI hasil kalibrasi)

// --- Dosing bertahap (pulsa) ---
const uint32_t NUTRISI_PULSA_MS = 1500;  // lama 1 pulsa nutrisi A+B. Atur agar 1 pulsa naik sekitar 15-25 ppm
const uint32_t PH_PULSA_MS      = 1000;  // lama 1 pulsa pH up / pH down
const uint32_t DOSIS_TUNGGU_MS  = 45000; // tunggu pengadukan sebelum ukur & dosis lagi
const uint8_t  MAKS_PULSA_BERUNTUN = 60; // lebih dari ini tanpa hasil -> alarm (cairan habis / sensor rusak)
const uint32_t AIR_DILUSI_PULSA_MS = 3000; // lama 1 pulsa pompa air baku saat dilusi TDS (isi ulang volume tetap kontinu)

// --- Pengaduk ---
const uint32_t ADUK_PERIODE_MS = 600000UL; // aduk berkala tiap 10 menit
const uint32_t ADUK_DURASI_MS  = 60000UL;  // selama 60 detik

// --- Probe pH naik-turun (servo) ---
const int      SERVO_ATAS_DEG  = 10;     // sudut probe di atas (kering)
const int      SERVO_BAWAH_DEG = 100;    // sudut probe tercelup
const uint32_t SERVO_JEDA_MS   = 2500;   // waktu tempuh servo
const uint32_t PH_STABIL_MS    = 30000;  // probe direndam dulu sebelum dibaca
const uint32_t PH_SIKLUS_MS    = 300000UL; // ukur pH tiap 5 menit

// --- Keamanan ---
const uint32_t AIR_BAKU_MAKS_MS     = 180000UL; // total waktu pompa air baku ON dalam satu keperluan > 3 menit -> alarm
const uint32_t AIR_BAKU_CEK_NAIK_MS = 30000UL;  // setelah ON kumulatif 30 detik ...
const float    AIR_BAKU_MIN_NAIK_L  = 0.3;      // ... volume harus naik minimal 0,3 L, bila tidak -> alarm (sensor jarak beku / galon kosong)
const uint32_t MANUAL_DOSIS_MAKS_MS = 10000UL;  // mode manual: dosing mati otomatis setelah 10 detik

// ====================== 4. OBJEK & VARIABEL GLOBAL ====================================
// true bila waktu 'now' sudah mencapai/melewati 't' (aman terhadap overflow millis)
static inline bool lewat(uint32_t now, uint32_t t) { return (int32_t)(now - t) >= 0; }

// Pewaktu berbasis flag: tidak "menua" walau alat menyala berminggu-minggu (millis 32-bit)
struct Pewaktu {
  bool aktif = false;
  uint32_t sampai = 0;
  void mulai(uint32_t now, uint32_t durasi) { aktif = true; sampai = now + durasi; }
  bool jalan(uint32_t now) { if (aktif && lewat(now, sampai)) aktif = false; return aktif; }
};
Pewaktu tDosis, tKunci, tAduk, tDilusi;   // pulsa dosing, kunci tunggu pengadukan, aduk berkala, pulsa dilusi

OneWire oneWire(PIN_DS18B20);
DallasTemperature dsSensor(&oneWire);
DHT dht(PIN_DHT, DHT11);
Servo servoPh;

enum DosisJenis : uint8_t { DOS_NONE, DOS_NUTRISI, DOS_PH_UP, DOS_PH_DN };
enum PhState    : uint8_t { PH_ATAS, PH_DI_AIR, PH_NAIK };
enum : uint8_t { F_AIRBAKU = 1, F_NUTRISI = 2, F_PH = 4 };

// Nilai sensor
float tdsPpm = 0, tdsMv = 0, phValue = 7.0, phMv = 0, volumeL = 0, jarakCm = 0;
float suhuAir = 25.0, suhuUdara = 28.0, humUdara = 0;
bool  tdsValid = false, phValid = false, volValid = false, suhuAirValid = false, humValid = false;
bool  faultLevel = false;
bool tdsBaru = false, phBaru = false;   // ada bacaan baru sejak kunci / sejak probe turun

// Keadaan keluaran
bool outSirkulasi = true, outAirBaku = false, outNutA = false, outNutB = false;
bool outPhUp = false, outPhDn = false, outMixer = false, probeTurun = false;
uint32_t probeSejak = 0;

// Mode & manual
bool autoMode = true;
bool manSirkulasi = true, manAirBaku = false, manNutA = false, manNutB = false;
bool manPhUp = false, manPhDn = false, manMixer = false, manProbe = false;
uint32_t manMulai[4] = {0, 0, 0, 0};   // untuk batas waktu dosing manual (nutA, nutB, phUp, phDn)

// Status kontrol otomatis
bool isiUlang = false, dilusi = false, kering = false, penuhTdsTinggi = false;
bool modeNutrisi = false;
int8_t modePh = 0;
bool phFresh = false, phMenungguDosis = false, phMinta = false;
uint8_t nutBeruntun = 0, phBeruntun = 0;
uint8_t faultLatch = 0;
DosisJenis dosAktif = DOS_NONE;
uint32_t adukBerikut = 0;
PhState phState = PH_ATAS;
uint32_t phT = 0, terakhirUkurPh = 0;
uint32_t rawAkumMs = 0, rawTerakhir = 0;   // pengaman pompa air baku
float rawVolAwal = 0;
bool rawEpisode = false;

uint32_t lastSerial = 0;
uint32_t phWaktu = 0;             // millis saat pH terakhir terbaca

// ====================== 5. FUNGSI BANTU ===============================================
// rata-rata terpangkas: urutkan, buang 25% terkecil & 25% terbesar, rata-ratakan sisanya
float robustMean(float* a, uint8_t n) {
  for (uint8_t i = 1; i < n; i++) {
    float key = a[i];
    int8_t j = i - 1;
    while (j >= 0 && a[j] > key) { a[j + 1] = a[j]; j--; }
    a[j + 1] = key;
  }
  uint8_t trim = n / 4;
  float sum = 0;
  for (uint8_t i = trim; i < n - trim; i++) sum += a[i];
  return sum / (n - 2 * trim);
}

float hitungTDS(float mv, float suhu) {
  // Rumus sensor TDS analog (tipe DFRobot) + kompensasi suhu 2 persen per derajat C
  float v    = mv / 1000.0;
  float koef = 1.0 + 0.02 * (suhu - 25.0);
  float vc   = v / koef;
  float tds  = (133.42 * vc * vc * vc - 255.86 * vc * vc + 857.39 * vc) * 0.5;
  if (tds < 0) tds = 0;
  return tds * TDS_FAKTOR_KAL;
}

float hitungPh(float mv) {
  float ph = 7.0 + (mv - PH_MV_PH7) * (4.0 - 7.0) / (PH_MV_PH4 - PH_MV_PH7);
  if (ph < 0) ph = 0;
  if (ph > 14) ph = 14;
  return ph;
}

void tulisRelay(uint8_t pin, bool on)  { digitalWrite(pin, RELAY_ACTIVE_LOW ? !on : on); }
void tulisMosfet(uint8_t pin, bool on) { digitalWrite(pin, on ? HIGH : LOW); }

void setProbe(bool turun) {
  if (turun == probeTurun) return;
  probeTurun = turun;
  probeSejak = millis();
  if (turun) phBaru = false;
  servoPh.write(turun ? SERVO_BAWAH_DEG : SERVO_ATAS_DEG);
}

// ====================== 6. PEMBACAAN SENSOR (tanpa delay) =============================
// --- TDS: 30 sampel @40 ms, dijeda saat probe pH di air (hindari interferensi antar probe) ---
const uint8_t N_TDS = 30;
float tdsBuf[N_TDS];
uint8_t tdsN = 0;
uint32_t tdsLast = 0;
void sampelTDS(uint32_t now) {
  if (probeTurun) { tdsN = 0; return; }
  if (now - tdsLast < 40) return;
  tdsLast = now;
  tdsBuf[tdsN++] = analogReadMilliVolts(PIN_TDS);
  if (tdsN >= N_TDS) {
    tdsN = 0;
    tdsMv = robustMean(tdsBuf, N_TDS);
    tdsPpm = hitungTDS(tdsMv, suhuAirValid ? suhuAir : 25.0);
    tdsValid = true;
    if (!tKunci.jalan(now)) tdsBaru = true;   // hanya hitung bacaan setelah masa tunggu pengadukan
  }
}

// --- pH: 20 sampel @50 ms, hanya setelah probe cukup lama di air ---
const uint8_t N_PH = 20;
float phBuf[N_PH];
uint8_t phN = 0;
uint32_t phLast = 0;
const uint32_t PH_PERLU_MS = SERVO_JEDA_MS + PH_STABIL_MS;
void sampelPh(uint32_t now) {
  if (!probeTurun || (now - probeSejak) < PH_PERLU_MS) { phN = 0; return; }
  if (now - phLast < 50) return;
  phLast = now;
  phBuf[phN++] = analogReadMilliVolts(PIN_PH);
  if (phN >= N_PH) {
    phN = 0;
    phMv = robustMean(phBuf, N_PH);
    phValue = hitungPh(phMv);
    phValid = true;
    phBaru = true;
    phWaktu = now;
  }
}

// --- Ultrasonik: 1 ping / 200 ms, median 7 sampel, kompensasi suhu udara ---
const uint8_t N_US = 7;
float usBuf[N_US];
uint8_t usIdx = 0, usIsi = 0;
uint32_t usLast = 0;
float ukurJarakCm() {
  digitalWrite(PIN_US_TRIG, LOW);
  delayMicroseconds(3);
  digitalWrite(PIN_US_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_US_TRIG, LOW);
  unsigned long dur = pulseIn(PIN_US_ECHO, HIGH, 25000UL);
  if (dur == 0) return NAN;
  float v = (331.3 + 0.606 * suhuUdara) / 10000.0;   // cm per mikrodetik
  float d = dur * v / 2.0 + US_OFFSET_CM;
  if (d < 2.0 || d > SENSOR_KE_DASAR_CM + 5.0) return NAN;
  return d;
}
void sampelLevel(uint32_t now) {
  if (now - usLast < 200) return;
  usLast = now;
  usBuf[usIdx] = ukurJarakCm();
  usIdx = (usIdx + 1) % N_US;
  if (usIsi < N_US) usIsi++;
  float tmp[N_US];
  uint8_t n = 0;
  for (uint8_t i = 0; i < usIsi; i++) if (!isnan(usBuf[i])) tmp[n++] = usBuf[i];
  if (n >= 4) {
    for (uint8_t i = 1; i < n; i++) {             // urut, ambil median
      float key = tmp[i]; int8_t j = i - 1;
      while (j >= 0 && tmp[j] > key) { tmp[j + 1] = tmp[j]; j--; }
      tmp[j + 1] = key;
    }
    jarakCm = tmp[n / 2];
    float tinggi = SENSOR_KE_DASAR_CM - jarakCm;
    if (tinggi < 0) tinggi = 0;
    volumeL = tinggi * RES_PANJANG_CM * RES_LEBAR_CM / 1000.0;
    volValid = true;
    faultLevel = false;
  } else if (usIsi == N_US) {                      // >= 4 dari 7 ping gagal
    volValid = false;
    faultLevel = true;
  }
}

// --- DS18B20 non-blocking ---
bool dsMinta = false;
uint32_t dsLast = 0;
uint8_t dsGagal = 0;
void sampelSuhuAir(uint32_t now) {
  if (!dsMinta) {
    if (now - dsLast >= 1000) { dsSensor.requestTemperatures(); dsMinta = true; dsLast = now; }
  } else if (now - dsLast >= 800) {
    float t = dsSensor.getTempCByIndex(0);
    dsMinta = false;
    if (t > -100.0 && t < 100.0 && t != 85.0) { suhuAir = t; suhuAirValid = true; dsGagal = 0; }
    else if (++dsGagal >= 5) suhuAirValid = false;
  }
}

// --- DHT11 ---
uint32_t dhtLast = 0;
uint8_t dhtGagal = 0;
void sampelDHT(uint32_t now) {
  if (now - dhtLast < 3000) return;
  dhtLast = now;
  float h = dht.readHumidity();
  float t = dht.readTemperature();
  if (!isnan(h)) { humUdara = h; humValid = true; dhtGagal = 0; }
  else if (++dhtGagal >= 5) humValid = false;
  if (!isnan(t)) suhuUdara = t;
}

// ====================== 7. KONTROL ====================================================
void perbaruiKering(bool levelOK) {
  if (!levelOK) return;
  if (volumeL < VOL_KERING_L) kering = true;
  else if (volumeL >= VOL_KERING_PULIH_L) kering = false;
}

// Pengaman pompa air baku (cegah luber bila sensor jarak beku/salah baca, atau galon air baku kosong):
// 'butuh' = ada permintaan air baku (isi ulang / dilusi). Waktu ON dihitung kumulatif selama permintaan itu.
void jagaAirBaku(uint32_t now, bool butuh, bool &ingin) {
  uint32_t dt = now - rawTerakhir;
  rawTerakhir = now;
  if (dt > 1000) dt = 1000;
  if (!butuh) { rawAkumMs = 0; rawEpisode = false; return; }
  if (!rawEpisode) { rawEpisode = true; rawAkumMs = 0; rawVolAwal = volumeL; }
  if (ingin) rawAkumMs += dt;
  if (rawAkumMs > AIR_BAKU_MAKS_MS ||
      (rawAkumMs > AIR_BAKU_CEK_NAIK_MS && (volumeL - rawVolAwal) < AIR_BAKU_MIN_NAIK_L)) {
    faultLatch |= F_AIRBAKU;
    ingin = false;
  }
}

void mulaiPulsa(uint8_t j, uint32_t now, uint32_t durasi) {
  dosAktif = (DosisJenis)j;
  tDosis.mulai(now, durasi);
}
void mulaiKunci(uint32_t now) {            // tunggu pengadukan sebelum ukur / dosis lagi
  tKunci.mulai(now, DOSIS_TUNGGU_MS);
  tdsBaru = false;
}
void akhiriPulsa(uint32_t now) {
  dosAktif = DOS_NONE;
  mulaiKunci(now);
}
// Mesin keadaan probe pH: naik(kering) -> turun & rendam -> baca -> naik
void mesinPh(uint32_t now) {
  switch (phState) {
    case PH_ATAS: {
      bool waktunya = phMinta || (now - terakhirUkurPh >= PH_SIKLUS_MS);
      bool aman = !tKunci.jalan(now) && dosAktif == DOS_NONE && !outAirBaku
                  && volValid && !faultLevel && !kering;
      if (waktunya && aman) { phMinta = false; setProbe(true); phState = PH_DI_AIR; }
      break;
    }
    case PH_DI_AIR:
      if (phBaru) {                                                      // bacaan baru sudah ada
        phFresh = true; terakhirUkurPh = now;
        setProbe(false); phState = PH_NAIK; phT = now;
      } else if (now - probeSejak > PH_PERLU_MS + 20000UL) {           // pengaman
        terakhirUkurPh = now;
        setProbe(false); phState = PH_NAIK; phT = now;
      }
      break;
    case PH_NAIK:
      if (now - phT >= SERVO_JEDA_MS) phState = PH_ATAS;
      break;
  }
}

void kontrolOtomatis(uint32_t now) {
  const bool levelOK = volValid && !faultLevel;
  perbaruiKering(levelOK);

  // ---- 1. Pompa air baku: jaga volume 15-20 L, dan dilusi bila TDS terlalu tinggi ----
  bool ingin = false;
  penuhTdsTinggi = false;
  if (levelOK) {
    if (volumeL < VOL_MIN_L) isiUlang = true;
    else if (volumeL >= VOL_MAX_L) isiUlang = false;
    if (tdsValid) {
      if (tdsPpm > TDS_IDEAL + TDS_TOL_ATAS) dilusi = true;
      else if (tdsPpm <= TDS_IDEAL) dilusi = false;
    }
    const bool adaRuang = volumeL < VOL_MAX_L;
    if (isiUlang && adaRuang) ingin = true;           // isi ulang volume: kontinu sampai 20 L
    if (dilusi && !isiUlang && adaRuang) {            // dilusi TDS: bertahap (pulsa lalu tunggu TDS terbaca)
      if (!tDilusi.jalan(now) && dosAktif == DOS_NONE && !tKunci.jalan(now) && tdsBaru && !probeTurun)
        tDilusi.mulai(now, AIR_DILUSI_PULSA_MS);
      if (tDilusi.jalan(now)) ingin = true;
    }
    penuhTdsTinggi = dilusi && !adaRuang;
  } else {
    isiUlang = false; dilusi = false;
  }
  if (faultLatch & F_AIRBAKU) ingin = false;
  jagaAirBaku(now, isiUlang || dilusi, ingin);
  outAirBaku = ingin;
  if (outAirBaku) mulaiKunci(now);                    // setelah air baku berhenti, tunggu teraduk dulu

  // ---- 2. Pompa sirkulasi: selalu ON kecuali reservoir hampir kosong (anti dry-run) ----
  outSirkulasi = !(levelOK && kering);

  // ---- 3. Dosing: satu jenis dosing pada satu waktu ----
  if (dosAktif != DOS_NONE && !tDosis.jalan(now)) akhiriPulsa(now);

  const bool boleh = levelOK && !kering && !outAirBaku && dosAktif == DOS_NONE
                     && !tKunci.jalan(now) && !probeTurun;

  // 3a. Nutrisi (prioritas pertama)
  if (tdsValid && !(faultLatch & F_NUTRISI)) {
    if (tdsPpm < TDS_MIN) modeNutrisi = true;
    else if (tdsPpm >= TDS_IDEAL) { modeNutrisi = false; nutBeruntun = 0; }
  }
  if (boleh && modeNutrisi && !(faultLatch & F_NUTRISI) && tdsBaru) {
    if (nutBeruntun >= MAKS_PULSA_BERUNTUN) { faultLatch |= F_NUTRISI; modeNutrisi = false; }
    else { mulaiPulsa(DOS_NUTRISI, now, NUTRISI_PULSA_MS); nutBeruntun++; phMenungguDosis = false; }
  }

  // 3b. pH: keputusan diambil tiap ada bacaan baru
  if (phFresh) {
    phFresh = false;
    if (phValid && !(faultLatch & F_PH)) {
      if (phValue < PH_MIN) modePh = +1;
      else if (phValue > PH_MAX) modePh = -1;
      else if (modePh > 0 && phValue >= PH_IDEAL) modePh = 0;
      else if (modePh < 0 && phValue <= PH_IDEAL) modePh = 0;
      if (modePh == 0) phBeruntun = 0;
      phMenungguDosis = (modePh != 0);
    }
  }
  if (boleh && dosAktif == DOS_NONE && phMenungguDosis && modePh != 0 && !modeNutrisi) {
    if (phBeruntun >= MAKS_PULSA_BERUNTUN) { faultLatch |= F_PH; modePh = 0; phMenungguDosis = false; }
    else {
      mulaiPulsa(modePh > 0 ? DOS_PH_UP : DOS_PH_DN, now, PH_PULSA_MS);
      phBeruntun++;
      phMenungguDosis = false;
      phMinta = true;                // ukur ulang pH setelah waktu tunggu pengadukan
    }
  }

  outNutA = outNutB = (dosAktif == DOS_NUTRISI);
  outPhUp = (dosAktif == DOS_PH_UP);
  outPhDn = (dosAktif == DOS_PH_DN);

  // ---- 4. Pengaduk: saat dosing/tunggu campur/air baku + berkala ----
  if (lewat(now, adukBerikut)) { tAduk.mulai(now, ADUK_DURASI_MS); adukBerikut = now + ADUK_PERIODE_MS; }
  bool aduk = (dosAktif != DOS_NONE) || tKunci.jalan(now) || outAirBaku || tAduk.jalan(now);
  outMixer = aduk && !(levelOK && kering);

  // ---- 5. Probe pH ditangani mesinPh() ----
}

void kontrolManual(uint32_t now) {
  const bool levelOK = volValid && !faultLevel;
  perbaruiKering(levelOK);
  penuhTdsTinggi = false;
  isiUlang = dilusi = false;

  bool ingin = manAirBaku && levelOK && volumeL < VOL_MAX_L && !(faultLatch & F_AIRBAKU);
  jagaAirBaku(now, manAirBaku, ingin);
  if (!ingin) manAirBaku = false;
  outAirBaku = ingin;

  outSirkulasi = manSirkulasi && !(levelOK && kering);
  outMixer     = manMixer && !(levelOK && kering);

  bool* man[4] = {&manNutA, &manNutB, &manPhUp, &manPhDn};
  for (uint8_t i = 0; i < 4; i++) {
    if (*man[i] && ((levelOK && kering) || (now - manMulai[i] > MANUAL_DOSIS_MAKS_MS))) *man[i] = false;
  }
  outNutA = manNutA; outNutB = manNutB; outPhUp = manPhUp; outPhDn = manPhDn;
  // keselamatan: pompa nutrisi dan pH tidak boleh jalan bersamaan
  if ((outNutA || outNutB) && (outPhUp || outPhDn)) { outPhUp = outPhDn = false; manPhUp = manPhDn = false; }
  if (outPhUp && outPhDn) { outPhDn = false; manPhDn = false; }

  setProbe(manProbe);
}

void terapkanOutput() {
  tulisRelay(PIN_RLY_SIRKULASI, outSirkulasi);
  tulisRelay(PIN_RLY_AIRBAKU,   outAirBaku);
  tulisMosfet(PIN_DOS_NUT_A, outNutA);
  tulisMosfet(PIN_DOS_NUT_B, outNutB);
  tulisMosfet(PIN_DOS_PH_UP, outPhUp);
  tulisMosfet(PIN_DOS_PH_DN, outPhDn);
  tulisMosfet(PIN_MIXER,     outMixer);
}

void matikanSemuaDosing() {
  dosAktif = DOS_NONE; tDosis = Pewaktu();
  outNutA = outNutB = outPhUp = outPhDn = false;
  manNutA = manNutB = manPhUp = manPhDn = false;
  terapkanOutput();
}

void aturMode(bool otomatis) {
  if (otomatis == autoMode) return;
  autoMode = otomatis;
  const uint32_t now = millis();
  matikanSemuaDosing();
  if (autoMode) {                      // manual -> otomatis: mulai dari keadaan bersih
    modeNutrisi = false; modePh = 0; isiUlang = dilusi = false;
    phFresh = phMenungguDosis = false; phMinta = false;
    nutBeruntun = phBeruntun = 0;
    tKunci = Pewaktu(); tDilusi = Pewaktu(); tAduk = Pewaktu(); tdsBaru = false;
    adukBerikut = now + ADUK_PERIODE_MS;
    terakhirUkurPh = now;
    manProbe = false; setProbe(false);
    phState = PH_NAIK; phT = now;
  } else {                             // otomatis -> manual: sirkulasi tetap jalan, lainnya mati
    manSirkulasi = outSirkulasi; manAirBaku = false; manMixer = false;
    manProbe = probeTurun;
    phState = PH_ATAS;
  }
}

// ====================== 8. STATUS, SET POINT & PERINTAH WEB ===========================
// Tambah teks ke buffer dengan batas aman (tidak pernah menulis melewati ukuran buffer)
void tambahTeks(char* buf, size_t kapasitas, size_t &n, const char* teks) {
  if (n + 1 >= kapasitas) return;
  size_t sisa = kapasitas - n;
  int w = snprintf(buf + n, sisa, "%s", teks);
  if (w > 0) n += ((size_t)w < sisa - 1) ? (size_t)w : (sisa - 1);
}

const char* buatStatus() {
  static char buf[128];
  size_t n = 0;
  buf[0] = '\0';
  tambahTeks(buf, sizeof(buf), n, autoMode ? "AUTO | " : "MANUAL | ");
  const bool adaAlarm = faultLevel || faultLatch || penuhTdsTinggi || kering;
  if (adaAlarm) {
    if (faultLevel)             tambahTeks(buf, sizeof(buf), n, "ALARM sensor jarak; ");
    if (kering)                 tambahTeks(buf, sizeof(buf), n, "ALARM air hampir habis; ");
    if (faultLatch & F_AIRBAKU) tambahTeks(buf, sizeof(buf), n, "ALARM air baku; ");
    if (faultLatch & F_NUTRISI) tambahTeks(buf, sizeof(buf), n, "ALARM nutrisi tak naik; ");
    if (faultLatch & F_PH)      tambahTeks(buf, sizeof(buf), n, "ALARM pH tak tercapai; ");
    if (penuhTdsTinggi)         tambahTeks(buf, sizeof(buf), n, "TDS tinggi tapi penuh; ");
  } else if (outAirBaku)        tambahTeks(buf, sizeof(buf), n, dilusi ? "dilusi air baku" : "isi air baku");
  else if (outNutA)             tambahTeks(buf, sizeof(buf), n, "dosis nutrisi");
  else if (outPhUp)             tambahTeks(buf, sizeof(buf), n, "dosis pH up");
  else if (outPhDn)             tambahTeks(buf, sizeof(buf), n, "dosis pH down");
  else if (probeTurun)          tambahTeks(buf, sizeof(buf), n, "ukur pH");
  else if (outMixer)            tambahTeks(buf, sizeof(buf), n, "mengaduk");
  else                          tambahTeks(buf, sizeof(buf), n, "normal");
  return buf;
}

// --- Set point (disimpan di flash ESP32) ---
bool phSah(float mn, float ideal, float mx) {
  const float e = 0.001;
  return ideal >= 4.5 - e && ideal <= 8.5 + e && ideal - mn >= 0.02 - e && ideal - mn <= 1.0 + e
         && mx - ideal >= 0.02 - e && mx - ideal <= 1.0 + e;
}
bool ppmSah(float mn, float ideal, float mx) {
  return mn >= 150 && mn < ideal && ideal <= mx && mx <= 2000;
}
void muatSetPoint() {
  Preferences p;
  p.begin("hidroweb", true);
  float a = p.getFloat("phMin", PH_MIN), b = p.getFloat("phIdeal", PH_IDEAL), c = p.getFloat("phMax", PH_MAX);
  float d = p.getFloat("tdsMin", TDS_MIN), e = p.getFloat("tdsIdeal", TDS_IDEAL), f = p.getFloat("tdsMax", TDS_IDEAL + TDS_TOL_ATAS);
  p.end();
  if (phSah(a, b, c))  { PH_MIN = a; PH_IDEAL = b; PH_MAX = c; }
  if (ppmSah(d, e, f)) { TDS_MIN = d; TDS_IDEAL = e; TDS_TOL_ATAS = f - e; }
}
void simpanSetPoint() {
  Preferences p;
  p.begin("hidroweb", false);
  p.putFloat("phMin", PH_MIN);   p.putFloat("phIdeal", PH_IDEAL);   p.putFloat("phMax", PH_MAX);
  p.putFloat("tdsMin", TDS_MIN); p.putFloat("tdsIdeal", TDS_IDEAL); p.putFloat("tdsMax", TDS_IDEAL + TDS_TOL_ATAS);
  p.end();
}
void aturPh(float ideal, float tol) {
  if (!phSah(ideal - tol, ideal, ideal + tol)) { Serial.println("[Web] set point pH ditolak"); return; }
  PH_IDEAL = ideal; PH_MIN = ideal - tol; PH_MAX = ideal + tol;
  modePh = 0; phMenungguDosis = false;          // keputusan dosing pH diambil ulang pada bacaan berikutnya
  simpanSetPoint();
}
void aturPpm(float mn, float ideal, float mx) {
  if (!ppmSah(mn, ideal, mx)) { Serial.println("[Web] set point TDS ditolak"); return; }
  TDS_MIN = mn; TDS_IDEAL = ideal; TDS_TOL_ATAS = mx - ideal;
  modeNutrisi = false; dilusi = false; tDilusi = Pewaktu();   // dievaluasi ulang dengan batas baru
  simpanSetPoint();
}

// --- Relay dari web (nomor mengikuti tombol di web) ---
void perintahRelay(int nomor, bool nyala) {
  aturMode(false);
  const uint32_t now = millis();
  switch (nomor) {
    case 1: manSirkulasi = nyala; break;
    case 2: manPhUp = nyala; manMulai[2] = now; break;
    case 3: manPhDn = nyala; manMulai[3] = now; break;
    case 4: manNutA = manNutB = nyala; manMulai[0] = manMulai[1] = now; break;
    case 5: manAirBaku = nyala; break;
    case 6: manMixer = nyala; break;
  }
}

void jalankanPerintah(const char* cmd) {
  float a, b, c;
  int nomor;
  char aksi[4], sisa;
  if (!strcmp(cmd, "auto"))               aturMode(true);
  else if (!strcmp(cmd, "manual"))        aturMode(false);
  else if (!strcmp(cmd, "all off")) {
    aturMode(false);
    manSirkulasi = manAirBaku = manMixer = false;
    manNutA = manNutB = manPhUp = manPhDn = false;
  }
  else if (!strcmp(cmd, "reset"))         { faultLatch = 0; nutBeruntun = phBeruntun = 0; }
  else if (!strcmp(cmd, "servo ph up"))   { if (!autoMode) manProbe = false; }
  else if (!strcmp(cmd, "servo ph down")) { if (!autoMode) manProbe = true; }
  else if (sscanf(cmd, "setph %f %c", &a, &sisa) == 1)  aturPh(a, (PH_MAX - PH_MIN) / 2.0);
  else if (sscanf(cmd, "settol %f %c", &a, &sisa) == 1) aturPh(PH_IDEAL, a);
  else if (sscanf(cmd, "setppm %f %f %f %c", &a, &b, &c, &sisa) == 3) aturPpm(a, b, c);
  else if (sscanf(cmd, "%d %3s %c", &nomor, aksi, &sisa) == 2 && nomor >= 1 && nomor <= 6
           && (!strcmp(aksi, "on") || !strcmp(aksi, "off")))
    perintahRelay(nomor, !strcmp(aksi, "on"));
  else { Serial.printf("[Web] perintah diabaikan: %s\n", cmd); return; }

  if (!autoMode) {                 // mode manual: terapkan sekarang, lengkap dengan semua pengamannya
    kontrolManual(millis());
    terapkanOutput();
  }
}

// ====================== 9. MQTT ========================================================
// loop() (core 1) hanya menyusun data dan menjalankan perintah. Koneksi/publish MQTT yang bisa
// memblokir beberapa detik berjalan di netTask (core 0), jadi pulsa dosing tidak ikut memanjang
// saat internet lambat.
#define TELE_MAX 1024
#define CMD_MAX  65
#define CMD_QUEUE_LEN 12

#if MQTT_USE_TLS
WiFiClientSecure netClient;
#else
WiFiClient netClient;
#endif
PubSubClient mqttClient(netClient);
SemaphoreHandle_t teleLock;
QueueHandle_t cmdQueue;
TaskHandle_t netTaskHandle = nullptr;
char teleShared[TELE_MAX];          // dilindungi teleLock
volatile bool teleFresh = false;
bool publishNow = true;
uint32_t lastWifiTry = 0, lastTele = 0;
const bool remoteCmdAllowed = MQTT_ALLOW_COMMANDS;

// Topic MQTT: hidro/<DEVICE_ID>/telemetry (publish), /cmd (subscribe), /status (Last Will)
String topicTele, topicCmd, topicStatus;

void jnum(String& s, const char* k, float v, int d) {   // NAN -> null
  s += '"'; s += k; s += "\":";
  if (isnan(v)) s += "null"; else s += String(v, d);
  s += ',';
}
void jint(String& s, const char* k, long v) {
  s += '"'; s += k; s += "\":"; s += String(v); s += ',';
}
void jtxt(String& s, const char* k, const char* v) {
  s += '"'; s += k; s += "\":\""; s += v; s += "\",";
}

String daftarAlarm(uint32_t now) {
  static bool lewatMasaAwal = false;                 // sensor diberi waktu 20 detik setelah menyala
  if (now >= 20000UL) lewatMasaAwal = true;
  String m = "";
  if (faultLevel)                        m += "SENSOR-LEVEL ";
  if (kering)                            m += "LEVEL-KRITIS ";
  if (faultLatch & F_AIRBAKU)            m += "REFILL-GAGAL ";
  if (faultLatch & (F_NUTRISI | F_PH))   m += "DOSING-GAGAL ";
  if (penuhTdsTinggi)                    m += "TDS-TINGGI-PENUH ";
  if (lewatMasaAwal && !suhuAirValid)    m += "SENSOR-SUHU-AIR ";
  if (lewatMasaAwal && !humValid)        m += "SENSOR-DHT ";
  m.trim();
  return m;
}

String buildTelemetry() {
  const uint32_t now = millis();
  const bool levelOK = volValid && !faultLevel;
  const bool dosis = outNutA || outNutB || outPhUp || outPhDn;
  const bool tunggu = autoMode && tKunci.aktif && !lewat(now, tKunci.sampai);
  const String alarm = daftarAlarm(now);
  String s = "{";
  jnum(s, "ph", phValid ? phValue : NAN, 2);
  jnum(s, "ph_set", PH_IDEAL, 2);
  jnum(s, "ph_tol", (PH_MAX - PH_MIN) / 2.0, 2);
  jnum(s, "tds_min", TDS_MIN, 0);
  jnum(s, "tds_target", TDS_IDEAL, 0);
  jnum(s, "tds_max", TDS_IDEAL + TDS_TOL_ATAS, 0);
  jtxt(s, "probe", probeTurun ? "down" : (autoMode && phState == PH_NAIK ? "raising" : "up"));
  jnum(s, "ph_age_s", phValid ? (float)((now - phWaktu) / 1000UL) : NAN, 0);
  jint(s, "probe_hold", !autoMode && manProbe);
  jnum(s, "ec", tdsValid ? tdsPpm / 500.0 : NAN, 2);          // perkiraan mS/cm (skala 500)
  jnum(s, "tds_ppm", tdsValid ? tdsPpm : NAN, 0);
  jnum(s, "water_temp", suhuAirValid ? suhuAir : NAN, 1);
  jnum(s, "air_temp", humValid ? suhuUdara : NAN, 1);
  jnum(s, "rh", humValid ? humUdara : NAN, 0);
  jnum(s, "flow", NAN, 0);                                    // tidak ada sensor debit
  jint(s, "flow_sensor", 0);
  jnum(s, "level_pct", levelOK ? volumeL / (RES_PANJANG_CM * RES_LEBAR_CM * SENSOR_KE_DASAR_CM / 1000.0) * 100.0 : NAN, 0);
  jnum(s, "level_l", levelOK ? volumeL : NAN, 1);
  jnum(s, "level_dist", levelOK ? jarakCm : NAN, 1);
  jtxt(s, "level", !levelOK ? "invalid" : (kering ? "kritis" : (volumeL < VOL_MIN_L ? "rendah" : "ok")));
  jnum(s, "refill_l", VOL_MIN_L, 0);
  jnum(s, "full_l", VOL_MAX_L, 0);
  jint(s, "refill", outAirBaku);
  jtxt(s, "mode", autoMode ? "auto" : "manual");
  jtxt(s, "dose", dosis ? "dosing" : (tunggu ? "mixing" : "idle"));
  jint(s, "alarm", alarm.length() > 0);
  jtxt(s, "alarm_msg", alarm.c_str());
  jint(s, "remote_cmd", remoteCmdAllowed);
  const bool r[9] = {outSirkulasi, outPhUp, outPhDn, outNutA || outNutB, outAirBaku, outMixer, false, false, false};
  for (int i = 0; i < 9; i++) {
    s += "\"r"; s += String(i + 1); s += "\":"; s += r[i] ? "1" : "0"; s += ",";
  }
  jint(s, "rssi", WiFi.RSSI());
  s += "\"uptime\":"; s += String(now / 1000UL);
  s += "}";
  return s;
}

// ringkasan keadaan; bila berubah, data langsung dikirim tanpa menunggu 10 detik
uint16_t sidikKeadaan() {
  return outSirkulasi | outAirBaku << 1 | outNutA << 2 | outNutB << 3 | outPhUp << 4 | outPhDn << 5
         | outMixer << 6 | probeTurun << 7 | autoMode << 8 | kering << 9 | faultLevel << 10 | (faultLatch & 7) << 11;
}

// dipanggil dari loop(): serahkan telemetri terbaru ke netTask
void publishTelemetry() {
  String s = buildTelemetry();
  if (s.length() < TELE_MAX && xSemaphoreTake(teleLock, 0) == pdTRUE) {
    strcpy(teleShared, s.c_str());
    teleFresh = true;
    xSemaphoreGive(teleLock);
    lastTele = millis();
    publishNow = false;
    if (netTaskHandle) xTaskNotifyGive(netTaskHandle);   // kirim sekarang
  }
}

// Dipanggil oleh PubSubClient (dari netTask, lewat mqttClient.loop()) tiap ada pesan masuk di
// topic perintah. Satu pesan = satu perintah teks, langsung didorong ke cmdQueue yang sama
// dipakai layananWeb() di loop() -> tidak ada perintah yang dieksekusi langsung di netTask.
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  if (!remoteCmdAllowed) return;
  if (length == 0 || length >= CMD_MAX) return;
  char item[CMD_MAX];
  memcpy(item, payload, length);
  item[length] = '\0';
  xQueueSend(cmdQueue, item, 0);
}

// Sambung/subscribe ke broker bila belum terhubung (hanya dijalankan netTask)
bool mqttEnsureConnected() {
  if (mqttClient.connected()) return true;
  bool ok;
  if (strlen(MQTT_USER) > 0)
    ok = mqttClient.connect(DEVICE_ID, MQTT_USER, MQTT_PASS, topicStatus.c_str(), 1, true, "offline");
  else
    ok = mqttClient.connect(DEVICE_ID, topicStatus.c_str(), 1, true, "offline");
  if (ok) {
    mqttClient.publish(topicStatus.c_str(), "online", true);     // retained, supaya web langsung tahu status terakhir
    if (remoteCmdAllowed) mqttClient.subscribe(topicCmd.c_str());
    Serial.printf("[MQTT] terhubung (perintah dari web: %s)\n", remoteCmdAllowed ? "AKTIF" : "nonaktif");
  } else {
    Serial.printf("[MQTT] gagal konek, state=%d\n", mqttClient.state());
  }
  return ok;
}

// Publish telemetri terbaru bila ada (hanya dijalankan netTask)
bool mqttPublishTele() {
  char tele[TELE_MAX];
  bool withTele = false;
  if (xSemaphoreTake(teleLock, pdMS_TO_TICKS(50)) == pdTRUE) {
    if (teleFresh) { strcpy(tele, teleShared); teleFresh = false; withTele = true; }
    xSemaphoreGive(teleLock);
  }
  if (!withTele) return true;             // tidak ada yang baru, bukan kegagalan
  bool ok = mqttClient.publish(topicTele.c_str(), tele);
  if (!ok) Serial.println("[MQTT] publish telemetry gagal (cek MQTT_MAX_PACKET_SIZE / koneksi)");
  return ok;
}

void netTask(void*) {
  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      if (millis() - lastWifiTry > 20000UL) {
        lastWifiTry = millis();
        Serial.println("[WiFi] mencoba menyambung ulang...");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASS);
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!mqttEnsureConnected()) {
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    mqttClient.loop();           // proses pesan masuk (callback) + keep-alive PING
    mqttPublishTele();
    // tidur sampai jadwal berikutnya, atau langsung bangun bila ada telemetri baru dari loop()
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(COMMAND_POLL_MS));
  }
}

void webMulai() {
  teleLock = xSemaphoreCreateMutex();
  cmdQueue = xQueueCreate(CMD_QUEUE_LEN, CMD_MAX);
  topicTele   = String("hidro/") + DEVICE_ID + "/telemetry";
  topicCmd    = String("hidro/") + DEVICE_ID + "/cmd";
  topicStatus = String("hidro/") + DEVICE_ID + "/status";
#if MQTT_USE_TLS
  netClient.setInsecure();       // koneksi terenkripsi tetapi server TIDAK diverifikasi (lihat catatan TLS di atas)
#endif
  mqttClient.setServer(MQTT_HOST, MQTT_PORT);
  mqttClient.setCallback(mqttCallback);
  mqttClient.setBufferSize(MQTT_MAX_PACKET_SIZE);
  mqttClient.setKeepAlive(20);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  lastWifiTry = millis();
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, &netTaskHandle, 0);
}

// Tidak pernah memblokir: kontrol lokal tetap jalan walau jaringan putus
void layananWeb() {
#if !IOT_ENABLED
  return;                                                // IOT_ENABLED = 0 -> tidak ada WiFi/MQTT sama sekali
#endif
  char item[CMD_MAX];
  while (xQueueReceive(cmdQueue, item, 0) == pdTRUE) {   // perintah dijalankan di loop() agar aman
    Serial.printf("[Web] perintah: %s\n", item);
    jalankanPerintah(item);
    publishNow = true;
  }
  static uint16_t sidikLama = 0xFFFF;
  const uint16_t sidik = sidikKeadaan();
  if (sidik != sidikLama) { sidikLama = sidik; publishNow = true; }
  if (publishNow || millis() - lastTele >= TELEMETRY_MS) publishTelemetry();
}

void logSerial(uint32_t now) {
  if (now - lastSerial < 10000UL) return;
  lastSerial = now;
  Serial.printf("[%lus] %s | TDS=%.0f ppm (%.0f mV) | pH=%.2f (%.0f mV) | Suhu air=%.1f C | Vol=%.1f L (jarak %.1f cm) | RH=%.0f %%\n",
                (unsigned long)(now / 1000UL), autoMode ? "AUTO" : "MANUAL", tdsPpm, tdsMv, phValue, phMv,
                suhuAir, volumeL, jarakCm, humUdara);
  Serial.printf("        sirkulasi=%d airBaku=%d nutA=%d nutB=%d pHup=%d pHdn=%d aduk=%d probe=%d | %s\n",
                outSirkulasi, outAirBaku, outNutA, outNutB, outPhUp, outPhDn, outMixer, probeTurun, buatStatus());
}

// ====================== 10. SETUP & LOOP ===============================================
void setup() {
  // Keluaran dibuat OFF dulu sebelum hal lain
  const uint8_t relayPins[]  = {PIN_RLY_SIRKULASI, PIN_RLY_AIRBAKU};
  const uint8_t mosfetPins[] = {PIN_DOS_NUT_A, PIN_DOS_NUT_B, PIN_DOS_PH_UP, PIN_DOS_PH_DN, PIN_MIXER};
  for (uint8_t p : relayPins)  { digitalWrite(p, RELAY_ACTIVE_LOW ? HIGH : LOW); pinMode(p, OUTPUT); digitalWrite(p, RELAY_ACTIVE_LOW ? HIGH : LOW); }
  for (uint8_t p : mosfetPins) { digitalWrite(p, LOW); pinMode(p, OUTPUT); digitalWrite(p, LOW); }

  Serial.begin(115200);
  delay(200);
  Serial.println("\nHidroponik NFT ESP32 - mulai");

  pinMode(PIN_US_TRIG, OUTPUT);
  pinMode(PIN_US_ECHO, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_TDS, ADC_11db);   // rentang ~0 - 3,1 V
  analogSetPinAttenuation(PIN_PH,  ADC_11db);

  dsSensor.begin();
  dsSensor.setResolution(12);
  dsSensor.setWaitForConversion(false);
  dht.begin();

  ESP32PWM::allocateTimer(0);
  servoPh.setPeriodHertz(50);
  servoPh.attach(PIN_SERVO_PH, 500, 2400);
  servoPh.write(SERVO_ATAS_DEG);
  probeTurun = false;

  const uint32_t now = millis();
  terakhirUkurPh = now - PH_SIKLUS_MS + 20000UL;   // ukur pH pertama ~20 detik setelah menyala
  adukBerikut = now + ADUK_PERIODE_MS;
  tKunci.mulai(now, 15000UL);                      // beri waktu sensor stabil sebelum dosing pertama
  tdsBaru = false;

  muatSetPoint();
#if IOT_ENABLED
  webMulai();
#endif
}

void loop() {
  const uint32_t now = millis();

  sampelLevel(now);
  sampelSuhuAir(now);
  sampelDHT(now);
  sampelTDS(now);
  sampelPh(now);

  static uint32_t lastKontrol = 0;
  if (now - lastKontrol >= 250) {
    lastKontrol = now;
    if (autoMode) { mesinPh(now); kontrolOtomatis(now); }
    else          { kontrolManual(now); }
    terapkanOutput();
  }

  layananWeb();
  logSerial(now);
}
