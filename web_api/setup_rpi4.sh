#!/usr/bin/env bash
set -e

echo "=== Instalando dependencias en Raspberry Pi 4 ==="
sudo apt-get update
sudo apt-get install -y mosquitto mosquitto-clients python3-venv python3-pip autossh

echo "=== Configurando entorno virtual Python para API REST ==="
python3 -m venv venv
./venv/bin/pip install --upgrade pip
./venv/bin/pip install -r requirements.txt

echo "=== Listo! Para iniciar ==="
echo "1. Broker MQTTS: sudo mosquitto -c ../mosquitto.conf -d"
echo "2. API REST Web: ./venv/bin/uvicorn app:app --host 0.0.0.0 --port 8000"
echo "3. Túnel hacia servidor remoto (opcional):"
echo "   autossh -M 0 -N -R 8000:127.0.0.1:8000 -p 2222 jbcgames@aprendizaje-guiado.com"

