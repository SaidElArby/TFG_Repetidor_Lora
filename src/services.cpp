#include "services.h"

#include <Arduino.h>
#include <Preferences.h>
#include <cctype>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Almacenamiento estático estrictamente acotado (0 asignaciones dinámicas)
// ---------------------------------------------------------------------------
static AliasRecord alias_table[SVC_MAX_ALIASES];
static TelemetryRecord telemetry_table[SVC_MAX_TELEMETRY];
static MailboxRecord mailbox_table[SVC_MAX_MAILBOX];
static ContactRecord contact_table[SVC_MAX_CONTACTS];
static uint32_t next_mailbox_id = 1;

struct RateLimitRecord {
  bool used;
  char sender_hash[SVC_HASH_HEX_LEN + 1];
  uint32_t window_start_ms;
  uint16_t count;
};
static RateLimitRecord rate_table[CFG_RATE_LIMIT_MAX_SLOTS];

static constexpr uint32_t CONTACTS_NVS_MAGIC = 0x524E5343UL; // "RNSC"
static constexpr uint8_t CONTACTS_NVS_VERSION = 1;
static constexpr const char *CONTACTS_NVS_KEY = "contacts";

struct ContactsNvsBlob {
  uint32_t magic;
  uint8_t version;
  uint8_t count;
  uint8_t reserved[2];
  ContactRecord records[SVC_MAX_CONTACTS];
};

// ---------------------------------------------------------------------------
// Utilidades internas de tiempo (aritmética con signo segura en rollover)
// ---------------------------------------------------------------------------
static bool is_expired(uint32_t now_ms, uint32_t start_ms, uint32_t ttl_ms) {
  return static_cast<int32_t>(now_ms - start_ms) >=
         static_cast<int32_t>(ttl_ms);
}

static uint32_t elapsed_ms_safe(uint32_t now_ms, uint32_t start_ms) {
  int32_t diff = static_cast<int32_t>(now_ms - start_ms);
  return (diff > 0) ? static_cast<uint32_t>(diff) : 0UL;
}

static uint32_t remaining_minutes(uint32_t now_ms, uint32_t start_ms,
                                  uint32_t ttl_ms) {
  uint32_t elapsed = elapsed_ms_safe(now_ms, start_ms);
  if (elapsed >= ttl_ms) {
    return 0UL;
  }
  uint32_t rem_ms = ttl_ms - elapsed;
  return (rem_ms + 59999UL) / 60000UL;
}

// ---------------------------------------------------------------------------
// Utilidades internas de parseo y validación (sin heap)
// ---------------------------------------------------------------------------
static void trim_span(const char *src, const char **out_start,
                      size_t *out_len) {
  if (src == nullptr) {
    *out_start = "";
    *out_len = 0;
    return;
  }
  const char *p = src;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
    ++p;
  }
  size_t len = std::strlen(p);
  while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                     p[len - 1] == '\r' || p[len - 1] == '\n')) {
    --len;
  }
  *out_start = p;
  *out_len = len;
}

static bool normalize_hex_hash_32(const char *raw, char *out_hash,
                                  size_t out_size) {
  if (out_hash == nullptr || out_size <= SVC_HASH_HEX_LEN) {
    return false;
  }
  const char *start = nullptr;
  size_t len = 0;
  trim_span(raw, &start, &len);
  if (len != SVC_HASH_HEX_LEN) {
    return false;
  }
  for (size_t i = 0; i < SVC_HASH_HEX_LEN; ++i) {
    unsigned char ch = static_cast<unsigned char>(start[i]);
    if (!std::isxdigit(ch)) {
      return false;
    }
    out_hash[i] = static_cast<char>(std::tolower(ch));
  }
  out_hash[SVC_HASH_HEX_LEN] = '\0';
  return true;
}

static void format_short_hash(const char *full_hash, char *out_short,
                              size_t out_size) {
  if (out_short == nullptr || out_size == 0) {
    return;
  }
  if (full_hash == nullptr || full_hash[0] == '\0') {
    std::snprintf(out_short, out_size, "????????");
    return;
  }
  size_t copy_len = SVC_SHORT_HASH_LEN;
  size_t src_len = std::strlen(full_hash);
  if (src_len < copy_len) {
    copy_len = src_len;
  }
  if (copy_len >= out_size) {
    copy_len = out_size - 1;
  }
  std::memcpy(out_short, full_hash, copy_len);
  out_short[copy_len] = '\0';
}

// Alias/petname: 1..20 chars, normalizado a minúsculas, permitido [a-z0-9.-]
bool services_normalize_alias(const char *raw, char *out_alias,
                              size_t out_size) {
  if (out_alias == nullptr || out_size <= SVC_ALIAS_MAX_LEN) {
    return false;
  }
  const char *start = nullptr;
  size_t len = 0;
  trim_span(raw, &start, &len);
  if (len == 0 || len > SVC_ALIAS_MAX_LEN) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    unsigned char ch = static_cast<unsigned char>(start[i]);
    char lower = static_cast<char>(std::tolower(ch));
    bool ok = ((lower >= 'a' && lower <= 'z') ||
               (lower >= '0' && lower <= '9') || lower == '-' || lower == '.');
    if (!ok) {
      return false;
    }
    out_alias[i] = lower;
  }
  out_alias[len] = '\0';
  return true;
}

static bool copy_valid_telem_key(const char *start, size_t len, char *out_key,
                                 size_t out_size) {
  if (out_key == nullptr || out_size <= SVC_TELEM_KEY_MAX_LEN) {
    return false;
  }
  while (len > 0 && (*start == ' ' || *start == '\t')) {
    ++start;
    --len;
  }
  while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
    --len;
  }
  if (len == 0 || len > SVC_TELEM_KEY_MAX_LEN) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    unsigned char ch = static_cast<unsigned char>(start[i]);
    if (ch <= 0x20 || ch > 0x7E || ch == '=' || ch == ':') {
      return false;
    }
    out_key[i] = static_cast<char>(ch);
  }
  out_key[len] = '\0';
  return true;
}

static bool copy_valid_telem_val(const char *start, size_t len, char *out_val,
                                 size_t out_size) {
  if (out_val == nullptr || out_size <= SVC_TELEM_VAL_MAX_LEN) {
    return false;
  }
  while (len > 0 && (*start == ' ' || *start == '\t')) {
    ++start;
    --len;
  }
  while (len > 0 && (start[len - 1] == ' ' || start[len - 1] == '\t')) {
    --len;
  }
  if (len == 0 || len > SVC_TELEM_VAL_MAX_LEN) {
    return false;
  }
  for (size_t i = 0; i < len; ++i) {
    unsigned char ch = static_cast<unsigned char>(start[i]);
    if (ch < 0x20 || ch > 0x7E) {
      return false;
    }
    out_val[i] = static_cast<char>(ch);
  }
  out_val[len] = '\0';
  return true;
}

// ---------------------------------------------------------------------------
// Persistencia NVS de contact_table (namespace "rns_contacts")
// ---------------------------------------------------------------------------
static bool save_contacts_nvs() {
  ContactsNvsBlob blob;
  std::memset(&blob, 0, sizeof(blob));
  blob.magic = CONTACTS_NVS_MAGIC;
  blob.version = CONTACTS_NVS_VERSION;

  uint8_t active_cnt = 0;
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used) {
      blob.records[i] = contact_table[i];
      ++active_cnt;
    }
  }
  blob.count = active_cnt;

  Preferences prefs;
  if (!prefs.begin(SVC_CONTACTS_NVS_NS, false)) {
    Serial.println("[CONTACTS] Error al abrir NVS para guardar agenda.");
    return false;
  }
  size_t written = prefs.putBytes(CONTACTS_NVS_KEY, &blob, sizeof(blob));
  prefs.end();
  if (written != sizeof(blob)) {
    Serial.println("[CONTACTS] Error escribiendo agenda en NVS.");
    return false;
  }
  return true;
}

static void load_contacts_nvs() {
  std::memset(contact_table, 0, sizeof(contact_table));

  Preferences prefs;
  if (!prefs.begin(SVC_CONTACTS_NVS_NS, true)) {
    Serial.println("[CONTACTS] Sin agenda previa en NVS (0/16).");
    return;
  }

  size_t stored_len = prefs.getBytesLength(CONTACTS_NVS_KEY);
  if (stored_len != sizeof(ContactsNvsBlob)) {
    prefs.end();
    Serial.println("[CONTACTS] Sin registros previos en NVS (0/16).");
    return;
  }

  ContactsNvsBlob blob;
  std::memset(&blob, 0, sizeof(blob));
  size_t read_len = prefs.getBytes(CONTACTS_NVS_KEY, &blob, sizeof(blob));
  prefs.end();

  if (read_len != sizeof(blob) || blob.magic != CONTACTS_NVS_MAGIC ||
      blob.version != CONTACTS_NVS_VERSION) {
    Serial.println("[CONTACTS] Blob NVS invalido o incompatible; ignorado.");
    return;
  }

  size_t loaded = 0;
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (!blob.records[i].used) {
      continue;
    }
    blob.records[i].name[SVC_CONTACT_NAME_MAX_LEN] = '\0';
    blob.records[i].dest_hash[SVC_HASH_HEX_LEN] = '\0';

    char norm_name[SVC_CONTACT_NAME_MAX_LEN + 1];
    char norm_hash[SVC_HASH_HEX_LEN + 1];
    if (services_normalize_alias(blob.records[i].name, norm_name,
                                 sizeof(norm_name)) &&
        normalize_hex_hash_32(blob.records[i].dest_hash, norm_hash,
                              sizeof(norm_hash))) {
      contact_table[loaded].used = true;
      std::snprintf(contact_table[loaded].name,
                    sizeof(contact_table[loaded].name), "%s", norm_name);
      std::snprintf(contact_table[loaded].dest_hash,
                    sizeof(contact_table[loaded].dest_hash), "%s", norm_hash);
      ++loaded;
    }
  }

  Serial.printf("[CONTACTS] Cargados %u contacto(s) desde NVS.\n",
                static_cast<unsigned>(loaded));
}

// ---------------------------------------------------------------------------
// Inicialización y purga periódica
// ---------------------------------------------------------------------------
void services_init() {
  std::memset(alias_table, 0, sizeof(alias_table));
  std::memset(telemetry_table, 0, sizeof(telemetry_table));
  std::memset(mailbox_table, 0, sizeof(mailbox_table));
  std::memset(rate_table, 0, sizeof(rate_table));
  next_mailbox_id = 1;
  load_contacts_nvs();
}

void services_prune_expired(uint32_t now_ms) {
  for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
    if (alias_table[i].used &&
        is_expired(now_ms, alias_table[i].updated_ms, alias_table[i].ttl_ms)) {
      Serial.printf("[SVC/ALIAS] Expirado: %s\n", alias_table[i].alias);
      alias_table[i].used = false;
    }
  }

  for (size_t i = 0; i < SVC_MAX_TELEMETRY; ++i) {
    if (telemetry_table[i].used &&
        is_expired(now_ms, telemetry_table[i].updated_ms,
                   telemetry_table[i].ttl_ms)) {
      Serial.printf("[SVC/TELEM] Expirado: %s\n", telemetry_table[i].key);
      telemetry_table[i].used = false;
    }
  }

  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (!mailbox_table[i].used) {
      continue;
    }
    if (is_expired(now_ms, mailbox_table[i].created_ms,
                   mailbox_table[i].ttl_ms)) {
      char short_dst[SVC_SHORT_HASH_LEN + 1];
      format_short_hash(mailbox_table[i].dest_hash, short_dst,
                        sizeof(short_dst));
      Serial.printf("[SVC/BUZON] Mensaje #%lu expirado para %s\n",
                    static_cast<unsigned long>(mailbox_table[i].msg_id),
                    short_dst);
      mailbox_table[i].used = false;
      mailbox_table[i].in_flight = false;
    } else if (mailbox_table[i].in_flight &&
               is_expired(now_ms, mailbox_table[i].sent_ms,
                          SVC_MAILBOX_INFLIGHT_TIMEOUT_MS)) {
      Serial.printf("[BUZON] Timeout de vuelo (>%lus) -> msg #%lu liberado "
                    "para reintento.\n",
                    static_cast<unsigned long>(
                        SVC_MAILBOX_INFLIGHT_TIMEOUT_MS / 1000UL),
                    static_cast<unsigned long>(mailbox_table[i].msg_id));
      mailbox_table[i].in_flight = false;
      mailbox_table[i].sent_ms = 0;
    }
  }

  for (size_t i = 0; i < CFG_RATE_LIMIT_MAX_SLOTS; ++i) {
    if (rate_table[i].used &&
        is_expired(now_ms, rate_table[i].window_start_ms,
                   CFG_RATE_LIMIT_WINDOW_MS)) {
      rate_table[i].used = false;
    }
  }
}

// ---------------------------------------------------------------------------
// 1. Directorio de alias (retdns + rns-resolve, directa e inversa)
// ---------------------------------------------------------------------------
void services_handle_reg(const char *alias_raw, const char *sender_hash_hex,
                         uint32_t now_ms, char *out_reply,
                         size_t out_reply_size) {
  services_prune_expired(now_ms);

  char norm_alias[SVC_ALIAS_MAX_LEN + 1];
  if (!services_normalize_alias(alias_raw, norm_alias, sizeof(norm_alias))) {
    std::snprintf(out_reply, out_reply_size, "REG ERR | Alias invalido");
    return;
  }

  char norm_owner[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(sender_hash_hex, norm_owner, sizeof(norm_owner))) {
    std::snprintf(out_reply, out_reply_size, "REG ERR | Hash invalido");
    return;
  }

  char short_owner[SVC_SHORT_HASH_LEN + 1];
  format_short_hash(norm_owner, short_owner, sizeof(short_owner));

  int free_idx = -1;
  int oldest_idx = 0;
  int32_t oldest_age = -1;

  for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
    if (alias_table[i].used) {
      if (std::strcmp(alias_table[i].alias, norm_alias) == 0) {
        if (std::strcmp(alias_table[i].owner_hash, norm_owner) == 0) {
          alias_table[i].updated_ms = now_ms;
          alias_table[i].ttl_ms = SVC_ALIAS_TTL_MS;
          if (alias_table[i].version < 0xFFFFU) {
            ++alias_table[i].version;
          }
          std::snprintf(out_reply, out_reply_size,
                        "REG OK | %s -> %s | v%u | TTL:30m", norm_alias,
                        short_owner,
                        static_cast<unsigned>(alias_table[i].version));
          return;
        }
        std::snprintf(out_reply, out_reply_size, "REG ERR | Alias en uso");
        return;
      }

      int32_t age = static_cast<int32_t>(now_ms - alias_table[i].updated_ms);
      if (oldest_age < 0 || age > oldest_age) {
        oldest_age = age;
        oldest_idx = static_cast<int>(i);
      }
    } else if (free_idx < 0) {
      free_idx = static_cast<int>(i);
    }
  }

  int target_idx = (free_idx >= 0) ? free_idx : oldest_idx;
  AliasRecord &slot = alias_table[target_idx];
  slot.used = true;
  std::snprintf(slot.alias, sizeof(slot.alias), "%s", norm_alias);
  std::snprintf(slot.owner_hash, sizeof(slot.owner_hash), "%s", norm_owner);
  slot.version = 1;
  slot.updated_ms = now_ms;
  slot.ttl_ms = SVC_ALIAS_TTL_MS;

  std::snprintf(out_reply, out_reply_size, "REG OK | %s -> %s | v1 | TTL:30m",
                norm_alias, short_owner);
}

void services_handle_resolve(const char *arg_raw, uint32_t now_ms,
                             char *out_reply, size_t out_reply_size) {
  services_prune_expired(now_ms);

  // Consulta inversa: si arg_raw es un hash válido de 32 hex, buscar su alias
  char norm_hash[SVC_HASH_HEX_LEN + 1];
  if (normalize_hex_hash_32(arg_raw, norm_hash, sizeof(norm_hash))) {
    int best_idx = -1;
    uint32_t best_elapsed = 0xFFFFFFFFUL;
    for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
      if (alias_table[i].used &&
          std::strcmp(alias_table[i].owner_hash, norm_hash) == 0) {
        uint32_t el = elapsed_ms_safe(now_ms, alias_table[i].updated_ms);
        if (best_idx < 0 || el < best_elapsed) {
          best_idx = static_cast<int>(i);
          best_elapsed = el;
        }
      }
    }

    if (best_idx >= 0) {
      const AliasRecord &rec = alias_table[best_idx];
      uint32_t rem_min = remaining_minutes(now_ms, rec.updated_ms, rec.ttl_ms);
      std::snprintf(out_reply, out_reply_size,
                    "RESOLVE OK | %s -> %s | v%u | TTL:%lum", rec.owner_hash,
                    rec.alias, static_cast<unsigned>(rec.version),
                    static_cast<unsigned long>(rem_min));
    } else {
      std::snprintf(out_reply, out_reply_size, "RESOLVE ERR | No encontrado");
    }
    return;
  }

  // Consulta directa por alias
  char norm_alias[SVC_ALIAS_MAX_LEN + 1];
  if (!services_normalize_alias(arg_raw, norm_alias, sizeof(norm_alias))) {
    std::snprintf(out_reply, out_reply_size, "RESOLVE ERR | No encontrado");
    return;
  }

  for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
    if (alias_table[i].used &&
        std::strcmp(alias_table[i].alias, norm_alias) == 0) {
      uint32_t rem_min = remaining_minutes(now_ms, alias_table[i].updated_ms,
                                           alias_table[i].ttl_ms);
      std::snprintf(out_reply, out_reply_size,
                    "RESOLVE OK | %s -> %s | v%u | TTL:%lum",
                    alias_table[i].alias, alias_table[i].owner_hash,
                    static_cast<unsigned>(alias_table[i].version),
                    static_cast<unsigned long>(rem_min));
      return;
    }
  }

  std::snprintf(out_reply, out_reply_size, "RESOLVE ERR | No encontrado");
}

bool services_resolve_alias_hash(const char *alias_raw, uint32_t now_ms,
                                 char *out_owner_hash_hex, size_t out_size) {
  if (out_owner_hash_hex == nullptr || out_size <= SVC_HASH_HEX_LEN) {
    return false;
  }
  services_prune_expired(now_ms);

  char norm_alias[SVC_ALIAS_MAX_LEN + 1];
  if (!services_normalize_alias(alias_raw, norm_alias, sizeof(norm_alias))) {
    return false;
  }

  for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
    if (alias_table[i].used &&
        std::strcmp(alias_table[i].alias, norm_alias) == 0) {
      std::snprintf(out_owner_hash_hex, out_size, "%s",
                    alias_table[i].owner_hash);
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// 2. Caché de telemetría
// ---------------------------------------------------------------------------
void services_handle_pub(const char *key_val_expr, const char *sender_hash_hex,
                         uint32_t now_ms, char *out_reply,
                         size_t out_reply_size) {
  services_prune_expired(now_ms);

  const char *start = nullptr;
  size_t total_len = 0;
  trim_span(key_val_expr, &start, &total_len);

  const char *eq =
      (total_len > 0)
          ? static_cast<const char *>(std::memchr(start, '=', total_len))
          : nullptr;
  if (eq == nullptr) {
    std::snprintf(out_reply, out_reply_size, "PUB ERR | Formato invalido");
    return;
  }

  size_t key_raw_len = static_cast<size_t>(eq - start);
  size_t val_raw_len = total_len - key_raw_len - 1;

  char norm_key[SVC_TELEM_KEY_MAX_LEN + 1];
  char norm_val[SVC_TELEM_VAL_MAX_LEN + 1];
  if (!copy_valid_telem_key(start, key_raw_len, norm_key, sizeof(norm_key)) ||
      !copy_valid_telem_val(eq + 1, val_raw_len, norm_val, sizeof(norm_val))) {
    std::snprintf(out_reply, out_reply_size,
                  "PUB ERR | Clave o valor invalido");
    return;
  }

  char norm_owner[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(sender_hash_hex, norm_owner, sizeof(norm_owner))) {
    norm_owner[0] = '\0';
  }

  int free_idx = -1;
  int oldest_idx = 0;
  int32_t oldest_age = -1;

  for (size_t i = 0; i < SVC_MAX_TELEMETRY; ++i) {
    if (telemetry_table[i].used) {
      if (std::strcmp(telemetry_table[i].key, norm_key) == 0) {
        std::snprintf(telemetry_table[i].value, sizeof(telemetry_table[i].value),
                      "%s", norm_val);
        std::snprintf(telemetry_table[i].owner_hash,
                      sizeof(telemetry_table[i].owner_hash), "%s", norm_owner);
        telemetry_table[i].updated_ms = now_ms;
        telemetry_table[i].ttl_ms = SVC_TELEM_TTL_MS;
        std::snprintf(out_reply, out_reply_size, "PUB OK | %s=%s", norm_key,
                      norm_val);
        return;
      }

      int32_t age =
          static_cast<int32_t>(now_ms - telemetry_table[i].updated_ms);
      if (oldest_age < 0 || age > oldest_age) {
        oldest_age = age;
        oldest_idx = static_cast<int>(i);
      }
    } else if (free_idx < 0) {
      free_idx = static_cast<int>(i);
    }
  }

  int target_idx = (free_idx >= 0) ? free_idx : oldest_idx;
  TelemetryRecord &slot = telemetry_table[target_idx];
  slot.used = true;
  std::snprintf(slot.key, sizeof(slot.key), "%s", norm_key);
  std::snprintf(slot.value, sizeof(slot.value), "%s", norm_val);
  std::snprintf(slot.owner_hash, sizeof(slot.owner_hash), "%s", norm_owner);
  slot.updated_ms = now_ms;
  slot.ttl_ms = SVC_TELEM_TTL_MS;

  std::snprintf(out_reply, out_reply_size, "PUB OK | %s=%s", norm_key,
                norm_val);
}

void services_handle_get(const char *key_raw, uint32_t now_ms, char *out_reply,
                         size_t out_reply_size) {
  services_prune_expired(now_ms);

  const char *start = nullptr;
  size_t len = 0;
  trim_span(key_raw, &start, &len);

  char norm_key[SVC_TELEM_KEY_MAX_LEN + 1];
  if (!copy_valid_telem_key(start, len, norm_key, sizeof(norm_key))) {
    std::snprintf(out_reply, out_reply_size, "GET ERR | No encontrado");
    return;
  }

  for (size_t i = 0; i < SVC_MAX_TELEMETRY; ++i) {
    if (telemetry_table[i].used &&
        std::strcmp(telemetry_table[i].key, norm_key) == 0) {
      uint32_t age_s =
          elapsed_ms_safe(now_ms, telemetry_table[i].updated_ms) / 1000UL;
      std::snprintf(out_reply, out_reply_size, "GET OK | %s=%s | Age:%lus",
                    telemetry_table[i].key, telemetry_table[i].value,
                    static_cast<unsigned long>(age_s));
      return;
    }
  }

  std::snprintf(out_reply, out_reply_size, "GET ERR | No encontrado");
}

// ---------------------------------------------------------------------------
// 3. Buzón diferido (Store & Forward) con entrega garantizada (Proof)
// ---------------------------------------------------------------------------
void services_handle_drop(const char *target_or_alias, const char *text_raw,
                          const char *sender_hash_hex, uint32_t now_ms,
                          char *out_reply, size_t out_reply_size) {
  services_prune_expired(now_ms);

  const char *text_start = nullptr;
  size_t text_len = 0;
  trim_span(text_raw, &text_start, &text_len);
  if (text_len == 0 || text_len > SVC_MAIL_TEXT_MAX_LEN) {
    std::snprintf(out_reply, out_reply_size, "DROP ERR | Texto invalido");
    return;
  }

  char norm_dest[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(target_or_alias, norm_dest, sizeof(norm_dest))) {
    if (!services_resolve_alias_hash(target_or_alias, now_ms, norm_dest,
                                     sizeof(norm_dest))) {
      std::snprintf(out_reply, out_reply_size,
                    "DROP ERR | Destino/alias no encontrado");
      return;
    }
  }

  char norm_from[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(sender_hash_hex, norm_from, sizeof(norm_from))) {
    norm_from[0] = '\0';
  }

  int free_idx = -1;
  int oldest_idle_idx = -1;
  int32_t oldest_idle_age = -1;
  int oldest_any_idx = 0;
  int32_t oldest_any_age = -1;

  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (!mailbox_table[i].used) {
      if (free_idx < 0) {
        free_idx = static_cast<int>(i);
      }
    } else {
      int32_t age = static_cast<int32_t>(now_ms - mailbox_table[i].created_ms);
      if (oldest_any_age < 0 || age > oldest_any_age) {
        oldest_any_age = age;
        oldest_any_idx = static_cast<int>(i);
      }
      if (!mailbox_table[i].in_flight &&
          (oldest_idle_age < 0 || age > oldest_idle_age)) {
        oldest_idle_age = age;
        oldest_idle_idx = static_cast<int>(i);
      }
    }
  }

  int target_idx = (free_idx >= 0)
                       ? free_idx
                       : ((oldest_idle_idx >= 0) ? oldest_idle_idx
                                                 : oldest_any_idx);

  uint32_t assigned_id = next_mailbox_id++;
  if (next_mailbox_id == 0) {
    next_mailbox_id = 1;
  }

  MailboxRecord &slot = mailbox_table[target_idx];
  slot.used = true;
  slot.in_flight = false;
  slot.msg_id = assigned_id;
  std::snprintf(slot.dest_hash, sizeof(slot.dest_hash), "%s", norm_dest);
  std::snprintf(slot.from_hash, sizeof(slot.from_hash), "%s", norm_from);
  std::memcpy(slot.text, text_start, text_len);
  slot.text[text_len] = '\0';
  slot.created_ms = now_ms;
  slot.sent_ms = 0;
  slot.ttl_ms = SVC_MAILBOX_TTL_MS;

  char short_dest[SVC_SHORT_HASH_LEN + 1];
  format_short_hash(norm_dest, short_dest, sizeof(short_dest));
  std::snprintf(out_reply, out_reply_size, "DROP OK | Encolado para %s",
                short_dest);
}

size_t services_take_mailbox_for_dest(const char *dest_hash_hex,
                                      uint32_t now_ms, MailboxMessage *out_msgs,
                                      size_t max_out_msgs) {
  if (out_msgs == nullptr || max_out_msgs == 0) {
    return 0;
  }

  services_prune_expired(now_ms);

  char norm_dest[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(dest_hash_hex, norm_dest, sizeof(norm_dest))) {
    return 0;
  }

  size_t match_idx[SVC_MAX_MAILBOX];
  size_t match_count = 0;

  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (mailbox_table[i].used && !mailbox_table[i].in_flight &&
        std::strcmp(mailbox_table[i].dest_hash, norm_dest) == 0) {
      match_idx[match_count++] = i;
    }
  }

  // Insertion sort (máx 12 elementos): primero los más antiguos (FIFO)
  for (size_t i = 1; i < match_count; ++i) {
    size_t key_idx = match_idx[i];
    int32_t key_age =
        static_cast<int32_t>(now_ms - mailbox_table[key_idx].created_ms);
    size_t j = i;
    while (j > 0) {
      size_t prev_idx = match_idx[j - 1];
      int32_t prev_age =
          static_cast<int32_t>(now_ms - mailbox_table[prev_idx].created_ms);
      if (prev_age >= key_age) {
        break;
      }
      match_idx[j] = prev_idx;
      --j;
    }
    match_idx[j] = key_idx;
  }

  // Marcar in_flight sin borrar: solo se elimina al confirmar Proof con ACK
  size_t taken = 0;
  for (size_t i = 0; i < match_count && taken < max_out_msgs; ++i) {
    MailboxRecord &slot = mailbox_table[match_idx[i]];
    slot.in_flight = true;
    slot.sent_ms = now_ms;
    out_msgs[taken++] = slot;
  }

  return taken;
}

bool services_mailbox_ack(uint32_t msg_id) {
  if (msg_id == 0) {
    return false;
  }
  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (mailbox_table[i].used && mailbox_table[i].msg_id == msg_id) {
      mailbox_table[i].used = false;
      mailbox_table[i].in_flight = false;
      mailbox_table[i].sent_ms = 0;
      Serial.printf(
          "[BUZON] Proof recibido -> msg #%lu eliminado definitivamente.\n",
          static_cast<unsigned long>(msg_id));
      return true;
    }
  }
  return false;
}

bool services_mailbox_release(uint32_t msg_id) {
  if (msg_id == 0) {
    return false;
  }
  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (mailbox_table[i].used && mailbox_table[i].msg_id == msg_id) {
      mailbox_table[i].in_flight = false;
      mailbox_table[i].sent_ms = 0;
      Serial.printf(
          "[BUZON] Timeout/error -> msg #%lu liberado para reintento.\n",
          static_cast<unsigned long>(msg_id));
      return true;
    }
  }
  return false;
}

// ---------------------------------------------------------------------------
// 4. Agenda local de contactos (Petnames) + política TOFU en NVS
// ---------------------------------------------------------------------------
bool services_contact_add(const char *name_raw, const char *dest_hash_hex,
                          char *out_msg, size_t out_msg_size) {
  char norm_name[SVC_CONTACT_NAME_MAX_LEN + 1];
  if (!services_normalize_alias(name_raw, norm_name, sizeof(norm_name))) {
    if (out_msg != nullptr && out_msg_size > 0) {
      std::snprintf(out_msg, out_msg_size,
                    "[CONTACTS] Nombre invalido (1..20 chars: a-z, 0-9, -, .)");
    }
    return false;
  }

  char norm_hash[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(dest_hash_hex, norm_hash, sizeof(norm_hash))) {
    if (out_msg != nullptr && out_msg_size > 0) {
      std::snprintf(out_msg, out_msg_size,
                    "[CONTACTS] Hash invalido (debe ser 32 hex)");
    }
    return false;
  }

  char short_hash[SVC_SHORT_HASH_LEN + 1];
  format_short_hash(norm_hash, short_hash, sizeof(short_hash));

  int free_idx = -1;
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used) {
      if (std::strcmp(contact_table[i].name, norm_name) == 0) {
        std::snprintf(contact_table[i].dest_hash,
                      sizeof(contact_table[i].dest_hash), "%s", norm_hash);
        save_contacts_nvs();
        if (out_msg != nullptr && out_msg_size > 0) {
          std::snprintf(out_msg, out_msg_size,
                        "[CONTACTS] Actualizado: %s -> %s (NVS OK)", norm_name,
                        short_hash);
        }
        return true;
      }
    } else if (free_idx < 0) {
      free_idx = static_cast<int>(i);
    }
  }

  if (free_idx < 0) {
    if (out_msg != nullptr && out_msg_size > 0) {
      std::snprintf(out_msg, out_msg_size,
                    "[CONTACTS] Agenda llena (%u/%u); borra alguno antes.",
                    static_cast<unsigned>(SVC_MAX_CONTACTS),
                    static_cast<unsigned>(SVC_MAX_CONTACTS));
    }
    return false;
  }

  ContactRecord &slot = contact_table[free_idx];
  slot.used = true;
  std::snprintf(slot.name, sizeof(slot.name), "%s", norm_name);
  std::snprintf(slot.dest_hash, sizeof(slot.dest_hash), "%s", norm_hash);
  save_contacts_nvs();

  if (out_msg != nullptr && out_msg_size > 0) {
    std::snprintf(out_msg, out_msg_size,
                  "[CONTACTS] Guardado: %s -> %s (NVS OK)", norm_name,
                  short_hash);
  }
  return true;
}

bool services_contact_del(const char *name_raw, char *out_msg,
                          size_t out_msg_size) {
  char norm_name[SVC_CONTACT_NAME_MAX_LEN + 1];
  if (!services_normalize_alias(name_raw, norm_name, sizeof(norm_name))) {
    if (out_msg != nullptr && out_msg_size > 0) {
      std::snprintf(out_msg, out_msg_size, "[CONTACTS] Nombre invalido.");
    }
    return false;
  }

  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used &&
        std::strcmp(contact_table[i].name, norm_name) == 0) {
      std::memset(&contact_table[i], 0, sizeof(contact_table[i]));
      save_contacts_nvs();
      if (out_msg != nullptr && out_msg_size > 0) {
        std::snprintf(out_msg, out_msg_size,
                      "[CONTACTS] Eliminado: %s (NVS OK)", norm_name);
      }
      return true;
    }
  }

  if (out_msg != nullptr && out_msg_size > 0) {
    std::snprintf(out_msg, out_msg_size, "[CONTACTS] No encontrado: %s",
                  norm_name);
  }
  return false;
}

bool services_contact_resolve(const char *name_raw, char *out_dest_hash_hex,
                              size_t out_size) {
  if (out_dest_hash_hex == nullptr || out_size <= SVC_HASH_HEX_LEN) {
    return false;
  }

  char norm_name[SVC_CONTACT_NAME_MAX_LEN + 1];
  if (!services_normalize_alias(name_raw, norm_name, sizeof(norm_name))) {
    return false;
  }

  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used &&
        std::strcmp(contact_table[i].name, norm_name) == 0) {
      std::snprintf(out_dest_hash_hex, out_size, "%s",
                    contact_table[i].dest_hash);
      return true;
    }
  }
  return false;
}

static size_t count_active_contacts() {
  size_t cnt = 0;
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used) {
      ++cnt;
    }
  }
  return cnt;
}

static void print_contacts_body() {
  size_t cnt = count_active_contacts();
  if (cnt == 0) {
    Serial.println("   (vacia)");
    return;
  }
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (!contact_table[i].used) {
      continue;
    }
    Serial.printf("   - %s -> %s\n", contact_table[i].name,
                  contact_table[i].dest_hash);
  }
}

void services_contact_print_list() {
  size_t cnt = count_active_contacts();
  Serial.println();
  Serial.println("=============== CONTACTOS ===============");
  Serial.printf("Agenda local NVS (%u/%u):\n", static_cast<unsigned>(cnt),
                static_cast<unsigned>(SVC_MAX_CONTACTS));
  print_contacts_body();
  Serial.println("=========================================");
}

TofuResult services_tofu_check_and_save(const char *alias_raw,
                                        const char *dest_hash_hex,
                                        char *out_prev_hash_hex,
                                        size_t out_prev_size) {
  if (out_prev_hash_hex != nullptr && out_prev_size > 0) {
    out_prev_hash_hex[0] = '\0';
  }

  char norm_name[SVC_CONTACT_NAME_MAX_LEN + 1];
  char norm_hash[SVC_HASH_HEX_LEN + 1];
  if (!services_normalize_alias(alias_raw, norm_name, sizeof(norm_name)) ||
      !normalize_hex_hash_32(dest_hash_hex, norm_hash, sizeof(norm_hash))) {
    return TOFU_NONE;
  }

  int free_idx = -1;
  for (size_t i = 0; i < SVC_MAX_CONTACTS; ++i) {
    if (contact_table[i].used) {
      if (std::strcmp(contact_table[i].name, norm_name) == 0) {
        if (std::strcmp(contact_table[i].dest_hash, norm_hash) == 0) {
          return TOFU_MATCH;
        }
        if (out_prev_hash_hex != nullptr && out_prev_size > 0) {
          std::snprintf(out_prev_hash_hex, out_prev_size, "%s",
                        contact_table[i].dest_hash);
        }
        return TOFU_CONFLICT;
      }
    } else if (free_idx < 0) {
      free_idx = static_cast<int>(i);
    }
  }

  if (free_idx < 0) {
    return TOFU_TABLE_FULL;
  }

  ContactRecord &slot = contact_table[free_idx];
  slot.used = true;
  std::snprintf(slot.name, sizeof(slot.name), "%s", norm_name);
  std::snprintf(slot.dest_hash, sizeof(slot.dest_hash), "%s", norm_hash);
  save_contacts_nvs();
  return TOFU_SAVED;
}

// ---------------------------------------------------------------------------
// 5. Contadores activos (CMD:HEALTH) y protección anti-spam (Rate Limiting)
// ---------------------------------------------------------------------------
ServicesCounts services_get_counts(uint32_t now_ms) {
  services_prune_expired(now_ms);

  ServicesCounts c;
  c.aliases = 0;
  c.telemetry = 0;
  c.mailbox = 0;
  c.contacts = static_cast<uint8_t>(count_active_contacts());

  for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
    if (alias_table[i].used) {
      ++c.aliases;
    }
  }
  for (size_t i = 0; i < SVC_MAX_TELEMETRY; ++i) {
    if (telemetry_table[i].used) {
      ++c.telemetry;
    }
  }
  for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
    if (mailbox_table[i].used) {
      ++c.mailbox;
    }
  }
  return c;
}

bool services_rate_limit_allow(const char *sender_hash_hex, uint32_t now_ms) {
  char norm_sender[SVC_HASH_HEX_LEN + 1];
  if (!normalize_hex_hash_32(sender_hash_hex, norm_sender,
                             sizeof(norm_sender))) {
    return false;
  }

  int free_idx = -1;
  int oldest_idx = 0;
  int32_t oldest_age = -1;

  for (size_t i = 0; i < CFG_RATE_LIMIT_MAX_SLOTS; ++i) {
    if (rate_table[i].used) {
      if (std::strcmp(rate_table[i].sender_hash, norm_sender) == 0) {
        if (is_expired(now_ms, rate_table[i].window_start_ms,
                       CFG_RATE_LIMIT_WINDOW_MS)) {
          rate_table[i].window_start_ms = now_ms;
          rate_table[i].count = 1;
          return true;
        }
        if (rate_table[i].count < CFG_RATE_LIMIT_MAX_CMDS) {
          ++rate_table[i].count;
          return true;
        }
        return false;
      }

      int32_t age =
          static_cast<int32_t>(now_ms - rate_table[i].window_start_ms);
      if (oldest_age < 0 || age > oldest_age) {
        oldest_age = age;
        oldest_idx = static_cast<int>(i);
      }
    } else if (free_idx < 0) {
      free_idx = static_cast<int>(i);
    }
  }

  int target_idx = (free_idx >= 0) ? free_idx : oldest_idx;
  RateLimitRecord &slot = rate_table[target_idx];
  slot.used = true;
  std::snprintf(slot.sender_hash, sizeof(slot.sender_hash), "%s", norm_sender);
  slot.window_start_ms = now_ms;
  slot.count = 1;
  return true;
}

// ---------------------------------------------------------------------------
// 6. Diagnóstico local por consola serie (/services)
// ---------------------------------------------------------------------------
void services_print_status(uint32_t now_ms) {
  ServicesCounts counts = services_get_counts(now_ms);

  Serial.println();
  Serial.println("=============== SERVICIOS ===============");
  Serial.printf("1) Directorio de alias (%u/%u):\n",
                static_cast<unsigned>(counts.aliases),
                static_cast<unsigned>(SVC_MAX_ALIASES));
  if (counts.aliases == 0) {
    Serial.println("   (vacio)");
  } else {
    for (size_t i = 0; i < SVC_MAX_ALIASES; ++i) {
      if (!alias_table[i].used) {
        continue;
      }
      uint32_t rem_min = remaining_minutes(now_ms, alias_table[i].updated_ms,
                                           alias_table[i].ttl_ms);
      Serial.printf("   - %s -> %s | v%u | TTL:%lum\n", alias_table[i].alias,
                    alias_table[i].owner_hash,
                    static_cast<unsigned>(alias_table[i].version),
                    static_cast<unsigned long>(rem_min));
    }
  }

  Serial.printf("2) Cache de telemetria (%u/%u):\n",
                static_cast<unsigned>(counts.telemetry),
                static_cast<unsigned>(SVC_MAX_TELEMETRY));
  if (counts.telemetry == 0) {
    Serial.println("   (vacia)");
  } else {
    for (size_t i = 0; i < SVC_MAX_TELEMETRY; ++i) {
      if (!telemetry_table[i].used) {
        continue;
      }
      uint32_t age_s =
          elapsed_ms_safe(now_ms, telemetry_table[i].updated_ms) / 1000UL;
      uint32_t rem_min = remaining_minutes(
          now_ms, telemetry_table[i].updated_ms, telemetry_table[i].ttl_ms);
      char short_owner[SVC_SHORT_HASH_LEN + 1];
      format_short_hash(telemetry_table[i].owner_hash, short_owner,
                        sizeof(short_owner));
      Serial.printf("   - %s=%s | By:%s | Age:%lus | TTL:%lum\n",
                    telemetry_table[i].key, telemetry_table[i].value,
                    short_owner, static_cast<unsigned long>(age_s),
                    static_cast<unsigned long>(rem_min));
    }
  }

  Serial.printf("3) Buzon diferido (%u/%u):\n",
                static_cast<unsigned>(counts.mailbox),
                static_cast<unsigned>(SVC_MAX_MAILBOX));
  if (counts.mailbox == 0) {
    Serial.println("   (vacio)");
  } else {
    for (size_t i = 0; i < SVC_MAX_MAILBOX; ++i) {
      if (!mailbox_table[i].used) {
        continue;
      }
      uint32_t rem_min = remaining_minutes(now_ms, mailbox_table[i].created_ms,
                                           mailbox_table[i].ttl_ms);
      char short_dst[SVC_SHORT_HASH_LEN + 1];
      char short_src[SVC_SHORT_HASH_LEN + 1];
      format_short_hash(mailbox_table[i].dest_hash, short_dst,
                        sizeof(short_dst));
      format_short_hash(mailbox_table[i].from_hash, short_src,
                        sizeof(short_src));
      Serial.printf("   - #%lu Para:%s De:%s | TTL:%lum%s | \"%s\"\n",
                    static_cast<unsigned long>(mailbox_table[i].msg_id),
                    short_dst, short_src, static_cast<unsigned long>(rem_min),
                    mailbox_table[i].in_flight ? " [EN VUELO]" : "",
                    mailbox_table[i].text);
    }
  }

  Serial.printf("4) Agenda local de contactos NVS (%u/%u):\n",
                static_cast<unsigned>(counts.contacts),
                static_cast<unsigned>(SVC_MAX_CONTACTS));
  print_contacts_body();
  Serial.println("=========================================");
}
