# Nodo Base LoRa con Reticulum (TFG)

Firmware en C++ (PlatformIO / Arduino) para un nodo autónomo de comunicaciones LoRa basado en la pila **microReticulum** sobre **Heltec WiFi LoRa 32 V4** (ESP32-S3 + SX1262 + FEM GC1109).

## Características principales

* **Pila de red:** `microReticulum` con identidad criptográfica persistente en NVS, descubrimiento automático (`Announce`), tabla de hasta 16 vecinos y confirmación extremo a extremo (`Proof`).
* **Capa física LoRa (EU868):** 868 MHz, BW 125 kHz, SF8, CR 4/5, potencia TX 14 dBm y fragmentación automática para paquetes de hasta 508 bytes.
* **Control RF Heltec V4.2:** gestión del FEM GC1109 (`GPIO 7`, `GPIO 2`, `GPIO 46`) y conmutación TX/RX mediante `DIO2`.
* **Servicios v2.0 (`src/services.h/.cpp`):**
  * **Directorio de alias autenticado:** registro firmado con **Ed25519** (`CMD:REG`), consulta directa e inversa (`CMD:RESOLVE`), versionado y TTL de 30 minutos.
  * **Agenda local NVS + TOFU:** almacenamiento atómico en NVS de hasta 16 contactos con detección y alerta en consola/OLED ante cambios inesperados de hash.
  * **Buzón diferido con entrega garantizada:** cola de hasta 12 mensajes que solo se eliminan tras recibir el `Proof` criptográfico del destinatario.
  * **Alertas selectivas y telemetría:** difusión global o dirigida por alias (`/alert`) y diagnóstico remoto de salud del nodo (`/health`).
  * **Protección de canal (ETSI 868 MHz):** *Rate Limiting* de 20 comandos `CMD:`/min por remitente.
* **Interfaz local:** pantalla OLED SSD1306 (128x64) con LVGL 8.4.0, 3 vistas rotatorias, botón `PRG`, *overlays* de eventos y modo de ahorro de energía por tensión de batería.

## Estructura del proyecto

* `platformio.ini`: entorno `heltec_wifi_lora_32_V4`, *build flags*, partición `no_ota.csv` y dependencias.
* `include/config.h`: centralización de constantes RF (EU868), pines Heltec V4, límites de colas, TTLs y *Rate Limiting*.
* `include/lv_conf.h`: configuración de LVGL para pantalla monocroma.
* `src/main.cpp`: inicialización de Reticulum, gestión de vecinos, cola de respuestas diferidas, consola serie y bucle principal no bloqueante.
* `src/services.h/.cpp`: lógica de directorio Ed25519, telemetría, buzón con `Proof`, agenda NVS/TOFU y *Rate Limiting*.
* `src/LoRaInterface.h/.cpp`: driver de radio SX1262/FEM y protocolo de fragmentación.
* `src/display_ui.h/.cpp`: interfaz gráfica LVGL, vistas y control del botón `PRG`.

## Compilación y flasheo

Requiere PlatformIO. Desde la raíz del proyecto:

```bash
pio run -e heltec_wifi_lora_32_V4 -t upload
pio device monitor -b 115200
```

## Comandos por Monitor Serie (115200 baudios)

| Comando | Función |
| :--- | :--- |
| `/status` | Muestra identidad, destino, batería, vecino activo, RSSI/SNR y contadores RX/TX |
| `/announce` | Emite un paquete `Announce` del destino base (`tfg.nodo_base`) |
| `/ping` | Envía `CMD:PING` al vecino activo (devuelve *uptime*, RSSI y SNR) |
| `/info` | Envía `CMD:INFO` al vecino activo (devuelve telemetría de batería y enlace) |
| `/hash` | Envía `CMD:HASH` al vecino activo (devuelve *Identity* y *Destination hash*) |
| `/health` | Diagnóstico remoto: batería, *uptime*, *heap* libre, vecinos y ocupación de servicios |
| `/reg <alias>` | Registra el alias propio firmado con Ed25519 en el directorio del nodo base |
| `/resolve <alias\|hash>` | Resolución directa (`alias → hash`) o inversa (`hash → alias`) con guardado TOFU |
| `/pub <clave>=<valor>` | Publica o actualiza un par clave-valor en la caché de telemetría remota (TTL 30 min) |
| `/get <clave>` | Consulta un valor en la caché de telemetría remota junto con su antigüedad |
| `/drop <alias> <texto>` | Deja un mensaje en el buzón diferido con entrega garantizada por `Proof` |
| `/alert <all\|alias> <texto>` | Envía una alerta general o dirigida a un alias registrado |
| `/contact list\|add\|del` | Gestiona la agenda local de contactos persistente en NVS |
| `/services` | Muestra en consola el estado local del directorio, caché de telemetría, buzón y agenda NVS |
| `/log [info\|debug]` | Consulta o cambia el nivel de trazas de Reticulum en vivo |
| `<texto>` | Envía un mensaje de texto cifrado al vecino activo |
