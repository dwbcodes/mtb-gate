#include "gate_wifi_pairing.h"
#include "gate_network_address.h"

#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_netif_sta_list.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <lwip/def.h>
#include <mbedtls/md.h>

namespace {
constexpr char kNamespace[] = "mtb-wifi-pair";

String hexString(const uint8_t* bytes, size_t size) {
  constexpr char digits[] = "0123456789abcdef";
  String value;
  value.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    value += digits[bytes[i] >> 4];
    value += digits[bytes[i] & 15];
  }
  return value;
}

int nibble(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

bool decode(const String& value, uint8_t* bytes, size_t count, bool mac = false) {
  if (value.length() != count * (mac ? 3 : 2) - (mac ? 1 : 0)) return false;
  for (size_t i = 0; i < count; ++i) {
    const size_t offset = i * (mac ? 3 : 2);
    const int hi = nibble(value[offset]);
    const int lo = nibble(value[offset + 1]);
    if (hi < 0 || lo < 0 || (mac && i + 1 < count && value[offset + 2] != ':')) return false;
    bytes[i] = (hi << 4) | lo;
  }
  return true;
}

bool nonzero(const uint8_t* bytes, size_t count) {
  for (size_t i = 0; i < count; ++i) if (bytes[i] != 0) return true;
  return false;
}

bool hotspotInfo(esp_netif_ip_info_t& info) {
  auto* netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
  return netif && esp_netif_get_ip_info(netif, &info) == ESP_OK && info.ip.addr != 0;
}

IPAddress legacyGateway() { return IPAddress(192, 168, 4, 1); }
IPAddress legacySubnet() { return IPAddress(255, 255, 255, 0); }

String storageKey(uint8_t gate) {
  return "gate" + String(gate);
}
}

bool GateWifiPairing::profileMatches(const Profile& profile, const GateConfig& config) const {
  uint8_t localMac[6], startMac[6];
  return config.role != GateRole::Start && profile.gate == config.gateNumber &&
      esp_read_mac(localMac, ESP_MAC_WIFI_STA) == ESP_OK &&
      decode(config.peerMac, startMac, sizeof(startMac), true) &&
      memcmp(localMac, profile.mac, sizeof(localMac)) == 0 &&
      memcmp(startMac, profile.startMac, sizeof(startMac)) == 0 &&
      profile.ssid[0] != 0 && profile.ssid[sizeof(profile.ssid) - 1] == 0 &&
      profile.password[sizeof(profile.password) - 1] == 0 && strlen(profile.password) >= 8 &&
      uint32_t(hostAddress(IPAddress(profile.gateway), IPAddress(profile.subnet), profile.gate)) != 0 &&
      nonzero(profile.bssid, sizeof(profile.bssid)) && nonzero(profile.key, sizeof(profile.key));
}

void GateWifiPairing::load(const GateConfig& config) {
  Preferences prefs;
  if (!prefs.begin(kNamespace, true)) return;
  if (config.role == GateRole::Start) {
    for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
      const String key = storageKey(gate);
      if (prefs.getBytesLength(key.c_str()) == sizeof(Credential)) {
        prefs.getBytes(key.c_str(), &keys_[gate], sizeof(Credential));
      }
    }
  } else {
    Profile candidate{};
    constexpr size_t legacySize = offsetof(Profile, gateway);
    static_assert(legacySize == 148, "Stored Wi-Fi pairing profile layout changed");
    const size_t stored = prefs.getBytesLength("profile");
    if ((stored == sizeof(candidate) || stored == legacySize) &&
        prefs.getBytes("profile", &candidate, stored) == stored) {
      if (stored == legacySize) {
        candidate.gateway = uint32_t(legacyGateway());
        candidate.subnet = uint32_t(legacySubnet());
      }
      if (profileMatches(candidate, config)) profile_ = candidate;
    }
  }
}

String GateWifiPairing::enroll(uint8_t gate, const uint8_t* mac, const GateConfig& config) {
  if (config.role != GateRole::Start || gate < 2 || gate > kGateCount || !nonzero(mac, 6) ||
      config.apPassword.length() < 8 || config.apPassword.length() > 63) return "";
  uint8_t startMac[6], bssid[6];
  esp_netif_ip_info_t network{};
  if (esp_read_mac(startMac, ESP_MAC_WIFI_STA) != ESP_OK ||
      esp_wifi_get_mac(WIFI_IF_AP, bssid) != ESP_OK || !nonzero(bssid, sizeof(bssid)) ||
      !hotspotInfo(network) ||
      uint32_t(hostAddress(IPAddress(network.ip.addr), IPAddress(network.netmask.addr), gate)) == 0) return "";
  Credential credential{};
  memcpy(credential.mac, mac, sizeof(credential.mac));
  esp_fill_random(credential.key, sizeof(credential.key));
  Preferences prefs;
  const String key = storageKey(gate);
  if (!prefs.begin(kNamespace, false) ||
      prefs.putBytes(key.c_str(), &credential, sizeof(credential)) != sizeof(credential)) return "";
  keys_[gate] = credential;

  JsonDocument doc;
  doc["gate"] = gate;
  doc["mac"] = hexString(mac, sizeof(credential.mac));
  doc["start"] = hexString(startMac, sizeof(startMac));
  doc["bssid"] = hexString(bssid, sizeof(bssid));
  doc["ssid"] = config.deviceId;
  doc["password"] = config.apPassword;
  doc["key"] = hexString(credential.key, sizeof(credential.key));
  doc["gateway"] = IPAddress(network.ip.addr).toString();
  doc["subnet"] = IPAddress(network.netmask.addr).toString();
  String result;
  serializeJson(doc, result);
  return result;
}

bool GateWifiPairing::join(const String& json, const GateConfig& config) {
  JsonDocument doc;
  if (json.length() > 640 || deserializeJson(doc, json) || !doc["gate"].is<uint8_t>()) return false;
  Profile candidate{};
  candidate.gate = doc["gate"].as<uint8_t>();
  const String ssid = doc["ssid"] | "";
  const String password = doc["password"] | "";
  if (ssid.length() == 0 || ssid.length() >= sizeof(candidate.ssid) ||
      password.length() < 8 || password.length() >= sizeof(candidate.password) ||
      !decode(doc["mac"] | "", candidate.mac, sizeof(candidate.mac)) ||
      !decode(doc["start"] | "", candidate.startMac, sizeof(candidate.startMac)) ||
      !decode(doc["bssid"] | "", candidate.bssid, sizeof(candidate.bssid)) ||
      !decode(doc["key"] | "", candidate.key, sizeof(candidate.key))) return false;
  IPAddress gateway = legacyGateway();
  IPAddress subnet = legacySubnet();
  if (!doc["gateway"].isNull() || !doc["subnet"].isNull()) {
    if (!gateway.fromString(doc["gateway"] | "") || !subnet.fromString(doc["subnet"] | "")) return false;
  }
  candidate.gateway = uint32_t(gateway);
  candidate.subnet = uint32_t(subnet);
  memcpy(candidate.ssid, ssid.c_str(), ssid.length());
  memcpy(candidate.password, password.c_str(), password.length());
  if (!profileMatches(candidate, config)) return false;
  Preferences prefs;
  if (!prefs.begin(kNamespace, false) ||
      prefs.putBytes("profile", &candidate, sizeof(candidate)) != sizeof(candidate)) return false;
  profile_ = candidate;
  return true;
}

bool GateWifiPairing::forget(uint8_t gate) {
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) return false;
  const String key = storageKey(gate);
  if (prefs.isKey(key.c_str()) && !prefs.remove(key.c_str())) return false;
  keys_[gate] = {};
  return true;
}

bool GateWifiPairing::leave() {
  Preferences prefs;
  if (!prefs.begin(kNamespace, false)) return false;
  if (prefs.isKey("profile") && !prefs.remove("profile")) return false;
  profile_ = {};
  return true;
}

void GateWifiPairing::clear() {
  Preferences prefs;
  if (prefs.begin(kNamespace, false)) prefs.clear();
}

void GateWifiPairing::connect() const {
  const IPAddress gateway(profile_.gateway);
  const IPAddress subnet(profile_.subnet);
  const IPAddress address = hostAddress(gateway, subnet, profile_.gate);
  if (uint32_t(address) == 0 || !WiFi.config(address, gateway, subnet)) return;
  WiFi.setAutoReconnect(true);
  WiFi.begin(profile_.ssid, profile_.password, 0, profile_.bssid);
}

bool GateWifiPairing::connected() const {
  if (!hasProfile() || WiFi.status() != WL_CONNECTED || uint32_t(WiFi.gatewayIP()) != profile_.gateway ||
      WiFi.localIP() != hostAddress(IPAddress(profile_.gateway), IPAddress(profile_.subnet), profile_.gate)) return false;
  const uint8_t* bssid = WiFi.BSSID();
  return bssid && memcmp(bssid, profile_.bssid, sizeof(profile_.bssid)) == 0;
}

IPAddress GateWifiPairing::localStationAddress() const {
  return connected() ? WiFi.localIP() : IPAddress();
}

IPAddress GateWifiPairing::controllerAddress() const {
  return connected() ? IPAddress(profile_.gateway) : IPAddress();
}

const uint8_t* GateWifiPairing::keyFor(uint8_t gate, const uint8_t* mac) const {
  if (gate < 2 || gate > kGateCount) return nullptr;
  const Credential& entry = keys_[gate];
  return memcmp(entry.mac, mac, sizeof(entry.mac)) == 0 && nonzero(entry.key, sizeof(entry.key)) ?
      entry.key : nullptr;
}

IPAddress GateWifiPairing::hostAddress(IPAddress gateway, IPAddress mask, uint8_t host) {
  return IPAddress(lwip_htonl(gate_network::hostAddress(lwip_ntohl(uint32_t(gateway)), lwip_ntohl(uint32_t(mask)), host)));
}

IPAddress GateWifiPairing::hotspotHostAddress(uint8_t host) {
  esp_netif_ip_info_t network{};
  return hotspotInfo(network) ?
      hostAddress(IPAddress(network.ip.addr), IPAddress(network.netmask.addr), host) : IPAddress();
}

IPAddress GateWifiPairing::stationAddress(uint8_t gate, const uint8_t* mac, IPAddress reported) {
  wifi_sta_list_t wifi{};
  if (esp_wifi_ap_get_sta_list(&wifi) != ESP_OK) return IPAddress();
  bool associated = false;
  for (int i = 0; i < wifi.num; ++i) {
    if (memcmp(wifi.sta[i].mac, mac, sizeof(wifi.sta[i].mac)) == 0) {
      associated = true;
      break;
    }
  }
  if (!associated) return IPAddress();
  if (uint32_t(reported) != 0 && reported == hotspotHostAddress(gate)) return reported;

  // Older paired peers still use DHCP until they receive the static-address release.
  esp_netif_sta_list_t clients{};
  if (esp_netif_get_sta_list(&wifi, &clients) == ESP_OK) {
    for (int i = 0; i < clients.num; ++i) {
      const auto& client = clients.sta[i];
      if (memcmp(client.mac, mac, sizeof(client.mac)) == 0) return IPAddress(client.ip.addr);
    }
  }
  return IPAddress(0, 0, 0, 0);
}

String GateWifiPairing::makeNonce() {
  uint8_t bytes[kNonceSize];
  esp_fill_random(bytes, sizeof(bytes));
  return hexString(bytes, sizeof(bytes));
}

String GateWifiPairing::proof(const uint8_t* key, uint32_t job, uint8_t gate, const String& nonce) {
  uint8_t nonceBytes[kNonceSize];
  if (!key || !decode(nonce, nonceBytes, sizeof(nonceBytes))) return "";
  const String input = "mtb-ota-wifi-download-v1:" + String(job) + ":" + String(gate) + ":" + nonce;
  uint8_t digest[kKeySize];
  if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, kKeySize,
        reinterpret_cast<const uint8_t*>(input.c_str()), input.length(), digest) != 0) return "";
  return hexString(digest, sizeof(digest));
}

bool GateWifiPairing::verifyProof(const String& expected, const String& received) {
  if (expected.length() != kKeySize * 2 || received.length() != expected.length()) return false;
  uint8_t difference = 0;
  for (size_t i = 0; i < expected.length(); ++i) difference |= expected[i] ^ received[i];
  return difference == 0;
}
