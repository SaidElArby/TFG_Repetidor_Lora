#pragma once

#include "config.h"

#include <stddef.h>
#include <stdint.h>

// ---------------------------------------------------------------------------
// Límites estrictos de memoria (centralizados desde include/config.h)
// ---------------------------------------------------------------------------
static constexpr size_t SVC_MAX_ALIASES = CFG_SVC_MAX_ALIASES;
static constexpr size_t SVC_ALIAS_MAX_LEN = CFG_SVC_ALIAS_MAX_LEN;

static constexpr size_t SVC_MAX_TELEMETRY = CFG_SVC_MAX_TELEMETRY;
static constexpr size_t SVC_TELEM_KEY_MAX_LEN = CFG_SVC_TELEM_KEY_MAX_LEN;
static constexpr size_t SVC_TELEM_VAL_MAX_LEN = CFG_SVC_TELEM_VAL_MAX_LEN;

static constexpr size_t SVC_MAX_MAILBOX = CFG_SVC_MAX_MAILBOX;
static constexpr size_t SVC_MAIL_TEXT_MAX_LEN = CFG_SVC_MAIL_TEXT_MAX_LEN;

static constexpr size_t SVC_MAX_CONTACTS = CFG_SVC_MAX_CONTACTS;
static constexpr size_t SVC_CONTACT_NAME_MAX_LEN = CFG_SVC_CONTACT_NAME_MAX_LEN;
static constexpr const char *SVC_CONTACTS_NVS_NS = CFG_NVS_CONTACTS_NS;

static constexpr size_t SVC_HASH_HEX_LEN = 32;
static constexpr size_t SVC_SHORT_HASH_LEN = 8; // <hash_corto> en respuestas
static constexpr size_t SVC_REPLY_MAX_LEN = 200;

// TTLs por defecto (ms)
static constexpr uint32_t SVC_ALIAS_TTL_MS = CFG_SVC_ALIAS_TTL_MS;
static constexpr uint32_t SVC_TELEM_TTL_MS = CFG_SVC_TELEM_TTL_MS;
static constexpr uint32_t SVC_MAILBOX_TTL_MS = CFG_SVC_MAILBOX_TTL_MS;
static constexpr uint32_t SVC_MAILBOX_INFLIGHT_TIMEOUT_MS =
    CFG_SVC_MAILBOX_INFLIGHT_TIMEOUT_MS;

struct AliasRecord {
  bool used;
  char alias[SVC_ALIAS_MAX_LEN + 1];
  char owner_hash[SVC_HASH_HEX_LEN + 1];
  uint16_t version;
  uint32_t updated_ms;
  uint32_t ttl_ms;
};

struct TelemetryRecord {
  bool used;
  char key[SVC_TELEM_KEY_MAX_LEN + 1];
  char value[SVC_TELEM_VAL_MAX_LEN + 1];
  char owner_hash[SVC_HASH_HEX_LEN + 1];
  uint32_t updated_ms;
  uint32_t ttl_ms;
};

struct MailboxMessage {
  bool used;
  bool in_flight;
  uint32_t msg_id;
  char dest_hash[SVC_HASH_HEX_LEN + 1];
  char from_hash[SVC_HASH_HEX_LEN + 1];
  char text[SVC_MAIL_TEXT_MAX_LEN + 1];
  uint32_t created_ms;
  uint32_t sent_ms;
  uint32_t ttl_ms;
};
using MailboxRecord = MailboxMessage;

struct ContactRecord {
  bool used;
  char name[SVC_CONTACT_NAME_MAX_LEN + 1];
  char dest_hash[SVC_HASH_HEX_LEN + 1];
};

struct ServicesCounts {
  uint8_t aliases;
  uint8_t telemetry;
  uint8_t mailbox;
  uint8_t contacts;
};

enum TofuResult : uint8_t {
  TOFU_NONE = 0,
  TOFU_SAVED,      // Nuevo contacto guardado en RAM + NVS
  TOFU_MATCH,      // Ya existía con el mismo hash
  TOFU_CONFLICT,   // Ya existía con un hash distinto (NO sobrescribe)
  TOFU_TABLE_FULL  // Agenda llena (16/16), no sobrescribe contactos confiables
};

// Inicialización (carga agenda NVS) y mantenimiento periódico no bloqueante
void services_init();
void services_prune_expired(uint32_t now_ms);

// Normalización canónica de alias/petnames ([a-z0-9.-], 1..20 chars)
bool services_normalize_alias(const char *raw, char *out_alias,
                              size_t out_size);

// 1. Directorio de alias (enfoque híbrido retdns + rns-resolve, directa e inversa)
void services_handle_reg(const char *alias_raw, const char *sender_hash_hex,
                         uint32_t now_ms, char *out_reply,
                         size_t out_reply_size);

void services_handle_resolve(const char *arg_raw, uint32_t now_ms,
                             char *out_reply, size_t out_reply_size);

bool services_resolve_alias_hash(const char *alias_raw, uint32_t now_ms,
                                 char *out_owner_hash_hex, size_t out_size);

// 2. Caché de telemetría
void services_handle_pub(const char *key_val_expr, const char *sender_hash_hex,
                         uint32_t now_ms, char *out_reply,
                         size_t out_reply_size);

void services_handle_get(const char *key_raw, uint32_t now_ms, char *out_reply,
                         size_t out_reply_size);

// 3. Buzón diferido (Store & Forward) con entrega garantizada (Proof)
void services_handle_drop(const char *target_or_alias, const char *text_raw,
                          const char *sender_hash_hex, uint32_t now_ms,
                          char *out_reply, size_t out_reply_size);

size_t services_take_mailbox_for_dest(const char *dest_hash_hex,
                                      uint32_t now_ms, MailboxMessage *out_msgs,
                                      size_t max_out_msgs);

bool services_mailbox_ack(uint32_t msg_id);
bool services_mailbox_release(uint32_t msg_id);

// 4. Agenda local de contactos (Petnames) + política TOFU persistente en NVS
bool services_contact_add(const char *name_raw, const char *dest_hash_hex,
                          char *out_msg, size_t out_msg_size);

bool services_contact_del(const char *name_raw, char *out_msg,
                          size_t out_msg_size);

bool services_contact_resolve(const char *name_raw, char *out_dest_hash_hex,
                              size_t out_size);

void services_contact_print_list();

TofuResult services_tofu_check_and_save(const char *alias_raw,
                                        const char *dest_hash_hex,
                                        char *out_prev_hash_hex,
                                        size_t out_prev_size);

// 5. Contadores activos (CMD:HEALTH) y protección anti-spam (Rate Limiting)
ServicesCounts services_get_counts(uint32_t now_ms);
bool services_rate_limit_allow(const char *sender_hash_hex, uint32_t now_ms);

// 6. Diagnóstico local por consola serie (/services)
void services_print_status(uint32_t now_ms);
