/*
 * Smart Hydroponics ESP32 -> EMQX Cloud (MQTT TLS port 8883)
 *
 * Library yang perlu di-install di Arduino IDE (Library Manager):
 * 1. PubSubClient (by Nick O'Leary)
 * 2. ArduinoJson (by Benoit Blanchon)
 * 3. DHT sensor library (by Adafruit) + Adafruit Unified Sensor
 *
 * PENTING: Untuk sensor analog (pH & TDS) di ESP32 saat WiFi aktif,
 * WAJIB gunakan pin ADC1 (GPIO 32, 33, 34, 35, 36, 39).
 * Jangan pakai ADC2 (GPIO 0, 2, 4, 12-15, 25-27) untuk analogRead karena bentrok dengan WiFi.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <DHT.h>

// ===================== 1. PENGATURAN WIFI & EMQX =====================
const char* WIFI_SSID     = "NAMA_WIFI_KAMU";
const char* WIFI_PASSWORD = "PASSWORD_WIFI_KAMU";

const char* MQTT_BROKER   = "d9b9bcfe.ala.asia-southeast1.emqxsl.com";
const int   MQTT_PORT     = 8883;
const char* MQTT_USER     = "hidropoinikESP32";
const char* MQTT_PASS     = "hidroponiksaiksaik";
const char* MQTT_TOPIC    = "hidroponik/nisrinaf/sensor/data";

// ===================== 2. PIN SENSOR & RELAY =========================
#define PH_PIN         34   // Pin ADC1 untuk sensor pH
#define TDS_PIN        35   // Pin ADC1 untuk sensor TDS
#define DHT_PIN        4    // Pin digital untuk DHT22
#define DHT_TYPE       DHT22
#define TRIG_PIN       5    // Pin Trig sensor jarak (HC-SR04 / JSN-SR04T)
#define ECHO_PIN       18   // Pin Echo sensor jarak

// Pin relay pompa (sesuaikan dengan modul relay kamu)
#define RELAY_NFT      25
#define RELAY_PH_UP    26
#define RELAY_PH_DOWN  27
#define RELAY_NUTRIENT 14
#define RELAY_RAW_WATER 12
#define RELAY_MIXER    13

// Banyak modul relay aktif saat sinyal LOW; ubah ke false jika relay aktif saat HIGH
const bool RELAY_ACTIVE_LOW = true;

// ===================== 3. KALIBRASI & SETPOINT PAKCOY ================
// Jarak sensor ultrasonik ke permukaan air (cm) untuk tangki 30 L
const float TANK_EMPTY_CM = 30.0;  // Jarak saat tangki kosong (0%)
const float TANK_FULL_CM  = 5.0;   // Jarak saat tangki penuh (100%)

// Kalibrasi linear pH sederhana (sesuaikan dengan larutan buffer pH 4.01 & pH 6.86/7.00)
float PH_SLOPE  = -5.70;
float PH_OFFSET = 21.34;

// Faktor kalibrasi TDS (sesuaikan dengan larutan standar EC/TDS)
float TDS_FACTOR = 0.5;

// Batas otomatis Pakcoy (sesuai Set Point di dashboard)
const float PH_MIN           = 6.40;
const float PH_MAX           = 6.60;
const float TDS_MIN          = 1050.0;
const float TDS_MAX          = 1250.0;
const float WATER_REFILL_PCT = 33.0;  // ~10 L dari 30 L
const float WATER_STOP_PCT   = 60.0;  // ~18 L dari 30 L

const unsigned long PUBLISH_INTERVAL_MS = 3000;
const unsigned long DOSING_COOLDOWN_MS  = 15000;

WiFiClientSecure espClient;
PubSubClient mqtt(espClient);
DHT dht(DHT_PIN, DHT_TYPE);

unsigned long lastPublishMs = 0;
unsigned long lastDosingMs  = 0;

bool pumpNft      = true;
bool pumpPhUp     = false;
bool pumpPhDown   = false;
bool pumpNutrient = false;
bool pumpRawWater = false;
bool pumpMixer    = false;

void setRelay(int pin, bool on) {
  int level = RELAY_ACTIVE_LOW ? (on ? LOW : HIGH) : (on ? HIGH : LOW);
  digitalWrite(pin, level);
}

void applyRelays() {
  setRelay(RELAY_NFT, pumpNft);
  setRelay(RELAY_PH_UP, pumpPhUp);
  setRelay(RELAY_PH_DOWN, pumpPhDown);
  setRelay(RELAY_NUTRIENT, pumpNutrient);
  setRelay(RELAY_RAW_WATER, pumpRawWater);
  setRelay(RELAY_MIXER, pumpMixer);
}

float readAverageVoltage(int pin, int samples = 15) {
  long sum = 0;
  for (int i = 0; i < samples; i++) {
    sum += analogRead(pin);
    delay(10);
  }
  float avgAdc = sum / (float)samples;
  return (avgAdc / 4095.0) * 3.3;
}

float readPH() {
  float voltage = readAverageVoltage(PH_PIN);
  float ph = PH_SLOPE * voltage + PH_OFFSET;
  return constrain(ph, 0.0, 14.0);
}

float readTDS(float temperatureC) {
  float voltage = readAverageVoltage(TDS_PIN);
  float compCoeff = 1.0 + 0.02 * (temperatureC - 25.0);
  float compVoltage = voltage / compCoeff;
  float tds = (133.42 * pow(compVoltage, 3) - 255.86 * pow(compVoltage, 2) + 857.39 * compVoltage) * TDS_FACTOR;
  return max(0.0f, tds);
}

float readDistanceCm() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  long duration = pulseIn(ECHO_PIN, HIGH, 30000); // timeout 30 ms (~5 m)
  if (duration == 0) {
    return TANK_EMPTY_CM;
  }
  return (duration * 0.0343) / 2.0;
}

float distanceToPercent(float distanceCm) {
  float span = TANK_EMPTY_CM - TANK_FULL_CM;
  if (span <= 0) return 0.0;
  float pct = ((TANK_EMPTY_CM - distanceCm) / span) * 100.0;
  return constrain(pct, 0.0, 100.0);
}

void updateAutomation(float ph, float tds, float waterPct) {
  unsigned long now = millis();

  // Kontrol pengisian air baku (histeresis)
  if (waterPct < WATER_REFILL_PCT || tds > TDS_MAX) {
    pumpRawWater = true;
  } else if (waterPct >= WATER_STOP_PCT && tds <= TDS_MAX) {
    pumpRawWater = false;
  }

  // Kontrol dosing pH & nutrisi dengan jeda antar-dosing agar larutan tercampur rata
  if (now - lastDosingMs >= DOSING_COOLDOWN_MS) {
    pumpPhUp = (ph < PH_MIN);
    pumpPhDown = (ph > PH_MAX);
    pumpNutrient = (tds < TDS_MIN);
    if (pumpPhUp || pumpPhDown || pumpNutrient) {
      lastDosingMs = now;
    }
  } else if (now - lastDosingMs >= 2000) {
    // Matikan pompa dosing setelah 2 detik menyala agar tidak overdosis
    pumpPhUp = false;
    pumpPhDown = false;
    pumpNutrient = false;
  }

  pumpMixer = pumpPhUp || pumpPhDown || pumpNutrient || pumpRawWater;
  pumpNft = true;
  applyRelays();
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  Serial.print("Menghubungkan ke WiFi ");
  Serial.println(WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.print("\nWiFi terhubung! IP: ");
  Serial.println(WiFi.localIP());
}

void connectMQTT() {
  while (!mqtt.connected()) {
    Serial.print("Menghubungkan ke EMQX Cloud...");
    String clientId = "ESP32-Hidroponik-" + String((uint32_t)ESP.getEfuseMac(), HEX);
    if (mqtt.connect(clientId.c_str(), MQTT_USER, MQTT_PASS)) {
      Serial.println(" terhubung!");
    } else {
      Serial.print(" gagal, rc=");
      Serial.print(mqtt.state());
      Serial.println(" — coba lagi 5 detik");
      delay(5000);
    }
  }
}

void setup() {
  Serial.begin(115200);
  dht.begin();

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  int relays[] = {RELAY_NFT, RELAY_PH_UP, RELAY_PH_DOWN, RELAY_NUTRIENT, RELAY_RAW_WATER, RELAY_MIXER};
  for (int pin : relays) {
    pinMode(pin, OUTPUT);
  }
  applyRelays();

  connectWiFi();
  espClient.setInsecure(); // Untuk koneksi TLS cepat ke EMQX Cloud
  mqtt.setServer(MQTT_BROKER, MQTT_PORT);
  mqtt.setBufferSize(512);
}

void loop() {
  connectWiFi();
  if (!mqtt.connected()) {
    connectMQTT();
  }
  mqtt.loop();

  unsigned long now = millis();
  if (now - lastPublishMs >= PUBLISH_INTERVAL_MS) {
    lastPublishMs = now;

    float humidity = dht.readHumidity();
    float airTemp  = dht.readTemperature();
    if (isnan(humidity)) humidity = 65.0;
    if (isnan(airTemp))  airTemp  = 25.0;

    float ph         = readPH();
    float tds        = readTDS(airTemp);
    float distanceCm = readDistanceCm();
    float waterPct   = distanceToPercent(distanceCm);

    updateAutomation(ph, tds, waterPct);

    StaticJsonDocument<384> doc;
    doc["ph"]            = round(ph * 100.0) / 100.0;
    doc["tds"]           = round(tds);
    doc["reservoirTemp"] = round(airTemp * 10.0) / 10.0;
    doc["humidity"]      = round(humidity * 10.0) / 10.0;
    doc["waterDistance"] = round(distanceCm * 10.0) / 10.0;
    doc["waterLevel"]    = round(waterPct * 10.0) / 10.0;
    doc["waterFlow"]     = pumpNft;

    JsonObject pumps = doc.createNestedObject("pumps");
    pumps["nutrientA"] = pumpNutrient;
    pumps["nutrientB"] = pumpNutrient;
    pumps["phDown"]    = pumpPhDown;
    pumps["phUp"]      = pumpPhUp;
    pumps["nft"]       = pumpNft;
    pumps["rawWater"]  = pumpRawWater;
    pumps["mixer"]     = pumpMixer;

    char jsonBuffer[384];
    serializeJson(doc, jsonBuffer);

    if (mqtt.publish(MQTT_TOPIC, jsonBuffer)) {
      Serial.print("Terkirim ke EMQX: ");
      Serial.println(jsonBuffer);
    } else {
      Serial.println("Gagal publish ke EMQX!");
    }
  }
}
