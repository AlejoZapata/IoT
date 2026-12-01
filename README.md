# Proyecto IoT — Control Ambiental con ESP32-S3, MQTTS (mTLS), Raspberry Pi 4 e IA Local

Sistema integral de monitoreo y control ambiental (temperatura y humedad) con comunicación cifrada **MQTTS (mTLS)**, broker en **Raspberry Pi 4**, **API REST + Dashboard Web HTTPS** en `https://mqtt.aprendizaje-guiado.com` y **aplicación Android** con inferencia visual 100% local usando **SmolVLM2-500M**.

## Arquitectura General

```text
[DHT11 + 2x LM35 + 5 Relés] <──> [ESP32-S3 (ESP-IDF / FreeRTOS)]
                                         │ Wi-Fi 'test' + MQTTS mTLS (8883)
                                         ▼
              [Raspberry Pi 4 (192.168.137.160): Mosquitto + iot-tunnel.service]
                                         │ SSH Reverse Tunnel (-R 8883:127.0.0.1:8883)
                                         ▼
           [Servidor aprendizaje-guiado.com: Nginx HTTPS (443) -> FastAPI (8000)]
                                         │
           [Dashboard Web]  &  [App Android (Kotlin/Compose + SmolVLM2-500M local)]
```

## Estructura del Repositorio

- `src/`: Firmware ESP32-S3 (PlatformIO + ESP-IDF):
  - `main.c`: Tareas FreeRTOS (`sensors_task`, `control_task`, `display_task`, `cli_task`, `mqtts_telemetry_task`), histéresis (±0.5 °C / ±2.0 %) y protección térmica Peltier (>50 °C).
  - `dht11.c` / `dht11.h`: Driver DHT11 en modo Open-Drain con pull-up y sección crítica para coexistir con Wi-Fi/TLS.
  - `mqtts_client.c` / `mqtts_client.h`: Conexión Wi-Fi STA y cliente `esp_mqtt_client` con mTLS.
- `certs/`: Certificados públicos de la PKI local (`ca.crt`, `server.crt`, `esp32.crt`, `pc_client.crt`). *(Las llaves privadas `*.key` y `src/certs_embed.h` están excluidas en `.gitignore`.)*
- `mosquitto.conf` y `pc_mqtts_client.py`: Configuración de referencia del broker MQTTS y cliente CLI Python.
- `web_api/`: Backend FastAPI (`app.py`), dashboard web (`static/index.html`) y script de preparación para RPi4 (`setup_rpi4.sh`).
- `android_app/`: App Android nativa (Kotlin + Jetpack Compose) con `LocalSmolVlm.kt` para inferencia local con `llama.cpp` (`arm64-v8a`).
- `Documentacion_Proyecto_IoT.pdf`: Documentación técnica completa del proyecto.

## Protocolo MQTTS (mTLS)

- **Puerto:** `8883/TCP` con `require_certificate true` y `use_identity_as_username true`.
- **Tópico de telemetría (`esp32/telemetry`, QoS 0, cada 2 s):**
  ```json
  {"t_amb":20.2,"h_amb":54.0,"t_dis":27.77,"t_prod":19.11,"dht_ok":true,"dis_ok":true,"prod_ok":true,"target_temp":25.0,"temp_ctrl":false,"target_hum":50.0,"hum_ctrl":false,"relays":{"dis":false,"pel":false,"rad":false,"v_des":false,"hum":false},"overheat":false}
  ```
- **Tópico de comandos (`esp32/cmd`, QoS 1):** `T:<float>`, `H:<float>`, `T:<float>, H:<float>`, `STOP` / `PARAR`.

## Generación, Firma e Implementación de Certificados

```bash
# 1. CA raíz local
openssl genrsa -out certs/ca.key 2048
openssl req -x509 -new -nodes -key certs/ca.key -sha256 -days 3650 -out certs/ca.crt -subj "/CN=ProyectoIoT-CA"

# 2. Certificado del servidor Mosquitto con SAN multi-IP/DNS
openssl genrsa -out certs/server.key 2048
openssl req -new -key certs/server.key -out certs/server.csr -subj "/CN=192.168.137.160"
echo "subjectAltName=IP:192.168.137.160,IP:192.168.137.1,DNS:localhost" > certs/server_ext.cnf
openssl x509 -req -in certs/server.csr -CA certs/ca.crt -CAkey certs/ca.key -CAcreateserial -out certs/server.crt -days 3650 -sha256 -extfile certs/server_ext.cnf

# 3. Certificados de clientes (ESP32-S3 y API REST / PC)
openssl genrsa -out certs/esp32.key 2048
openssl req -new -key certs/esp32.key -out certs/esp32.csr -subj "/CN=esp32s3-client"
openssl x509 -req -in certs/esp32.csr -CA certs/ca.crt -CAkey certs/ca.key -CAcreateserial -out certs/esp32.crt -days 3650 -sha256

openssl genrsa -out certs/pc_client.key 2048
openssl req -new -key certs/pc_client.key -out certs/pc_client.csr -subj "/CN=pc-client"
openssl x509 -req -in certs/pc_client.csr -CA certs/ca.crt -CAkey certs/ca.key -CAcreateserial -out certs/pc_client.crt -days 3650 -sha256
```

- **Raspberry Pi 4:** `/etc/mosquitto/certs/` (`ca.crt`, `server.crt`, `server.key`) + `/etc/mosquitto/conf.d/iot_mqtts.conf`.
- **ESP32-S3:** Embeber `ca.crt`, `esp32.crt` y `esp32.key` en `src/certs_embed.h`.
- **Servidor Remoto (`iot-web.service`):** `~/iot_web_api/certs/` (`ca.crt`, `pc_client.crt`, `pc_client.key`).

## API REST (`https://mqtt.aprendizaje-guiado.com`)

| Método | Ruta | Descripción |
| :--- | :--- | :--- |
| `GET` | `/` | Dashboard web responsivo en tiempo real |
| `GET` | `/api/telemetry` | Última lectura JSON del ESP32-S3 y estado de conexión MQTTS |
| `POST` | `/api/cmd` | Envía comando (`{"command": "T:18.0, H:55.0"}`) a `esp32/cmd` |
| `POST` | `/api/analyze-product` | Endpoint opcional en servidor con Qwen2.5-VL 7B |

## App Android (SmolVLM2-500M Local)

1. Abrir `android_app/` en **Android Studio** (Gradle JDK 17/21).
2. En el primer análisis, la app descarga automáticamente `SmolVLM2-500M-Video-Instruct-Q8_0.gguf` y su proyector `mmproj` desde Hugging Face; a partir de ahí la detección funciona **100% offline** en el dispositivo.
3. Permite tomar foto o subir imagen de galería, muestra barra de progreso con promedio adaptativo de las últimas 5 ejecuciones y solicita confirmación (**Aceptar y Aplicar** / **Descartar**) antes de enviar la consigna al ESP32-S3.
