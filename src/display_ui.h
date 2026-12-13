#pragma once

#include <stdint.h>

struct DisplayTelemetry {
  float battery_voltage = 0.0f;
  int battery_percent = 0;
  uint32_t uptime_sec = 0;
  uint16_t peer_count = 0;
  float last_rssi = 0.0f;
  float last_snr = 0.0f;
  bool has_signal_stats = false;
  uint32_t rx_count = 0;
  uint32_t tx_count = 0;
  const char *node_id_hex = "";
  const char *radio_state = "OK";
  const char *last_service = "En espera...";
};

void display_ui_init();
void display_ui_loop();
void display_ui_update_telemetry(const DisplayTelemetry &telemetry);
void display_ui_show_event(const char *event_text);
