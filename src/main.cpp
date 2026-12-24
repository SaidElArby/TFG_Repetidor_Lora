#include "LoRaInterface.h"
#include "config.h"
#include "display_ui.h"
#include "services.h"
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
// Constantes centralizadas desde include/config.h
// ---------------------------------------------------------------------------
static constexpr int BAT_ADC_PIN = CFG_BAT_ADC_PIN;
static constexpr int BAT_ADC_CTRL_PIN = CFG_BAT_ADC_CTRL_PIN;
static constexpr int BAT_ADC_SAMPLES = CFG_BAT_ADC_SAMPLES;
static constexpr uint32_t BAT_ADC_SETTLE_US = CFG_BAT_ADC_SETTLE_US;
static constexpr uint32_t BAT_ADC_SAMPLE_US = CFG_BAT_ADC_SAMPLE_US;
static constexpr float BAT_DIVIDER_FACTOR = CFG_BAT_DIVIDER_FACTOR;
static constexpr float BAT_MIN_V = CFG_BAT_MIN_V;
static constexpr float BAT_MAX_V = CFG_BAT_MAX_V;

static constexpr uint32_t SERVICE_REPLY_DELAY_MS = CFG_SERVICE_REPLY_DELAY_MS;
static constexpr uint32_t SERVICE_REPLY_SPACING_MS =
    CFG_SERVICE_REPLY_SPACING_MS;
static constexpr uint32_t AUTO_ANNOUNCE_INTERVAL_MS =
    CFG_AUTO_ANNOUNCE_INTERVAL_MS;
static constexpr uint32_t PEER_PRUNE_INTERVAL_MS = CFG_PEER_PRUNE_INTERVAL_MS;
static constexpr uint32_t PEER_EXPIRE_MS = CFG_PEER_EXPIRE_MS;
static constexpr uint32_t UI_TELEMETRY_SYNC_MS = CFG_UI_TELEMETRY_SYNC_MS;
static constexpr size_t MAX_KNOWN_PEERS = CFG_MAX_KNOWN_PEERS;
static constexpr size_t MAX_PENDING_REPLIES = CFG_MAX_PENDING_REPLIES;
static constexpr size_t MAX_SERIAL_LINE = CFG_MAX_SERIAL_LINE;

static constexpr const char *NVS_NAMESPACE = CFG_NVS_IDENTITY_NS;
static constexpr const char *NVS_PRV_KEY = CFG_NVS_IDENTITY_KEY;

#ifndef LED_BUILTIN
#define LED_BUILTIN CFG_LED_PIN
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
  uint32_t mailbox_msg_id = 0;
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

static std::string to_lower_ascii(std::string s) {
  for (size_t i = 0; i < s.size(); ++i) {
    s[i] = static_cast<char>(
        std::tolower(static_cast<unsigned char>(s[i])));
  }
  return s;
}

static bool is_hex_hash_32(const std::string &hex) {
  if (hex.size() != 32) {
    return false;
  }
  for (size_t i = 0; i < hex.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(hex[i]))) {
      return false;
    }
  }
  return true;
}

static bool parse_hex_bytes(const std::string &hex, size_t expected_bytes,
                            RNS::Bytes &out_bytes) {
  if (hex.size() != expected_bytes * 2) {
    return false;
  }
  for (size_t i = 0; i < hex.size(); ++i) {
    if (!std::isxdigit(static_cast<unsigned char>(hex[i]))) {
      return false;
    }
  }
  out_bytes.clear();
  out_bytes.assignHex(hex.c_str());
  return out_bytes.size() == expected_bytes;
}

static bool parse_hex_hash_32(const std::string &hex, RNS::Bytes &out_hash) {
  return parse_hex_bytes(hex, RNS::Type::Reticulum::DESTINATION_LENGTH,
                         out_hash);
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

static void queue_service_reply(const std::string &cmd,
                                const std::string &reply_text,
                                const RNS::Bytes &dest_hash,
                                uint32_t mailbox_msg_id = 0);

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

    // Hook del buzón diferido (entrega garantizada: marcar in_flight, borrar
    // solo tras recibir Proof criptográfico)
    std::string peer_hex = destination_hash.toHex();
    MailboxRecord delivered[SVC_MAX_MAILBOX];
    size_t delivered_count = services_take_mailbox_for_dest(
        peer_hex.c_str(), millis(), delivered, SVC_MAX_MAILBOX);
    if (delivered_count > 0) {
      Serial.printf("[BUZON] %u mensaje(s) pendiente(s) para %s; encolando "
                    "(en espera de Proof).\n",
                    static_cast<unsigned>(delivered_count), peer_hex.c_str());
      for (size_t i = 0; i < delivered_count; ++i) {
        char short_from[SVC_SHORT_HASH_LEN + 1];
        if (delivered[i].from_hash[0] != '\0') {
          std::snprintf(short_from, sizeof(short_from), "%.8s",
                        delivered[i].from_hash);
        } else {
          std::snprintf(short_from, sizeof(short_from), "????????");
        }
        char msg_buf[SVC_MAIL_TEXT_MAX_LEN + 32];
        std::snprintf(msg_buf, sizeof(msg_buf), "BUZON [%s]: %s", short_from,
                      delivered[i].text);
        queue_service_reply("BUZON", msg_buf, destination_hash,
                            delivered[i].msg_id);
      }
    }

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
                                 const std::string &srv_cmd_tag = "",
                                 uint32_t mailbox_msg_id = 0) {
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
    if (mailbox_msg_id != 0) {
      services_mailbox_release(mailbox_msg_id);
    }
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
        receipt.set_delivery_handler(
            [mailbox_msg_id](const RNS::PacketReceipt &r) {
              (void)r;
              current_radio_state = "OK";
              Serial.println("[ACK/PROOF] Paquete entregado y verificado "
                             "criptograficamente por el receptor.");
              if (mailbox_msg_id != 0) {
                services_mailbox_ack(mailbox_msg_id);
              }
              sync_display_telemetry(false);
            });
        receipt.set_timeout_handler(
            [mailbox_msg_id](const RNS::PacketReceipt &r) {
              (void)r;
              current_radio_state = "OK";
              Serial.println("[TIMEOUT] No se recibio Proof del receptor.");
              if (mailbox_msg_id != 0) {
                services_mailbox_release(mailbox_msg_id);
              }
              sync_display_telemetry(false);
            });
      } else if (mailbox_msg_id != 0) {
        services_mailbox_release(mailbox_msg_id);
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
    if (mailbox_msg_id != 0) {
      services_mailbox_release(mailbox_msg_id);
    }
    if (is_service_reply) {
      Serial.println("[SRV] Error al transmitir la respuesta por LoRa.");
    } else {
      Serial.println("[TX] Error al transmitir el paquete por LoRa.");
    }
  } catch (const std::exception &e) {
    current_radio_state = "OK";
    if (mailbox_msg_id != 0) {
      services_mailbox_release(mailbox_msg_id);
    }
    Serial.printf("[TX] Excepcion al enviar: %s\n", e.what());
  }
  return false;
}

static void queue_service_reply(const std::string &cmd,
                                const std::string &reply_text,
                                const RNS::Bytes &dest_hash,
                                uint32_t mailbox_msg_id) {
  if (pending_replies.size() >= MAX_PENDING_REPLIES) {
    if (pending_replies.front().mailbox_msg_id != 0) {
      services_mailbox_release(pending_replies.front().mailbox_msg_id);
    }
    pending_replies.pop_front();
  }
  uint32_t now = millis();
  uint32_t ready_at = now + SERVICE_REPLY_DELAY_MS;
  if (!pending_replies.empty()) {
    uint32_t staggered =
        pending_replies.back().ready_at_ms + SERVICE_REPLY_SPACING_MS;
    if (static_cast<int32_t>(staggered - ready_at) > 0) {
      ready_at = staggered;
    }
  }
  PendingReply item;
  item.cmd = cmd;
  item.text = reply_text;
  item.dest_hash = dest_hash;
  item.ready_at_ms = ready_at;
  item.mailbox_msg_id = mailbox_msg_id;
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
    send_message_to_dest(item.text, item.dest_hash, true, item.cmd,
                         item.mailbox_msg_id);
  }
}

static RNS::Identity resolve_peer_identity(const RNS::Bytes &dest_hash) {
  if (!dest_hash) {
    return RNS::Identity({RNS::Type::NONE});
  }
  KnownPeer *peer = find_peer_by_dest(dest_hash);
  if (peer != nullptr && peer->identity) {
    return peer->identity;
  }
  return RNS::Identity::recall(dest_hash);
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
    if (trimmed.rfind("ALERTA:", 0) == 0) {
      last_service_label = "RX: ALERTA";
      sync_display_telemetry(false);
      display_ui_show_event("ALERTA RECIBIDA");
    } else if (trimmed.rfind("RESOLVE OK | ", 0) == 0) {
      // Política TOFU automática sobre RESOLVE OK | <alias> -> <hash_32hex> ...
      std::string payload = trimmed.substr(13);
      size_t arrow = payload.find(" -> ");
      if (arrow != std::string::npos) {
        std::string lhs = trim_copy(payload.substr(0, arrow));
        std::string after_arrow = payload.substr(arrow + 4);
        size_t pipe_pos = after_arrow.find(" | ");
        std::string rhs = trim_copy((pipe_pos != std::string::npos)
                                        ? after_arrow.substr(0, pipe_pos)
                                        : after_arrow);
        if (!is_hex_hash_32(lhs) && is_hex_hash_32(rhs)) {
          char prev_hash[SVC_HASH_HEX_LEN + 1];
          TofuResult tr = services_tofu_check_and_save(
              lhs.c_str(), rhs.c_str(), prev_hash, sizeof(prev_hash));
          if (tr == TOFU_SAVED) {
            Serial.printf("[TOFU] Contacto guardado: %s -> %.8s\n",
                          lhs.c_str(), rhs.c_str());
            last_service_label = "TOFU: GUARDADO";
            sync_display_telemetry(false);
            display_ui_show_event("RX: RESOLVE OK");
          } else if (tr == TOFU_CONFLICT) {
            Serial.printf("[TOFU ALERTA] El alias '%s' cambio de hash! "
                          "(Guardado: %.8s vs Recibido: %.8s)\n",
                          lhs.c_str(), prev_hash, rhs.c_str());
            last_service_label = "TOFU ALERTA!";
            sync_display_telemetry(false);
            char tofu_evt[40];
            std::snprintf(tofu_evt, sizeof(tofu_evt), "TOFU ALERTA: %s",
                          lhs.c_str());
            display_ui_show_event(tofu_evt);
          } else if (tr == TOFU_TABLE_FULL) {
            Serial.printf("[TOFU] Agenda llena (%u/%u); no se guardo '%s'.\n",
                          static_cast<unsigned>(SVC_MAX_CONTACTS),
                          static_cast<unsigned>(SVC_MAX_CONTACTS), lhs.c_str());
            last_service_label = "RX: RESOLVE OK";
            sync_display_telemetry(false);
            display_ui_show_event("RX: RESOLVE OK");
          } else {
            last_service_label = "RX: RESOLVE OK";
            sync_display_telemetry(false);
            display_ui_show_event("RX: RESOLVE OK");
          }
        } else {
          last_service_label = "RX: RESOLVE OK";
          sync_display_telemetry(false);
          display_ui_show_event("RX: RESOLVE OK");
        }
      } else {
        last_service_label = "RX: RESOLVE OK";
        sync_display_telemetry(false);
        display_ui_show_event("RX: RESOLVE OK");
      }
    } else {
      last_service_label = "RX: TEXTO";
      sync_display_telemetry(false);
      display_ui_show_event("RX: MENSAJE");
    }
    current_radio_state = "OK";
    return;
  }

  // Formatos soportados:
  //   CMD:<PING|INFO|HASH|HEALTH>[:<hash_remitente>]
  //   CMD:REG:<alias>:<sender_dest_hash_32hex>:<sig_128hex>
  //   CMD:<RESOLVE|PUB|GET>:<arg>[:<hash_remitente>]
  //   CMD:DROP:<destino_o_alias>:<texto>[:<hash_remitente>]
  //   CMD:ALERT:<all|dest1,dest2,...>:<texto>[:<hash_remitente>]
  std::string body = trimmed.substr(4);
  std::string cmd_name = body;
  std::string rest;
  size_t first_colon = body.find(':');
  if (first_colon != std::string::npos) {
    cmd_name = body.substr(0, first_colon);
    rest = body.substr(first_colon + 1);
  }

  std::string arg_str;
  std::string sender_hex;
  std::string reg_sig_hex;
  if (cmd_name == "PING" || cmd_name == "INFO" || cmd_name == "HASH" ||
      cmd_name == "HEALTH") {
    sender_hex = trim_copy(rest);
  } else if (cmd_name == "REG") {
    size_t c1 = rest.find(':');
    size_t c2 = (c1 != std::string::npos) ? rest.find(':', c1 + 1)
                                          : std::string::npos;
    if (c1 != std::string::npos && c2 != std::string::npos) {
      arg_str = trim_copy(rest.substr(0, c1));
      sender_hex = trim_copy(rest.substr(c1 + 1, c2 - c1 - 1));
      reg_sig_hex = trim_copy(rest.substr(c2 + 1));
    } else if (c1 != std::string::npos) {
      arg_str = trim_copy(rest.substr(0, c1));
      sender_hex = trim_copy(rest.substr(c1 + 1));
    } else {
      arg_str = trim_copy(rest);
    }
  } else if (cmd_name == "DROP") {
    size_t arg_first = rest.find(':');
    size_t arg_last = rest.rfind(':');
    if (arg_first != std::string::npos && arg_last > arg_first) {
      std::string tail = trim_copy(rest.substr(arg_last + 1));
      if (is_hex_hash_32(tail)) {
        sender_hex = tail;
        arg_str = trim_copy(rest.substr(0, arg_last));
      } else {
        arg_str = trim_copy(rest);
      }
    } else {
      arg_str = trim_copy(rest);
    }
  } else {
    size_t last_colon = rest.rfind(':');
    if (last_colon != std::string::npos) {
      std::string tail = trim_copy(rest.substr(last_colon + 1));
      if (is_hex_hash_32(tail)) {
        sender_hex = tail;
        arg_str = trim_copy(rest.substr(0, last_colon));
      } else {
        arg_str = trim_copy(rest);
      }
    } else {
      arg_str = trim_copy(rest);
    }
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

  uint32_t now_ms = millis();
  unsigned long uptime_s = now_ms / 1000UL;
  std::string rssi_str = format_one_decimal(rssi);
  std::string snr_str = format_one_decimal(snr);
  std::string resolved_sender_hex = to_lower_ascii(reply_dest.toHex());

  // Protección anti-spam (ETSI 868 MHz): descartar silenciosamente si supera
  // el máximo de comandos por minuto para este remitente
  if (!services_rate_limit_allow(resolved_sender_hex.c_str(), now_ms)) {
    Serial.printf("[SRV/RATE] Limite excedido para %.8s (%s descartado)\n",
                  resolved_sender_hex.c_str(), full_cmd.c_str());
    last_service_label = "SRV: RATE LIM";
    sync_display_telemetry(false);
    current_radio_state = "OK";
    return;
  }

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
  } else if (cmd_name == "HEALTH") {
    BatteryTelemetry bat = read_battery_telemetry();
    latest_battery = bat;
    unsigned long up_h = uptime_s / 3600UL;
    unsigned long up_m = (uptime_s % 3600UL) / 60UL;
    unsigned long heap_kb = ESP.getFreeHeap() / 1024UL;
    ServicesCounts sc = services_get_counts(now_ms);
    char reply[SVC_REPLY_MAX_LEN];
    std::snprintf(reply, sizeof(reply),
                  "HEALTH OK | Bat:%.2fV (%d%%) | Up:%luh%lum | Heap:%luKB | "
                  "Peers:%u | Svc:A%u/%u,T%u/%u,M%u/%u",
                  bat.voltage, bat.percentage, up_h, up_m, heap_kb,
                  static_cast<unsigned>(known_peers.size()),
                  static_cast<unsigned>(sc.aliases),
                  static_cast<unsigned>(SVC_MAX_ALIASES),
                  static_cast<unsigned>(sc.telemetry),
                  static_cast<unsigned>(SVC_MAX_TELEMETRY),
                  static_cast<unsigned>(sc.mailbox),
                  static_cast<unsigned>(SVC_MAX_MAILBOX));
    last_service_label = "CMD:HEALTH -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "REG") {
    // Verificación criptográfica Ed25519 anti-suplantación
    RNS::Bytes sig_bytes;
    constexpr size_t sig_len_bytes = RNS::Type::Identity::SIGLENGTH / 8;
    char norm_alias[SVC_ALIAS_MAX_LEN + 1];
    bool sig_valid = false;

    if (!reg_sig_hex.empty() &&
        parse_hex_bytes(reg_sig_hex, sig_len_bytes, sig_bytes) &&
        services_normalize_alias(arg_str.c_str(), norm_alias,
                                 sizeof(norm_alias))) {
      RNS::Identity sender_id = resolve_peer_identity(reply_dest);
      if (sender_id) {
        std::string canonical =
            "REG:" + std::string(norm_alias) + ":" + resolved_sender_hex;
        try {
          sig_valid = sender_id.validate(sig_bytes, RNS::Bytes(canonical));
        } catch (const std::exception &e) {
          Serial.printf("[SRV/SEC] Excepcion validando firma REG: %s\n",
                        e.what());
          sig_valid = false;
        }
      }
    }

    if (!sig_valid) {
      Serial.printf("[SRV/SEC] Firma Ed25519 invalida o ausente en CMD:REG "
                    "para '%s' de %s\n",
                    arg_str.c_str(), resolved_sender_hex.c_str());
      last_service_label = "CMD:REG -> NO SIG";
      queue_service_reply(full_cmd, "REG ERR | Firma invalida", reply_dest);
    } else {
      Serial.printf("[SRV/SEC] Firma Ed25519 verificada para CMD:REG (%s)\n",
                    norm_alias);
      char reply[SVC_REPLY_MAX_LEN];
      services_handle_reg(norm_alias, resolved_sender_hex.c_str(), now_ms,
                          reply, sizeof(reply));
      last_service_label = "CMD:REG -> WAIT";
      queue_service_reply(full_cmd, reply, reply_dest);
    }
  } else if (cmd_name == "RESOLVE") {
    char reply[SVC_REPLY_MAX_LEN];
    services_handle_resolve(arg_str.c_str(), now_ms, reply, sizeof(reply));
    last_service_label = "CMD:RES -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "PUB") {
    char reply[SVC_REPLY_MAX_LEN];
    services_handle_pub(arg_str.c_str(), resolved_sender_hex.c_str(), now_ms,
                        reply, sizeof(reply));
    last_service_label = "CMD:PUB -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "GET") {
    char reply[SVC_REPLY_MAX_LEN];
    services_handle_get(arg_str.c_str(), now_ms, reply, sizeof(reply));
    last_service_label = "CMD:GET -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "DROP") {
    char reply[SVC_REPLY_MAX_LEN];
    size_t sep = arg_str.find(':');
    if (sep == std::string::npos) {
      std::snprintf(reply, sizeof(reply), "DROP ERR | Formato invalido");
    } else {
      std::string drop_target = trim_copy(arg_str.substr(0, sep));
      std::string drop_text = trim_copy(arg_str.substr(sep + 1));
      services_handle_drop(drop_target.c_str(), drop_text.c_str(),
                           resolved_sender_hex.c_str(), now_ms, reply,
                           sizeof(reply));
    }
    last_service_label = "CMD:DROP -> WAIT";
    queue_service_reply(full_cmd, reply, reply_dest);
  } else if (cmd_name == "ALERT") {
    std::string targets_raw = "all";
    std::string alert_text;
    size_t sep = arg_str.find(':');
    if (sep != std::string::npos) {
      targets_raw = trim_copy(arg_str.substr(0, sep));
      alert_text = trim_copy(arg_str.substr(sep + 1));
    } else {
      alert_text = trim_copy(arg_str);
    }

    if (alert_text.empty()) {
      queue_service_reply(full_cmd, "ALERT ERR | Texto vacio", reply_dest);
      last_service_label = "CMD:ALERT -> ERR";
    } else {
      if (alert_text.size() > 160) {
        alert_text.resize(160);
      }
      std::string alert_payload = "ALERTA: " + alert_text;
      std::string targets_lower = to_lower_ascii(targets_raw);

      constexpr size_t max_alert_targets = MAX_PENDING_REPLIES - 1;
      RNS::Bytes resolved_targets[max_alert_targets];
      size_t target_count = 0;

      auto try_add_target = [&](const RNS::Bytes &cand) {
        if (!cand || cand == reply_dest || target_count >= max_alert_targets) {
          return;
        }
        if (!resolve_peer_identity(cand)) {
          return;
        }
        for (size_t i = 0; i < target_count; ++i) {
          if (resolved_targets[i] == cand) {
            return;
          }
        }
        resolved_targets[target_count++] = cand;
      };

      if (targets_lower == "all" || targets_lower.empty()) {
        for (const auto &peer : known_peers) {
          try_add_target(peer.destination_hash);
        }
      } else {
        size_t pos = 0;
        while (pos <= targets_raw.size()) {
          size_t comma = targets_raw.find(',', pos);
          std::string tok = trim_copy(
              (comma == std::string::npos)
                  ? targets_raw.substr(pos)
                  : targets_raw.substr(pos, comma - pos));
          if (!tok.empty()) {
            RNS::Bytes cand_bytes;
            if (parse_hex_hash_32(tok, cand_bytes)) {
              try_add_target(cand_bytes);
            } else {
              char resolved_hex[SVC_HASH_HEX_LEN + 1];
              bool ok = services_resolve_alias_hash(
                  tok.c_str(), now_ms, resolved_hex, sizeof(resolved_hex));
              if (!ok) {
                ok = services_contact_resolve(tok.c_str(), resolved_hex,
                                              sizeof(resolved_hex));
              }
              if (ok && parse_hex_hash_32(resolved_hex, cand_bytes)) {
                try_add_target(cand_bytes);
              } else {
                Serial.printf("[ALERT] Destino no resuelto: '%s'\n",
                              tok.c_str());
              }
            }
          }
          if (comma == std::string::npos) {
            break;
          }
          pos = comma + 1;
        }
      }

      // Prioridad en cola: primero las alertas a destinatarios, luego ALERT OK
      for (size_t i = 0; i < target_count; ++i) {
        queue_service_reply("ALERT", alert_payload, resolved_targets[i]);
      }

      char reply[SVC_REPLY_MAX_LEN];
      std::snprintf(reply, sizeof(reply), "ALERT OK | Enviada a %u nodos",
                    static_cast<unsigned>(target_count));
      queue_service_reply(full_cmd, reply, reply_dest);

      Serial.printf("[ALERT] Difundiendo a %u nodo(s) [targets=%s]: %s\n",
                    static_cast<unsigned>(target_count), targets_raw.c_str(),
                    alert_text.c_str());
      display_ui_show_event("ALERTA DIFUNDIDA");
      last_service_label = "CMD:ALERT -> WAIT";
    }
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
  } else if (line == "/health") {
    std::string cmd = own_dest_hex_cache.empty()
                          ? "CMD:HEALTH"
                          : "CMD:HEALTH:" + own_dest_hex_cache;
    send_message_to_dest(cmd, active_dest, false);
  } else if (line == "/log" || line.rfind("/log ", 0) == 0) {
    std::string lvl =
        (line.size() > 5) ? to_lower_ascii(trim_copy(line.substr(5))) : "";
    if (lvl == "info") {
      RNS::loglevel(RNS::LOG_INFO);
      Serial.println("[LOG] Nivel Reticulum -> INFO");
    } else if (lvl == "debug") {
      RNS::loglevel(RNS::LOG_DEBUG);
      Serial.println("[LOG] Nivel Reticulum -> DEBUG");
    } else {
      Serial.printf("[LOG] Nivel actual: %s | Uso: /log info | /log debug\n",
                    RNS::getLevelName(RNS::loglevel()));
    }
  } else if (line == "/services") {
    services_print_status(millis());
  } else if (line == "/contact" || line.rfind("/contact ", 0) == 0) {
    std::string sub = (line.size() > 9) ? trim_copy(line.substr(9)) : "";
    if (sub == "list") {
      services_contact_print_list();
    } else if (sub.rfind("add ", 0) == 0) {
      std::string args = trim_copy(sub.substr(4));
      size_t sp = args.find(' ');
      if (sp == std::string::npos) {
        Serial.println("[CLI] Uso: /contact add <nombre> <hash_32hex>");
      } else {
        std::string cname = trim_copy(args.substr(0, sp));
        std::string chash = trim_copy(args.substr(sp + 1));
        char msg[128];
        services_contact_add(cname.c_str(), chash.c_str(), msg, sizeof(msg));
        Serial.println(msg);
      }
    } else if (sub.rfind("del ", 0) == 0) {
      std::string cname = trim_copy(sub.substr(4));
      char msg[128];
      services_contact_del(cname.c_str(), msg, sizeof(msg));
      Serial.println(msg);
    } else {
      Serial.println("[CLI] Uso: /contact add <nombre> <hash_32hex> | "
                     "/contact del <nombre> | /contact list");
    }
  } else if (line == "/reg" || line.rfind("/reg ", 0) == 0) {
    std::string alias = (line.size() > 5) ? trim_copy(line.substr(5)) : "";
    char norm_alias[SVC_ALIAS_MAX_LEN + 1];
    if (alias.empty()) {
      Serial.println("[CLI] Uso: /reg <alias>");
    } else if (!services_normalize_alias(alias.c_str(), norm_alias,
                                         sizeof(norm_alias))) {
      Serial.println("[CLI] Alias invalido (1..20 chars: a-z, 0-9, -, .)");
    } else if (!my_identity || own_dest_hex_cache.empty()) {
      Serial.println("[CLI] Identidad o destino propio aun no inicializados.");
    } else {
      std::string own_lower = to_lower_ascii(own_dest_hex_cache);
      std::string canonical =
          "REG:" + std::string(norm_alias) + ":" + own_lower;
      try {
        RNS::Bytes sig = my_identity.sign(RNS::Bytes(canonical));
        std::string cmd = "CMD:REG:" + std::string(norm_alias) + ":" +
                          own_lower + ":" + to_lower_ascii(sig.toHex());
        send_message_to_dest(cmd, active_dest, false);
      } catch (const std::exception &e) {
        Serial.printf("[CLI] Error firmando CMD:REG: %s\n", e.what());
      }
    }
  } else if (line == "/resolve" || line.rfind("/resolve ", 0) == 0) {
    std::string arg = (line.size() > 9) ? trim_copy(line.substr(9)) : "";
    if (arg.empty()) {
      Serial.println("[CLI] Uso: /resolve <alias_o_hash_32hex>");
    } else {
      std::string cmd = "CMD:RESOLVE:" + arg;
      if (!own_dest_hex_cache.empty()) {
        cmd += ":" + own_dest_hex_cache;
      }
      send_message_to_dest(cmd, active_dest, false);
    }
  } else if (line == "/pub" || line.rfind("/pub ", 0) == 0) {
    std::string expr = (line.size() > 5) ? trim_copy(line.substr(5)) : "";
    if (expr.empty() || expr.find('=') == std::string::npos) {
      Serial.println("[CLI] Uso: /pub <clave>=<valor>");
    } else {
      std::string cmd = "CMD:PUB:" + expr;
      if (!own_dest_hex_cache.empty()) {
        cmd += ":" + own_dest_hex_cache;
      }
      send_message_to_dest(cmd, active_dest, false);
    }
  } else if (line == "/get" || line.rfind("/get ", 0) == 0) {
    std::string key = (line.size() > 5) ? trim_copy(line.substr(5)) : "";
    if (key.empty()) {
      Serial.println("[CLI] Uso: /get <clave>");
    } else {
      std::string cmd = "CMD:GET:" + key;
      if (!own_dest_hex_cache.empty()) {
        cmd += ":" + own_dest_hex_cache;
      }
      send_message_to_dest(cmd, active_dest, false);
    }
  } else if (line == "/drop" || line.rfind("/drop ", 0) == 0) {
    std::string rest_drop = (line.size() > 6) ? trim_copy(line.substr(6)) : "";
    size_t sp = rest_drop.find(' ');
    if (sp == std::string::npos) {
      Serial.println("[CLI] Uso: /drop <dest_o_alias> <texto>");
    } else {
      std::string dst = trim_copy(rest_drop.substr(0, sp));
      std::string msg = trim_copy(rest_drop.substr(sp + 1));
      if (dst.empty() || msg.empty()) {
        Serial.println("[CLI] Uso: /drop <dest_o_alias> <texto>");
      } else {
        std::string cmd = "CMD:DROP:" + dst + ":" + msg;
        if (!own_dest_hex_cache.empty()) {
          cmd += ":" + own_dest_hex_cache;
        }
        send_message_to_dest(cmd, active_dest, false);
      }
    }
  } else if (line == "/alert" || line.rfind("/alert ", 0) == 0) {
    std::string rest_alert =
        (line.size() > 7) ? trim_copy(line.substr(7)) : "";
    if (rest_alert.empty()) {
      Serial.println("[CLI] Uso: /alert all <texto> | "
                     "/alert <dest1,dest2,...> <texto>");
    } else {
      size_t sp = rest_alert.find(' ');
      std::string targets_out = "all";
      std::string text_out = rest_alert;

      if (sp != std::string::npos) {
        std::string first_tok = trim_copy(rest_alert.substr(0, sp));
        std::string after_sp = trim_copy(rest_alert.substr(sp + 1));
        std::string first_lower = to_lower_ascii(first_tok);
        char tmp_hash[SVC_HASH_HEX_LEN + 1];

        if (first_lower == "all" && !after_sp.empty()) {
          targets_out = "all";
          text_out = after_sp;
        } else if (!after_sp.empty() &&
                   (first_tok.find(',') != std::string::npos ||
                    is_hex_hash_32(first_tok) ||
                    services_contact_resolve(first_tok.c_str(), tmp_hash,
                                             sizeof(tmp_hash)) ||
                    services_resolve_alias_hash(first_tok.c_str(), millis(),
                                                tmp_hash, sizeof(tmp_hash)))) {
          // Expandir petnames locales a hash de 32 hex; dejar aliases remotos intactos
          std::string expanded;
          size_t pos = 0;
          while (pos <= first_tok.size()) {
            size_t comma = first_tok.find(',', pos);
            std::string tok = trim_copy(
                (comma == std::string::npos)
                    ? first_tok.substr(pos)
                    : first_tok.substr(pos, comma - pos));
            if (!tok.empty()) {
              if (!expanded.empty()) {
                expanded += ",";
              }
              if (services_contact_resolve(tok.c_str(), tmp_hash,
                                           sizeof(tmp_hash))) {
                expanded += tmp_hash;
              } else {
                expanded += tok;
              }
            }
            if (comma == std::string::npos) {
              break;
            }
            pos = comma + 1;
          }
          if (!expanded.empty()) {
            targets_out = expanded;
            text_out = after_sp;
          }
        }
      }

      std::string cmd = "CMD:ALERT:" + targets_out + ":" + text_out;
      if (!own_dest_hex_cache.empty()) {
        cmd += ":" + own_dest_hex_cache;
      }
      send_message_to_dest(cmd, active_dest, false);
    }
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
                   "/hash | /health | /log info|debug | /services | "
                   "/contact add|del|list | /reg <alias> | "
                   "/resolve <alias|hash> | /pub <k>=<v> | /get <k> | "
                   "/drop <dst> <txt> | /alert all <txt> | "
                   "/alert <dst1,dst2> <txt> | <texto>");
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

  // Inicializar tablas estáticas de servicios de infraestructura
  services_init();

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

  // 3. Caducidad periódica de vecinos inactivos (> 15 min) y servicios cada 30 s
  if (static_cast<int32_t>(now - last_peer_prune_ms) >=
      static_cast<int32_t>(PEER_PRUNE_INTERVAL_MS)) {
    last_peer_prune_ms = now;
    prune_expired_peers();
    services_prune_expired(now);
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
