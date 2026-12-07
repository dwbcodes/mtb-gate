#pragma once

#include <Arduino.h>
#include <IPAddress.h>
#include "gate_config.h"

class GateWifiPairing {
public:
  static constexpr size_t kKeySize = 32;
  static constexpr size_t kNonceSize = 16;
  static constexpr size_t kGateCount = 12;

  void load(const GateConfig& config);
  String enroll(uint8_t gate, const uint8_t* mac, const GateConfig& config);
  bool join(const String& profile, const GateConfig& config);
  bool leave();
  bool forget(uint8_t gate);
  static void clear();

  bool hasProfile() const { return profile_.gate != 0; }
  void connect() const;
  bool connected() const;
  IPAddress localStationAddress() const;
  IPAddress controllerAddress() const;
  const uint8_t* keyFor(uint8_t gate, const uint8_t* mac) const;
  const uint8_t* localKey() const { return profile_.key; }
  static IPAddress stationAddress(uint8_t gate, const uint8_t* mac, IPAddress reported);
  static IPAddress hostAddress(IPAddress gateway, IPAddress mask, uint8_t host);
  static IPAddress hotspotHostAddress(uint8_t host);
  static String makeNonce();
  static String proof(const uint8_t* key, uint32_t job, uint8_t gate, const String& nonce);
  static bool verifyProof(const String& expected, const String& received);

private:
  struct Credential {
    uint8_t mac[6];
    uint8_t key[kKeySize];
  };
  struct Profile {
    uint8_t gate;
    uint8_t mac[6];
    uint8_t startMac[6];
    uint8_t bssid[6];
    uint8_t key[kKeySize];
    char ssid[33];
    char password[64];
    uint32_t gateway;
    uint32_t subnet;
  };
  bool profileMatches(const Profile& profile, const GateConfig& config) const;
  Credential keys_[kGateCount + 1]{};
  Profile profile_{};
};
