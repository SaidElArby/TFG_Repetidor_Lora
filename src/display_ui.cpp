#include "display_ui.h"
#include "config.h"

#include <Arduino.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <cstdio>
#include <cstring>
#include <lvgl.h>

// ---------------------------------------------------------------------------
// Pines OLED SSD1306 128x64 I2C y botón PRG — Heltec WiFi LoRa 32 V4
// Centralizados en include/config.h
// ---------------------------------------------------------------------------
static constexpr uint8_t OLED_VEXT_PIN = CFG_OLED_VEXT_PIN;
static constexpr uint8_t OLED_SDA_PIN = CFG_OLED_SDA_PIN;
static constexpr uint8_t OLED_SCL_PIN = CFG_OLED_SCL_PIN;
static constexpr uint8_t OLED_RST_PIN = CFG_OLED_RST_PIN;
static constexpr uint8_t PRG_BTN_PIN = CFG_PRG_BTN_PIN;

static constexpr uint16_t OLED_WIDTH = CFG_OLED_WIDTH;
static constexpr uint16_t OLED_HEIGHT = CFG_OLED_HEIGHT;

static constexpr uint32_t UI_REFRESH_INTERVAL_MS = CFG_UI_REFRESH_INTERVAL_MS;
static constexpr uint32_t VIEW_ROTATE_INTERVAL_MS = CFG_VIEW_ROTATE_INTERVAL_MS;
static constexpr uint32_t OVERLAY_DURATION_MS = CFG_OVERLAY_DURATION_MS;
static constexpr uint32_t BTN_DEBOUNCE_MS = CFG_BTN_DEBOUNCE_MS;

static constexpr float OLED_POWER_SAVE_LOW_V = CFG_OLED_POWER_SAVE_LOW_V;
static constexpr float OLED_POWER_SAVE_HYST_V = CFG_OLED_POWER_SAVE_HYST_V;
static constexpr float OLED_VBAT_VALID_MIN_V = CFG_OLED_VBAT_VALID_MIN_V;
static constexpr uint8_t OLED_LOW_BAT_STREAK_LIMIT =
    CFG_OLED_LOW_BAT_STREAK_LIMIT;

static U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R0, OLED_RST_PIN);

static lv_disp_draw_buf_t disp_draw_buf;
static lv_color_t lv_buf[OLED_WIDTH * 32];
static lv_disp_drv_t disp_drv;

// Objetos LVGL de las 3 vistas y overlay
static lv_obj_t *scr_main = nullptr;
static lv_obj_t *view_containers[3] = {nullptr, nullptr, nullptr};

// Vista 1: Energía
static lv_obj_t *lbl_v1_state = nullptr;
static lv_obj_t *bar_v1_bat = nullptr;
static lv_obj_t *lbl_v1_bat = nullptr;
static lv_obj_t *lbl_v1_foot = nullptr;

// Vista 2: Red RNS
static lv_obj_t *lbl_v2_head = nullptr;
static lv_obj_t *lbl_v2_id = nullptr;
static lv_obj_t *lbl_v2_foot = nullptr;

// Vista 3: Actividad
static lv_obj_t *lbl_v3_srv = nullptr;
static lv_obj_t *lbl_v3_cnt = nullptr;

// Overlay temporal de eventos (2 s)
static lv_obj_t *overlay_box = nullptr;
static lv_obj_t *lbl_overlay = nullptr;

static DisplayTelemetry cached_telemetry;
static char cached_node_id[20] = "------------";
static char cached_radio_state[8] = "OK";
static char cached_last_service[48] = "En espera...";

static uint8_t active_view = 0;
static uint32_t last_view_switch_ms = 0;
static uint32_t last_lv_tick_ms = 0;
static uint32_t last_lv_handler_ms = 0;

static bool overlay_active = false;
static uint32_t overlay_until_ms = 0;

static bool power_save_active = false;
static uint8_t low_bat_streak = 0;
static int last_btn_state = HIGH;
static uint32_t last_btn_press_ms = 0;
static bool ui_initialized = false;

static void oled_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area,
                          lv_color_t *color_p) {
  uint8_t *buf = u8g2.getBufferPtr();
  if (buf != nullptr) {
    for (int32_t y = area->y1; y <= area->y2; ++y) {
      if (y < 0 || y >= OLED_HEIGHT) {
        color_p += (area->x2 - area->x1 + 1);
        continue;
      }
      const uint16_t page_offset = static_cast<uint16_t>((y >> 3) * OLED_WIDTH);
      const uint8_t bit_mask = static_cast<uint8_t>(1U << (y & 7));

      for (int32_t x = area->x1; x <= area->x2; ++x) {
        if (x >= 0 && x < OLED_WIDTH) {
          uint8_t &cell = buf[page_offset + x];
          if (color_p->full != 0) {
            cell |= bit_mask;
          } else {
            cell &= static_cast<uint8_t>(~bit_mask);
          }
        }
        ++color_p;
      }
    }

    if (lv_disp_flush_is_last(drv)) {
      u8g2.sendBuffer();
    }
  }
  lv_disp_flush_ready(drv);
}

static lv_obj_t *create_view_panel(lv_obj_t *parent) {
  lv_obj_t *cont = lv_obj_create(parent);
  lv_obj_remove_style_all(cont);
  lv_obj_set_size(cont, OLED_WIDTH, OLED_HEIGHT);
  lv_obj_set_pos(cont, 0, 0);
  lv_obj_set_style_bg_color(cont, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(cont, LV_OPA_COVER, 0);
  lv_obj_add_flag(cont, LV_OBJ_FLAG_HIDDEN);
  return cont;
}

static lv_obj_t *create_mono_label(lv_obj_t *parent, const lv_font_t *font) {
  lv_obj_t *lbl = lv_label_create(parent);
  lv_obj_set_style_text_color(lbl, lv_color_white(), 0);
  lv_obj_set_style_text_font(lbl, font, 0);
  return lbl;
}

static void show_active_view(uint8_t view_idx) {
  active_view = static_cast<uint8_t>(view_idx % 3);
  for (uint8_t i = 0; i < 3; ++i) {
    if (view_containers[i] == nullptr) {
      continue;
    }
    if (i == active_view) {
      lv_obj_clear_flag(view_containers[i], LV_OBJ_FLAG_HIDDEN);
    } else {
      lv_obj_add_flag(view_containers[i], LV_OBJ_FLAG_HIDDEN);
    }
  }
}

static void refresh_widgets() {
  if (!ui_initialized) {
    return;
  }

  char buf[64];

  // --- Vista 1: Energía ---
  std::snprintf(buf, sizeof(buf), "[%s]", cached_radio_state);
  lv_label_set_text(lbl_v1_state, buf);

  lv_bar_set_value(bar_v1_bat, cached_telemetry.battery_percent, LV_ANIM_OFF);

  std::snprintf(buf, sizeof(buf), "BAT: %.2fV (%d%%)",
                cached_telemetry.battery_voltage,
                cached_telemetry.battery_percent);
  lv_label_set_text(lbl_v1_bat, buf);

  std::snprintf(buf, sizeof(buf), "UP: %lus | 18650",
                static_cast<unsigned long>(cached_telemetry.uptime_sec));
  lv_label_set_text(lbl_v1_foot, buf);

  // --- Vista 2: Red RNS ---
  std::snprintf(buf, sizeof(buf), "RED RNS | NODOS: %u",
                static_cast<unsigned>(cached_telemetry.peer_count));
  lv_label_set_text(lbl_v2_head, buf);

  std::snprintf(buf, sizeof(buf), "ID: %.12s", cached_node_id);
  lv_label_set_text(lbl_v2_id, buf);

  if (cached_telemetry.has_signal_stats) {
    std::snprintf(buf, sizeof(buf), "RSSI:%.0f SNR:%.1f",
                  cached_telemetry.last_rssi, cached_telemetry.last_snr);
  } else {
    std::snprintf(buf, sizeof(buf), "RSSI:-- SNR:--");
  }
  lv_label_set_text(lbl_v2_foot, buf);

  // --- Vista 3: Actividad ---
  lv_label_set_text(lbl_v3_srv, cached_last_service);

  std::snprintf(buf, sizeof(buf), "RX: %lu | TX: %lu",
                static_cast<unsigned long>(cached_telemetry.rx_count),
                static_cast<unsigned long>(cached_telemetry.tx_count));
  lv_label_set_text(lbl_v3_cnt, buf);
}

static void build_views() {
  scr_main = lv_scr_act();
  lv_obj_set_style_bg_color(scr_main, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(scr_main, LV_OPA_COVER, 0);

  // --- Vista 1: Energía ---
  view_containers[0] = create_view_panel(scr_main);
  lv_obj_t *v1_title = create_mono_label(view_containers[0], &lv_font_montserrat_12);
  lv_label_set_text(v1_title, "ANTENA TFG");
  lv_obj_align(v1_title, LV_ALIGN_TOP_LEFT, 2, 1);

  lbl_v1_state = create_mono_label(view_containers[0], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v1_state, "[OK]");
  lv_obj_align(lbl_v1_state, LV_ALIGN_TOP_RIGHT, -2, 1);

  bar_v1_bat = lv_bar_create(view_containers[0]);
  lv_obj_remove_style_all(bar_v1_bat);
  lv_obj_set_size(bar_v1_bat, 118, 11);
  lv_obj_align(bar_v1_bat, LV_ALIGN_TOP_MID, 0, 18);
  lv_obj_set_style_bg_color(bar_v1_bat, lv_color_black(), LV_PART_MAIN);
  lv_obj_set_style_bg_opa(bar_v1_bat, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_border_color(bar_v1_bat, lv_color_white(), LV_PART_MAIN);
  lv_obj_set_style_border_width(bar_v1_bat, 1, LV_PART_MAIN);
  lv_obj_set_style_radius(bar_v1_bat, 0, LV_PART_MAIN);
  lv_obj_set_style_pad_all(bar_v1_bat, 2, LV_PART_MAIN);
  lv_obj_set_style_bg_color(bar_v1_bat, lv_color_white(), LV_PART_INDICATOR);
  lv_obj_set_style_bg_opa(bar_v1_bat, LV_OPA_COVER, LV_PART_INDICATOR);
  lv_obj_set_style_radius(bar_v1_bat, 0, LV_PART_INDICATOR);
  lv_bar_set_range(bar_v1_bat, 0, 100);
  lv_bar_set_value(bar_v1_bat, 0, LV_ANIM_OFF);

  lbl_v1_bat = create_mono_label(view_containers[0], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v1_bat, "BAT: 0.00V (0%)");
  lv_obj_align(lbl_v1_bat, LV_ALIGN_TOP_MID, 0, 33);

  lbl_v1_foot = create_mono_label(view_containers[0], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v1_foot, "UP: 0s | 18650");
  lv_obj_align(lbl_v1_foot, LV_ALIGN_BOTTOM_MID, 0, -1);

  // --- Vista 2: Red RNS ---
  view_containers[1] = create_view_panel(scr_main);
  lbl_v2_head = create_mono_label(view_containers[1], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v2_head, "RED RNS | NODOS: 0");
  lv_obj_align(lbl_v2_head, LV_ALIGN_TOP_MID, 0, 2);

  lbl_v2_id = create_mono_label(view_containers[1], &lv_font_montserrat_14);
  lv_label_set_text(lbl_v2_id, "ID: ------------");
  lv_label_set_long_mode(lbl_v2_id, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(lbl_v2_id, 124);
  lv_obj_set_style_text_align(lbl_v2_id, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl_v2_id, LV_ALIGN_CENTER, 0, 0);

  lbl_v2_foot = create_mono_label(view_containers[1], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v2_foot, "RSSI:-- SNR:--");
  lv_obj_align(lbl_v2_foot, LV_ALIGN_BOTTOM_MID, 0, -2);

  // --- Vista 3: Actividad ---
  view_containers[2] = create_view_panel(scr_main);
  lv_obj_t *v3_title = create_mono_label(view_containers[2], &lv_font_montserrat_12);
  lv_label_set_text(v3_title, "ACTIVIDAD LORA");
  lv_obj_align(v3_title, LV_ALIGN_TOP_MID, 0, 2);

  lbl_v3_srv = create_mono_label(view_containers[2], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v3_srv, "En espera...");
  lv_label_set_long_mode(lbl_v3_srv, LV_LABEL_LONG_CLIP);
  lv_obj_set_width(lbl_v3_srv, 124);
  lv_obj_set_style_text_align(lbl_v3_srv, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl_v3_srv, LV_ALIGN_CENTER, 0, 0);

  lbl_v3_cnt = create_mono_label(view_containers[2], &lv_font_montserrat_12);
  lv_label_set_text(lbl_v3_cnt, "RX: 0 | TX: 0");
  lv_obj_align(lbl_v3_cnt, LV_ALIGN_BOTTOM_MID, 0, -2);

  // --- Overlay de eventos (2 s) ---
  overlay_box = lv_obj_create(scr_main);
  lv_obj_remove_style_all(overlay_box);
  lv_obj_set_size(overlay_box, OLED_WIDTH - 4, OLED_HEIGHT - 8);
  lv_obj_align(overlay_box, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(overlay_box, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(overlay_box, LV_OPA_COVER, 0);
  lv_obj_set_style_border_color(overlay_box, lv_color_white(), 0);
  lv_obj_set_style_border_width(overlay_box, 2, 0);
  lv_obj_set_style_radius(overlay_box, 0, 0);
  lv_obj_add_flag(overlay_box, LV_OBJ_FLAG_HIDDEN);

  lbl_overlay = create_mono_label(overlay_box, &lv_font_montserrat_14);
  lv_label_set_text(lbl_overlay, "");
  lv_label_set_long_mode(lbl_overlay, LV_LABEL_LONG_WRAP);
  lv_obj_set_width(lbl_overlay, OLED_WIDTH - 14);
  lv_obj_set_style_text_align(lbl_overlay, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl_overlay, LV_ALIGN_CENTER, 0, 0);

  show_active_view(0);
}

void display_ui_init() {
  // Encender Vext (GPIO 36 LOW) antes de resetear e inicializar la OLED
  pinMode(OLED_VEXT_PIN, OUTPUT);
  digitalWrite(OLED_VEXT_PIN, LOW);
  delay(50);

  // Reset hardware explícito de la SSD1306 (GPIO 21)
  pinMode(OLED_RST_PIN, OUTPUT);
  digitalWrite(OLED_RST_PIN, LOW);
  delay(10);
  digitalWrite(OLED_RST_PIN, HIGH);
  delay(20);

  pinMode(PRG_BTN_PIN, INPUT_PULLUP);
  last_btn_state = digitalRead(PRG_BTN_PIN);

  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  Wire.setTimeOut(50);

  Wire.beginTransmission(0x3C);
  uint8_t i2c_err = Wire.endTransmission();
  if (i2c_err != 0) {
    Serial.printf("[OLED] I2C probe 0x3C -> FAIL (err=%u); continuando sin pantalla.\n",
                  static_cast<unsigned>(i2c_err));
    Serial.flush();
    ui_initialized = false;
    return;
  }
  Serial.println("[OLED] I2C probe 0x3C -> OK");
  Serial.flush();

  u8g2.setBusClock(400000);
  u8g2.begin();
  u8g2.setPowerSave(0);
  u8g2.clearBuffer();
  u8g2.sendBuffer();

  lv_init();
  lv_disp_draw_buf_init(&disp_draw_buf, lv_buf, nullptr, OLED_WIDTH * 32);

  lv_disp_drv_init(&disp_drv);
  disp_drv.hor_res = OLED_WIDTH;
  disp_drv.ver_res = OLED_HEIGHT;
  disp_drv.flush_cb = oled_flush_cb;
  disp_drv.draw_buf = &disp_draw_buf;
  lv_disp_t *disp = lv_disp_drv_register(&disp_drv);
  if (disp == nullptr) {
    Serial.println("[OLED] lv_disp_drv_register -> FAIL; continuando sin pantalla.");
    Serial.flush();
    ui_initialized = false;
    return;
  }

  lv_theme_t *theme = lv_theme_mono_init(disp, true, &lv_font_montserrat_12);
  lv_disp_set_theme(disp, theme);

  // Pantalla de arranque breve mientras arranca RNS
  lv_obj_t *boot_scr = lv_scr_act();
  lv_obj_set_style_bg_color(boot_scr, lv_color_black(), 0);
  lv_obj_set_style_bg_opa(boot_scr, LV_OPA_COVER, 0);

  lv_obj_t *boot_title = create_mono_label(boot_scr, &lv_font_montserrat_14);
  lv_label_set_text(boot_title, "NODO BASE TFG");
  lv_obj_align(boot_title, LV_ALIGN_CENTER, 0, -10);

  lv_obj_t *boot_sub = create_mono_label(boot_scr, &lv_font_montserrat_12);
  lv_label_set_text(boot_sub, "Iniciando RNS...");
  lv_obj_align(boot_sub, LV_ALIGN_CENTER, 0, 10);

  lv_refr_now(disp);

  // Limpiar pantalla de arranque y construir vistas principales
  lv_obj_clean(boot_scr);
  build_views();

  uint32_t now = millis();
  last_view_switch_ms = now;
  last_lv_tick_ms = now;
  last_lv_handler_ms = now;
  ui_initialized = true;
}

void display_ui_update_telemetry(const DisplayTelemetry &telemetry) {
  cached_telemetry = telemetry;

  if (telemetry.node_id_hex != nullptr && telemetry.node_id_hex[0] != '\0') {
    std::snprintf(cached_node_id, sizeof(cached_node_id), "%s",
                  telemetry.node_id_hex);
  }
  if (telemetry.radio_state != nullptr && telemetry.radio_state[0] != '\0') {
    std::snprintf(cached_radio_state, sizeof(cached_radio_state), "%s",
                  telemetry.radio_state);
  }
  if (telemetry.last_service != nullptr && telemetry.last_service[0] != '\0') {
    std::snprintf(cached_last_service, sizeof(cached_last_service), "%s",
                  telemetry.last_service);
  }

  // Ahorro energético OLED solo sin USB activo y tras varias lecturas bajas válidas
  bool usb_serial_active = static_cast<bool>(Serial);
  if (!usb_serial_active &&
      telemetry.battery_voltage > OLED_VBAT_VALID_MIN_V) {
    if (!power_save_active &&
        telemetry.battery_voltage < OLED_POWER_SAVE_LOW_V) {
      if (low_bat_streak < OLED_LOW_BAT_STREAK_LIMIT) {
        ++low_bat_streak;
      }
      if (low_bat_streak >= OLED_LOW_BAT_STREAK_LIMIT) {
        power_save_active = true;
        u8g2.setPowerSave(1);
        Serial.println("[OLED] PowerSave ON");
      }
    } else {
      low_bat_streak = 0;
      if (power_save_active &&
          telemetry.battery_voltage >= OLED_POWER_SAVE_HYST_V) {
        power_save_active = false;
        u8g2.setPowerSave(0);
        Serial.println("[OLED] PowerSave OFF");
      }
    }
  } else {
    low_bat_streak = 0;
    if (power_save_active) {
      power_save_active = false;
      u8g2.setPowerSave(0);
      Serial.println("[OLED] PowerSave OFF");
    }
  }

  refresh_widgets();
}

void display_ui_show_event(const char *event_text) {
  if (!ui_initialized || power_save_active || event_text == nullptr) {
    return;
  }
  lv_label_set_text(lbl_overlay, event_text);
  lv_obj_clear_flag(overlay_box, LV_OBJ_FLAG_HIDDEN);
  lv_obj_move_foreground(overlay_box);
  overlay_active = true;
  overlay_until_ms = millis() + OVERLAY_DURATION_MS;
}

void display_ui_loop() {
  if (!ui_initialized) {
    return;
  }

  uint32_t now = millis();

  // Botón físico PRG (GPIO 0) con antirrebote de 200 ms
  int btn_state = digitalRead(PRG_BTN_PIN);
  if (btn_state == LOW && last_btn_state == HIGH &&
      static_cast<int32_t>(now - last_btn_press_ms) >=
          static_cast<int32_t>(BTN_DEBOUNCE_MS)) {
    last_btn_press_ms = now;
    if (overlay_active) {
      overlay_active = false;
      lv_obj_add_flag(overlay_box, LV_OBJ_FLAG_HIDDEN);
    }
    show_active_view(static_cast<uint8_t>((active_view + 1) % 3));
    last_view_switch_ms = now;
  }
  last_btn_state = btn_state;

  // Expirar overlay temporal de 2 s
  if (overlay_active &&
      static_cast<int32_t>(now - overlay_until_ms) >= 0) {
    overlay_active = false;
    lv_obj_add_flag(overlay_box, LV_OBJ_FLAG_HIDDEN);
  }

  // Rotación automática cada 4 s cuando no hay overlay activo
  if (!overlay_active &&
      static_cast<int32_t>(now - last_view_switch_ms) >=
          static_cast<int32_t>(VIEW_ROTATE_INTERVAL_MS)) {
    last_view_switch_ms = now;
    show_active_view(static_cast<uint8_t>((active_view + 1) % 3));
  }

  // Tick y refresco LVGL no bloqueante cada 25 ms
  if (!power_save_active &&
      static_cast<int32_t>(now - last_lv_handler_ms) >=
          static_cast<int32_t>(UI_REFRESH_INTERVAL_MS)) {
    uint32_t dt = now - last_lv_tick_ms;
    last_lv_tick_ms = now;
    last_lv_handler_ms = now;
    lv_tick_inc(dt);
    lv_timer_handler();
  }
}
