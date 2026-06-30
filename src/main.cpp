#include <Arduino.h>
#include <RadioLib.h>

// Configuración de pines para Heltec WiFi LoRa 32 (V4) / ESP32 + SX1262
#define NSS_PIN 8
#define DIO1_PIN 14
#define NRST_PIN 12
#define BUSY_PIN 13

SX1262 radio = new Module(NSS_PIN, DIO1_PIN, NRST_PIN, BUSY_PIN);

// ====================================================================
// ESTRUCTURA ANTI-BUCLES (MEMORIA A CORTO PLAZO)
// ====================================================================
const int MAX_HISTORIAL = 10; // Cantidad de mensajes que recordará
String historialMensajes[MAX_HISTORIAL];
int indiceHistorial = 0;

// Función que revisa si el mensaje ya está en nuestro historial
bool esMensajeDuplicado(String mensaje) {
  for (int i = 0; i < MAX_HISTORIAL; i++) {
    if (historialMensajes[i] == mensaje) {
      return true; // El mensaje ya se retransmitió recientemente
    }
  }
  return false; // Es un mensaje totalmente nuevo
}

// Función para añadir un mensaje al historial (sobreescribe el más antiguo)
void registrarMensaje(String mensaje) {
  historialMensajes[indiceHistorial] = mensaje;
  indiceHistorial =
      (indiceHistorial + 1) % MAX_HISTORIAL; // Lógica de búfer circular
}
// ====================================================================

void setup() {
  Serial.begin(115200);
  delay(2000);

  Serial.println(F("======================================="));
  Serial.println(F("   NODO REPETIDOR INTELIGENTE v1.0   "));
  Serial.println(F("======================================="));
  Serial.print(F("[INIT] Iniciando radio SX1262... "));

  // Configuración de red: 868MHz (Europa), BW 125kHz, SF 9
  int state = radio.begin(868.0, 125.0, 9, 7, 18, 22);

  if (state == RADIOLIB_ERR_NONE) {
    Serial.println(F("OK."));
    Serial.println(F("[INIT] Antena en modo escucha."));
  } else {
    Serial.print(F("ERROR código: "));
    Serial.println(state);
    while (true)
      ; // Bucle infinito si falla el hardware
  }
}

void loop() {
  String mensajeEntrante;

  // Escucha activa en el aire
  int estadoRecepcion = radio.receive(mensajeEntrante);

  if (estadoRecepcion == RADIOLIB_ERR_NONE) {
    Serial.println(F("\n>>> PAQUETE INTERCEPTADO <<<"));
    Serial.print(F("Contenido: "));
    Serial.println(mensajeEntrante);
    Serial.print(F("Señal (RSSI): "));
    Serial.print(radio.getRSSI());
    Serial.println(F(" dBm"));

    // PASO CLAVE: Evaluar si el paquete causa un bucle
    if (esMensajeDuplicado(mensajeEntrante)) {
      Serial.println(
          F("[FILTRO] Mensaje duplicado. Descartando para evitar bucle."));
    } else {
      Serial.println(F("[FILTRO] Mensaje nuevo. Procesando retransmisión..."));

      // Guardamos el mensaje en memoria para no volver a repetirlo
      registrarMensaje(mensajeEntrante);

      // Breve pausa para no colisionar con el emisor original
      delay(250);

      // Retransmitir al aire
      int estadoTransmision = radio.transmit(mensajeEntrante);

      if (estadoTransmision == RADIOLIB_ERR_NONE) {
        Serial.println(F("[TX] Retransmisión completada con éxito."));
      } else {
        Serial.print(F("[TX] Fallo en transmisión. Error: "));
        Serial.println(estadoTransmision);
      }
    }
  }
}