import json
import ssl
import sys
import threading
import paho.mqtt.client as mqtt

BROKER_HOST = "192.168.137.160"
BROKER_PORT = 8883
TOPIC_TELEMETRY = "esp32/telemetry"
TOPIC_CMD = "esp32/cmd"


def on_connect(client, userdata, flags, reason_code, properties=None):
    print(f"[MQTTS] Conectado al broker ({reason_code}). Suscrito a '{TOPIC_TELEMETRY}'.")
    client.subscribe(TOPIC_TELEMETRY)


def on_message(client, userdata, msg):
    payload = msg.payload.decode("utf-8", errors="replace")
    try:
        data = json.loads(payload)
        print(f"\n[TELEMETRÍA] {json.dumps(data, ensure_ascii=False)}")
    except json.JSONDecodeError:
        print(f"\n[TELEMETRÍA] {payload}")
    print("Comando> ", end="", flush=True)


def main():
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="pc-client")
    client.tls_set(
        ca_certs="certs/ca.crt",
        certfile="certs/pc_client.crt",
        keyfile="certs/pc_client.key",
        tls_version=ssl.PROTOCOL_TLS_CLIENT,
    )
    client.on_connect = on_connect
    client.on_message = on_message

    print(f"Conectando a MQTTS {BROKER_HOST}:{BROKER_PORT}...")
    client.connect(BROKER_HOST, BROKER_PORT, keepalive=60)
    client.loop_start()

    print("Escribe comandos (ej. T 24, H 55, STATUS, HELP) o 'exit' para salir.")
    try:
        while True:
            cmd = input("Comando> ").strip()
            if cmd.lower() in ("exit", "quit"):
                break
            if cmd:
                client.publish(TOPIC_CMD, cmd, qos=1)
    except (KeyboardInterrupt, EOFError):
        pass
    finally:
        client.loop_stop()
        client.disconnect()


if __name__ == "__main__":
    main()

