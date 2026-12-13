#include "LoRaInterface.h"
#include "display_ui.h"
#include <Arduino.h>
#include <Preferences.h>
#include <cctype>
#include <cstdio>
#include <deque>
#include <microReticulum.h>
#include <microStore/Adapters/UniversalFileSystem.h>
#include <microStore/FileSystem.h>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Configuración de telemetría de batería 18650 (Heltec WiFi LoRa 32 V4)
// ---------------------------------------------------------------------------
static constexpr int BAT_ADC_PIN = 1;       // GPIO 1 (ADC1_CH0)
static constexpr int BAT_ADC_CTRL_PIN = 37; // GPIO 37 (ADC_Ctrl, HIGH en V4)
static constexpr int BAT_ADC_SAMPLES = 8;
static constexpr uint32_t BAT_ADC_SETTLE_US = 2000;
static constexpr uint32_t BAT_ADC_SAMPLE_US = 250;
static constexpr float BAT_DIVIDER_FACTOR = 4.9f; // Divisor 390k + 100k / 100k
static constexpr float BAT_MIN_V = 3.0f;
static constexpr float BAT_MAX_V = 4.2f;

// ---------------------------------------------------------------------------
// Tiempos y constantes del protocolo
// ---------------------------------------------------------------------------
static constexpr uint32_t SERVICE_REPLY_DELAY_MS = 600;
static constexpr uint32_t AUTO_ANNOUNCE_INTERVAL_MS = 60000;
static constexpr uint32_t PEER_PRUNE_INTERVAL_MS = 30000;
static constexpr uint32_t PEER_EXPIRE_MS = 900000; // 15 minutos
static constexpr uint32_t UI_TELEMETRY_SYNC_MS = 1000;
static constexpr size_t MAX_KNOWN_PEERS = 16;
static constexpr size_t MAX_PENDING_REPLIES = 4;
static constexpr size_t MAX_SERIAL_LINE = 380;

static constexpr const char *NVS_NAMESPACE = "rns_tfg";
static constexpr const char *NVS_PRV_KEY = "prv_key";

#ifndef LED_BUILTIN
#define LED_BUILTIN 35
#endif

struct KnownPeer {
  RNS::Bytes destination_hash;
  RNS::Bytes identity_hash;
  RNS::Identity identity{RNS::Type::NONE};
  uint32_t last_seen_ms = 0;
};

struct PendingReply {
  std::string cmd;
  std::string text;
  RNS::Bytes dest_hash;
  uint32_t ready_at_ms = 0;
};

struct BatteryTelemetry {
  float voltage = 0.0f;
  int percentage = 0;
};

RNS::Reticulum reticulum({RNS::Type::NONE});
RNS::Interface lora_interface(RNS::Type::NONE);
RNS::Identity my_identity({RNS::Type::NONE});
RNS::Destination base_dest({RNS::Type::NONE});

static std::vector<KnownPeer> known_peers;
static std::deque<PendingReply> pending_replies;

static std::string serial_line_buf;
static uint32_t last_auto_announce_ms = 0;
static uint32_t last_peer_prune_ms = 0;
static uint32_t last_ui_sync_ms = 0;
static unsigned long ultimoLatido = 0;
static bool estadoLed = false;

static uint32_t rx_packet_count = 0;
static uint32_t tx_packet_count = 0;
static std::string last_service_label = "En espera...";
static std::string current_radio_state = "OK";
static std::string own_dest_hex_cache;
static BatteryTelemetry latest_battery;

static std::string trim_copy(std::string s) {
  while (!s.empty() &&
         (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' ||
          s.back() == '\t')) {
    s.pop_back();
  }
  size_t start = 0;
  while (start < s.size() &&
         (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' ||
          s[start] == '\n')) {
    ++start;
  }
  if (start > 0) {
    s.erase(0, start);
  }
  return s;
}

static std::string format_one_decimal(float value) {
  if (RNS::Type::isNan(value)) {
    return "N/A";
  }
  char buf[24];
  std::snprintf(buf, sizeof(buf), "%.1f", value);
  return std::string(buf);
}

static bool parse_hex_hash_32(const std::string &hex, RNS::Bytes &out_hash) {
  if (hex.size() != 32) {
    return false;
  }
  for (size_t i = 0; i < hex.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(hex[i]))) {
      return false;
    }
  }
  out_hash.clear();
  out_hash.assignHex(hex.c_str());
  return out_hash.size() == RNS::Type::Reticulum::DESTINATION_LENGTH;
}

static BatteryTelemetry read_battery_telemetry() {
  digitalWrite(BAT_ADC_CTRL_PIN, HIGH);
  delayMicroseconds(BAT_ADC_SETTLE_US);

  uint32_t sum_mv = 0;
  for (int i = 0; i < BAT_ADC_SAMPLES; ++i) {
    sum_mv += analogReadMilliVolts(BAT_ADC_PIN);
    delayMicroseconds(BAT_ADC_SAMPLE_US);
  }

  digitalWrite(BAT_ADC_CTRL_PIN, LOW);

  float avg_adc_v =
      (static_cast<float>(sum_mv) / BAT_ADC_SAMPLES) / 1000.0f;
  float vbat = avg_adc_v * BAT_DIVIDER_FACTOR;

  float pct = ((vbat - BAT_MIN_V) / (BAT_MAX_V - BAT_MIN_V)) * 100.0f;
  if (pct < 0.0f) {
    pct = 0.0f;
  }
  if (pct > 100.0f) {
    pct = 100.0f;
  }

  BatteryTelemetry tel;
  tel.voltage = vbat;
  tel.percentage = static_cast<int>(pct + 0.5f);
  return tel;
}

static KnownPeer *find_peer_by_dest(const RNS::Bytes &dest_hash) {
  if (!dest_hash) {
    return nullptr;
  }
  for (auto &peer : known_peers) {
    if (peer.destination_hash == dest_hash) {
      return &peer;
    }
  }
  return nullptr;
}

static const KnownPeer *get_active_peer() {
  if (known_peers.empty()) {
    return nullptr;
  }
  return &known_peers.back();
}

static void sync_display_telemetry(bool refresh_adc) {
  if (refresh_adc) {
    latest_battery = read_battery_telemetry();
  }

  DisplayTelemetry ui_tel;
  ui_tel.battery_voltage = latest_battery.voltage;
  ui_tel.battery_percent = latest_battery.percentage;
  ui_tel.uptime_sec = millis() / 1000UL;
  ui_tel.peer_count = static_cast<uint16_t>(known_peers.size());

  if (lora_interface && !RNS::Type::isNan(lora_interface.r_stat_rssi()) &&
      !RNS::Type::isNan(lora_interface.r_stat_snr())) {
    ui_tel.last_rssi = lora_interface.r_stat_rssi();
    ui_tel.last_snr = lora_interface.r_stat_snr();
    ui_tel.has_signal_stats = true;
  }

  ui_tel.rx_count = rx_packet_count;
  ui_tel.tx_count = tx_packet_count;
  ui_tel.node_id_hex = own_dest_hex_cache.c_str();
  ui_tel.radio_state = current_radio_state.c_str();
  ui_tel.last_service = last_service_label.c_str();

  display_ui_update_telemetry(ui_tel);
}

static void prune_expired_peers() {
  uint32_t now = millis();
  size_t before = known_peers.size();
  for (size_t i = 0; i < known_peers.size();) {
    if (static_cast<uint32_t>(now - known_peers[i].last_seen_ms) >
        PEER_EXPIRE_MS) {
      Serial.printf("[VECINO] Expirado por inactividad (>15m): %s\n",
                    known_peers[i].destination_hash.toHex().c_str());
      known_peers.erase(known_peers.begin() + static_cast<ptrdiff_t>(i));
    } else {
      ++i;
    }
  }
  if (known_peers.size() != before) {
    sync_display_telemetry(false);
  }
}

static RNS::Identity load_or_create_identity() {
  static constexpr size_t expected_len = RNS::Type::Identity::KEYSIZE / 8;
  Preferences prefs;

  if (!prefs.begin(NVS_NAMESPACE, false)) {
    WARNING("No se pudo abrir NVS (Preferences); creando identidad temporal.");
    return RNS::Identity(true);
  }

  size_t stored_len = prefs.getBytesLength(NVS_PRV_KEY);
  if (stored_len == expected_len) {
    uint8_t key_buf[expected_len];
    size_t read_len = prefs.getBytes(NVS_PRV_KEY, key_buf, expected_len);
    if (read_len == expected_len) {
      RNS::Identity loaded(false);
      RNS::Bytes prv_bytes(key_buf, expected_len);
      if (loaded.load_private_key(prv_bytes)) {
        prefs.end();
        INFOF("Identidad cargada desde NVS. Hash: %s",
              loaded.hash().toHex().c_str());
        return loaded;
      }
      WARNING("Clave privada en NVS invalida; regenerando identidad...");
    }
  }

  RNS::Identity created(true);
  RNS::Bytes prv_bytes = created.get_private_key();
  size_t written =
      prefs.putBytes(NVS_PRV_KEY, prv_bytes.data(), prv_bytes.size());
  prefs.end();

  if (written == prv_bytes.size()) {
    INFOF("Nueva identidad generada y guardada en NVS. Hash: %s",
          created.hash().toHex().c_str());
  } else {
    WARNING("Nueva identidad generada, pero fallo al guardar en NVS.");
  }
  return created;
}

class PeerAnnounceHandler : public RNS::AnnounceHandler {
public:
  PeerAnnounceHandler(const char *aspect_filter = nullptr)
      : AnnounceHandler(aspect_filter) {}
  virtual ~PeerAnnounceHandler() {}

  virtual void received_announce(const RNS::Bytes &destination_hash,
                                 const RNS::Identity &announced_identity,
                                 const RNS::Bytes &app_data) override {
    (void)app_data;

    if (base_dest && destination_hash == base_dest.hash()) {
      return;
    }
    if (my_identity && announced_identity &&
        announced_identity.hash() == my_identity.hash()) {
      return;
    }

    RNS::Identity resolved_id = announced_identity;
    if (!resolved_id) {
      resolved_id = RNS::Identity::recall(destination_hash);
    }

    RNS::Bytes id_hash;
    if (resolved_id) {
      id_hash = resolved_id.hash();
    }

    KnownPeer *existing = find_peer_by_dest(destination_hash);
    if (existing != nullptr) {
      if (resolved_id) {
        existing->identity = resolved_id;
        existing->identity_hash = id_hash;
      }
      existing->last_seen_ms = millis();
      KnownPeer updated = *existing;
      for (size_t i = 0; i < known_peers.size(); ++i) {
        if (known_peers[i].destination_hash == destination_hash) {
          known_peers.erase(known_peers.begin() + static_cast<ptrdiff_t>(i));
          break;
        }
      }
      known_peers.push_back(updated);
    } else {
      if (known_peers.size() >= MAX_KNOWN_PEERS) {
        known_peers.erase(known_peers.begin());
      }
      KnownPeer peer;
      peer.destination_hash = destination_hash;
      peer.identity_hash = id_hash;
      peer.identity = resolved_id;
      peer.last_seen_ms = millis();
      known_peers.push_back(peer);
    }

    Serial.println();
    Serial.println("-----------------------------------------");
    Serial.println("[VECINO] Descubierto via Announce!");
    Serial.printf("[VECINO] Destination hash: %s\n",
                  destination_hash.toHex().c_str());
    if (id_hash) {
      Serial.printf("[VECINO] Identity hash:    %s\n",
                    id_hash.toHex().c_str());
    }
    Serial.printf("[VECINO] Vecinos en tabla: %u\n",
                  static_cast<unsigned>(known_peers.size()));
    Serial.println("-----------------------------------------");

    ++rx_packet_count;
    current_radio_state = "RX";
    sync_display_telemetry(false);
    display_ui_show_event("RX: ANNOUNCE");
  }
};

static RNS::HAnnounceHandler announce_handler(new PeerAnnounceHandler());

static bool send_message_to_dest(const std::string &text,
                                 const RNS::Bytes &target_dest_hash,
                                 bool is_service_reply = false,
                                 const std::string &srv_cmd_tag = "") {
  RNS::Bytes dest_hash = target_dest_hash;
  RNS::Identity target_identity({RNS::Type::NONE});

  if (dest_hash) {
    KnownPeer *peer = find_peer_by_dest(dest_hash);
    if (peer != nullptr && peer->identity) {
      target_identity = peer->identity;
    } else {
      target_identity = RNS::Identity::recall(dest_hash);
    }
  }

  if (!dest_hash) {
    const KnownPeer *fallback = get_active_peer();
    if (fallback != nullptr) {
      dest_hash = fallback->destination_hash;
      target_identity = fallback->identity;
      if (!target_identity) {
        target_identity = RNS::Identity::recall(dest_hash);
      }
    }
  }

  if (!dest_hash || !target_identity) {
    if (is_service_reply) {
      Serial.println("[SRV] Sin vecino valido en cache para enviar respuesta.");
    } else {
      Serial.println("[TX] No hay vecino descubierto aun. Ejecuta /announce "
                     "en la otra placa o espera su anuncio.");
    }
    return false;
  }

  try {
    current_radio_state = "TX";
    RNS::Destination out_dest(target_identity, RNS::Type::Destination::OUT,
                              RNS::Type::Destination::SINGLE, dest_hash);
    RNS::Bytes payload(text);
    RNS::Packet packet(out_dest, payload);
    RNS::PacketReceipt receipt = packet.receipt_send();

    if (packet.sent()) {
      ++tx_packet_count;
      if (receipt) {
        receipt.set_delivery_handler([](const RNS::PacketReceipt &r) {
          (void)r;
          current_radio_state = "OK";
          Serial.println("[ACK/PROOF] Paquete entregado y verificado "
                         "criptograficamente por el receptor.");
          sync_display_telemetry(false);
        });
        receipt.set_timeout_handler([](const RNS::PacketReceipt &r) {
          (void)r;
          current_radio_state = "OK";
          Serial.println("[TIMEOUT] No se recibio Proof del receptor.");
          sync_display_telemetry(false);
        });
      }

      if (is_service_reply) {
        Serial.printf("[SRV] Respuesta enviada: %s\n", text.c_str());
        if (!srv_cmd_tag.empty()) {
          last_service_label = srv_cmd_tag + " -> OK";
        } else {
          last_service_label = "SRV -> OK";
        }
        sync_display_telemetry(false);
        display_ui_show_event("TX: RESPUESTA OK");
      } else {
        Serial.printf("[TX -> %s] %s\n", dest_hash.toHex().c_str(),
                      text.c_str());
        last_service_label = "TX -> ENV";
        sync_display_telemetry(false);
      }
      current_radio_state = "OK";
      return true;
    }

    current_radio_state = "OK";
    if (is_service_reply) {
      Serial.println("[SRV] Error al transmitir la respuesta por LoRa.");
    } else {
      Serial.println("[TX] Error al transmitir el paquete por LoRa.");
    }
  } catch (const std::exception &e) {
    current_radio_state = "OK";
    Serial.printf("[TX] Excepcion al enviar: %s\n", e.what());
  }
  return false;
}

static void queue_service_reply(const std::string &cmd,
                                const std::string &reply_text,
                                const RNS::Bytes &dest_hash) {
  if (pending_replies.size() >= MAX_PENDING_REPLIES) {
    pending_replies.pop_front();
  }
  PendingReply item;
  item.cmd = cmd;
  item.text = reply_text;
  item.dest_hash = dest_hash;
  item.ready_at_ms = millis() + SERVICE_REPLY_DELAY_MS;
  pending_replies.push_back(item);
}

static void process_pending_replies() {
  if (pending_replies.empty()) {
    return;
  }
  const PendingReply &front = pending_replies.front();
  if (static_cast<int32_t>(millis() - front.ready_at_ms) >= 0) {
    PendingReply item = front;
    pending_replies.pop_front();
    send_message_to_dest(item.text, item.dest_hash, true, item.cmd);
  }
}

static void on_packet_received(const RNS::Bytes &data,
                               const RNS::Packet &packet) {
  float rssi = packet.rssi();
  float snr = packet.snr();

  if (RNS::Type::isNan(rssi) && lora_interface) {
    rssi = lora_interface.r_stat_rssi();
  }
  if (RNS::Type::isNan(snr) && lora_interface) {
    snr = lora_interface.r_stat_snr();
  }

  std::string raw_text = data.toString();
  std::string trimmed = trim_copy(raw_text);

  ++rx_packet_count;
  current_radio_state = "RX";

  Serial.println();
  Serial.println("=========================================");
  Serial.print("[RX] Mensaje: ");
  Serial.println(raw_text.c_str());
  if (!RNS::Type::isNan(rssi) && !RNS::Type::isNan(snr)) {
    Serial.printf("[RX] Radio -> RSSI: %.1f dBm | SNR: %.1f dB\n", rssi, snr);
  } else {
    Serial.println("[RX] Radio -> RSSI/SNR no disponibles");
  }
  Serial.println("=========================================");

  if (trimmed.rfind("CMD:", 0) != 0) {
    last_service_label = "RX: TEXTO";
    sync_display_telemetry(false);
    display_ui_show_event("RX: MENSAJE");
    current_radio_state = "OK";
    return;
  }

  // Formato soportado: CMD:<COMANDO> o CMD:<COMANDO>:<HASH_EMISOR_32HEX>
  std::string body = trimmed.substr(4);
  std::string cmd_name = body;
  std::string sender_hex;
  size_t colon_pos = body.find(':');
  if (colon_pos != std::string::npos) {
    cmd_name = body.substr(0, colon_pos);
    sender_hex = trim_copy(body.substr(colon_pos + 1));
  }

  std::string full_cmd = "CMD:" + cmd_name;
  std::string overlay_evt = "RX: " + full_cmd;
  display_ui_show_event(overlay_evt.c_str());

  RNS::Bytes reply_dest;
  if (!sender_hex.empty()) {
    RNS::Bytes parsed_sender;
    if (parse_hex_hash_32(sender_hex, parsed_sender)) {
      KnownPeer *peer = find_peer_by_dest(parsed_sender);
      bool has_known_id = false;
      if (peer != nullptr) {
        if (peer->identity || RNS::Identity::recall(parsed_sender)) {
          peer->last_seen_ms = millis();
          has_known_id = true;
        }
      } else if (RNS::Identity::recall(parsed_sender)) {
        has_known_id = true;
      }

      if (has_known_id) {
        reply_dest = parsed_sender;
      }
    }

    if (!reply_dest) {
      Serial.printf("[SRV] Remitente explicito '%s' invalido o sin identidad "
                    "conocida para %s; no se envia respuesta.\n",
                    sender_hex.c_str(), full_cmd.c_str());
      last_service_label = full_cmd + " -> SIN ID";
      sync_display_telemetry(false);
      current_radio_state = "OK";
      return;
    }
  } else {
    const KnownPeer *target_peer = get_active_peer();
    if (target_peer != nullptr) {
      reply_dest = target_peer->destination_hash;
    }
    if (!reply_dest) {
      Serial.printf("[SRV] Comando %s recibido sin vecino conocido para "
                    "responder; espera un Announce.\n",
                    full_cmd.c_str());
      last_service_label = full_cmd + " -> SIN RUTA";
      sync_display_telemetry(false);
      current_radio_state = "OK";
      return;
    }
  }

  unsigned long uptime_s = millis() / 1000UL;
  std::string rssi_str = format_one_decimal(rssi);
  std::string snr_str = format_one_decimal(snr);

  if (cmd_name == "PING") {
    char reply[160];
    std::snprintf(reply, sizeof(reply),
                  "PONG | Uptime: %lus | RSSI: %s dBm | SNR: %s dB", uptime_s,
                  rssi_str.c_str(), snr_str.c_str());
    last_service_label = "CMD:PING -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "INFO") {
    BatteryTelemetry bat = read_battery_telemetry();
    latest_battery = bat;
    char reply[176];
    std::snprintf(reply, sizeof(reply),
                  "NODO_BASE_TFG | Bat: %.2fV (%d%%) | Uptime: %lus | RSSI: %s "
                  "dBm",
                  bat.voltage, bat.percentage, uptime_s, rssi_str.c_str());
    last_service_label = "CMD:INFO -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "HASH") {
    std::string id_hash = my_identity ? my_identity.hash().toHex() : "N/A";
    std::string dst_hash = base_dest ? base_dest.hash().toHex() : "N/A";
    std::string reply = "ID: " + id_hash + " | DEST: " + dst_hash;
    last_service_label = "CMD:HASH -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else {
    Serial.printf("[SRV] Comando desconocido: %s\n", full_cmd.c_str());
    last_service_label = "CMD:? -> ERR";
  }

  sync_display_telemetry(false);
  current_radio_state = "OK";
}

static void print_status() {
  BatteryTelemetry bat = read_battery_telemetry();
  latest_battery = bat;
  const KnownPeer *active = get_active_peer();

  Serial.println();
  Serial.println("================ STATUS =================");
  if (my_identity) {
    Serial.printf("Identity hash propio:    %s\n",
                  my_identity.hash().toHex().c_str());
  }
  if (base_dest) {
    Serial.printf("Destination hash propio: %s\n",
                  base_dest.hash().toHex().c_str());
  }
  Serial.printf("Bateria 18650 (ADC):     %.2f V (%d%%)\n", bat.voltage,
                bat.percentage);
  if (active != nullptr) {
    Serial.printf("Vecino activo (%u):      %s\n",
                  static_cast<unsigned>(known_peers.size()),
                  active->destination_hash.toHex().c_str());
  } else {
    Serial.println("Vecino activo (0):       Ninguno (esperando Announce)");
  }

  if (lora_interface && !RNS::Type::isNan(lora_interface.r_stat_rssi()) &&
      !RNS::Type::isNan(lora_interface.r_stat_snr())) {
    Serial.printf("Ultimo RSSI / SNR:       %.1f dBm / %.1f dB\n",
                  lora_interface.r_stat_rssi(), lora_interface.r_stat_snr());
  } else {
    Serial.println("Ultimo RSSI / SNR:       Sin paquetes recibidos aun");
  }
  Serial.printf("Contadores RX / TX:      %lu / %lu\n",
                static_cast<unsigned long>(rx_packet_count),
                static_cast<unsigned long>(tx_packet_count));
  Serial.println("=========================================");
}

static void handle_serial_line(const std::string &raw_line) {
  std::string line = trim_copy(raw_line);
  if (line.empty()) {
    return;
  }

  const KnownPeer *active = get_active_peer();
  RNS::Bytes active_dest =
      (active != nullptr) ? active->destination_hash : RNS::Bytes();

  if (line == "/announce") {
    if (base_dest) {
      base_dest.announce();
      last_auto_announce_ms = millis();
      ++tx_packet_count;
      Serial.printf("[ANNOUNCE] Enviado desde %s\n",
                    base_dest.hash().toHex().c_str());
      sync_display_telemetry(false);
    }
  } else if (line == "/status") {
    print_status();
    sync_display_telemetry(false);
  } else if (line == "/ping") {
    std::string cmd =
        own_dest_hex_cache.empty() ? "CMD:PING" : "CMD:PING:" + own_dest_hex_cache;
    send_message_to_dest(cmd, active_dest, false);
  } else if (line == "/info") {
    std::string cmd =
        own_dest_hex_cache.empty() ? "CMD:INFO" : "CMD:INFO:" + own_dest_hex_cache;
    send_message_to_dest(cmd, active_dest, false);
  } else if (line == "/hash") {
    std::string cmd =
        own_dest_hex_cache.empty() ? "CMD:HASH" : "CMD:HASH:" + own_dest_hex_cache;
    send_message_to_dest(cmd, active_dest, false);
  } else {
    send_message_to_dest(line, active_dest, false);
  }
}

static void poll_serial_input() {
  while (Serial.available() > 0) {
    char c = static_cast<char>(Serial.read());
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      std::string line;
      line.swap(serial_line_buf);
      handle_serial_line(line);
    } else if (serial_line_buf.size() < MAX_SERIAL_LINE) {
      serial_line_buf.push_back(c);
    }
  }
}

void reticulum_setup() {
  INFO("Configurando Reticulum Network Stack...");
  try {
    Serial.println("[BOOT 3/6] Iniciando FileSystem (microStore)...");
    Serial.flush();
    HEAD("Registrando sistema de archivos...", RNS::LOG_INFO);
    microStore::FileSystem filesystem{
        microStore::Adapters::UniversalFileSystem()};
    filesystem.init();
    RNS::Utilities::OS::register_filesystem(filesystem);
    Serial.println("[BOOT 3/6] FileSystem OK");
    Serial.flush();

    Serial.println("[BOOT 4/6] Iniciando LoRaInterface (SX1262 + FEM)...");
    Serial.flush();
    HEAD("Registrando Interfaz LoRa (Heltec V4)...", RNS::LOG_INFO);
    lora_interface = new LoRaInterface();
    lora_interface.mode(RNS::Type::Interface::MODE_FULL);
    RNS::Transport::register_interface(lora_interface);

    if (!lora_interface.start()) {
      ERROR("Fallo al inicializar LoRaInterface");
      Serial.println("[BOOT 4/6] LoRaInterface FAIL");
    } else {
      Serial.println("[BOOT 4/6] LoRaInterface OK");
    }
    Serial.flush();

    Serial.println("[BOOT 5/6] Iniciando Reticulum + cargando identidad NVS...");
    Serial.flush();
    HEAD("Creando instancia Reticulum...", RNS::LOG_INFO);
    reticulum = RNS::Reticulum();
    reticulum.transport_enabled(true);
    reticulum.start();

    HEAD("Cargando/creando identidad persistente (NVS)...", RNS::LOG_INFO);
    my_identity = load_or_create_identity();
    Serial.println("[BOOT 5/6] Reticulum + NVS OK");
    Serial.flush();

    Serial.println("[BOOT 6/6] Configurando Destination + AnnounceHandler + Announce...");
    Serial.flush();
    HEAD("Configurando Destino Base (SINGLE)...", RNS::LOG_INFO);
    base_dest =
        RNS::Destination(my_identity, RNS::Type::Destination::IN,
                         RNS::Type::Destination::SINGLE, "tfg", "nodo_base");
    base_dest.set_packet_callback(on_packet_received);
    base_dest.set_proof_strategy(RNS::Type::Destination::PROVE_ALL);
    own_dest_hex_cache = base_dest.hash().toHex();

    HEAD("Registrando AnnounceHandler...", RNS::LOG_INFO);
    RNS::Transport::register_announce_handler(announce_handler);

    HEAD("Anunciando presencia en la red...", RNS::LOG_INFO);
    base_dest.announce();
    last_auto_announce_ms = millis();
    Serial.println("[BOOT 6/6] reticulum_setup() completo");
    Serial.flush();

    HEAD("¡Nodo RNS Autonomo listo!", RNS::LOG_INFO);
    print_status();
    sync_display_telemetry(false);
    Serial.println("Comandos Serial: /status | /announce | /ping | /info | "
                   "/hash | <texto>");
    Serial.flush();
  } catch (const std::exception &e) {
    ERRORF("!!! Excepcion en reticulum_setup: %s", e.what());
    Serial.printf("[BOOT] Excepcion en reticulum_setup: %s\n", e.what());
    Serial.flush();
  }
}

void setup() {
  // Señal de vida hardware inmediata en GPIO 35 antes de inicializar periféricos
  pinMode(LED_BUILTIN, OUTPUT);
  for (int i = 0; i < 3; ++i) {
    digitalWrite(LED_BUILTIN, HIGH);
    delay(80);
    digitalWrite(LED_BUILTIN, LOW);
    delay(80);
  }

  Serial.begin(115200);

  // Configurar ADC de batería Heltec V4
  pinMode(BAT_ADC_CTRL_PIN, OUTPUT);
  digitalWrite(BAT_ADC_CTRL_PIN, LOW);
  analogReadResolution(12);
  analogSetPinAttenuation(BAT_ADC_PIN, ADC_11db);

  uint32_t t_start = millis();
  while (!Serial && (millis() - t_start < 500)) {
    delay(10);
  }

  Serial.println("=========================================");
  Serial.println("   NODO REPETIDOR AUTONOMO RNS           ");
  Serial.println("=========================================");
  Serial.println("[BOOT 1/6] Serial + ADC configurados");
  Serial.flush();

  // Inicializar OLED SSD1306 + LVGL antes de arrancar LoRa/Reticulum
  Serial.println("[BOOT 2/6] Iniciando display_ui_init()...");
  Serial.flush();
  display_ui_init();
  Serial.println("[BOOT 2/6] display_ui_init() OK");
  Serial.flush();

  // Cambiamos el nivel de log a DEBUG para que puedas ver todo lo que hace el
  // protocolo
  RNS::loglevel(RNS::LOG_DEBUG);
  reticulum_setup();

  uint32_t now = millis();
  last_peer_prune_ms = now;
  last_ui_sync_ms = now;

  Serial.println("[BOOT] Entrando en loop()...");
  Serial.flush();
}

void loop() {
  // 1. Procesamiento interno de Reticulum (prioridad absoluta)
  reticulum.loop();

  // 2. Envío diferido (600 ms) de respuestas CMD: para evitar colisión con Proof
  process_pending_replies();

  uint32_t now = millis();

  // 3. Caducidad periódica de vecinos inactivos (> 15 min) cada 30 s
  if (static_cast<int32_t>(now - last_peer_prune_ms) >=
      static_cast<int32_t>(PEER_PRUNE_INTERVAL_MS)) {
    last_peer_prune_ms = now;
    prune_expired_peers();
  }

  // 4. Anuncio automático de respaldo cada 60 s si aún no hay vecinos
  if (known_peers.empty() && base_dest &&
      static_cast<int32_t>(now - last_auto_announce_ms) >=
          static_cast<int32_t>(AUTO_ANNOUNCE_INTERVAL_MS)) {
    last_auto_announce_ms = now;
    base_dest.announce();
    ++tx_packet_count;
    Serial.printf("[ANNOUNCE-AUTO] Sin vecinos aun; re-anunciando %s\n",
                  base_dest.hash().toHex().c_str());
    sync_display_telemetry(false);
  }

  // 5. Sincronización de telemetría hacia OLED cada 1000 ms
  if (static_cast<int32_t>(now - last_ui_sync_ms) >=
      static_cast<int32_t>(UI_TELEMETRY_SYNC_MS)) {
    last_ui_sync_ms = now;
    sync_display_telemetry(true);
  }

  // 6. Refresco LVGL (25 ms) y lectura de botón PRG (GPIO 0)
  display_ui_loop();

  // 7. Lectura interactiva por Monitor Serie
  poll_serial_input();

  // 8. Latido (Heartbeat) para ver que no se cuelga (cada 5s)
  if (millis() - ultimoLatido > 5000) {
    ultimoLatido = millis();
    estadoLed = !estadoLed;
    digitalWrite(LED_BUILTIN, estadoLed);
  }
}
