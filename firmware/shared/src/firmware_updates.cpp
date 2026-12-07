#include "firmware_updates.h"
#include "gate_http.h"
#include "gate_log.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_system.h>
#include <mbedtls/ecdsa.h>

namespace {
constexpr char kNamespace[] = "mtb-ota";
constexpr uint8_t kBroadcast[] = {255, 255, 255, 255, 255, 255};
constexpr unsigned long kIdleBeaconMs = 8000;
constexpr unsigned long kCampaignBeaconMs = 1000;
constexpr unsigned long kPeerIntervalMs = 3000;
constexpr unsigned long kOnlineMs = 20000;
constexpr unsigned long kTargetTimeoutMs = 120000;
constexpr unsigned long kRequestRetryMs = 120;
constexpr unsigned long kReceiveTimeoutMs = 12000;
constexpr unsigned long kTransferRestartMs = 2000;
constexpr unsigned long kWifiNonceMs = 10000;
constexpr unsigned long kWifiTransferMs = 45000;
constexpr char kMagic[] = "MTBOTA01";

bool nonzero(const uint8_t* bytes, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    if (bytes[i] != 0) return true;
  }
  return false;
}

String hexString(const uint8_t* bytes, size_t len) {
  const char digits[] = "0123456789abcdef";
  String output;
  output.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    output += digits[bytes[i] >> 4];
    output += digits[bytes[i] & 15];
  }
  return output;
}

int hexDigit(char ch) {
  if (ch >= '0' && ch <= '9') return ch - '0';
  if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
  if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
  return -1;
}

bool decodeMac(const String& value, uint8_t* mac) {
  if (value.length() != 17) return false;
  for (size_t i = 0; i < 6; ++i) {
    const int hi = hexDigit(value[3 * i]);
    const int lo = hexDigit(value[3 * i + 1]);
    if (hi < 0 || lo < 0 || (i < 5 && value[3 * i + 2] != ':')) return false;
    mac[i] = (hi << 4) | lo;
  }
  return true;
}

void sendUnicast(const uint8_t* mac, const void* data, size_t length) {
  if (!esp_now_is_peer_exist(mac)) {
    esp_now_peer_info_t peer{};
    memcpy(peer.peer_addr, mac, sizeof(peer.peer_addr));
    const auto result = esp_now_add_peer(&peer);
    if (result != ESP_OK && result != ESP_ERR_ESPNOW_EXIST) return;
  }
  esp_now_send(mac, static_cast<const uint8_t*>(data), length);
}

bool partitionBuild(const esp_partition_t* partition, uint8_t* build) {
  esp_app_desc_t description{};
  if (!partition || esp_ota_get_partition_description(partition, &description) != ESP_OK) return false;
  memcpy(build, description.app_elf_sha256, sizeof(description.app_elf_sha256));
  return true;
}

void reply(WebServer& server, uint16_t status, const String& message) {
  JsonDocument body;
  body[status < 400 ? "message" : "error"] = message;
  String json;
  serializeJson(body, json);
  server.send(status, "application/json", json);
}
}

void FirmwareUpdates::begin(const GateConfig& config) {
  pairing_.load(config);
  controller_ = config.role == GateRole::Start;
  if (controller_) decodeMac(config.peerMac, configuredFinish_);
  inbox_ = xQueueCreateStatic(kInboxSize, sizeof(Packet), inboxData_, &inboxState_);
  memcpy(runningBuild_, esp_ota_get_app_description()->app_elf_sha256, sizeof(runningBuild_));

  Preferences prefs;
  if (!prefs.begin(kNamespace, true)) return;
  trusted_ = prefs.getBytesLength("publicKey") == sizeof(trustedKey_) &&
             prefs.getBytes("publicKey", trustedKey_, sizeof(trustedKey_)) == sizeof(trustedKey_);
  if (!controller_) {
    PendingActivation previous{};
    if (prefs.getBytesLength("activation") == sizeof(previous) &&
        prefs.getBytes("activation", &previous, sizeof(previous)) == sizeof(previous)) {
      bootedPeerUpdate_ = memcmp(previous.build, runningBuild_, kDigestSize) == 0;
      if (!bootedPeerUpdate_) {
        localJob_ = previous.job;
        localState_ = LocalState::FailedBoot;
      }
    }
    return;
  }
  uint8_t roster[kGateCount + 1][6]{};
  if (prefs.getBytesLength("roster") == sizeof(roster) &&
      prefs.getBytes("roster", roster, sizeof(roster)) == sizeof(roster)) {
    for (uint8_t gate = 2; gate <= kGateCount; ++gate) memcpy(peers_[gate].mac, roster[gate], 6);
  }
  if (prefs.getBytes("saved", &saved_, sizeof(saved_)) != sizeof(saved_) ||
      !verifyHeader(saved_.header)) saved_ = {};
  if (prefs.getBytesLength("campaign") != sizeof(campaign_) ||
      prefs.getBytes("campaign", &campaign_, sizeof(campaign_)) != sizeof(campaign_)) {
    campaign_ = {};
    return;
  }
  prefs.end();

  if (campaign_.state == JobState::Installing) {
    if (memcmp(runningBuild_, campaign_.build, kDigestSize) != 0) {
      campaign_.state = JobState::Failed;
      message_ = "The Start Gate returned to its previous firmware. Upload a corrected package.";
      saveCampaign();
    }
  } else if (campaign_.state == JobState::Complete) {
    // Recover metadata from releases that stored it only in the completed job.
    if (!hasSavedPackage() && memcmp(runningBuild_, campaign_.build, kDigestSize) == 0 &&
        verifyRunningImage(campaign_.header)) rememberRunningPackage(campaign_.header);
  } else if (campaign_.state == JobState::Distribute || campaign_.state == JobState::Failed) {
    if (hasSavedCampaign() && verifyRunningImage(saved_.header)) {
      if (campaign_.state == JobState::Failed) message_ = "Update paused. Retry when all gates are ready.";
    } else {
      campaign_.state = JobState::Failed;
      message_ = "The previous update does not match the running firmware. Use a signed package.";
    }
  }
}

bool FirmwareUpdates::supported() const {
  return esp_ota_get_next_update_partition(nullptr) != nullptr &&
         esp_ota_get_next_update_partition(nullptr) != esp_ota_get_running_partition();
}

bool FirmwareUpdates::campaignActive() const {
  return controller_ && (campaign_.state == JobState::Distribute || campaign_.state == JobState::Installing);
}

bool FirmwareUpdates::hasSavedPackage() const {
  return controller_ && saved_.header.imageSize != 0 &&
         memcmp(saved_.build, runningBuild_, kDigestSize) == 0;
}

bool FirmwareUpdates::hasSavedCampaign() const {
  return hasSavedPackage() &&
         memcmp(campaign_.build, runningBuild_, kDigestSize) == 0 &&
         memcmp(&campaign_.header, &saved_.header, sizeof(PackageHeader)) == 0;
}

bool FirmwareUpdates::needsRadioUpgrade() const {
  for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
    if (peers_[gate].seenAt != 0 && !peers_[gate].radioOta) return true;
  }
  return false;
}

uint16_t FirmwareUpdates::registeredTargets() const {
  uint16_t targets = 0;
  for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
    if (nonzero(peers_[gate].mac, sizeof(peers_[gate].mac))) targets |= 1U << gate;
  }
  return targets;
}

bool FirmwareUpdates::blocksTiming() const {
  return campaignActive() || writeHandle_ != 0 || rebootAt_ != 0 ||
         (!controller_ && offer_.action != Action::Idle && millis() - offerAt_ < kOnlineMs);
}

String FirmwareUpdates::version() const {
  return hexString(runningBuild_, 8);
}

void FirmwareUpdates::confirmBoot(bool healthy) {
  esp_ota_img_states_t bootState;
  const bool pending = esp_ota_get_state_partition(esp_ota_get_running_partition(), &bootState) == ESP_OK &&
                       bootState == ESP_OTA_IMG_PENDING_VERIFY;
  if (pending && (!healthy || esp_ota_mark_app_valid_cancel_rollback() != ESP_OK)) {
    esp_ota_mark_app_invalid_rollback_and_reboot();
    // A restart lets the bootloader handle a still-unconfirmed slot.
    ESP.restart();
    return;
  }
  if (!healthy) return;
  if (campaign_.state == JobState::Installing &&
      memcmp(runningBuild_, campaign_.build, kDigestSize) == 0) {
    if (!verifyRunningImage(campaign_.header) || !rememberRunningPackage(campaign_.header)) {
      campaign_.state = JobState::Failed;
      message_ = "The Start Gate booted, but could not retain a verified package.";
      saveCampaign();
      return;
    }
    campaign_.state = JobState::Complete;
    message_ = "Start Gate updated. The running firmware is saved for other gates.";
    saveCampaign();
  }
  if (bootedPeerUpdate_ || (hasSavedCampaign() && campaign_.state == JobState::Complete))
    erasePreviousImage();
}

void FirmwareUpdates::erasePreviousImage() {
  const auto* running = esp_ota_get_running_partition();
  const auto* boot = esp_ota_get_boot_partition();
  const auto* previous = esp_ota_get_next_update_partition(running);
  if (!running || !boot || boot->address != running->address ||
      !previous || previous->address == running->address) return;

  Preferences prefs;
  uint8_t cleaned[kDigestSize];
  if (!prefs.begin(kNamespace, false)) return;
  if (prefs.getBytesLength("slotCleaned") == sizeof(cleaned) &&
      prefs.getBytes("slotCleaned", cleaned, sizeof(cleaned)) == sizeof(cleaned) &&
      memcmp(cleaned, runningBuild_, sizeof(cleaned)) == 0) return;

  // The running slot supplies the OTA package. Keep the old slot until the
  // new boot passes its health checks and the Start Gate has saved its header.
  if (esp_partition_erase_range(previous, 0, previous->size) != ESP_OK ||
      prefs.putBytes("slotCleaned", runningBuild_, sizeof(runningBuild_)) != sizeof(runningBuild_)) {
    GateLog::info("OTA", "Previous firmware cleanup will retry on next boot");
    return;
  }
  GateLog::info("OTA", String("Erased previous firmware in ") + previous->label);
}

bool FirmwareUpdates::trustKey(const String& hex) {
  if (hex.length() != sizeof(trustedKey_) * 2 || blocksTiming()) return false;
  uint8_t key[sizeof(trustedKey_)];
  for (size_t i = 0; i < sizeof(key); ++i) {
    const int hi = hexDigit(hex[i * 2]);
    const int lo = hexDigit(hex[i * 2 + 1]);
    if (hi < 0 || lo < 0) return false;
    key[i] = (hi << 4) | lo;
  }

  mbedtls_ecp_group group;
  mbedtls_ecp_point point;
  mbedtls_ecp_group_init(&group);
  mbedtls_ecp_point_init(&point);
  const bool valid = key[0] == 4 && mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
      mbedtls_ecp_point_read_binary(&group, &point, key, sizeof(key)) == 0 &&
      mbedtls_ecp_check_pubkey(&group, &point) == 0;
  mbedtls_ecp_point_free(&point);
  mbedtls_ecp_group_free(&group);
  if (!valid) return false;

  Preferences prefs;
  if (!prefs.begin(kNamespace, false) || prefs.putBytes("publicKey", key, sizeof(key)) != sizeof(key)) return false;
  memcpy(trustedKey_, key, sizeof(key));
  trusted_ = true;
  if (!verifyHeader(saved_.header)) saved_ = {};
  return true;
}

void FirmwareUpdates::clearConfiguration() {
  GateWifiPairing::clear();
  Preferences prefs;
  if (prefs.begin(kNamespace, false)) prefs.clear();
}

bool FirmwareUpdates::forgetGate(unsigned int gate) {
  if (!controller_ || timingActive_ || blocksTiming() || gate < 2 || gate > kGateCount) return false;
  if (!pairing_.forget(gate)) return false;
  peers_[gate] = {};
  savePeers();
  if (campaign_.state == JobState::Failed) {
    campaign_.targets &= ~(1U << gate);
    return saveCampaign();
  }
  return true;
}

String FirmwareUpdates::pairWifi(unsigned int gate, const GateConfig& config) {
  if (!controller_ || timingActive_ || blocksTiming() || gate < 2 || gate > kGateCount) return "";
  return pairing_.enroll(gate, peers_[gate].mac, config);
}

bool FirmwareUpdates::joinWifi(const String& profile, const GateConfig& config) {
  return !controller_ && !timingActive_ && !blocksTiming() && pairing_.join(profile, config);
}

bool FirmwareUpdates::leaveWifi() {
  return !controller_ && !timingActive_ && !blocksTiming() && pairing_.leave();
}

bool FirmwareUpdates::verifyHeader(const PackageHeader& header) const {
  static_assert(sizeof(PackageHeader) == 108, "Package format must match the signing tool");
  if (!trusted_ || memcmp(header.magic, kMagic, sizeof(header.magic)) != 0 ||
      header.imageSize < 288 || !supported() ||
      header.imageSize > esp_ota_get_next_update_partition(nullptr)->size) return false;

  uint8_t digest[32];
  if (mbedtls_sha256_ret(reinterpret_cast<const uint8_t*>(&header),
      offsetof(PackageHeader, signature), digest, 0) != 0) return false;
  mbedtls_ecp_group group;
  mbedtls_ecp_point point;
  mbedtls_mpi r, s;
  mbedtls_ecp_group_init(&group);
  mbedtls_ecp_point_init(&point);
  mbedtls_mpi_init(&r);
  mbedtls_mpi_init(&s);
  const bool valid = mbedtls_ecp_group_load(&group, MBEDTLS_ECP_DP_SECP256R1) == 0 &&
      mbedtls_ecp_point_read_binary(&group, &point, trustedKey_, sizeof(trustedKey_)) == 0 &&
      mbedtls_mpi_read_binary(&r, header.signature, 32) == 0 &&
      mbedtls_mpi_read_binary(&s, header.signature + 32, 32) == 0 &&
      mbedtls_ecdsa_verify(&group, digest, sizeof(digest), &point, &r, &s) == 0;
  mbedtls_mpi_free(&s);
  mbedtls_mpi_free(&r);
  mbedtls_ecp_point_free(&point);
  mbedtls_ecp_group_free(&group);
  return valid;
}

bool FirmwareUpdates::verifyRunningImage(const PackageHeader& header) const {
  return verifyHeader(header) && runningImageMatches(header.imageSize, header.digest);
}

bool FirmwareUpdates::runningImageMatches(uint32_t size, const uint8_t* expectedDigest) const {
  const auto* running = esp_ota_get_running_partition();
  if (!running || size < 288 || size > running->size) return false;

  mbedtls_sha256_context hash;
  mbedtls_sha256_init(&hash);
  bool ok = mbedtls_sha256_starts_ret(&hash, 0) == 0;
  uint8_t chunk[1024];
  for (size_t offset = 0; ok && offset < size; ) {
    const size_t count = min(sizeof(chunk), size_t(size) - offset);
    ok = esp_partition_read(running, offset, chunk, count) == ESP_OK &&
         mbedtls_sha256_update_ret(&hash, chunk, count) == 0;
    offset += count;
  }
  uint8_t digest[kDigestSize];
  ok = ok && mbedtls_sha256_finish_ret(&hash, digest) == 0 &&
       memcmp(digest, expectedDigest, sizeof(digest)) == 0;
  mbedtls_sha256_free(&hash);
  return ok;
}

bool FirmwareUpdates::rememberRunningPackage(const PackageHeader& header) {
  SavedPackage saved{header, {}};
  memcpy(saved.build, runningBuild_, kDigestSize);
  Preferences prefs;
  if (!prefs.begin(kNamespace, false) || prefs.putBytes("saved", &saved, sizeof(saved)) != sizeof(saved)) return false;
  saved_ = saved;
  return true;
}

bool FirmwareUpdates::startWrite(const PackageHeader& header) {
  staged_ = esp_ota_get_next_update_partition(nullptr);
  if (!staged_ || esp_ota_begin(staged_, OTA_WITH_SEQUENTIAL_WRITES, &writeHandle_) != ESP_OK) return false;
  inputHeader_ = header;
  imageBytes_ = 0;
  mbedtls_sha256_init(&hash_);
  if (mbedtls_sha256_starts_ret(&hash_, 0) == 0) return true;
  abortWrite();
  return false;
}

bool FirmwareUpdates::appendImage(const uint8_t* bytes, size_t length) {
  if (!writeHandle_ || imageBytes_ + length > inputHeader_.imageSize ||
      esp_ota_write(writeHandle_, bytes, length) != ESP_OK ||
      mbedtls_sha256_update_ret(&hash_, bytes, length) != 0) return false;
  imageBytes_ += length;
  return true;
}

void FirmwareUpdates::abortWrite() {
  if (!writeHandle_) return;
  esp_ota_abort(writeHandle_);
  writeHandle_ = 0;
  mbedtls_sha256_free(&hash_);
}

bool FirmwareUpdates::finishWrite(uint8_t* build) {
  uint8_t digest[32];
  if (!writeHandle_ || imageBytes_ != inputHeader_.imageSize ||
      mbedtls_sha256_finish_ret(&hash_, digest) != 0 ||
      memcmp(digest, inputHeader_.digest, sizeof(digest)) != 0) {
    abortWrite();
    return false;
  }

  const auto result = esp_ota_end(writeHandle_);
  writeHandle_ = 0;
  mbedtls_sha256_free(&hash_);
  return result == ESP_OK && partitionBuild(staged_, build);
}

bool FirmwareUpdates::saveCampaign() {
  Preferences prefs;
  return prefs.begin(kNamespace, false) &&
         prefs.putBytes("campaign", &campaign_, sizeof(campaign_)) == sizeof(campaign_);
}

void FirmwareUpdates::savePeers() {
  uint8_t roster[kGateCount + 1][6]{};
  for (uint8_t gate = 2; gate <= kGateCount; ++gate) memcpy(roster[gate], peers_[gate].mac, 6);
  Preferences prefs;
  if (prefs.begin(kNamespace, false)) prefs.putBytes("roster", roster, sizeof(roster));
}

bool FirmwareUpdates::knowsConfiguredFinish() const {
  if (!nonzero(configuredFinish_, sizeof(configuredFinish_))) return true;
  for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
    if (memcmp(configuredFinish_, peers_[gate].mac, sizeof(configuredFinish_)) == 0) return true;
  }
  return false;
}

bool FirmwareUpdates::activate(const esp_partition_t* partition) {
  if (!partition || esp_ota_set_boot_partition(partition) != ESP_OK) return false;
  rebootAt_ = millis() + 700;
  return true;
}

bool FirmwareUpdates::activatePeer() {
  PendingActivation activation{offer_.job, {}};
  memcpy(activation.build, offer_.build, kDigestSize);
  Preferences prefs;
  if (!prefs.begin(kNamespace, false) ||
      prefs.putBytes("activation", &activation, sizeof(activation)) != sizeof(activation)) return false;
  return activate(staged_);
}

void FirmwareUpdates::registerRoutes(WebServer& server) {
  server_ = &server;
  registerGateApi(server, "/api/firmware/status", HTTP_GET, [this]() { sendStatus(); });
  registerGateApi(server, "/api/firmware/update", HTTP_POST, [this]() { finishUpload(); },
      [this]() { receiveUpload(); });
  registerGateApi(server, "/api/firmware/deploy", HTTP_POST, [this]() { deploySaved(); });
  registerGateApi(server, "/api/firmware/wifi/challenge", HTTP_GET, [this]() { sendWifiChallenge(); });
  registerGateApi(server, "/api/firmware/wifi/package", HTTP_GET, [this]() { sendWifiPackage(); });
  registerGateApi(server, "/api/firmware/retry", HTTP_POST, [this]() { controlCampaign(true); });
  registerGateApi(server, "/api/firmware/pause", HTTP_POST, [this]() { controlCampaign(false); });
}

IPAddress FirmwareUpdates::peerStationAddress(uint8_t gate) const {
  const Peer& peer = peers_[gate];
  const bool fresh = peer.stationSeenAt != 0 && millis() - peer.stationSeenAt < kOnlineMs;
  return pairing_.stationAddress(gate, peer.mac, IPAddress(fresh ? peer.stationIp : uint32_t(0)));
}

void FirmwareUpdates::addPeerConsoles(JsonArray consoles, uint8_t localGate) const {
  if (localGate != 1) {
    const IPAddress address = pairing_.controllerAddress();
    if (uint32_t(address) != 0) {
      auto row = consoles.add<JsonObject>();
      row["gate"] = 1;
      row["address"] = address.toString();
    }
    return;
  }
  for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
    const Peer& peer = peers_[gate];
    if (!nonzero(peer.mac, sizeof(peer.mac))) continue;
    auto row = consoles.add<JsonObject>();
    row["gate"] = gate;
    if (!pairing_.keyFor(gate, peer.mac)) continue;
    const IPAddress live = peerStationAddress(gate);
    const IPAddress address = uint32_t(live) != 0 ? live : GateWifiPairing::hotspotHostAddress(gate);
    if (uint32_t(address) != 0) row["address"] = address.toString();
  }
}

void FirmwareUpdates::sendStatus() {
  const unsigned long now = millis();
  const String running = version();
  JsonDocument data;
  data["version"] = running;
  data["supported"] = supported();
  data["trusted"] = trusted_;
  data["controller"] = controller_;
  data["timingActive"] = timingActive_;
  data["waitingForFinish"] = controller_ && !knowsConfiguredFinish();
  data["active"] = campaignActive();
  data["canPause"] = controller_ && campaign_.state == JobState::Distribute;
  const bool saved = hasSavedPackage();
  const bool installing = controller_ && campaign_.state == JobState::Installing;
  const bool distributing = controller_ && campaign_.state == JobState::Distribute;
  if (distributing && action_ == Action::StageWifi) data["transferProtocol"] = "wifi";
  if (distributing && action_ == Action::Stage) data["transferProtocol"] = "esp-now";
  const bool knownCampaign = campaign_.job != 0 && hasSavedCampaign();
  const bool legacyPeer = controller_ && needsRadioUpgrade();
  const bool paused = knownCampaign && campaign_.state == JobState::Failed;
  data["canRetry"] = paused && !legacyPeer;
  if (saved) data["savedVersion"] = running;
  data["canDeploySaved"] = saved && registeredTargets() != 0 && !legacyPeer && !timingActive_ && !campaignActive();
  data["installing"] = installing;
  if (installing) data["proposedVersion"] = hexString(campaign_.build, 8);
  else if (saved) data["proposedVersion"] = running;
  data["message"] = legacyPeer && !campaignActive() ?
      String("Install the ESP-NOW OTA release over USB on gates marked USB update required.") : message_;
  if (campaign_.job != 0 || campaign_.state == JobState::Installing) {
    data["targetVersion"] = hexString(campaign_.build, 8);
  }

  auto gates = data["gates"].to<JsonArray>();
  unsigned int selectedGates = 0;
  unsigned int progressSum = 0;
  if (controller_) {
    for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
      const Peer& peer = peers_[gate];
      if (!nonzero(peer.mac, sizeof(peer.mac))) continue;
      auto row = gates.add<JsonObject>();
      row["gate"] = gate;
      row["mac"] = hexString(peer.mac, sizeof(peer.mac));
      const bool online = peer.seenAt != 0 && now - peer.seenAt < kOnlineMs;
      const bool selected = knownCampaign && (campaign_.targets & (1U << gate));
      const bool pairedWifi = pairing_.keyFor(gate, peer.mac) != nullptr;
      row["wifiPaired"] = pairedWifi;
      if (online && pairedWifi) {
        const IPAddress address = peerStationAddress(gate);
        if (uint32_t(address) != 0) row["wifiIp"] = address.toString();
      }
      const bool verified = memcmp(peer.build, campaign_.build, kDigestSize) == 0 &&
          memcmp(peer.runningDigest, campaign_.header.digest, kDigestSize) == 0;
      const bool staged = peer.job == campaign_.job && peer.state == LocalState::Staged;
      if (selected && distributing) {
        ++selectedGates;
        constexpr unsigned int stagedProgress = 95;
        if (verified) progressSum += 100;
        else if (staged || (gate == target_ && action_ == Action::Activate)) progressSum += stagedProgress;
        else if (gate == target_ && (action_ == Action::Stage || action_ == Action::StageWifi)) {
          progressSum += requestedOffset_ * stagedProgress / (sizeof(PackageHeader) + campaign_.header.imageSize);
        }
      }
      row["online"] = online;
      if (nonzero(peer.build, sizeof(peer.build))) row["version"] = hexString(peer.build, 8);
      if (saved && !installing && (selected || (!distributing && !paused))) {
        row["proposedVersion"] = running;
      }
      if (peer.conflictAt != 0 && now - peer.conflictAt < kOnlineMs) row["state"] = "Duplicate gate number";
      else if (!online) row["state"] = "Offline";
      else if (!peer.radioOta) row["state"] = "USB update required";
      else if (installing) row["state"] = "Waiting for Start Gate";
      else if (!selected) row["state"] = "Ready";
      else if (verified) row["state"] = "Updated";
      else if (peer.job == campaign_.job && peer.state == LocalState::FailedBoot) row["state"] = "Boot verification failed";
      else if (peer.job == campaign_.job && peer.state == LocalState::Failed) row["state"] = "Transfer failed";
      else if (paused) row["state"] = "Paused";
      else if (gate == target_ && distributing) row["state"] = action_ == Action::Activate ? "Rebooting" : "Transferring";
      else if (staged) row["state"] = "Staged";
      else row["state"] = distributing ? "Waiting" : "Ready";
    }
  }
  if (selectedGates != 0) data["fleetProgress"] = progressSum / selectedGates;
  String json;
  serializeJson(data, json);
  server_->sendHeader("Cache-Control", "no-store");
  server_->send(200, "application/json", json);
}

void FirmwareUpdates::receiveUpload() {
  HTTPUpload& item = server_->upload();
  if (item.status == UPLOAD_FILE_START) {
    if (uploadSeen_) {
      abortWrite();
      uploadReady_ = false;
      uploadError_ = "Select one signed package";
      return;
    }
    uploadSeen_ = true;
    uploadReady_ = false;
    uploadError_ = "";
    headerBytes_ = 0;
    uploadStatus_ = 400;
    if (!controller_ || !supported() || !trusted_) {
      uploadStatus_ = 409;
      uploadError_ = "The Start Gate needs the OTA layout and a trusted signing key";
    } else if (timingActive_ || campaignActive()) {
      uploadStatus_ = 409;
      uploadError_ = "Wait for the current run or update to finish";
    }
    return;
  }
  if (item.status == UPLOAD_FILE_ABORTED) {
    abortWrite();
    uploadSeen_ = false;
    uploadReady_ = false;
    return;
  }
  if (!uploadSeen_ || !uploadError_.isEmpty()) return;
  if (item.status == UPLOAD_FILE_WRITE) {
    size_t consumed = 0;
    if (headerBytes_ < sizeof(inputHeader_)) {
      consumed = min(sizeof(inputHeader_) - headerBytes_, item.currentSize);
      memcpy(reinterpret_cast<uint8_t*>(&inputHeader_) + headerBytes_, item.buf, consumed);
      headerBytes_ += consumed;
      if (headerBytes_ == sizeof(inputHeader_)) {
        if (!verifyHeader(inputHeader_)) {
          uploadError_ = "Package signature, board layout, or image length is invalid";
          return;
        }
        if (!startWrite(inputHeader_)) {
          uploadStatus_ = 500;
          uploadError_ = "Could not open the inactive firmware slot";
          return;
        }
      }
    }
    if (item.currentSize > consumed && !appendImage(item.buf + consumed, item.currentSize - consumed)) {
      abortWrite();
      uploadError_ = "Image is too large or could not be written";
    }
  } else if (item.status == UPLOAD_FILE_END) {
    uploadReady_ = finishWrite(uploadBuild_);
    if (!uploadReady_) uploadError_ = "Image incomplete, corrupted, or incompatible with this gate";
  }
}

void FirmwareUpdates::finishUpload() {
  uploadSeen_ = false;
  if (!uploadReady_) {
    abortWrite();
    reply(*server_, uploadStatus_, uploadError_.isEmpty() ? "Signed package required" : uploadError_);
    return;
  }
  uploadReady_ = false;
  if (memcmp(runningBuild_, uploadBuild_, kDigestSize) == 0 && verifyRunningImage(inputHeader_)) {
    if (!rememberRunningPackage(inputHeader_)) {
      reply(*server_, 500, "Could not save the signed firmware metadata");
      return;
    }
    message_ = "The running firmware is saved for other gates.";
    reply(*server_, 200, message_);
    return;
  }

  const Campaign previous = campaign_;
  campaign_ = {};
  campaign_.header = inputHeader_;
  memcpy(campaign_.build, uploadBuild_, kDigestSize);
  campaign_.state = JobState::Installing;
  if (!saveCampaign()) {
    campaign_ = previous;
    reply(*server_, 500, "Could not save the Start Gate update");
    return;
  }
  if (!activate(staged_)) {
    campaign_ = previous;
    saveCampaign();
    reply(*server_, 500, "The Start Gate could not activate the image");
    return;
  }
  message_ = "Image verified. Rebooting the Start Gate.";
  reply(*server_, 202, message_);
}

void FirmwareUpdates::deploySaved() {
  const uint16_t targets = registeredTargets();
  if (needsRadioUpgrade()) {
    reply(*server_, 409, "Use USB to install the ESP-NOW OTA release on older gates");
    return;
  }
  if (!hasSavedPackage() || targets == 0 || timingActive_ || campaignActive()) {
    reply(*server_, 409, "A saved running build and registered gates are required. Finish any active run or update.");
    return;
  }
  if (!verifyRunningImage(saved_.header)) {
    saved_ = {};
    reply(*server_, 409, "The saved checksum does not match the Start Gate's running image");
    return;
  }

  const Campaign previous = campaign_;
  campaign_ = {};
  campaign_.header = saved_.header;
  memcpy(campaign_.build, runningBuild_, kDigestSize);
  campaign_.targets = targets;
  campaign_.job = esp_random();
  if (campaign_.job == 0) campaign_.job = 1;
  campaign_.state = JobState::Distribute;
  if (!saveCampaign()) {
    campaign_ = previous;
    reply(*server_, 500, "Could not save the update job");
    return;
  }
  for (auto& peer : peers_) memset(peer.runningDigest, 0, sizeof(peer.runningDigest));
  target_ = 0;
  action_ = Action::Idle;
  message_ = "Start Gate checksum verified. Staging registered gates.";
  reply(*server_, 202, message_);
}

const uint8_t* FirmwareUpdates::wifiRequestKey() const {
  if (campaign_.state != JobState::Distribute || !hasSavedCampaign() ||
      action_ != Action::StageWifi || target_ == 0 ||
      server_->arg("job") != String(campaign_.job) || server_->arg("gate") != String(target_)) return nullptr;
  const Peer& peer = peers_[target_];
  const auto* key = pairing_.keyFor(target_, peer.mac);
  if (!key || !peer.radioOta) return nullptr;
  const IPAddress address = peerStationAddress(target_);
  return uint32_t(address) != 0 && server_->client().remoteIP() == address ? key : nullptr;
}

void FirmwareUpdates::sendWifiChallenge() {
  if (!wifiRequestKey()) {
    reply(*server_, 403, "This update is available to the assigned paired gate");
    return;
  }
  const unsigned long now = millis();
  if (wifiNonce_.isEmpty() || now - wifiNonceAt_ >= kWifiNonceMs) {
    wifiNonce_ = GateWifiPairing::makeNonce();
    wifiNonceAt_ = now;
  }
  server_->sendHeader("Cache-Control", "no-store");
  server_->send(200, "text/plain", wifiNonce_);
}

void FirmwareUpdates::sendWifiPackage() {
  const auto* key = wifiRequestKey();
  if (!key || wifiNonce_.isEmpty() || millis() - wifiNonceAt_ >= kWifiNonceMs ||
      !GateWifiPairing::verifyProof(GateWifiPairing::proof(key, campaign_.job, target_, wifiNonce_),
                                  server_->header("X-MTB-Proof"))) {
    reply(*server_, 403, "Firmware download authentication failed");
    return;
  }
  wifiNonce_ = "";
  const uint32_t headerSize = sizeof(PackageHeader);
  const uint32_t total = headerSize + campaign_.header.imageSize;
  const auto* running = esp_ota_get_running_partition();
  server_->sendHeader("Cache-Control", "no-store");
  server_->setContentLength(total);
  server_->send(200, "application/octet-stream", "");
  WiFiClient client = server_->client();
  client.setTimeout(3);
  if (client.write(reinterpret_cast<const uint8_t*>(&campaign_.header), headerSize) != headerSize) return;
  const unsigned long started = millis();
  uint8_t bytes[2048];
  uint32_t offset = 0;
  while (offset < campaign_.header.imageSize && millis() - started < kWifiTransferMs) {
    const size_t count = min(sizeof(bytes), size_t(campaign_.header.imageSize - offset));
    if (!client.connected() || esp_partition_read(running, offset, bytes, count) != ESP_OK ||
        client.write(bytes, count) != count) break;
    offset += count;
    requestedOffset_ = headerSize + offset;
    targetSince_ = millis();
    yield();
  }
}

bool FirmwareUpdates::fetchWifiPackage(uint8_t gate) {
  const String base = "http://" + WiFi.gatewayIP().toString() + "/api/firmware/wifi/";
  const String query = "?job=" + String(offer_.job) + "&gate=" + String(gate);
  WiFiClient client;
  HTTPClient request;
  request.setTimeout(3000);
  request.setConnectTimeout(2500);
  char nonce[GateWifiPairing::kNonceSize * 2];
  const bool challenged = request.begin(client, base + "challenge" + query) &&
      request.GET() == 200 && request.getSize() == sizeof(nonce) &&
      client.readBytes(nonce, sizeof(nonce)) == sizeof(nonce);
  request.end();
  if (!challenged) return false;
  const String proof = GateWifiPairing::proof(pairing_.localKey(), offer_.job, gate, String(nonce, sizeof(nonce)));
  if (proof.isEmpty() || !request.begin(client, base + "package" + query)) return false;
  request.addHeader("X-MTB-Proof", proof);
  const unsigned long started = millis();
  PackageHeader header{};
  if (request.GET() != 200 || request.getSize() != int(sizeof(header) + offer_.imageSize) ||
      client.readBytes(reinterpret_cast<char*>(&header), sizeof(header)) != sizeof(header) ||
      header.imageSize != offer_.imageSize || memcmp(header.digest, offer_.digest, kDigestSize) != 0 ||
      !verifyHeader(header) || !startWrite(header)) {
    request.end();
    return false;
  }

  uint8_t bytes[2048];
  while (imageBytes_ < header.imageSize && millis() - started < kWifiTransferMs) {
    const size_t count = min(sizeof(bytes), size_t(header.imageSize - imageBytes_));
    if (client.readBytes(reinterpret_cast<char*>(bytes), count) != count || !appendImage(bytes, count)) break;
    yield();
  }
  request.end();
  uint8_t build[kDigestSize];
  return finishWrite(build) && memcmp(build, offer_.build, kDigestSize) == 0;
}

void FirmwareUpdates::sendChunk(const Packet& packet, unsigned long now) {
  if (campaign_.state != JobState::Distribute || !hasSavedCampaign() ||
      action_ != Action::Stage || target_ == 0 || !peers_[target_].radioOta ||
      memcmp(packet.mac, peers_[target_].mac, sizeof(packet.mac)) != 0) return;

  firmware_ota::Position request;
  memcpy(&request, packet.data, sizeof(request));
  if (request.job != campaign_.job) return;
  const uint32_t headerSize = sizeof(PackageHeader);
  const uint32_t count = firmware_ota::chunkSize(headerSize + campaign_.header.imageSize, request.offset);
  if (count == 0) return;

  firmware_ota::Chunk frame{{kChunkType, request.job, request.offset}, {}};
  // Only the first frame spans the signed header and the app partition.
  const uint32_t prefix = request.offset == 0 ? headerSize : 0;
  if (prefix != 0) memcpy(frame.data, &campaign_.header, prefix);
  const uint32_t appOffset = request.offset == 0 ? 0 : request.offset - headerSize;
  if (esp_partition_read(esp_ota_get_running_partition(), appOffset, frame.data + prefix, count - prefix) != ESP_OK) return;
  if (request.offset > requestedOffset_) {
    requestedOffset_ = request.offset;
    targetSince_ = now;
  }
  sendUnicast(packet.mac, &frame, sizeof(frame.position) + count);
}

void FirmwareUpdates::controlCampaign(bool resume) {
  if (!hasSavedCampaign() || timingActive_ || (resume && needsRadioUpgrade()) ||
      (resume ? campaign_.state != JobState::Failed : campaign_.state != JobState::Distribute)) {
    reply(*server_, 409, "This update cannot be changed now");
    return;
  }
  if (resume && !verifyRunningImage(saved_.header)) {
    saved_ = {};
    reply(*server_, 409, "The saved checksum does not match the Start Gate's running image");
    return;
  }
  const JobState previous = campaign_.state;
  campaign_.state = resume ? JobState::Distribute : JobState::Failed;
  if (!saveCampaign()) {
    campaign_.state = previous;
    reply(*server_, 500, "Could not save the update state");
    return;
  }
  if (resume) {
    for (auto& peer : peers_) memset(peer.runningDigest, 0, sizeof(peer.runningDigest));
  }
  target_ = 0;
  action_ = Action::Idle;
  message_ = resume ? "Resuming the staged update." : "Update paused. You can retry with the same image.";
  reply(*server_, 200, message_);
}

bool FirmwareUpdates::receive(const uint8_t* mac, const uint8_t* data, int size) {
  if (size < 1) return false;
  bool valid;
  switch (data[0]) {
    case kLegacyBeaconType:
    case kLegacyVerifiedBeaconType: return true;
    case kBeaconType: valid = size == sizeof(Beacon); break;
    case kLegacyPeerType: valid = size == sizeof(PeerReport); break;
    case kLegacyVerifiedPeerType:
    case kPeerType: valid = size == sizeof(VerifiedPeerReport); break;
    case kRequestType: valid = size == sizeof(firmware_ota::Position); break;
    case kChunkType: valid = size > sizeof(firmware_ota::Position) && size <= sizeof(firmware_ota::Chunk); break;
    case kStationReportType: valid = size == sizeof(StationReport); break;
    default: return false;
  }
  if (inbox_ && valid) {
    Packet packet{};
    memcpy(packet.mac, mac, sizeof(packet.mac));
    packet.size = size;
    memcpy(packet.data, data, size);
    xQueueSend(inbox_, &packet, 0);
  }
  return true;
}

void FirmwareUpdates::readPackets(bool start, const GateConfig& config, unsigned long now) {
  uint8_t paired[6];
  const bool hasPairedStart = !start && decodeMac(config.peerMac, paired);
  Packet packet;
  while (xQueueReceive(inbox_, &packet, 0) == pdTRUE) {
    const uint8_t type = packet.data[0];
    if (start && type == kStationReportType) {
      StationReport report;
      memcpy(&report, packet.data, sizeof(report));
      if (report.gate < 2 || report.gate > kGateCount) continue;
      Peer& peer = peers_[report.gate];
      if (memcmp(peer.mac, packet.mac, sizeof(peer.mac)) == 0 && pairing_.keyFor(report.gate, peer.mac)) {
        peer.stationIp = report.ip;
        peer.stationSeenAt = now;
      }
    } else if (start && type == kRequestType) {
      sendChunk(packet, now);
    } else if (start && (type == kPeerType || type == kLegacyPeerType || type == kLegacyVerifiedPeerType)) {
      VerifiedPeerReport incoming{};
      memcpy(&incoming, packet.data, packet.size);
      const auto& report = incoming.report;
      if (report.gate < 2 || report.gate > kGateCount || report.state > LocalState::FailedBoot) continue;
      Peer& peer = peers_[report.gate];
      if (nonzero(peer.mac, sizeof(peer.mac)) && memcmp(peer.mac, packet.mac, sizeof(peer.mac)) != 0) {
        // A replacement can take over a gate number after the old gate is offline.
        if (campaignActive() || (peer.seenAt != 0 && now - peer.seenAt < kOnlineMs)) {
          peer.conflictAt = now;
          continue;
        }
      }
      if (memcmp(peer.mac, packet.mac, sizeof(peer.mac)) != 0) {
        if (campaignActive()) continue;
        for (uint8_t oldGate = 2; oldGate <= kGateCount; ++oldGate) {
          if (oldGate == report.gate || memcmp(peers_[oldGate].mac, packet.mac, sizeof(peer.mac)) != 0) continue;
          peers_[oldGate] = {};
        }
        memcpy(peer.mac, packet.mac, sizeof(peer.mac));
        savePeers();
      }

      peer.seenAt = now;
      peer.radioOta = type == kPeerType;
      peer.job = report.job;
      peer.state = report.state;
      memcpy(peer.build, report.build, kDigestSize);
      if (nonzero(incoming.runningDigest, kDigestSize) || campaignActive()) {
        memcpy(peer.runningDigest, incoming.runningDigest, kDigestSize);
      }
    } else if (hasPairedStart && memcmp(paired, packet.mac, sizeof(paired)) == 0) {
      if (type == kChunkType) {
        if (!timingActive_ && now - offerAt_ < kOnlineMs) acceptChunk(packet, now);
      } else if (type == kBeaconType) {
        Beacon incoming;
        memcpy(&incoming, packet.data, sizeof(incoming));
        if (incoming.action > Action::StageWifi || incoming.target > kGateCount) continue;
        if (incoming.job != offer_.job || incoming.imageSize != offer_.imageSize ||
            memcmp(incoming.digest, offer_.digest, kDigestSize) != 0) {
          if (receiving_) finishReception(LocalState::Idle, now);
          nextRequestAt_ = 0;
          checkedOfferJob_ = 0;
          memset(runningOfferDigest_, 0, sizeof(runningOfferDigest_));
        }
        offer_ = incoming;
        offerAt_ = now;
      }
    }
  }
}

void FirmwareUpdates::coordinate(unsigned long now) {
  const unsigned long interval = campaignActive() ? kCampaignBeaconMs : kIdleBeaconMs;
  if (campaign_.state == JobState::Distribute && !hasSavedCampaign()) {
    campaign_.state = JobState::Failed;
    message_ = "The update no longer matches the Start Gate's running firmware.";
    saveCampaign();
  }
  if (campaign_.state == JobState::Distribute && needsRadioUpgrade()) {
    campaign_.state = JobState::Failed;
    message_ = "A registered gate needs the ESP-NOW OTA release.";
    saveCampaign();
    lastBeaconAt_ = 0;
  }
  if (campaign_.state == JobState::Distribute) {
    uint8_t stage = 0;
    uint8_t install = 0;
    for (uint8_t gate = 2; gate <= kGateCount; ++gate) {
      if (!(campaign_.targets & (1U << gate))) continue;
      const Peer& peer = peers_[gate];
      const bool online = peer.seenAt != 0 && now - peer.seenAt < kOnlineMs;
      const bool conflict = peer.conflictAt != 0 && now - peer.conflictAt < kOnlineMs;
      if (online && peer.job == campaign_.job && peer.state == LocalState::FailedBoot) {
        campaign_.state = JobState::Failed;
        saveCampaign();
        message_ = "Gate " + String(gate) + " could not boot the update. Check it and upload a corrected package.";
        lastBeaconAt_ = 0;
        return;
      }
      if (online && !conflict && memcmp(peer.build, campaign_.build, kDigestSize) == 0 &&
          memcmp(peer.runningDigest, campaign_.header.digest, kDigestSize) == 0) continue;
      if (online && !conflict && peer.job == campaign_.job && peer.state == LocalState::Staged) {
        if (install == 0) install = gate;
      } else if (stage == 0) {
        stage = gate;
      }
    }

    const uint8_t target = stage != 0 ? stage : install;
    Action action = install != 0 ? Action::Activate : Action::Idle;
    if (stage != 0) {
      action = pairing_.keyFor(stage, peers_[stage].mac) ? Action::StageWifi : Action::Stage;
    }
    if (target != target_ || action != action_) {
      target_ = target;
      action_ = action;
      targetSince_ = now;
      requestedOffset_ = 0;
      wifiNonce_ = "";
      lastBeaconAt_ = 0;
    }
    if (target_ == 0) {
      campaign_.state = JobState::Complete;
      message_ = "All selected gates are running the Start Gate's build.";
      saveCampaign();
    } else if (now - targetSince_ >= kTargetTimeoutMs) {
      campaign_.state = JobState::Failed;
      saveCampaign();
      message_ = "Gate " + String(target_) + " did not complete the update. Check its power and connection.";
      target_ = 0;
      action_ = Action::Idle;
    } else {
      if (action_ == Action::Stage) {
        const uint32_t total = sizeof(PackageHeader) + campaign_.header.imageSize;
        message_ = "Staging gate " + String(target_) + " over ESP-NOW (" + String(requestedOffset_ * 100 / total) + "%).";
      } else if (action_ == Action::StageWifi) {
        message_ = "Waiting for gate " + String(target_) + " to stage over paired Wi-Fi.";
      } else {
        message_ = "Verifying gate " + String(target_) + " after reboot.";
      }
    }
  }

  if (lastBeaconAt_ != 0 && now - lastBeaconAt_ < interval) return;
  lastBeaconAt_ = now;
  Beacon beacon{kBeaconType, Action::Idle, 0, 0, {}, 0, {}};
  if (campaign_.state == JobState::Distribute) {
    beacon.job = campaign_.job;
    beacon.target = target_;
    beacon.action = action_;
    memcpy(beacon.build, campaign_.build, kDigestSize);
    beacon.imageSize = campaign_.header.imageSize;
    memcpy(beacon.digest, campaign_.header.digest, kDigestSize);
  }
  esp_now_send(kBroadcast, reinterpret_cast<const uint8_t*>(&beacon), sizeof(beacon));
}

void FirmwareUpdates::followOffer(const GateConfig& config, unsigned long now) {
  if (now - offerAt_ >= kOnlineMs) offer_.action = Action::Idle;
  if (offer_.action != Action::Idle && offer_.job != checkedOfferJob_ && !timingActive_ &&
      memcmp(offer_.build, runningBuild_, kDigestSize) == 0) {
    checkedOfferJob_ = offer_.job;
    if (runningImageMatches(offer_.imageSize, offer_.digest)) {
      memcpy(runningOfferDigest_, offer_.digest, kDigestSize);
      lastPeerAt_ = 0;
    }
  }
  if (lastPeerAt_ == 0 || now - lastPeerAt_ >= kPeerIntervalMs) {
    lastPeerAt_ = now;
    VerifiedPeerReport report{{kPeerType, config.gateNumber, localState_, localJob_, {}}, {}};
    memcpy(report.report.build, runningBuild_, kDigestSize);
    memcpy(report.runningDigest, runningOfferDigest_, kDigestSize);
    esp_now_send(kBroadcast, reinterpret_cast<const uint8_t*>(&report), sizeof(report));
    const IPAddress local = pairing_.localStationAddress();
    if (uint32_t(local) != 0) {
      const StationReport station{kStationReportType, config.gateNumber, uint32_t(local)};
      esp_now_send(kBroadcast, reinterpret_cast<const uint8_t*>(&station), sizeof(station));
    }
  }

  const bool canReceive = offer_.target == config.gateNumber && offer_.job != 0 &&
      trusted_ && !timingActive_ && rebootAt_ == 0 && nonzero(offer_.digest, kDigestSize) &&
      memcmp(offer_.digest, runningOfferDigest_, kDigestSize) != 0;
  if (receiving_ && (!canReceive || offer_.action != Action::Stage)) {
    finishReception(LocalState::Idle, now);
  }
  if (!canReceive || offer_.action == Action::Idle) return;

  const bool stagedForOffer = localState_ == LocalState::Staged && localJob_ == offer_.job &&
      inputHeader_.imageSize == offer_.imageSize && memcmp(inputHeader_.digest, offer_.digest, kDigestSize) == 0;
  if (localJob_ == offer_.job && localState_ == LocalState::FailedBoot) return;
  if (offer_.action == Action::Activate) {
    if (stagedForOffer && !activatePeer()) finishReception(LocalState::FailedBoot, now);
    return;
  }
  if (stagedForOffer || !supported() || offer_.imageSize < 288 ||
      offer_.imageSize > esp_ota_get_next_update_partition(nullptr)->size) return;

  if (offer_.action == Action::StageWifi) {
    if ((nextRequestAt_ == 0 || static_cast<long>(now - nextRequestAt_) >= 0) && pairing_.connected()) {
      localJob_ = offer_.job;
      const bool staged = fetchWifiPackage(config.gateNumber);
      finishReception(staged ? LocalState::Staged : LocalState::Failed, millis());
    }
    return;
  }

  if (receiving_ && now - lastChunkAt_ >= kReceiveTimeoutMs) {
    finishReception(LocalState::Failed, now);
  }
  if (nextRequestAt_ != 0 && static_cast<long>(now - nextRequestAt_) < 0) return;
  uint8_t paired[6];
  if (!decodeMac(config.peerMac, paired)) return;
  if (!receiving_) {
    localJob_ = offer_.job;
    localState_ = LocalState::Idle;
    receiving_ = true;
    receiveOffset_ = 0;
    lastChunkAt_ = now;
  }

  // Requesting the next offset confirms the previous frame made it to flash.
  const firmware_ota::Position request{kRequestType, localJob_, receiveOffset_};
  sendUnicast(paired, &request, sizeof(request));
  nextRequestAt_ = now + kRequestRetryMs;
}

void FirmwareUpdates::acceptChunk(const Packet& packet, unsigned long now) {
  if (!receiving_ || offer_.action != Action::Stage || localJob_ != offer_.job) return;
  firmware_ota::Chunk frame{};
  memcpy(&frame, packet.data, packet.size);
  if (frame.position.job != localJob_ || frame.position.offset != receiveOffset_) return;

  const uint32_t total = sizeof(PackageHeader) + offer_.imageSize;
  const uint32_t count = firmware_ota::chunkSize(total, receiveOffset_);
  if (count == 0 || packet.size != sizeof(frame.position) + count) return;
  uint32_t prefix = 0;
  if (receiveOffset_ == 0) {
    PackageHeader header;
    prefix = sizeof(header);
    memcpy(&header, frame.data, prefix);
    if (header.imageSize != offer_.imageSize || memcmp(header.digest, offer_.digest, kDigestSize) != 0 ||
        !verifyHeader(header) || !startWrite(header)) {
      finishReception(LocalState::Failed, now);
      return;
    }
  }
  if (!appendImage(frame.data + prefix, count - prefix)) {
    finishReception(LocalState::Failed, now);
    return;
  }

  receiveOffset_ += count;
  lastChunkAt_ = now;
  nextRequestAt_ = 0;
  if (receiveOffset_ == total) {
    uint8_t build[kDigestSize];
    const bool valid = finishWrite(build) && memcmp(build, offer_.build, kDigestSize) == 0;
    finishReception(valid ? LocalState::Staged : LocalState::Failed, now);
  }
}

void FirmwareUpdates::finishReception(LocalState state, unsigned long now) {
  abortWrite();
  receiving_ = false;
  receiveOffset_ = 0;
  localState_ = state;
  nextRequestAt_ = state == LocalState::Failed ? now + kTransferRestartMs : 0;
  lastPeerAt_ = 0;
}

void FirmwareUpdates::tick(bool start, bool timingActive, const GateConfig& config) {
  controller_ = start;
  timingActive_ = timingActive;
  const unsigned long now = millis();
  if (rebootAt_ != 0 && static_cast<long>(now - rebootAt_) >= 0) ESP.restart();
  readPackets(start, config, now);
  if (start) coordinate(now);
  else followOffer(config, now);
}
