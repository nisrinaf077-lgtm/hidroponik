"""Simulator pengirim data sensor hidroponik ke EMQX Cloud untuk pengujian tanpa ESP32."""

from __future__ import annotations

import json
import os
import random
import ssl
import time
from pathlib import Path

import paho.mqtt.client as mqtt

BASE_DIR = Path(__file__).resolve().parent


def load_env_file(env_path: Path) -> None:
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
MQTT_USERNAME = os.environ.get("MQTT_USERNAME", "")
MQTT_PASSWORD = os.environ.get("MQTT_PASSWORD", "")
MQTT_TOPIC = os.environ.get("MQTT_TOPIC", "hidroponik/sensor/data")


def main() -> None:
    if MQTT_PORT == 8883 and (not MQTT_USERNAME or MQTT_USERNAME.startswith("ISI_")):
        raise SystemExit("Isi dulu MQTT_USERNAME dan MQTT_PASSWORD di file .env sebelum menjalankan simulator.")

    if hasattr(mqtt, "CallbackAPIVersion"):
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="hidroponik-sim-py")
    else:
        client = mqtt.Client(client_id="hidroponik-sim-py")

    if MQTT_USERNAME:
        client.username_pw_set(MQTT_USERNAME, MQTT_PASSWORD)
    if MQTT_PORT == 8883:
        client.tls_set(cert_reqs=ssl.CERT_REQUIRED)
    client.connect(MQTT_BROKER, MQTT_PORT, keepalive=60)
    client.loop_start()

    print(f"Mengirim data simulasi ke {MQTT_BROKER}:{MQTT_PORT} topik '{MQTT_TOPIC}' tiap 3 detik...")
    print("Tekan Ctrl+C untuk berhenti.\n")

    try:
        while True:
            ph = round(random.uniform(6.35, 6.65), 2)
            tds = round(random.uniform(1060, 1220), 0)
            temp = round(random.uniform(22.0, 25.5), 1)
            hum = round(random.uniform(62.0, 74.0), 1)
            dist = round(random.uniform(11.0, 17.0), 1)

            payload = {
                "ph": ph,
                "tds": tds,
                "reservoirTemp": temp,
                "humidity": hum,
                "waterDistance": dist,
                "waterFlow": True,
                "pumps": {
                    "nutrientA": tds < 1050,
                    "nutrientB": tds < 1050,
                    "phDown": ph > 6.60,
                    "phUp": ph < 6.40,
                    "nft": True,
                    "rawWater": dist > 22.0,
                    "mixer": (tds < 1050) or (ph > 6.60) or (ph < 6.40),
                },
            }
            client.publish(MQTT_TOPIC, json.dumps(payload))
            print("Terkirim:", payload)
            time.sleep(3)
    except KeyboardInterrupt:
        print("\nSimulator dihentikan.")
    finally:
        client.loop_stop()
        client.disconnect()


if __name__ == "__main__":
    main()
