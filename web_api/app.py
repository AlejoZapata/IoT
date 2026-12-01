import json
import os
import re
import ssl
import time
from pathlib import Path
from typing import Optional

import httpx
import paho.mqtt.client as mqtt
from fastapi import FastAPI, HTTPException
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles
from pydantic import BaseModel

BASE_DIR = Path(__file__).resolve().parent
CERTS_DIR = Path(os.getenv("CERTS_DIR", BASE_DIR.parent / "certs"))
BROKER_HOST = os.getenv("MQTT_HOST", "localhost")
BROKER_PORT = int(os.getenv("MQTT_PORT", "8883"))
TOPIC_TELEMETRY = "esp32/telemetry"
TOPIC_CMD = "esp32/cmd"

LLM_API_URL = os.getenv("LLM_API_URL", "http://127.0.0.1:8081/v1/chat/completions")
LLM_API_KEY = os.getenv(
    "LLM_API_KEY",
    "022e481c1e9f734f40488b7abcf93df2c712125849fb58610b7a5d77708348fd",
)
LLM_MODEL = os.getenv(
    "LLM_MODEL",
    r"H:\llamacpp\models\qwen2.5-vl-7b-instruct-q4_k_m.gguf",
)

app = FastAPI(title="Proyecto IoT - MQTTS REST API")

latest_telemetry: dict = {}
last_update_ts: Optional[float] = None
mqtt_connected: bool = False


class CmdRequest(BaseModel):
    command: str


class AnalyzeProductRequest(BaseModel):
    image_base64: str
    mime_type: str = "image/jpeg"
    auto_apply: bool = True


def on_connect(client, userdata, flags, reason_code, properties=None):
    global mqtt_connected
    mqtt_connected = True
    client.subscribe(TOPIC_TELEMETRY)


def on_disconnect(client, userdata, flags, reason_code, properties=None):
    global mqtt_connected
    mqtt_connected = False


def on_message(client, userdata, msg):
    global latest_telemetry, last_update_ts
    try:
        latest_telemetry = json.loads(msg.payload.decode("utf-8", errors="replace"))
        last_update_ts = time.time()
    except json.JSONDecodeError:
        pass


mqtt_client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="web-api-client")
mqtt_client.tls_set(
    ca_certs=str(CERTS_DIR / "ca.crt"),
    certfile=str(CERTS_DIR / "pc_client.crt"),
    keyfile=str(CERTS_DIR / "pc_client.key"),
    tls_version=ssl.PROTOCOL_TLS_CLIENT,
)
mqtt_client.on_connect = on_connect
mqtt_client.on_disconnect = on_disconnect
mqtt_client.on_message = on_message


@app.on_event("startup")
def startup_event():
    mqtt_client.connect_async(BROKER_HOST, BROKER_PORT, keepalive=60)
    mqtt_client.loop_start()


@app.on_event("shutdown")
def shutdown_event():
    mqtt_client.loop_stop()
    mqtt_client.disconnect()


@app.get("/api/telemetry")
def get_telemetry():
    return {
        "connected": mqtt_connected,
        "last_update": last_update_ts,
        "data": latest_telemetry,
    }


@app.post("/api/cmd")
def send_command(req: CmdRequest):
    cmd = req.command.strip()
    if not cmd:
        raise HTTPException(status_code=400, detail="Comando vacío")
    if not mqtt_connected:
        raise HTTPException(status_code=503, detail="No conectado al broker MQTTS")
    info = mqtt_client.publish(TOPIC_CMD, cmd, qos=1)
    if info.rc != mqtt.MQTT_ERR_SUCCESS:
        raise HTTPException(status_code=500, detail="Error al publicar comando")
    return {"status": "sent", "command": cmd}


@app.post("/api/analyze-product")
async def analyze_product(req: AnalyzeProductRequest):
    t0 = time.time()
    prompt = (
        "Eres un experto en conservación y almacenamiento de productos. "
        "Analiza la imagen, identifica el producto principal y calcula la temperatura objetivo "
        "real (en °C) y la humedad relativa óptima (en %, de 20 a 95) específicas para ese producto "
        "(por ejemplo: bebidas frías ~4°C, frutas/verduras frescas según tipo 4-14°C y 80-95%, "
        "comida preparada refrigerada ~4°C, productos secos o metálicos ~20-22°C y 35-45%). "
        "Responde ÚNICAMENTE con un objeto JSON válido sin texto ni bloques markdown, usando este formato: "
        '{"product": "<nombre>", "target_temp": <numero_float>, "target_hum": <numero_float>}'
    )

    payload = {
        "model": LLM_MODEL,
        "messages": [
            {
                "role": "user",
                "content": [
                    {"type": "text", "text": prompt},
                    {
                        "type": "image_url",
                        "image_url": {
                            "url": f"data:{req.mime_type};base64,{req.image_base64}"
                        },
                    },
                ],
            }
        ],
        "temperature": 0.3,
        "max_tokens": 150,
    }

    headers = {
        "Authorization": f"Bearer {LLM_API_KEY}",
        "Content-Type": "application/json",
    }

    try:
        async with httpx.AsyncClient(timeout=120.0) as client:
            resp = await client.post(LLM_API_URL, json=payload, headers=headers)
            resp.raise_for_status()
            llm_json = resp.json()
    except httpx.HTTPError as e:
        raise HTTPException(status_code=502, detail=f"Error consultando Qwen2.5-VL: {e}")

    raw_text = llm_json["choices"][0]["message"]["content"].strip()
    match = re.search(r"\{.*\}", raw_text, re.DOTALL)
    if not match:
        raise HTTPException(status_code=502, detail=f"Respuesta IA no es JSON: {raw_text}")

    try:
        parsed = json.loads(match.group(0))
        product = str(parsed["product"])
        target_temp = float(parsed["target_temp"])
        target_hum = float(parsed["target_hum"])
    except (KeyError, ValueError, json.JSONDecodeError) as e:
        raise HTTPException(status_code=502, detail=f"JSON IA incompleto: {raw_text} ({e})")

    applied = False
    command_sent = f"T:{target_temp:.1f}, H:{target_hum:.1f}"
    if req.auto_apply and mqtt_connected:
        info = mqtt_client.publish(TOPIC_CMD, command_sent, qos=1)
        applied = info.rc == mqtt.MQTT_ERR_SUCCESS

    return {
        "product": product,
        "target_temp": target_temp,
        "target_hum": target_hum,
        "command": command_sent,
        "applied": applied,
        "elapsed_sec": round(time.time() - t0, 2),
    }


app.mount("/static", StaticFiles(directory=str(BASE_DIR / "static")), name="static")


@app.get("/")
def index():
    return FileResponse(str(BASE_DIR / "static" / "index.html"))
