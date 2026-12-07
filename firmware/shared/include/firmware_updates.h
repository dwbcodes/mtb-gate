#pragma once

#include <Arduino.h>
#include <ArduinoJson.h>
#include <WebServer.h>
#include <esp_ota_ops.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <mbedtls/sha256.h>
#include "gate_config.h"
#include "firmware_ota_stream.h"
#include "gate_wifi_pairing.h"

class FirmwareUpdates {
public:
  void begin(const GateConfig& config);
  void registerRoutes(WebServer& server);
  bool receive(const uint8_t* mac, const uint8_t* data, int size);
  void tick(bool start, bool timingActive, const GateConfig& config);
  bool blocksTiming() const;
  void confirmBoot(bool healthy);
  bool trustKey(const String& hex);
  bool forgetGate(unsigned int gate);
  String pairWifi(unsigned int gate, const GateConfig& config);
  bool joinWifi(const String& profile, const GateConfig& config);
  bool leaveWifi();
  bool hasPairedWifi() const { return pairing_.hasProfile(); }
  void connectPairedWifi() const { pairing_.connect(); }
  void addPeerConsoles(JsonArray consoles, uint8_t localGate) const;
  static void clearConfiguration();
  String version() const;

private:
  static constexpr uint8_t kLegacyBeaconType = 20;
  static constexpr uint8_t kLegacyPeerType = 21;
  static constexpr uint8_t kLegacyVerifiedBeaconType = 22;
  static constexpr uint8_t kLegacyVerifiedPeerType = 23;
  static constexpr uint8_t kBeaconType = 24;
  static constexpr uint8_t kPeerType = 25;
  static constexpr uint8_t kRequestType = 26;
  static constexpr uint8_t kChunkType = 27;
  static constexpr uint8_t kStationReportType = 28;
  static constexpr uint8_t kDigestSize = 32;
  static constexpr uint8_t kGateCount = 12;
  static constexpr uint8_t kInboxSize = 16;

  enum class Action : uint8_t { Idle, Stage, Activate, StageWifi };
  enum class JobState : uint8_t { Empty, Distribute, Installing, Complete, Failed };
  enum class LocalState : uint8_t { Idle, Staged, Failed, FailedBoot };

  struct __attribute__((packed)) PackageHeader {
    char magic[8];
    uint32_t imageSize;
    uint8_t digest[kDigestSize];
    uint8_t signature[64];
  };

  struct __attribute__((packed)) Beacon {
    uint8_t type;
    Action action;
    uint8_t target;
    uint32_t job;
    uint8_t build[kDigestSize];
    uint32_t imageSize;
    uint8_t digest[kDigestSize];
  };

  struct __attribute__((packed)) PeerReport {
    uint8_t type;
    uint8_t gate;
    LocalState state;
    uint32_t job;
    uint8_t build[kDigestSize];
  };

  struct __attribute__((packed)) VerifiedPeerReport {
    PeerReport report;
    uint8_t runningDigest[kDigestSize];
  };

  struct __attribute__((packed)) StationReport {
    uint8_t type;
    uint8_t gate;
    uint32_t ip;
  };

  struct Packet {
    uint8_t mac[6];
    uint8_t size;
    uint8_t data[firmware_ota::kMaxPacketSize];
  };

  struct Peer {
    uint8_t mac[6];
    uint8_t build[kDigestSize];
    uint8_t runningDigest[kDigestSize];
    unsigned long seenAt;
    uint32_t job;
    uint32_t stationIp;
    unsigned long stationSeenAt;
    LocalState state;
    unsigned long conflictAt;
    bool radioOta;
  };

  struct PendingActivation {
    uint32_t job;
    uint8_t build[kDigestSize];
  };

  void erasePreviousImage();
  bool bootedPeerUpdate_ = false;

  struct Campaign {
    PackageHeader header;
    uint8_t build[kDigestSize];
    JobState state;
    uint32_t job;
    uint16_t targets;
  };

  struct SavedPackage {
    PackageHeader header;
    uint8_t build[kDigestSize];
  };

  StaticQueue_t inboxState_{};
  uint8_t inboxData_[kInboxSize * sizeof(Packet)]{};
  QueueHandle_t inbox_ = nullptr;
  WebServer* server_ = nullptr;
  GateWifiPairing pairing_;
  String wifiNonce_;
  unsigned long wifiNonceAt_ = 0;
  const esp_partition_t* staged_ = nullptr;
  Campaign campaign_{};
  SavedPackage saved_{};
  Peer peers_[kGateCount + 1]{};
  uint8_t runningBuild_[kDigestSize]{};
  uint8_t trustedKey_[65]{};
  bool trusted_ = false;
  bool controller_ = false;
  bool timingActive_ = false;
  uint8_t configuredFinish_[6]{};

  Beacon offer_{};
  uint8_t runningOfferDigest_[kDigestSize]{};
  uint32_t checkedOfferJob_ = 0;
  unsigned long offerAt_ = 0;
  unsigned long lastBeaconAt_ = 0;
  unsigned long lastPeerAt_ = 0;
  unsigned long nextRequestAt_ = 0;
  unsigned long lastChunkAt_ = 0;
  bool receiving_ = false;
  uint32_t receiveOffset_ = 0;
  unsigned long rebootAt_ = 0;
  unsigned long targetSince_ = 0;
  uint32_t requestedOffset_ = 0;
  Action action_ = Action::Idle;
  uint8_t target_ = 0;
  uint32_t localJob_ = 0;
  LocalState localState_ = LocalState::Idle;
  String message_;

  PackageHeader inputHeader_{};
  uint8_t uploadBuild_[kDigestSize]{};
  size_t headerBytes_ = 0;
  size_t imageBytes_ = 0;
  esp_ota_handle_t writeHandle_ = 0;
  mbedtls_sha256_context hash_{};
  bool uploadSeen_ = false;
  bool uploadReady_ = false;
  uint16_t uploadStatus_ = 400;
  String uploadError_;

  bool supported() const;
  bool campaignActive() const;
  bool hasSavedPackage() const;
  bool hasSavedCampaign() const;
  bool needsRadioUpgrade() const;
  IPAddress peerStationAddress(uint8_t gate) const;
  uint16_t registeredTargets() const;
  void sendStatus();
  void receiveUpload();
  void finishUpload();
  void deploySaved();
  const uint8_t* wifiRequestKey() const;
  void sendWifiChallenge();
  void sendWifiPackage();
  bool fetchWifiPackage(uint8_t gate);
  void controlCampaign(bool resume);
  void readPackets(bool start, const GateConfig& config, unsigned long now);
  void coordinate(unsigned long now);
  void followOffer(const GateConfig& config, unsigned long now);
  void sendChunk(const Packet& packet, unsigned long now);
  void acceptChunk(const Packet& packet, unsigned long now);
  void finishReception(LocalState state, unsigned long now);
  bool verifyHeader(const PackageHeader& header) const;
  bool verifyRunningImage(const PackageHeader& header) const;
  bool runningImageMatches(uint32_t size, const uint8_t* digest) const;
  bool rememberRunningPackage(const PackageHeader& header);
  bool startWrite(const PackageHeader& header);
  bool appendImage(const uint8_t* bytes, size_t length);
  bool finishWrite(uint8_t* build);
  void abortWrite();
  bool activate(const esp_partition_t* partition);
  bool activatePeer();
  bool saveCampaign();
  void savePeers();
  bool knowsConfiguredFinish() const;
};
