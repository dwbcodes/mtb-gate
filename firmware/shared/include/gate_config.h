#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include "gate_types.h"

// gateNumber is the single source of truth: role, deviceId, and
// deviceLabel are all derived from it (1 = Start, 12 = Finish, else
// Intermediate — see buildDeviceId()/defaultDeviceLabel() and
// updateMacConfigFromJson() in main.cpp). role is persisted redundantly
// for convenience but recomputed from gateNumber on every load().
struct GateConfig {
  String deviceId;
  String deviceLabel;
  String apPassword = "changeme123";
  String staSsid;
  String staPassword;
  float startThreshold = 2.0F;
  float finishThreshold = 2.0F;
  float line2Threshold = 2.0F;
  float triggerDelta = 0.3F;  // legacy pressure sensor setting retained for backup compatibility
  uint8_t wifiChannel = 1;
  GateRole role = GateRole::Start;
  String peerMac;
  uint8_t gateNumber = 1;
  uint16_t retentionDays = 0;            // 0 disables age-based cleanup
  uint8_t  countdownSeconds = 10;         // countdown duration (3-30)
};

// Persists GateConfig to NVS ("mtb-gate" namespace) via Preferences.
class GateConfigStore {
public:
  GateConfig load();
  GateConfig save(const GateConfig& config);
  bool saveRetentionDays(uint16_t days);
  // deviceId format: "Gate-<#>-<mac>", with "Start"/"Finish" substituted
  // for the number when gateNumber is 1/12 respectively. Also used as the
  // AP SSID and DHCP hostname.
  static String buildDeviceId(uint8_t gateNumber);

private:
  static constexpr const char* kNamespace = "mtb-gate";
  static constexpr const char* kDeviceLabelKey = "deviceLabel";
  static constexpr const char* kApPasswordKey = "apPassword";
  static constexpr const char* kStaSsidKey = "staSsid";
  static constexpr const char* kStaPasswordKey = "staPassword";
  static constexpr const char* kStartThresholdKey = "startTh";
  static constexpr const char* kFinishThresholdKey = "finishTh";
  static constexpr const char* kLine2ThresholdKey = "line2Th";
  static constexpr const char* kTriggerDeltaKey = "trigDelta";
  static constexpr const char* kWifiChannelKey = "wifiCh";
  static constexpr const char* kRoleKey = "role";
  static constexpr const char* kPeerMacKey = "peerMac";
  static constexpr const char* kGateNumberKey    = "gateNum";
  static constexpr const char* kRetentionDaysKey  = "retentionDays";
  static constexpr const char* kCountdownKey      = "countdown";

  static String defaultDeviceLabel(uint8_t gateNumber);
};

inline const char* gateRoleName(GateRole role) {
  switch (role) {
    case GateRole::Finish:       return "finish";
    case GateRole::Intermediate: return "intermediate";
    default:                     return "start";
  }
}

GateRole parseGateRole(const String& roleStr);
