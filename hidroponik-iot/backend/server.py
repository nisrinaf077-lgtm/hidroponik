"""Backend jembatan MQTT (EMQX Cloud) -> pengolahan data -> HTTP API untuk dashboard Netlify."""

from __future__ import annotations

import csv
import json
import os
import ssl
import threading
import time
from collections import deque
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

import paho.mqtt.client as mqtt

BASE_DIR = Path(__file__).resolve().parent


def load_env_file(env_path: Path) -> None:
    """Memuat variabel konfigurasi dari file .env tanpa library tambahan."""
    if not env_path.exists():
        return
    for raw_line in env_path.read_text(encoding="utf-8").splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        key, value = line.split("=", 1)
        os.environ.setdefault(key.strip(), value.strip().strip('"').strip("'"))


load_env_file(BASE_DIR / ".env")

MQTT_BROKER = os.environ.get("MQTT_BROKER", "d9b9bcfe.ala.asia-southeast1.emqxsl.com")
MQTT_PORT = int(os.environ.get("MQTT_PORT", "8883"))
MQTT_USERNAME = os.environ.get("MQTT_USERNAME", "hidroponikESP32")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "hidroponiksaiksaik")
MQTT_TOPIC = os.environ.get("MQTT_TOPIC", "hidroponik/sensor/data")
HTTP_PORT = int(os.environ.get("HTTP_PORT", "8000"))

TANK_EMPTY_CM = float(os.environ.get("TANK_EMPTY_CM", "30.0"))
TANK_FULL_CM = float(os.environ.get("TANK_FULL_CM", "5.0"))
CSV_LOG_INTERVAL_SEC = float(os.environ.get("CSV_LOG_INTERVAL_SEC", "10"))
CSV_LOG_FILE = BASE_DIR / os.environ.get("CSV_LOG_FILE", "data_hidroponik.csv")

PUMP_KEYS = ("nutrientA", "nutrientB", "phDown", "phUp", "nft", "rawWater", "mixer")
CSV_HEADERS = [
    "timestamp",
    "ph",
    "tds",
    "reservoirTemp",
    "humidity",
    "waterLevel",
    "waterVolumeLiters",
    "waterDistance",
    "waterFlow",
    "pumps",
]

state_lock = threading.Lock()
state: dict[str, Any] = {
    "mqtt_connected": False,
    "mqtt_error": None,
    "last_updated": None,
    "message_count": 0,
    "latest_payload": None,
    "history": deque(maxlen=50),
    "last_csv_write_ts": 0.0,
}


def compute_water_level_pct(distance_cm: float) -> float:
    """Mengonversi jarak sensor ultrasonik (cm) ke persentase isi tangki (0-100%)."""
    span = TANK_EMPTY_CM - TANK_FULL_CM
    if span <= 0:
        return 0.0
    pct = ((TANK_EMPTY_CM - distance_cm) / span) * 100.0
    return round(max(0.0, min(100.0, pct)), 1)


def to_float(value: Any, fallback: float) -> float:
    try:
        return float(value)
    except (TypeError, ValueError):
        return fallback


def process_sensor_payload(raw: dict[str, Any]) -> dict[str, Any]:
    """Menormalisasi dan mengolah payload mentah dari ESP32 menjadi skema JSON dashboard."""
    prev = state["latest_payload"] or {}
    prev_pumps = prev.get("pumps", {})

    distance = round(to_float(raw.get("waterDistance"), prev.get("waterDistance", 15.0)), 1)
    if "waterLevel" in raw and raw["waterLevel"] is not None:
        water_level = round(max(0.0, min(100.0, to_float(raw["waterLevel"], 0.0))), 1)
    else:
        water_level = compute_water_level_pct(distance)

    temp_raw = raw.get("reservoirTemp", raw.get("temp"))
    reservoir_temp = round(to_float(temp_raw, prev.get("reservoirTemp", 25.0)), 1)

    raw_pumps = raw.get("pumps") if isinstance(raw.get("pumps"), dict) else {}
    pumps = {
        key: bool(raw_pumps[key]) if key in raw_pumps else bool(prev_pumps.get(key, key == "nft"))
        for key in PUMP_KEYS
    }

    return {
        "ph": round(to_float(raw.get("ph"), prev.get("ph", 6.5)), 2),
        "tds": round(to_float(raw.get("tds"), prev.get("tds", 1100.0)), 1),
        "reservoirTemp": reservoir_temp,
        "humidity": round(to_float(raw.get("humidity"), prev.get("humidity", 65.0)), 1),
        "waterLevel": water_level,
        "waterDistance": distance,
        "waterFlow": bool(raw.get("waterFlow", prev.get("waterFlow", True))),
        "pumps": pumps,
    }


def append_csv_row(processed: dict[str, Any], timestamp_str: str) -> None:
    """Menyimpan hasil pengolahan data ke file CSV untuk catatan riwayat."""
    file_exists = CSV_LOG_FILE.exists() and CSV_LOG_FILE.stat().st_size > 0
    volume_liters = round(30.0 * processed["waterLevel"] / 100.0, 2)
    with CSV_LOG_FILE.open("a", newline="", encoding="utf-8") as f:
        writer = csv.writer(f)
        if not file_exists:
            writer.writerow(CSV_HEADERS)
        writer.writerow([
            timestamp_str,
            processed["ph"],
            processed["tds"],
            processed["reservoirTemp"],
            processed["humidity"],
            processed["waterLevel"],
            volume_liters,
            processed["waterDistance"],
            processed["waterFlow"],
            json.dumps(processed["pumps"], separators=(",", ":")),
        ])


def on_connect(client: mqtt.Client, userdata: Any, flags: Any, rc: Any, properties: Any = None) -> None:
    rc_code = getattr(rc, "value", rc)
    with state_lock:
        if rc_code == 0:
            state["mqtt_connected"] = True
            state["mqtt_error"] = None
        else:
            state["mqtt_connected"] = False
            state["mqtt_error"] = f"MQTT connect gagal (kode={rc_code})"

    if rc_code == 0:
        print(f"[MQTT] Terhubung ke {MQTT_BROKER}:{MQTT_PORT}, subscribe ke '{MQTT_TOPIC}'")
        client.subscribe(MQTT_TOPIC)
    else:
        print(f"[MQTT] Gagal terhubung (kode={rc_code}). Cek MQTT_USERNAME & MQTT_PASSWORD di .env")


def on_disconnect(client: mqtt.Client, userdata: Any, *args: Any) -> None:
    with state_lock:
        state["mqtt_connected"] = False
    print("[MQTT] Koneksi terputus, mencoba hubung ulang...")


def on_message(client: mqtt.Client, userdata: Any, msg: mqtt.MQTTMessage) -> None:
    try:
        raw = json.loads(msg.payload.decode("utf-8"))
        if not isinstance(raw, dict):
            return
    except (UnicodeDecodeError, json.JSONDecodeError) as exc:
        print(f"[MQTT] Payload bukan JSON valid: {exc}")
        return

    now = time.time()
    timestamp_str = datetime.now().isoformat(timespec="seconds")

    with state_lock:
        processed = process_sensor_payload(raw)
        state["latest_payload"] = processed
        state["last_updated"] = timestamp_str
        state["message_count"] += 1
        state["history"].append({"timestamp": timestamp_str, **processed})

        should_write_csv = (now - state["last_csv_write_ts"]) >= CSV_LOG_INTERVAL_SEC
        if should_write_csv:
            state["last_csv_write_ts"] = now

    if should_write_csv:
        append_csv_row(processed, timestamp_str)

    print(
        f"[{timestamp_str}] pH={processed['ph']} | TDS={processed['tds']} ppm | "
        f"Suhu={processed['reservoirTemp']} C | Hum={processed['humidity']}% | "
        f"Air={processed['waterLevel']}% ({processed['waterDistance']} cm)"
    )


def create_mqtt_client() -> mqtt.Client:
    if hasattr(mqtt, "CallbackAPIVersion"):
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="hidroponik-backend-py")
    else:
        client = mqtt.Client(client_id="hidroponik-backend-py")

    if MQTT_USERNAME:
        client.username_pw_set(MQTT_USERNAME, MQTT_PASSWORD)

    if MQTT_PORT == 8883:
        client.tls_set(cert_reqs=ssl.CERT_REQUIRED)
    client.on_connect = on_connect
    client.on_disconnect = on_disconnect
    client.on_message = on_message
    return client


class SensorHTTPHandler(BaseHTTPRequestHandler):
    """Menyajikan /api/sensors dengan header CORS agar dapat diakses dari Netlify."""

    def _send_cors_headers(self) -> None:
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "GET, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.send_header("Cache-Control", "no-store")

    def _send_json(self, status_code: int, payload: Any) -> None:
        body = json.dumps(payload).encode("utf-8")
        self.send_response(status_code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self._send_cors_headers()
        self.end_headers()
        self.wfile.write(body)

    def _send_html(self, status_code: int, html: str) -> None:
        body = html.encode("utf-8")
        self.send_response(status_code)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self._send_cors_headers()
        self.end_headers()
        self.wfile.write(body)

    def do_OPTIONS(self) -> None:
        self.send_response(204)
        self._send_cors_headers()
        self.end_headers()

    def do_GET(self) -> None:
        path = self.path.split("?", 1)[0]
        with state_lock:
            latest = state["latest_payload"]
            status_info = {
                "status": "running",
                "mqtt_broker": f"{MQTT_BROKER}:{MQTT_PORT}",
                "mqtt_topic": MQTT_TOPIC,
                "mqtt_connected": state["mqtt_connected"],
                "mqtt_error": state["mqtt_error"],
                "last_updated": state["last_updated"],
                "message_count": state["message_count"],
                "latest_payload": latest,
            }
            history_list = list(state["history"])

        if path == "/api/sensors":
            if latest is None:
                self._send_json(503, {"error": "Belum ada data sensor masuk dari MQTT"})
                return
            self._send_json(200, latest)
        elif path == "/api/history":
            self._send_json(200, {"count": len(history_list), "data": history_list})
        elif path == "/":
            mqtt_badge = "TERHUBUNG" if status_info["mqtt_connected"] else f"BELUM TERHUBUNG ({status_info['mqtt_error'] or 'menunggu'})"
            latest_json = json.dumps(latest, indent=2) if latest else "Belum ada data masuk..."
            html = f"""<!doctype html>
<html lang="id"><head><meta charset="utf-8"><meta http-equiv="refresh" content="3">
<title>Backend Hidroponik Aktif</title>
<style>body{{font-family:system-ui,sans-serif;max-width:680px;margin:32px auto;padding:0 16px;line-height:1.5}}
.card{{background:#f5f7fa;border:1px solid #d9e2ec;border-radius:10px;padding:16px;margin:16px 0}}
code,pre{{background:#eef2f6;padding:2px 6px;border-radius:6px}} pre{{padding:12px;overflow:auto}}</style></head>
<body>
<h2>Backend Hidroponik AKTIF</h2>
<div class="card">
  <p><b>Broker MQTT:</b> <code>{MQTT_BROKER}:{MQTT_PORT}</code></p>
  <p><b>Status MQTT:</b> {mqtt_badge}</p>
  <p><b>Topik:</b> <code>{MQTT_TOPIC}</code></p>
  <p><b>Total Pesan Diterima:</b> {status_info["message_count"]} (Update terakhir: {status_info["last_updated"] or "-"})</p>
</div>
<div class="card">
  <p><b>Cara sambungkan ke website Netlify kamu:</b></p>
  <ol>
    <li>Buka tab <b>Setelan</b> di website Netlify kamu.</li>
    <li>Pilih <b>IP WiFi Lokal (ESP32)</b>.</li>
    <li>Isi alamat: <code>http://localhost:{HTTP_PORT}</code> lalu klik <b>Simpan Koneksi</b>.</li>
  </ol>
</div>
<p><b>Data Sensor Terakhir (<code>/api/sensors</code>):</b></p>
<pre>{latest_json}</pre>
</body></html>"""
            self._send_html(200, html)
        else:
            self._send_json(404, {"error": "Endpoint tidak ditemukan"})

    def log_message(self, format: str, *args: Any) -> None:
        # Matikan log HTTP tiap 3 detik agar terminal tetap bersih untuk log sensor.
        return


def main() -> None:
    if MQTT_PORT == 8883 and (not MQTT_USERNAME or MQTT_USERNAME.startswith("ISI_")):
        print("[PERINGATAN] MQTT_USERNAME belum diisi di file .env!")
        print(f"Silakan salin .env.example menjadi .env di: {BASE_DIR}")

    mqtt_client = create_mqtt_client()
    try:
        mqtt_client.connect(MQTT_BROKER, MQTT_PORT, keepalive=60)
        mqtt_client.loop_start()
    except Exception as exc:
        with state_lock:
            state["mqtt_error"] = str(exc)
        print(f"[MQTT] Tidak dapat memulai koneksi ke {MQTT_BROKER}:{MQTT_PORT}: {exc}")

    server = ThreadingHTTPServer(("0.0.0.0", HTTP_PORT), SensorHTTPHandler)
    print(f"[HTTP] Server aktif di http://localhost:{HTTP_PORT}")
    print(f"[HTTP] Endpoint untuk dashboard Netlify: http://localhost:{HTTP_PORT}/api/sensors")
    print("Tekan Ctrl+C untuk berhenti.\n")

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nMenghentikan server...")
    finally:
        server.shutdown()
        mqtt_client.loop_stop()
        mqtt_client.disconnect()


if __name__ == "__main__":
    main()
