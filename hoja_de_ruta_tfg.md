# Hoja de Ruta Recomendada para el TFG (Red LoRa)

> [!TIP]
> **Regla de oro en proyectos de hardware:** Prueba el hardware con código que sepas que funciona *antes* de escribir tu propio código complejo. Si algo falla, sabrás que es culpa de tu código y no de un cable suelto.

## Fase 1: Validación del Hardware (Con Reticulum) - **[ESTADO ACTUAL]**
*El objetivo aquí no es tener el código final, sino confirmar que las placas físicas pueden "hablar" entre sí.*

### Software de validación (Completado)
- [x] **Interfaz radio Heltec V4 (`LoRaInterface`):** Configuración SX1262 (868 MHz, BW 125 kHz, SF 8, CR 4/5, 14 dBm) con control del FEM externo (`VFEM_EN`, `FEM_CE`, `PA_MODE`) y propagación de RSSI/SNR hacia `microReticulum`.
- [x] **Persistencia de identidad en Flash/NVS (`Preferences.h`):** La clave privada de `my_identity` se guarda la primera vez y se reutiliza en los siguientes reinicios, manteniendo fijo el `destination_hash`.
- [x] **Descubrimiento automático de vecinos (`PeerAnnounceHandler`):** Captura el `destination_hash` e identidad pública de otras placas al recibir su `announce` (ignorando el propio).
- [x] **Recepción de mensajes (`on_packet_received`):** Callback en `base_dest` que imprime por Monitor Serie el texto plano recibido junto con RSSI y SNR.
- [x] **Consola interactiva por Monitor Serie (`115200` baudios):** Soporta `/announce`, `/status` y envío directo de mensajes de texto al vecino descubierto.

### Validación física en placas (Pendiente)
- [ ] **Montaje básico:** Conecta las antenas a las dos placas **Heltec WiFi LoRa 32 V4** antes de alimentarlas. **NUNCA enciendas una placa LoRa sin la antena puesta**, puedes quemar el amplificador de radio / FEM.
- [ ] **Flasheo:** Compila y sube el firmware actual a ambas placas (`pio run -t upload`) y abre dos monitores serie a `115200` baudios (`pio device monitor -b 115200`).
- [ ] **Verificar persistencia de hash:** Reinicia una placa (botón `RST`) y ejecuta `/status` para comprobar que su `Destination hash propio` no cambia entre reinicios.
- [ ] **Descubrimiento mutuo (`/announce`):** En la Placa A, ejecuta `/announce` para que la Placa B la descubra (y viceversa en la Placa B). Verifica con `/status` en ambas placas que `Vecino descubierto` muestra `SI (<hash>)`.
- [ ] **Prueba de comunicación bidireccional:** Escribe un mensaje en el monitor serie de la Placa A y comprueba que aparece en la Placa B junto con `RSSI` y `SNR`. Responde desde la Placa B hacia la Placa A.
- [ ] **Prueba de distancia (Opcional pero recomendada):** Separa las placas (otra habitación o exterior) y observa la evolución de RSSI/SNR con distintos mensajes.

## Fase 2: Desarrollo del Protocolo Propio (Sin Reticulum)
*Una vez sabes que el hardware funciona perfectamente, pasamos a cumplir el requisito del tutor.*

- [ ] **Limpieza de código:** Eliminar las referencias a `microReticulum` y preparar el `main.cpp` para usar solo `RadioLib`.
- [ ] **Diseño de la Trama:** Definir en papel (o en un `.h`) cómo será tu paquete de datos. Ejemplo: `[ID Destino] [ID Origen] [TTL] [Mensaje]`.
- [ ] **Ping-Pong Básico:** Programar un código muy simple donde el Nodo A envía "Hola" y el Nodo B responde "Recibido".
- [ ] **Prueba en hardware:** Subir este nuevo código a las placas y comprobar que siguen comunicándose.

## Fase 3: Lógica del Repetidor (Algoritmo TTL)
*Añadir la inteligencia a la red para que los mensajes puedan saltar.*

- [ ] **Implementar salto:** Trasladar la lógica del TTL que tenías en `LoRaInterface.cpp` a tu nuevo flujo de recepción.
- [ ] **Prueba de 3 nodos (Si es posible):** Tener un Nodo A (Emisor), Nodo B (Repetidor) y Nodo C (Receptor final). Comprobar que si A envía a C con TTL=2, el mensaje llega gracias a B.

## Fase 4: El Servidor Central
*Desarrollo de la aplicación o nodo que centraliza la red.*

- [ ] **Definir el Servidor:** Decidir si el servidor será simplemente una de las placas conectada por USB a un PC (que guarda los logs) o si estará conectado a WiFi mandando datos a una base de datos.
- [ ] **Programación del Nodo Servidor:** Hacer que este nodo específico no solo repita mensajes, sino que los procese, los muestre en una pantalla (si tiene) o los mande por puerto serie en un formato fácil de leer (como JSON).

## Fase 5: Memoria y Documentación
*Esta fase se hace en paralelo, pero se remata al final.*

- [ ] **Esquemas:** Dibujar la arquitectura final de tu servidor vs clientes.
- [ ] **Documentar el protocolo:** Explicar por qué elegiste los bytes de tu trama.
- [ ] **Análisis de resultados:** Incluir las pruebas de alcance y de los saltos TTL.
