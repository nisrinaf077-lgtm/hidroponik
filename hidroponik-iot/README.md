# Sistem Pengolahan Data & Penghubung Hidroponik Otomatis (ESP32 → EMQX Cloud → Netlify)

Proyek ini menghubungkan **ESP32 (sensor pH, TDS, DHT22, jarak)** ke **dashboard Netlify** kamu secara real-time melalui **EMQX Cloud** tanpa mengubah situs Netlify yang sudah di-publish.

## Alur Kerja
1. **ESP32** (`esp32/hidroponik_esp32/hidroponik_esp32.ino`) membaca sensor, menjalankan kontrol pompa otomatis, dan mengirim data ke **EMQX Cloud** (`d9b9bcfe.ala.asia-southeast1.emqxsl.com:8883`).
2. **Backend Python** (`backend/server.py`) menerima data dari EMQX Cloud, menghitung persentase air tangki 30 L dari jarak `cm`, menyimpan riwayat otomatis ke `backend/data_hidroponik.csv`, dan menyediakan API di `http://localhost:8000/api/sensors`.
3. **Website Netlify** (`Setelan` → `IP WiFi Lokal (ESP32)` → `http://localhost:8000`) mengambil data dari backend setiap 3 detik.

---

## Cara Menjalankan (Langkah demi Langkah)

### 1. Siapkan Username & Password EMQX Cloud
Di EMQX Cloud → menu **Access Control** → **Authentication** → klik **+ Add** dan buat **Username** + **Password**.

### 2. Isi Pengaturan di File `.env`
Di dalam folder `backend/`, salin file `.env.example` menjadi `.env`, lalu isi `MQTT_USERNAME` dan `MQTT_PASSWORD` sesuai akun yang kamu buat di EMQX.

### 3. Install Library & Jalankan Backend di Laptop
Buka terminal di folder `backend/`:
```powershell
python -m pip install -r requirements.txt
python server.py
```
Biarkan terminal ini tetap terbuka.

### 4. Tes Tanpa Alat Dulu (Opsional, Sangat Disarankan!)
Buka terminal **kedua** di folder `backend/`, lalu jalankan:
```powershell
python test_simulator.py
```
Jika di terminal pertama (`server.py`) muncul angka pH, TDS, suhu, kelembapan, dan level air, berarti koneksi laptop ↔ EMQX Cloud sudah 100% berhasil!

### 5. Sambungkan ke Dashboard Netlify Kamu
1. Buka dashboard Netlify kamu di Chrome.
2. Masuk ke tab **Setelan**.
3. Pilih **IP WiFi Lokal (ESP32)**.
4. Masukkan **`http://localhost:8000`** lalu klik **Simpan Koneksi**.
5. Kembali ke **Beranda** — angka di dashboard akan langsung mengikuti data dari `server.py`!

### 6. Upload Kode ke ESP32
1. Buka `esp32/hidroponik_esp32/hidroponik_esp32.ino` di Arduino IDE.
2. Install library: `PubSubClient`, `ArduinoJson`, dan `DHT sensor library` (+ `Adafruit Unified Sensor`).
3. Sesuaikan `WIFI_SSID`, `WIFI_PASSWORD`, `MQTT_USER`, `MQTT_PASS`, serta nomor pin GPIO & kalibrasi pH/TDS/tangki di bagian atas kode.
4. Upload ke ESP32 (saat sudah di-upload, matikan `test_simulator.py`, cukup `server.py` yang menyala).
