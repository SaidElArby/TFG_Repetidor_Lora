#pragma once

#include "config.h"

#include <microReticulum/Bytes.h>
#include <microReticulum/Interface.h>
#include <microReticulum/Type.h>


#ifdef ARDUINO
#include <RadioLib.h>
#include <SPI.h>

#endif

#include <stdint.h>

class LoRaInterface : public RNS::InterfaceImpl {

public:
  // z def get_address_for_if(name):
  // z def get_broadcast_for_if(name):

public:
  // p def __init__(self, owner, name, device=None, bindip=None, bindport=None,
  // forwardip=None, forwardport=None):
  LoRaInterface(const char *name = "LoRaInterface");
  virtual ~LoRaInterface();

  virtual bool start();
  virtual void stop();
  virtual void loop();

  float last_rssi() const { return _last_rssi; }
  float last_snr() const { return _last_snr; }
  bool has_signal_stats() const { return _has_signal_stats; }

  // virtual inline std::string toString() const { return "LoRaInterface[" +
  // name() + "]"; }

private:
  virtual bool send_outgoing(const RNS::Bytes &data);
  void on_incoming(const RNS::Bytes &data);

public:
  // Split-packet protocol constants
  static constexpr uint8_t HEADER_SPLIT = 0x08;    // bit 3: split-packet flag
  static constexpr uint8_t HEADER_SEQ_MASK = 0x07; // bits 2:0: sequence number
  static constexpr uint8_t SEQ_UNSET = 0xFF;   // sentinel: no split in progress
  static constexpr int LORA_MAX_PAYLOAD = CFG_LORA_MAX_PAYLOAD; // 255 - 1 header byte
  static constexpr uint32_t SPLIT_RX_TIMEOUT_MS =
      CFG_LORA_SPLIT_RX_TIMEOUT_MS; // timeout for 2nd split fragment

private:
  // uint8_t buffer[Type::Reticulum::MTU] = {0};
  RNS::Bytes buffer;

  uint8_t _rx_seq = SEQ_UNSET;  // sequence of split RX in progress
  uint8_t _tx_seq_ctr = 0;      // rolling TX split sequence counter
  uint32_t _rx_split_ts_ms = 0; // timestamp of first split fragment RX

  float _last_rssi = 0.0f;
  float _last_snr = 0.0f;
  bool _has_signal_stats = false;

  // Radio parameters (RadioLib units: MHz, kHz; centralizados en include/config.h)
  const float frequency = CFG_LORA_FREQ_MHZ; // MHz (Europa / España)
  const float bandwidth = CFG_LORA_BW_KHZ;   // kHz
  const int spreading = CFG_LORA_SF;
  const int coding = CFG_LORA_CR;
  const int power = CFG_LORA_TX_POWER_DBM; // dBm (Límite legal Europa 868MHz)

#ifdef ARDUINO
  Module *_module = nullptr;
  PhysicalLayer *_radio = nullptr;
  int _pa_mode_pin = -1; // V4 FEM PA mode pin; -1 = not present
#endif
};
