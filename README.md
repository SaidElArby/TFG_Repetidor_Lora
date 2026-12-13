# Nodo Base LoRa con Reticulum (TFG)

Firmware en C++ (PlatformIO / Arduino) para un nodo autónomo de comunicaciones LoRa basado en la pila **microReticulum** sobre **Heltec WiFi LoRa 32 V4 (ESP32-S3 + SX1262 + FEM GC1109)**.

## Características principales
- **Pila de red:** `microReticulum` con identidad criptográfica persistente en NVS, descubrimiento automático (`Announce`), tabla de hasta 16 vecinos y confirmación extremo a extremo (`Proof`).
- **Capa física LoRa (EU868):** 868 MHz, BW 125 kHz, SF8, CR 4/5, potencia TX 14 dBm y fragmentación automática para paquetes de hasta 508 bytes.
- **Control RF Heltec V4.2:** gestión del FEM GC1109 (`GPIO 7`, `GPIO 2`, `GPIO 46`) y conmutación TX/RX mediante `DIO2`.
- **Interfaz local:** pantalla OLED SSD1306 (128x64) con LVGL 8.4.0, 3 vistas rotatorias, botón `PRG`, overlays de eventos y modo de ahorro de energía por tensión de batería.
- **Comandos remotos (`CMD:`):** soporte para `CMD:PING`, `CMD:INFO` y `CMD:HASH` con cola de respuestas diferidas (600 ms).

## Estructura del proyecto
- `platformio.ini`: entorno `heltec_wifi_lora_32_V4`, build flags, partición `no_ota.csv` y dependencias.
- `src/main.cpp`: inicialización de Reticulum, gestión de vecinos, comandos y bucle principal no bloqueante.
- `src/LoRaInterface.h/.cpp`: driver de radio SX1262/FEM y protocolo de fragmentación.
- `src/display_ui.h/.cpp`: interfaz gráfica LVGL, vistas y control del botón `PRG`.
- `include/lv_conf.h`: configuración de LVGL para pantalla monocroma.

## Compilación y flasheo
Requiere [PlatformIO](https://platformio.org/). Desde la raíz del proyecto:

```bash
pio run -e heltec_wifi_lora_32_V4 -t upload
pio device monitor -b 115200
```

## Comandos por Monitor Serie (115200 baudios)
| Comando | Función |
| :--- | :--- |
| `/status` | Muestra identidad, destino, batería, vecino activo, RSSI/SNR y contadores RX/TX |
| `/announce` | Emite un paquete `Announce` del destino base (`tfg.nodo_base`) |
| `/ping` | Envía `CMD:PING` al vecino activo (devuelve uptime, RSSI y SNR) |
| `/info` | Envía `CMD:INFO` al vecino activo (devuelve telemetría de batería y enlace) |
| `/hash` | Envía `CMD:HASH` al vecino activo (devuelve Identity y Destination hash) |
| `<texto>` | Envía un mensaje de texto cifrado al vecino activo |
