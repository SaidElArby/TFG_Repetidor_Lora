#pragma once

#include <stddef.h>
#include <stdint.h>

// ===========================================================================
// Configuración centralizada — Nodo Base LoRa Reticulum (Heltec V4.2 / EU868)
// ===========================================================================

// ---------------------------------------------------------------------------
// 1. Parámetros Radio LoRa (EU868 / España)
// ---------------------------------------------------------------------------
static constexpr float CFG_LORA_FREQ_MHZ = 868.0f;
static constexpr float CFG_LORA_BW_KHZ = 125.0f;
static constexpr int CFG_LORA_SF = 8;
static constexpr int CFG_LORA_CR = 5; // 4/5
static constexpr int CFG_LORA_TX_POWER_DBM = 14;
static constexpr uint16_t CFG_LORA_PREAMBLE_LEN = 20;
static constexpr float CFG_LORA_TCXO_V = 1.8f;
static constexpr float CFG_LORA_OCP_MA = 140.0f;
static constexpr int CFG_LORA_MAX_PAYLOAD = 254;
static constexpr uint32_t CFG_LORA_SPLIT_RX_TIMEOUT_MS = 2000UL;

// ---------------------------------------------------------------------------
// 2. Pines Hardware Heltec WiFi LoRa 32 V4.2 (ESP32-S3 + SX1262 + FEM GC1109)
// ---------------------------------------------------------------------------
// Bus SPI y control SX1262
static constexpr int CFG_RADIO_SCLK_PIN = 9;
static constexpr int CFG_RADIO_MISO_PIN = 11;
static constexpr int CFG_RADIO_MOSI_PIN = 10;
static constexpr int CFG_RADIO_CS_PIN = 8;
static constexpr int CFG_RADIO_DIO1_PIN = 14;
static constexpr int CFG_RADIO_RST_PIN = 12;
static constexpr int CFG_RADIO_BUSY_PIN = 13;

// Amplificador frontal FEM (GC1109)
static constexpr int CFG_RADIO_VFEM_EN_PIN = 7;  // LORA_PA_PWR_EN (activo HIGH)
static constexpr int CFG_RADIO_FEM_CE_PIN = 2;   // LORA_PA_CSD    (activo HIGH)
static constexpr int CFG_RADIO_PA_MODE_PIN = 46; // LORA_PA_CPS    (activo HIGH)

// Pantalla OLED SSD1306 128x64 I2C y botón físico PRG
static constexpr uint8_t CFG_OLED_VEXT_PIN = 36; // Activo LOW
static constexpr uint8_t CFG_OLED_SDA_PIN = 17;
static constexpr uint8_t CFG_OLED_SCL_PIN = 18;
static constexpr uint8_t CFG_OLED_RST_PIN = 21;
static constexpr uint8_t CFG_PRG_BTN_PIN = 0;

static constexpr uint16_t CFG_OLED_WIDTH = 128;
static constexpr uint16_t CFG_OLED_HEIGHT = 64;
static constexpr uint32_t CFG_UI_REFRESH_INTERVAL_MS = 25UL;
static constexpr uint32_t CFG_VIEW_ROTATE_INTERVAL_MS = 4000UL;
static constexpr uint32_t CFG_OVERLAY_DURATION_MS = 2000UL;
static constexpr uint32_t CFG_BTN_DEBOUNCE_MS = 200UL;
static constexpr float CFG_OLED_POWER_SAVE_LOW_V = 3.40f;
static constexpr float CFG_OLED_POWER_SAVE_HYST_V = 3.48f;
static constexpr float CFG_OLED_VBAT_VALID_MIN_V = 2.50f;
static constexpr uint8_t CFG_OLED_LOW_BAT_STREAK_LIMIT = 5;

// Telemetría de batería 18650 (ADC) y LED integrado
static constexpr int CFG_BAT_ADC_PIN = 1;       // GPIO 1 (ADC1_CH0)
static constexpr int CFG_BAT_ADC_CTRL_PIN = 37; // GPIO 37 (ADC_Ctrl, HIGH en V4)
static constexpr int CFG_BAT_ADC_SAMPLES = 8;
static constexpr uint32_t CFG_BAT_ADC_SETTLE_US = 2000UL;
static constexpr uint32_t CFG_BAT_ADC_SAMPLE_US = 250UL;
static constexpr float CFG_BAT_DIVIDER_FACTOR = 4.9f; // (390k + 100k) / 100k
static constexpr float CFG_BAT_MIN_V = 3.0f;
static constexpr float CFG_BAT_MAX_V = 4.2f;
static constexpr int CFG_LED_PIN = 35;

// ---------------------------------------------------------------------------
// 3. Límites de colas, vecinos y temporizaciones de protocolo
// ---------------------------------------------------------------------------
static constexpr uint32_t CFG_SERVICE_REPLY_DELAY_MS = 600UL;
static constexpr uint32_t CFG_SERVICE_REPLY_SPACING_MS = 650UL;
static constexpr uint32_t CFG_AUTO_ANNOUNCE_INTERVAL_MS = 60000UL;
static constexpr uint32_t CFG_PEER_PRUNE_INTERVAL_MS = 30000UL;
static constexpr uint32_t CFG_PEER_EXPIRE_MS = 900000UL; // 15 min
static constexpr uint32_t CFG_UI_TELEMETRY_SYNC_MS = 1000UL;

static constexpr size_t CFG_MAX_KNOWN_PEERS = 16;
static constexpr size_t CFG_MAX_PENDING_REPLIES = 12;
static constexpr size_t CFG_MAX_SERIAL_LINE = 380;

// ---------------------------------------------------------------------------
// 4. Persistencia NVS, Servicios de infraestructura y Rate Limiting (ETSI)
// ---------------------------------------------------------------------------
static constexpr const char *CFG_NVS_IDENTITY_NS = "rns_tfg";
static constexpr const char *CFG_NVS_IDENTITY_KEY = "prv_key";
static constexpr const char *CFG_NVS_CONTACTS_NS = "rns_contacts";

static constexpr size_t CFG_SVC_MAX_ALIASES = 16;
static constexpr size_t CFG_SVC_ALIAS_MAX_LEN = 20;

static constexpr size_t CFG_SVC_MAX_TELEMETRY = 16;
static constexpr size_t CFG_SVC_TELEM_KEY_MAX_LEN = 20;
static constexpr size_t CFG_SVC_TELEM_VAL_MAX_LEN = 48;

static constexpr size_t CFG_SVC_MAX_MAILBOX = 12;
static constexpr size_t CFG_SVC_MAIL_TEXT_MAX_LEN = 120;

static constexpr size_t CFG_SVC_MAX_CONTACTS = 16;
static constexpr size_t CFG_SVC_CONTACT_NAME_MAX_LEN = 20;

static constexpr uint32_t CFG_SVC_ALIAS_TTL_MS = 1800000UL;             // 30 min
static constexpr uint32_t CFG_SVC_TELEM_TTL_MS = 1800000UL;             // 30 min
static constexpr uint32_t CFG_SVC_MAILBOX_TTL_MS = 3600000UL;           // 60 min
static constexpr uint32_t CFG_SVC_MAILBOX_INFLIGHT_TIMEOUT_MS = 30000UL; // 30 s

// Protección anti-spam (normativa ETSI 868 MHz)
static constexpr size_t CFG_RATE_LIMIT_MAX_SLOTS = 16;
static constexpr uint32_t CFG_RATE_LIMIT_WINDOW_MS = 60000UL; // 60 s
static constexpr uint16_t CFG_RATE_LIMIT_MAX_CMDS = 20;       // 20 CMD/min por remitente
