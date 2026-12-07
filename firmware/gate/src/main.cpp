// MTB Gate unified firmware — one binary for every gate.
//
// Role is derived from the persisted gate number (1 = start, 12 = finish,
// anything else = intermediate) and configured at runtime via the web UI
// or serial; there is no per-role build. Responsibilities by role:
//   - Start gate: NFC rider scan, countdown, run queue/state machine
//     (handleStartGateLoop), all authoritative timestamps via millis(),
//     rider-roster broadcasts, peer discovery pings, clock sync.
//   - Finish gate: captures the beam-break time and reports it over ESP-NOW
//     on the synchronized start clock, retrying until acknowledged.
// Every gate serves the embedded device UI (device_ui.h) and REST API on
// its own AP (SSID = deviceId, IP = 192.168.4.<gateNumber>) and optional
// station network. HTTP docs for each route live in docs/ and are embedded
// alongside the UI. ESP-Now runs independently of Wi-Fi networking but
// shares its channel; a channel change is pushed to peers via Ping.
//
// Hardware (ESP32-C3 DevKit M1): optical beam input on GPIO4, buzzer via
// LEDC PWM on GPIO5, PN532 NFC on I2C SDA=GPIO8/SCL=GPIO10.
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <sys/time.h>
#include <limits>
#include <esp_system.h>
#include <Wire.h>
#include <WebServer.h>
#include <WiFi.h>
#include <LittleFS.h>
#include <esp_now.h>
#include <ArduinoJson.h>
#include "gate_config.h"
#include "run_queue.h"
#include "rider_store.h"
#include "nfc_reader.h"
#include "device_ui.h"
#include "event_store.h"
#include "finish_timing.h"
#include "firmware_updates.h"
#include "gate_http.h"
#include "storage_retention.h"
#include "gate_log.h"

// Arduino would otherwise confirm an OTA image before setup has checked storage and Wi-Fi.
extern "C" bool verifyRollbackLater() { return true; }

namespace {
FirmwareUpdates firmwareUpdates;
GateConfigStore configStore;
GateConfig config;  // overwritten by configStore.load() in setup()

RunQueue queue;
WebServer server(80);
RiderStore riderStore;
NfcReader nfcReader;
EventStore eventStore;
bool nfcInitDone = false;
unsigned long nfcInitAfterMs = 0;

IPAddress apIp;
bool pendingNetworkRestart = false;
bool pendingReboot = false;
bool stationClockRequested = false;
bool storageCheckPending = true;
unsigned long nextStorageCheckMs = 0;
constexpr unsigned long STORAGE_CHECK_INTERVAL_MS = 15 * 60 * 1000UL;
String lastScannedNfcTag = "";
String observedNfcTag = "";
bool nfcTagPresent = false;

// ESP-Now messaging
enum class EspNowMsgType : uint8_t {
  Ping = 1,          // Start→broadcast: discovery + keepalive
  // Message ID 2 was used by the unacknowledged finish trigger.
  SyncRequest = 3,   // Start→finish: T1 = start millis()
  SyncResponse = 4,  // Finish→start: echo T1 + T2 = finish millis()
  SyncConfirm = 5,   // Start→finish: corrected offset
  RiderSync = 6,     // Start→broadcast: rider entry (chunked)
  // Message ID 7 was used by pressure sensor calibration.
  RiderSyncAck = 8,  // Peer→start: confirms applied rider count + checksum
  ClockSyncAck = 9,  // Peer→start: confirms applied clock offset
  // Message ID 10 was used by the second-wheel trigger.
  FinishReport = 11, // Finish → start: captured crossing on the start clock
  FinishAck = 12,    // Start → finish: crossing handled
  StoragePolicy = 13, // Start → broadcast: archive retention and wall clock
};

struct __attribute__((packed)) StoragePolicyMsg {
  EspNowMsgType type;
  uint16_t retentionDays;
  uint32_t unixTime;
};

struct StoragePolicyPacket {
  StoragePolicyMsg policy;
  uint8_t mac[6];
};

StaticQueue_t storagePolicyQueueState;
uint8_t storagePolicyQueueData[sizeof(StoragePolicyPacket)];
QueueHandle_t storagePolicyQueue;
uint8_t storagePolicySource[6]{};

struct __attribute__((packed)) EspNowPayload {
  EspNowMsgType type;
  uint32_t timestampMs;   // primary timestamp
  uint32_t timestampMs2;  // secondary (used for sync)
};

struct __attribute__((packed)) ClockSyncConfirmMsg {
  EspNowPayload payload;
  uint32_t startClockId;
  int32_t peerOffsetMs;
};

struct __attribute__((packed)) FinishReport {
  EspNowMsgType type;
  uint32_t startClockId;
  uint32_t crossedAtMs;
};

struct FinishPacket {
  FinishReport report;
  uint8_t mac[6];
  uint32_t receivedAtMs;
};

struct PendingFinish {
  uint32_t captureBootId;
  uint32_t localMs;
  uint32_t startClockId;
  uint32_t crossedAtMs;
};

constexpr size_t FINISH_OUTBOX_CAPACITY = 8;
constexpr size_t FINISH_INBOX_CAPACITY = 8;
constexpr unsigned long FINISH_RETRY_MS = 250;
constexpr char FINISH_OUTBOX_KEY[] = "finishOutbox";
struct FinishOutbox {
  uint32_t count;
  PendingFinish entries[FINISH_OUTBOX_CAPACITY];
};

uint32_t bootId;
FinishOutbox finishOutbox{};
StaticQueue_t finishInboxState;
uint8_t finishInboxStorage[FINISH_INBOX_CAPACITY * sizeof(FinishPacket)];
QueueHandle_t finishInbox;
unsigned long nextFinishAttemptMs;

// Rider sync message — one rider per ESP-Now frame (max 250 bytes)
struct __attribute__((packed)) RiderSyncMsg {
  EspNowMsgType type;    // RiderSync
  uint8_t totalCount;    // total riders being sent (0 = clear all)
  uint8_t index;         // this rider's index (0-based)
  char tagId[24];        // null-terminated
  char displayName[32];  // null-terminated
};

struct RiderSyncPacket {
  RiderSyncMsg message;
  uint32_t receivedAt;
  uint8_t mac[6];
};

constexpr size_t RIDER_INBOX_CAPACITY = RiderStore::kCapacity + 1;
constexpr uint32_t RIDER_FRAME_TIMEOUT_MS = 1000;
StaticQueue_t riderInboxState;
uint8_t riderInboxData[RIDER_INBOX_CAPACITY * sizeof(RiderSyncPacket)];
QueueHandle_t riderInbox;

struct __attribute__((packed)) RiderSyncAckMsg {
  EspNowMsgType type;          // RiderSyncAck
  uint8_t totalCount;          // applied rider count
  uint32_t checksum;           // checksum of applied wire-format rider roster
};

struct __attribute__((packed)) ClockSyncAckMsg {
  EspNowMsgType type;             // ClockSyncAck
  int32_t appliedOffsetMs;        // peer offset applied after SyncConfirm
  uint32_t peerCorrectedMs;       // peer millis() + appliedOffsetMs at send time
  uint32_t rttMs;                 // RTT measured by the start gate
};

uint8_t peerMacBytes[6] = {0};
bool espNowReady = false;
unsigned long lastPingAt = 0;
constexpr unsigned long PING_INTERVAL_MS = 10000;
constexpr unsigned long CLOCK_SYNC_ACK_TIMEOUT_MS = 1500;

constexpr unsigned long RIDER_SYNC_ACK_TIMEOUT_MS = 1500;
unsigned long pendingRiderSyncStartedAtMs = 0;
uint8_t pendingRiderSyncTotal = 0;
uint32_t pendingRiderSyncChecksum = 0;
bool pendingRiderSyncValidated = false;
String lastRiderSyncAckMac = "";
uint8_t lastRiderSyncAckTotal = 0;
uint32_t lastRiderSyncAckChecksum = 0;
unsigned long lastRiderSyncAckAtMs = 0;

// Clock sync state
long clockOffsetMs = 0;        // finish gate: add to local millis() to get start-gate time
uint32_t finishStartClockId;
portMUX_TYPE finishClockLock = portMUX_INITIALIZER_UNLOCKED;
bool clockSynced = false;
unsigned long syncT1 = 0;      // start gate: T1 of pending sync request
unsigned long lastRttMs = 0;   // start gate: last measured RTT
unsigned long lastSyncAtMs = 0; // start gate: when last sync completed
struct PeerClockAcknowledgement {
  uint32_t receivedAtMs;
  int32_t appliedOffsetMs;
  int32_t differenceMs;
  uint32_t rttMs;
};
PeerClockAcknowledgement lastPeerClockAck{};
portMUX_TYPE peerClockLock = portMUX_INITIALIZER_UNLOCKED;

PeerClockAcknowledgement peerClockAcknowledgement() {
  portENTER_CRITICAL(&peerClockLock);
  const auto acknowledgement = lastPeerClockAck;
  portEXIT_CRITICAL(&peerClockLock);
  return acknowledgement;
}

// The 3.3 V interface pulls GPIO4 low when the QS18 beam is blocked.
constexpr int BEAM_PIN = 4;
constexpr uint32_t BEAM_REARM_US = 3000;
constexpr size_t BEAM_EVENT_CAPACITY = 8;
StaticQueue_t beamQueueState;
uint8_t beamQueueStorage[BEAM_EVENT_CAPACITY * sizeof(unsigned long)];
QueueHandle_t beamEvents;
uint32_t beamClearedAtUs;

bool beamBlocked() {
  return digitalRead(BEAM_PIN) == LOW;
}

void IRAM_ATTR captureBeamEdge() {
  const uint32_t nowUs = micros();
  if (digitalRead(BEAM_PIN) == HIGH) {
    beamClearedAtUs = nowUs;
    return;
  }

  // Require a clear beam between crossings. A held beam generates one event.
  if (nowUs - beamClearedAtUs >= BEAM_REARM_US) {
    const unsigned long crossedAt = millis();
    xQueueSendFromISR(beamEvents, &crossedAt, nullptr);
  }
}

constexpr int BUZZER_PIN = 5;
// LEDC hardware buzzer — attached once in setup(), toggled via duty
constexpr uint8_t BUZZER_LEDC_CHAN = 0;
unsigned long buzzerStopAtMs = 0;

void buzzerOff() {
  ledcWrite(BUZZER_LEDC_CHAN, 0);
  buzzerStopAtMs = 0;
}

unsigned long buzzerTone(unsigned int freq, unsigned long durationMs = 0) {
  if (freq == 0) {
    buzzerOff();
    return millis();
  }
  ledcSetup(BUZZER_LEDC_CHAN, freq, 8);
  ledcWrite(BUZZER_LEDC_CHAN, 128);
  const unsigned long startedAt = millis();
  if (durationMs > 0) buzzerStopAtMs = startedAt + durationMs;
  return startedAt;
}

// Ascending arpeggio inspired by classic arcade coin-insert jingle
void playStartTune() {
  static const uint16_t notes[] = {
    200, 240, 280, 320, 400, 480, 600, 800
  };
  static const uint16_t durations[] = {
    100, 100,  80,  80,  60,  60,  50,  200
  };
  for (int i = 0; i < 8; i++) {
    ledcSetup(BUZZER_LEDC_CHAN, notes[i], 8);
    ledcWrite(BUZZER_LEDC_CHAN, 128);
    delay(durations[i]);
    ledcWrite(BUZZER_LEDC_CHAN, 0);
    delay(10);
  }
}

// Countdown state
constexpr unsigned long PENALTY_MS = 5000;
constexpr unsigned long MAX_SYNC_RTT_MS = 2 * FINISH_CLOCK_TOLERANCE_MS;
String activeRunId = "";
int lastAnnouncedSecond = -1;
bool falseStartDetected = false;
unsigned long falseStartTriggeredAtMs = 0;

// ESP-NOW send-callback signaling (volatile: written in WiFi task, read in main task)
volatile bool espNowSendDone     = false;
volatile bool espNowSendOk       = false;
volatile bool espNowSendRetrying = false;  // true when caller is waiting to retry

// Format a 6-byte MAC address as "XX:XX:XX:XX:XX:XX"
String macToString(const uint8_t* mac) {
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
    mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

// Clear active run state — used at every run termination point
void resetActiveRunState(bool stopBuzzer = true) {
  activeRunId = "";
  falseStartDetected = false;
  falseStartTriggeredAtMs = 0;
  if (stopBuzzer) buzzerOff();
}

void startWifi();
void initEspNow();

// --- ESP-Now helpers ---

bool parseMac(const String& macStr, uint8_t* out) {
  if (macStr.length() != 17) return false;
  return sscanf(macStr.c_str(), "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx",
    &out[0], &out[1], &out[2], &out[3], &out[4], &out[5]) == 6;
}

void registerEspNowPeer(const uint8_t* mac) {
  esp_now_peer_info_t peerInfo = {};
  memcpy(peerInfo.peer_addr, mac, 6);
  peerInfo.channel = 0;
  peerInfo.encrypt = false;
  if (!esp_now_is_peer_exist(mac)) {
    esp_now_add_peer(&peerInfo);
  }
}

// retries: number of additional attempts after first failure (0 = fire-and-forget).
// ONLY pass retries>0 when called from loop() — NOT from ESP-NOW callbacks (would deadlock).
void sendEspNowMsg(EspNowMsgType type, const uint8_t* destMac, unsigned long ts1 = 0, unsigned long ts2 = 0, int retries = 0) {
  EspNowPayload payload;
  payload.type = type;
  payload.timestampMs = ts1 ? ts1 : millis();
  payload.timestampMs2 = ts2;

  String macStr = macToString(destMac);

  espNowSendRetrying = (retries > 0);

  for (int attempt = 0; attempt <= retries; attempt++) {
    if (attempt > 0) delay(50);

    espNowSendDone = false;
    espNowSendOk   = false;

    esp_err_t result = esp_now_send(destMac, (uint8_t*)&payload, sizeof(payload));
    if (result != ESP_OK) {
      espNowSendRetrying = false;
      GateLog::info("ESP-NOW", "Send queuing failed to " + macStr + " err=" + String(result));
      return;
    }

    if (retries == 0) return;  // fire-and-forget — callback handles logging

    // Wait for delivery callback (runs in WiFi task; we're in main task — safe to block)
    unsigned long waitStart = millis();
    while (!espNowSendDone && millis() - waitStart < 100) yield();

    if (espNowSendOk) { espNowSendRetrying = false; return; }  // delivered
  }

  espNowSendRetrying = false;
  GateLog::info("ESP-NOW", "Delivery FAILED after " + String(retries + 1) +
    " attempts to " + macStr);
}

static const uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

void sendStoragePolicy() {
  const time_t now = time(nullptr);
  const StoragePolicyMsg policy{EspNowMsgType::StoragePolicy, config.retentionDays,
                                now >= static_cast<time_t>(MIN_STORAGE_UNIX_TIME)
                                  ? static_cast<uint32_t>(now) : 0};
  esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&policy), sizeof(policy));
}

void sendPing() {
  // Include Wi-Fi channel in timestampMs2 so non-start gates can auto-adopt
  sendEspNowMsg(EspNowMsgType::Ping, BROADCAST_MAC, millis(), (unsigned long)config.wifiChannel);
  sendStoragePolicy();
}

void checksumAppend(uint32_t& hash, const char* value, size_t maxLen) {
  for (size_t i = 0; i < maxLen && value[i] != '\0'; i++) {
    hash ^= (uint8_t)value[i];
    hash *= 16777619UL;
  }
  hash ^= 0xff;
  hash *= 16777619UL;
}

uint32_t riderRosterChecksum() {
  uint32_t hash = 2166136261UL;
  uint8_t total = (uint8_t)riderStore.count();
  hash ^= total;
  hash *= 16777619UL;

  for (uint8_t i = 0; i < total; i++) {
    RiderEntry* entry = riderStore.at(i);
    if (!entry) continue;

    char tagId[24] = {};
    char displayName[32] = {};
    strncpy(tagId, entry->tagId.c_str(), sizeof(tagId) - 1);
    strncpy(displayName, entry->displayName.c_str(), sizeof(displayName) - 1);

    hash ^= i;
    hash *= 16777619UL;
    checksumAppend(hash, tagId, sizeof(tagId));
    checksumAppend(hash, displayName, sizeof(displayName));
  }
  return hash;
}

void sendRiderSyncAck(const uint8_t* destMac) {
  RiderSyncAckMsg ack = {};
  ack.type = EspNowMsgType::RiderSyncAck;
  ack.totalCount = (uint8_t)riderStore.count();
  ack.checksum = riderRosterChecksum();
  esp_now_send(destMac, (uint8_t*)&ack, sizeof(ack));
}

void processRiderSyncInbox() {
  static RiderEntry roster[RiderStore::kCapacity];
  static uint8_t source[6];
  static uint8_t total;
  static uint8_t nextIndex;
  static uint32_t lastFrameAt;
  RiderSyncPacket packet;
  for (size_t i = 0; i < RIDER_INBOX_CAPACITY && xQueueReceive(riderInbox, &packet, 0) == pdTRUE; ++i) {
    if (!espNowReady || memcmp(packet.mac, peerMacBytes, sizeof(packet.mac)) != 0) continue;
    const auto& message = packet.message;
    if (message.index == 0) {
      nextIndex = 0;
      total = message.totalCount;
      memcpy(source, packet.mac, sizeof(source));
    } else if (message.index != nextIndex || message.totalCount != total ||
               memcmp(source, packet.mac, sizeof(source)) != 0 ||
               packet.receivedAt - lastFrameAt > RIDER_FRAME_TIMEOUT_MS) {
      nextIndex = 0;
      continue;
    }
    lastFrameAt = packet.receivedAt;
    if (total != 0) {
      const String tagId(message.tagId);
      bool duplicate = false;
      for (uint8_t i = 0; i < nextIndex; ++i) {
        if (roster[i].tagId == tagId) {
          duplicate = true;
          break;
        }
      }
      if (duplicate) {
        nextIndex = 0;
        continue;
      }
      roster[nextIndex++] = {"rider-" + tagId, String(message.displayName), tagId};
      if (nextIndex < total) continue;
    }
    nextIndex = 0;
    bool changed;
    if (!riderStore.replaceAll(roster, total, changed)) continue;
    if (changed) eventStore.exportRiders(riderStore);
    sendRiderSyncAck(packet.mac);
  }
}

void broadcastRiders() {
  if (config.role != GateRole::Start) return;
  uint8_t total = (uint8_t)riderStore.count();

  if (total == 0) {
    // Send a single message with totalCount=0 to signal "clear all"
    RiderSyncMsg msg = {};
    msg.type = EspNowMsgType::RiderSync;
    msg.totalCount = 0;
    msg.index = 0;
    esp_now_send(BROADCAST_MAC, (uint8_t*)&msg, sizeof(msg));
    GateLog::info("RIDERS", "Broadcast clear (0 riders)");
    return;
  }

  for (uint8_t i = 0; i < total; i++) {
    RiderEntry* entry = riderStore.at(i);
    if (!entry) continue;

    RiderSyncMsg msg = {};
    msg.type = EspNowMsgType::RiderSync;
    msg.totalCount = total;
    msg.index = i;
    strncpy(msg.tagId, entry->tagId.c_str(), sizeof(msg.tagId) - 1);
    strncpy(msg.displayName, entry->displayName.c_str(), sizeof(msg.displayName) - 1);

    esp_now_send(BROADCAST_MAC, (uint8_t*)&msg, sizeof(msg));
    delay(15);  // small gap between frames to avoid congestion
  }
  GateLog::info("RIDERS", "Broadcast " + String(total) + " riders");
}

void sendSyncRequest() {
  syncT1 = millis();
  const EspNowPayload request{EspNowMsgType::SyncRequest, static_cast<uint32_t>(syncT1), 0};
  esp_now_send(espNowReady ? peerMacBytes : BROADCAST_MAC,
               reinterpret_cast<const uint8_t*>(&request), sizeof(request));
}

void sendClockSyncAck(const uint8_t* destMac, unsigned long rttMs) {
  ClockSyncAckMsg ack = {};
  ack.type = EspNowMsgType::ClockSyncAck;
  ack.appliedOffsetMs = clockOffsetMs;
  ack.peerCorrectedMs = static_cast<uint32_t>(millis()) + static_cast<int32_t>(clockOffsetMs);
  ack.rttMs = rttMs;
  esp_now_send(destMac, (uint8_t*)&ack, sizeof(ack));
}

bool saveFinishOutbox() {
  Preferences preferences;
  if (!preferences.begin("mtb-gate", false)) return false;
  const bool saved = preferences.putBytes(FINISH_OUTBOX_KEY, &finishOutbox,
                                          sizeof(finishOutbox)) == sizeof(finishOutbox);
  preferences.end();
  if (!saved) GateLog::info("FINISH", "Could not save pending finishes");
  return saved;
}

void loadFinishOutbox() {
  Preferences preferences;
  if (!preferences.begin("mtb-gate", true)) return;
  if (preferences.getBytesLength(FINISH_OUTBOX_KEY) == sizeof(finishOutbox) &&
      preferences.getBytes(FINISH_OUTBOX_KEY, &finishOutbox, sizeof(finishOutbox)) == sizeof(finishOutbox) &&
      finishOutbox.count <= FINISH_OUTBOX_CAPACITY) {
    GateLog::info("FINISH", "Recovered pending finishes: " + String(finishOutbox.count));
  } else {
    finishOutbox = {};
  }
  preferences.end();
}

void readFinishClock(uint32_t& startClockId, int32_t& offsetMs) {
  portENTER_CRITICAL(&finishClockLock);
  startClockId = finishStartClockId;
  offsetMs = clockOffsetMs;
  portEXIT_CRITICAL(&finishClockLock);
}

void queueFinishReport(uint32_t localMs) {
  if (finishOutbox.count == FINISH_OUTBOX_CAPACITY) {
    GateLog::info("FINISH", "Pending finish queue full; crossing kept in local events");
    return;
  }
  uint32_t startClockId;
  int32_t offsetMs;
  readFinishClock(startClockId, offsetMs);
  finishOutbox.entries[finishOutbox.count++] = {bootId, localMs, startClockId, localMs + offsetMs};
  saveFinishOutbox();
  if (finishOutbox.count == 1) nextFinishAttemptMs = millis();
}

void removePendingFinish() {
  const FinishOutbox previous = finishOutbox;
  --finishOutbox.count;
  memmove(finishOutbox.entries, finishOutbox.entries + 1, finishOutbox.count * sizeof(PendingFinish));
  finishOutbox.entries[finishOutbox.count] = {};
  if (!saveFinishOutbox()) finishOutbox = previous;
  nextFinishAttemptMs = millis();
}

void sendPendingFinish(unsigned long now) {
  if (!espNowReady || finishOutbox.count == 0 || static_cast<long>(now - nextFinishAttemptMs) < 0) return;
  nextFinishAttemptMs = now + FINISH_RETRY_MS;

  uint32_t startClockId;
  int32_t offsetMs;
  readFinishClock(startClockId, offsetMs);
  if (startClockId == 0) return;  // Discover and synchronize before replaying.

  PendingFinish& entry = finishOutbox.entries[0];
  if (entry.startClockId != startClockId) {
    if (entry.captureBootId != bootId) {
      GateLog::info("FINISH", "Saved crossing has no timestamp on the current start clock");
      removePendingFinish();
      return;
    }
    // The crossing preceded synchronization. Its original local clock is still running.
    entry.startClockId = startClockId;
    entry.crossedAtMs = entry.localMs + offsetMs;
    saveFinishOutbox();
  }

  const FinishReport report{EspNowMsgType::FinishReport, entry.startClockId, entry.crossedAtMs};
  esp_now_send(peerMacBytes, reinterpret_cast<const uint8_t*>(&report), sizeof(report));
}

bool applyFinishReport(const FinishPacket& packet) {
  const FinishReport& report = packet.report;
  if (report.startClockId != bootId) return false;

  RunRecord* run = queue.find(activeRunId);
  if (!run || run->status == RunStatus::Finished) return true;
  if (run->status != RunStatus::OnCourse) {
    // Allow the start task to consume the launch edge before a retry arrives.
    return static_cast<int32_t>(report.crossedAtMs - run->queuedAtMs) < 0;
  }

  if (!finishTimeInCourse(report.crossedAtMs, run->startTriggeredAtMs)) return true;
  if (finishTimeAheadOfReceiver(report.crossedAtMs, packet.receivedAtMs)) return false;

  run->finishTriggeredAtMs = report.crossedAtMs;
  if (!eventStore.logRunSummary(*run, falseStartDetected)) {
    run->finishTriggeredAtMs = 0;
    return false;
  }

  run->status = RunStatus::Finished;
  const unsigned long courseMs = run->finishTriggeredAtMs - run->startTriggeredAtMs;
  const unsigned long totalMs = falseStartDetected ? courseMs + PENALTY_MS
                                                   : run->finishTriggeredAtMs - run->goAtMs;
  buzzerTone(1500, 500);
  eventStore.logEvent("finish_triggered", run->runId, run->riderId, report.crossedAtMs);
  eventStore.logEvent("run_completed", run->runId, run->riderId, report.crossedAtMs);
  GateLog::info("FINISH", "Course: " + String(courseMs / 1000.0F, 3) +
    "s, total: " + String(totalMs / 1000.0F, 3) + "s");
  return true;
}

void processFinishInbox() {
  FinishPacket packet;
  while (xQueueReceive(finishInbox, &packet, 0) == pdTRUE) {
    if (!espNowReady || memcmp(packet.mac, peerMacBytes, sizeof(packet.mac)) != 0) continue;
    if (packet.report.type == EspNowMsgType::FinishReport && config.role == GateRole::Start) {
      if (!applyFinishReport(packet)) continue;
      packet.report.type = EspNowMsgType::FinishAck;
      esp_now_send(packet.mac, reinterpret_cast<const uint8_t*>(&packet.report), sizeof(packet.report));
    } else if (packet.report.type == EspNowMsgType::FinishAck && config.role == GateRole::Finish &&
               finishOutbox.count > 0) {
      const PendingFinish& entry = finishOutbox.entries[0];
      if (packet.report.startClockId == entry.startClockId && packet.report.crossedAtMs == entry.crossedAtMs)
        removePendingFinish();
    }
  }
}

void autoRegisterPeer(const uint8_t* mac, const String& senderMac) {
  if (!espNowReady || config.peerMac != senderMac) {
    config.peerMac = senderMac;
    memcpy(peerMacBytes, mac, 6);
    registerEspNowPeer(peerMacBytes);
    espNowReady = true;
    config = configStore.save(config);
  }
}

void onEspNowRecv(const uint8_t* mac, const uint8_t* data, int len) {
  if (len < 1 || firmwareUpdates.receive(mac, data, len)) return;
  EspNowMsgType msgType = (EspNowMsgType)data[0];

  if (msgType == EspNowMsgType::StoragePolicy) {
    if (config.role != GateRole::Start && len == sizeof(StoragePolicyMsg) && storagePolicyQueue) {
      StoragePolicyPacket packet{};
      memcpy(packet.mac, mac, sizeof(packet.mac));
      memcpy(&packet.policy, data, sizeof(packet.policy));
      xQueueOverwrite(storagePolicyQueue, &packet);
    }
    return;
  }

  if (msgType == EspNowMsgType::FinishReport || msgType == EspNowMsgType::FinishAck) {
    if (len != static_cast<int>(sizeof(FinishReport))) return;
    FinishPacket packet{};
    packet.receivedAtMs = millis();
    memcpy(packet.mac, mac, sizeof(packet.mac));
    memcpy(&packet.report, data, sizeof(packet.report));
    xQueueSend(finishInbox, &packet, 0);  // If full, the sender retries without an ACK.
    return;
  }

  if (msgType == EspNowMsgType::RiderSync) {
    if (config.role == GateRole::Start || len != sizeof(RiderSyncMsg) || !riderInbox) return;
    RiderSyncPacket packet{};
    memcpy(&packet.message, data, sizeof(packet.message));
    const auto& message = packet.message;
    if (message.totalCount > RiderStore::kCapacity ||
        (message.totalCount == 0 && message.index != 0) ||
        (message.totalCount != 0 &&
         (message.index >= message.totalCount || message.tagId[0] == 0 ||
          !memchr(message.tagId, 0, sizeof(message.tagId)) ||
          !memchr(message.displayName, 0, sizeof(message.displayName))))) return;
    memcpy(packet.mac, mac, sizeof(packet.mac));
    packet.receivedAt = millis();
    xQueueSend(riderInbox, &packet, 0);
    return;
  }

  if (msgType == EspNowMsgType::RiderSyncAck && len >= (int)sizeof(RiderSyncAckMsg)) {
    if (config.gateNumber != 1) return;  // only start gate tracks peer rider sync validation
    const RiderSyncAckMsg* ack = (const RiderSyncAckMsg*)data;

    lastRiderSyncAckMac = macToString(mac);
    lastRiderSyncAckTotal = ack->totalCount;
    lastRiderSyncAckChecksum = ack->checksum;
    lastRiderSyncAckAtMs = millis();
    pendingRiderSyncValidated = pendingRiderSyncStartedAtMs > 0
      && ack->totalCount == pendingRiderSyncTotal
      && ack->checksum == pendingRiderSyncChecksum;

    GateLog::info("RIDERS", "Peer " + lastRiderSyncAckMac + " ack count=" + String(ack->totalCount)
      + " checksum=" + String(ack->checksum)
      + (pendingRiderSyncValidated ? " validated" : " mismatch"));
    return;
  }

  if (msgType == EspNowMsgType::ClockSyncAck && len >= (int)sizeof(ClockSyncAckMsg)) {
    if (config.role != GateRole::Start || !espNowReady ||
        memcmp(mac, peerMacBytes, sizeof(peerMacBytes)) != 0) return;
    const ClockSyncAckMsg* ack = (const ClockSyncAckMsg*)data;
    const uint32_t receivedAt = millis();
    const PeerClockAcknowledgement acknowledgement{
      receivedAt, ack->appliedOffsetMs, static_cast<int32_t>(receivedAt - ack->peerCorrectedMs), ack->rttMs
    };
    const bool acceptable = peerClockDifferenceWithinTolerance(acknowledgement.differenceMs);
    portENTER_CRITICAL(&peerClockLock);
    lastPeerClockAck = acknowledgement;
    portEXIT_CRITICAL(&peerClockLock);

    GateLog::info("SYNC", "Peer " + macToString(mac) + " ack offset="
      + String(acknowledgement.appliedOffsetMs) + "ms diff=" + String(acknowledgement.differenceMs)
      + "ms rtt=" + String(acknowledgement.rttMs) + "ms"
      + (acceptable ? " acceptable" : " outside tolerance"));
    return;
  }

  if (len < (int)sizeof(EspNowPayload)) return;
  const EspNowPayload* payload = (const EspNowPayload*)data;

  String macStr = macToString(mac);

  // --- Non-start gate handlers ---
  if (config.gateNumber != 1) {
    if (payload->type == EspNowMsgType::Ping) {
      const String& senderMac = macStr;
      if (firmwareUpdates.hasPairedWifi() &&
          memcmp(mac, peerMacBytes, sizeof(peerMacBytes)) != 0) return;
      bool configChanged = false;

      // Auto-discover start gate MAC
      if (config.peerMac != senderMac) {
        GateLog::info("ESP-NOW", "Auto-discovered start gate: " + senderMac + " (was: " + config.peerMac + ")");
        config.peerMac = senderMac;
        memcpy(peerMacBytes, mac, 6);
        registerEspNowPeer(peerMacBytes);
        espNowReady = true;
        configChanged = true;
      }

      // Auto-adopt Wi-Fi channel from start gate (carried in timestampMs2)
      int startChannel = (int)payload->timestampMs2;
      if (startChannel >= 1 && startChannel <= 13 && startChannel != config.wifiChannel) {
        GateLog::info("ESP-NOW", "Adopting start gate channel " + String(startChannel) + " (was: " + String(config.wifiChannel) + ")");
        config.wifiChannel = startChannel;
        configChanged = true;
        // Restart Wi-Fi on new channel
        config = configStore.save(config);
        startWifi();
        initEspNow();
        return;
      }

      if (configChanged) {
        config = configStore.save(config);
      }
      return;
    }

    if (payload->type == EspNowMsgType::SyncRequest && config.role == GateRole::Finish &&
        (!espNowReady || memcmp(mac, peerMacBytes, sizeof(peerMacBytes)) == 0)) {
      const EspNowPayload response{EspNowMsgType::SyncResponse, payload->timestampMs,
                                   static_cast<uint32_t>(millis())};
      if (!espNowReady) autoRegisterPeer(mac, macStr);
      esp_now_send(mac, reinterpret_cast<const uint8_t*>(&response), sizeof(response));
      return;
    }

    if (payload->type == EspNowMsgType::SyncConfirm && len == static_cast<int>(sizeof(ClockSyncConfirmMsg)) &&
        espNowReady && memcmp(mac, peerMacBytes, sizeof(peerMacBytes)) == 0) {
      ClockSyncConfirmMsg confirmation;
      memcpy(&confirmation, data, sizeof(confirmation));
      portENTER_CRITICAL(&finishClockLock);
      clockOffsetMs = confirmation.peerOffsetMs;
      finishStartClockId = confirmation.startClockId;
      portEXIT_CRITICAL(&finishClockLock);
      clockSynced = true;
      sendClockSyncAck(mac, payload->timestampMs2);
      GateLog::info("SYNC", "Clock synced: offset=" + String(clockOffsetMs) + "ms");
      return;
    }

    return;
  }

  if (payload->type == EspNowMsgType::SyncResponse && payload->timestampMs == syncT1 &&
      (!espNowReady || memcmp(mac, peerMacBytes, sizeof(peerMacBytes)) == 0)) {
    const unsigned long receivedAt = millis();
    const unsigned long rttMs = receivedAt - payload->timestampMs;
    if (rttMs > MAX_SYNC_RTT_MS) return;
    autoRegisterPeer(mac, macStr);
    lastRttMs = rttMs;
    lastSyncAtMs = receivedAt;
    const ClockSyncConfirmMsg confirmation{
      {EspNowMsgType::SyncConfirm, static_cast<uint32_t>(receivedAt), static_cast<uint32_t>(rttMs)},
      bootId,
      finishClockOffset(payload->timestampMs, receivedAt, payload->timestampMs2)
    };
    esp_now_send(mac, reinterpret_cast<const uint8_t*>(&confirmation), sizeof(confirmation));
    GateLog::info("SYNC", "Confirmed: RTT=" + String(rttMs) + "ms");
  }
}

void initEspNow() {
  if (esp_now_init() != ESP_OK) {
    GateLog::info("ESP-NOW", "Init failed");
    return;
  }
  esp_now_register_recv_cb(onEspNowRecv);
  esp_now_register_send_cb([](const uint8_t* mac, esp_now_send_status_t status) {
    espNowSendOk   = (status == ESP_NOW_SEND_SUCCESS);
    espNowSendDone = true;
    // For fire-and-forget sends (retrying=false) log failures immediately;
    // retried sends are logged by the caller after all attempts exhausted.
    if (!espNowSendOk && !espNowSendRetrying) {
      GateLog::info("ESP-NOW", "Delivery FAILED to " + macToString(mac));
    }
  });

  // Register broadcast peer on all gates so they can receive broadcasts
  registerEspNowPeer(BROADCAST_MAC);
  GateLog::info("ESP-NOW", "Channel=" + String(config.wifiChannel));

  // If we already have a saved peer, register it
  if (config.peerMac.length() == 17 && parseMac(config.peerMac, peerMacBytes)) {
    registerEspNowPeer(peerMacBytes);
    espNowReady = true;
    GateLog::info("ESP-NOW", "Ready, peer=" + config.peerMac);
  } else {
    GateLog::info("ESP-NOW", "Listening for peer...");
  }
}

bool hasStaConnection() {
  return WiFi.status() == WL_CONNECTED && uint32_t(WiFi.localIP()) != 0;
}

void printHelp() {
  GateLog::print("Commands: status | wifi | sensor | reboot | scan=<tagId> | ota trust <public-key> | ota forget <gate>");
  GateLog::print("Gate Wi-Fi pairing: ota pair <gate-number> on Start | ota join <profile> or ota leave on the peer");
  GateLog::print("Console API: api status | api config | api config/wifi <json> | api config/time <json> | api config/mac <json> | api riders | api riders/add <json> | api riders/delete <json> | api ping");
}

void printStatus() {
  GateLog::print("Device " + config.deviceId + " (" + config.deviceLabel + ") running as " + gateRoleName(config.role));
  GateLog::print("AP SSID: " + config.deviceId);
  GateLog::print("AP Password: " + String(config.apPassword.length() > 0 ? config.apPassword : "<open>"));
  GateLog::print("AP IP: " + apIp.toString());
  GateLog::print("MAC: " + WiFi.macAddress());
  GateLog::print("STA SSID: " + (hasStaConnection() ? WiFi.SSID() : String("<disconnected>")));
  GateLog::print("STA IP: " + WiFi.localIP().toString());
}

void printWifiStatus() {
  GateLog::info("WIFI", "AP network " + config.deviceId + " available at http://" + apIp.toString());
  GateLog::info("WIFI", "AP SSID: " + config.deviceId);
  GateLog::info("WIFI", "AP Password: " + String(config.apPassword.length() > 0 ? config.apPassword : "<open>"));
  GateLog::info("WIFI", "AP IP: " + apIp.toString());
  if (hasStaConnection()) {
    GateLog::info("WIFI", "Station network " + WiFi.SSID() + " available at http://" + WiFi.localIP().toString());
  }
}

void startWifi() {
  yield();
  WiFi.mode(WIFI_AP_STA);
  yield();
  WiFi.setSleep(false);
  yield();

  const uint8_t gateIpOctet = config.gateNumber > 0 ? config.gateNumber : 1;
  const bool pairedWifi = firmwareUpdates.hasPairedWifi();
  const IPAddress apStaticIp(192, 168, pairedWifi ? 5 : 4, gateIpOctet);
  const IPAddress apGateway = pairedWifi ? apStaticIp : IPAddress(192, 168, 4, 1);
  const IPAddress apSubnet(255, 255, 255, 0);
  // The network's low host numbers belong to gates, outside the DHCP pool.
  const IPAddress leaseStart = config.role == GateRole::Start
      ? GateWifiPairing::hostAddress(apStaticIp, apSubnet, GateWifiPairing::kGateCount + 4)
      : IPAddress();
  if (!WiFi.softAPConfig(apStaticIp, apGateway, apSubnet, leaseStart)) {
    apIp = IPAddress();
    GateLog::info("WIFI", "Could not configure the access point address and DHCP pool");
    return;
  }
  yield();

  bool apStarted = false;
  if (config.apPassword.length() >= 8) {
    apStarted = WiFi.softAP(config.deviceId.c_str(), config.apPassword.c_str(), config.wifiChannel);
  } else {
    apStarted = WiFi.softAP(config.deviceId.c_str(), nullptr, config.wifiChannel);
  }
  yield();
  apIp = apStarted ? WiFi.softAPIP() : IPAddress(0, 0, 0, 0);
  yield();

  if (pairedWifi || config.staSsid.length() > 0) {
    WiFi.setHostname(config.deviceId.c_str());
    if (pairedWifi) {
      firmwareUpdates.connectPairedWifi();
    } else {
      WiFi.config(IPAddress(), IPAddress(), IPAddress());
      WiFi.begin(config.staSsid.c_str(), config.staPassword.c_str());
    }
    yield();
    const unsigned long startedAt = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - startedAt < 3000UL) {
      delay(50);
      yield();
    }
    yield();

  }
  yield();
}

bool validPassword(const String& password) {
  return password.isEmpty() || (password.length() >= 8 && password.length() <= 63);
}

static const char* runStatusName(RunStatus s) {
  switch (s) {
    case RunStatus::Queued:                 return "Queued";
    case RunStatus::Countdown:              return "Countdown";
    case RunStatus::AwaitingStart:          return "AwaitingStart";
    case RunStatus::OnCourse:               return "OnCourse";
    case RunStatus::Finished:               return "Finished";
    case RunStatus::TimedOut:               return "TimedOut";
    case RunStatus::Cancelled:              return "Cancelled";
    default:                                return "Unknown";
  }
}

String statusJson() {
  JsonDocument doc;
  doc["deviceId"] = config.deviceId;
  doc["deviceLabel"] = config.deviceLabel;
  doc["firmwareVersion"] = firmwareUpdates.version();
  doc["role"] = gateRoleName(config.role);
  doc["mac"] = WiFi.macAddress();
  doc["uptimeMs"] = millis();
  doc["apSsid"] = config.deviceId;
  doc["apIp"] = apIp.toString();
  doc["staSsid"] = firmwareUpdates.hasPairedWifi() ? WiFi.SSID() : config.staSsid;
  doc["staIp"] = hasStaConnection() ? WiFi.localIP().toString() : "0.0.0.0";
  doc["gateNumber"] = config.gateNumber;
  JsonArray consoles = doc["gateConsoles"].to<JsonArray>();
  auto localConsole = consoles.add<JsonObject>();
  localConsole["gate"] = config.gateNumber;
  const IPAddress consoleIp = firmwareUpdates.hasPairedWifi() && hasStaConnection() ? WiFi.localIP() : apIp;
  if (uint32_t(consoleIp) != 0) localConsole["address"] = consoleIp.toString();
  firmwareUpdates.addPeerConsoles(consoles, config.gateNumber);
  doc["startThreshold"] = config.startThreshold;
  doc["finishThreshold"] = config.finishThreshold;
  doc["line2Threshold"] = config.line2Threshold;
  doc["triggerDelta"] = config.triggerDelta;
  JsonObject espNow = doc["espNow"].to<JsonObject>();
  espNow["configured"] = config.peerMac.length() > 0;
  espNow["peerMac"] = config.peerMac;
  espNow["lastRttMs"] = lastRttMs;
  long syncAgo = lastSyncAtMs > 0 ? (long)(millis() - lastSyncAtMs) : -1;
  espNow["lastSyncAgoMs"] = syncAgo;
  espNow["reachable"] = syncAgo >= 0 && syncAgo < 60000;
  espNow["wifiChannel"] = config.wifiChannel;

  JsonArray queueArr = doc["queue"].to<JsonArray>();
  for (size_t i = 0; i < queue.size(); i++) {
    RunRecord* run = queue.at(i);
    if (!run) continue;
    JsonObject entry = queueArr.add<JsonObject>();
    entry["runId"] = run->runId;
    entry["riderId"] = run->riderId;
    entry["riderName"] = run->riderName;
    entry["status"] = runStatusName(run->status);
    JsonObject metrics = entry["metrics"].to<JsonObject>();
    metrics["reactionMs"] = nullptr;
    metrics["courseMs"] = nullptr;
    if (run->startTriggeredAtMs != 0) {
      metrics["reactionMs"] = static_cast<int32_t>(run->startTriggeredAtMs - run->goAtMs);
      if (run->finishTriggeredAtMs != 0)
        metrics["courseMs"] = run->finishTriggeredAtMs - run->startTriggeredAtMs;
    }
  }

  String payload;
  serializeJson(doc, payload);
  return payload;
}

String configJson(bool includePasswords = false) {
  JsonDocument doc;
  doc["deviceId"] = config.deviceId;
  doc["deviceLabel"] = config.deviceLabel;
  doc["gateNumber"] = config.gateNumber;
  doc["role"] = gateRoleName(config.role);
  doc["apPassword"] = includePasswords ? config.apPassword : "***";
  doc["staSsid"] = config.staSsid;
  doc["staPassword"] = includePasswords ? config.staPassword : "***";
  doc["startThreshold"] = config.startThreshold;
  doc["finishThreshold"] = config.finishThreshold;
  doc["line2Threshold"] = config.line2Threshold;
  doc["triggerDelta"] = config.triggerDelta;
  doc["countdownSeconds"] = config.countdownSeconds;
  doc["retentionDays"] = config.retentionDays;
  doc["wifiChannel"] = config.wifiChannel;
  doc["peerMac"] = config.peerMac;

  String payload;
  serializeJson(doc, payload);
  return payload;
}

String ridersJson() {
  JsonDocument doc;
  JsonArray riders = doc.to<JsonArray>();
  for (size_t i = 0; i < riderStore.count(); i++) {
    RiderEntry* entry = riderStore.at(i);
    if (entry) {
      JsonObject rider = riders.add<JsonObject>();
      rider["riderId"] = entry->riderId;
      rider["displayName"] = entry->displayName;
      rider["tagId"] = entry->tagId;
    }
  }

  String payload;
  serializeJson(doc, payload);
  return payload;
}

void printApiResponse(const String& payload) {
  GateLog::info("API", payload);
}

bool payloadHasError(const String& payload) {
  // Check that the payload starts with {"error": to avoid false positives
  // from payloads that happen to contain the word "error" in a value field.
  return payload.startsWith(R"({"error":)") || payload.startsWith(R"({"error" :)");
}

void sendJson(int statusCode, const String& payload) {
  server.send(statusCode, "application/json", payload);
}

void sendJsonError(int statusCode, const char* message) {
  JsonDocument doc;
  doc["error"] = message;
  String payload;
  serializeJson(doc, payload);
  sendJson(statusCode, payload);
}

void sendJsonOperation(HTTPMethod method, String (*operation)(const String&), bool restartNetwork = false) {
  if (server.method() != method) {
    sendJsonError(405, "Method not allowed");
    return;
  }

  const String body = server.arg("plain");
  if (body.length() == 0) {
    sendJsonError(400, "Body required");
    return;
  }

  const String payload = operation(body);
  if (payloadHasError(payload)) {
    sendJson(400, payload);
    return;
  }

  sendJson(200, payload);
  if (restartNetwork) {
    pendingNetworkRestart = true;
  }
}

void sendEmptyBodyOperation(HTTPMethod method, String (*operation)()) {
  if (server.method() != method) {
    sendJsonError(405, "Method not allowed");
    return;
  }

  sendJson(200, operation());
}

String updateTimeConfigFromJson(const String& body) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    return R"({"error":"Invalid JSON"})";
  }

  GateConfig next = config;
  if (doc["startThreshold"].is<float>()) next.startThreshold = doc["startThreshold"].as<float>();
  if (doc["finishThreshold"].is<float>()) next.finishThreshold = doc["finishThreshold"].as<float>();
  if (doc["line2Threshold"].is<float>()) next.line2Threshold = doc["line2Threshold"].as<float>();
  if (doc["triggerDelta"].is<float>()) next.triggerDelta = doc["triggerDelta"].as<float>();
  if (doc["countdownSeconds"].is<int>()) next.countdownSeconds = doc["countdownSeconds"].as<int>();

  if (next.startThreshold < 0.0F || next.startThreshold > 2.0F ||
      next.finishThreshold < 0.0F || next.finishThreshold > 2.0F ||
      next.line2Threshold < 0.0F || next.line2Threshold > 2.0F) {
    return R"({"error":"Thresholds must be 0.00-2.00"})";
  }
  if (next.triggerDelta < 0.01F || next.triggerDelta > 2.0F) {
    return R"({"error":"triggerDelta must be 0.01-2.00"})";
  }
  if (next.countdownSeconds < 3 || next.countdownSeconds > 30) {
    return R"({"error":"countdownSeconds must be 3-30"})";
  }

  config = configStore.save(next);
  return R"({"ok":true})";
}

String updateWifiConfigFromJson(const String& body) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    return R"({"error":"Invalid JSON"})";
  }

  GateConfig next = config;
  if (doc["apPassword"].is<String>()) next.apPassword = doc["apPassword"].as<String>();
  if (doc["staSsid"].is<String>()) next.staSsid = doc["staSsid"].as<String>();
  if (doc["staPassword"].is<String>()) next.staPassword = doc["staPassword"].as<String>();
  if (doc["wifiChannel"].is<int>()) next.wifiChannel = doc["wifiChannel"].as<int>();

  if (!validPassword(next.apPassword)) {
    return R"({"error":"apPassword must be empty or 8-63 bytes"})";
  }
  if (next.wifiChannel < 1 || next.wifiChannel > 13) {
    return R"({"error":"wifiChannel must be 1-13"})";
  }

  config = configStore.save(next);
  return R"({"ok":true})";
}

String updateMacConfigFromJson(const String& body) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    return R"({"error":"Invalid JSON"})";
  }

  GateConfig next = config;
  if (doc["peerMac"].is<String>()) next.peerMac = doc["peerMac"].as<String>();
  if (doc["gateNumber"].is<int>()) {
    const int gn = doc["gateNumber"].as<int>();
    if (gn < 1 || gn > 254) {
      return R"({"error":"gateNumber must be 1-254"})";
    }
    next.gateNumber = (uint8_t)gn;
  }
  // Always derive deviceId, role, and label from gate number
  next.deviceId = GateConfigStore::buildDeviceId(next.gateNumber);
  next.role = (next.gateNumber == 1) ? GateRole::Start
            : (next.gateNumber == 12) ? GateRole::Finish
            : GateRole::Intermediate;
  next.deviceLabel = (next.gateNumber == 1) ? "Gate Start"
                   : (next.gateNumber == 12) ? "Gate Finish"
                   : "Gate " + String(next.gateNumber);

  if (next.peerMac.length() > 0) {
    uint8_t tmp[6];
    if (!parseMac(next.peerMac, tmp)) {
      return R"({"error":"peerMac must be AA:BB:CC:DD:EE:FF format"})";
    }
  }

  config = configStore.save(next);
  pendingReboot = true;
  return R"({"ok":true,"rebooting":true})";
}

String addRiderFromJson(const String& body) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    return R"({"error":"Invalid JSON"})";
  }

  if (!doc["tagId"].is<String>() || !doc["displayName"].is<String>()) {
    return R"({"error":"tagId and displayName required"})";
  }

  String tagId = doc["tagId"].as<String>();
  String displayName = doc["displayName"].as<String>();
  RiderEntry entry;
  entry.riderId = "rider-" + tagId;
  entry.displayName = displayName;
  entry.tagId = tagId;
  riderStore.save(entry);
  eventStore.logEvent("rider_registered", "", entry.riderId);
  eventStore.exportRiders(riderStore);
  broadcastRiders();
  return R"({"ok":true})";
}

// Remove a rider by tagId and broadcast the updated roster
void removeRiderByTag(const String& tagId) {
  riderStore.remove(tagId);
  eventStore.logEvent("rider_removed", "", "rider-" + tagId);
  eventStore.exportRiders(riderStore);
  broadcastRiders();
}

String deleteRiderFromJson(const String& body) {
  JsonDocument doc;
  DeserializationError error = deserializeJson(doc, body);
  if (error) {
    return R"({"error":"Invalid JSON"})";
  }

  if (!doc["tagId"].is<String>()) {
    return R"({"error":"tagId required"})";
  }

  removeRiderByTag(doc["tagId"].as<String>());
  return R"({"ok":true})";
}

String pingJson() {
  return R"({"ok":true,"sent":false})";
}

bool requireStartGateForPeerCommand() {
  if (config.gateNumber == 1) return true;
  sendJsonError(409, "Start Gate only");
  return false;
}

bool requireEspNowForPeerCommand() {
  if (espNowReady) return true;
  sendJsonError(409, "ESP-NOW is not ready");
  return false;
}

bool requireConnectedPeerForPeerCommand() {
  if (config.peerMac.length() == 17) return true;
  sendJsonError(409, "No ESP-NOW peer connected");
  return false;
}

void sendPeerCommandOk(const char* message, bool sent = true) {
  JsonDocument doc;
  doc["ok"] = true;
  doc["sent"] = sent;
  doc["message"] = message;
  if (config.peerMac.length() > 0) doc["peerMac"] = config.peerMac;
  String payload;
  serializeJson(doc, payload);
  sendJson(200, payload);
}

void sendNoCacheHeaders() {
  server.sendHeader("Cache-Control", "no-cache, must-revalidate");
  server.sendHeader("Pragma", "no-cache");
}

void sendCompressedAsset(int statusCode, const char* contentType, const uint8_t* data, size_t len) {
  sendNoCacheHeaders();
  server.sendHeader("Content-Encoding", "gzip");
  server.send_P(statusCode, contentType, (const char*)data, len);
}

void handleRoot() {
  server.sendHeader("X-Frame-Options", "DENY");
  sendCompressedAsset(200, "text/html; charset=utf-8", index_html_data, index_html_len);
}

void handleStylesCss() {
  sendCompressedAsset(200, "text/css", styles_css_data, styles_css_len);
}

void handleMainJs() {
  sendCompressedAsset(200, "application/javascript", main_js_data, main_js_len);
}

void sendMarkdownDoc(const uint8_t* data, size_t len) {
  sendCompressedAsset(200, "text/markdown; charset=utf-8", data, len);
}

void handleDocsApi() { sendMarkdownDoc(docs_api_md_data, sizeof(docs_api_md_data)); }
void handleDocsCurlExamples() { sendMarkdownDoc(docs_curl_examples_md_data, sizeof(docs_curl_examples_md_data)); }
void handleDocsApiStatus() { sendMarkdownDoc(docs_api_status_md_data, sizeof(docs_api_status_md_data)); }
void handleDocsApiRiders() { sendMarkdownDoc(docs_api_riders_md_data, sizeof(docs_api_riders_md_data)); }
void handleDocsApiConfig() { sendMarkdownDoc(docs_api_config_md_data, sizeof(docs_api_config_md_data)); }
void handleDocsApiWifi() { sendMarkdownDoc(docs_api_wifi_md_data, sizeof(docs_api_wifi_md_data)); }
void handleDocsApiTime() { sendMarkdownDoc(docs_api_time_md_data, sizeof(docs_api_time_md_data)); }
void handleDocsApiMac() { sendMarkdownDoc(docs_api_mac_md_data, sizeof(docs_api_mac_md_data)); }
void handleDocsUserGuide() { sendMarkdownDoc(docs_user_guide_md_data, sizeof(docs_user_guide_md_data)); }

void handleDocsOpenApiJson() {
  sendCompressedAsset(200, "application/json; charset=utf-8", docs_openapi_json_data, docs_openapi_json_len);
}

}  // Close namespace

void startRunForRider(const String& tagId);

void handleStatusApi() {
  server.send(200, "application/json; charset=utf-8", statusJson());
}

void restartNetworking() {
  WiFi.disconnect(true, true);
  delay(200);
  startWifi();
  printWifiStatus();
}

void handleGetConfig() {
  sendJson(200, configJson());
}

void handlePutConfigWifi() {
  sendJsonOperation(HTTP_PUT, updateWifiConfigFromJson, true);
}

void handlePutConfigTime() {
  sendJsonOperation(HTTP_PUT, updateTimeConfigFromJson);
}

void handlePutConfigMac() {
  sendJsonOperation(HTTP_PUT, updateMacConfigFromJson);
}

void handleGetRiders() {
  sendJson(200, ridersJson());
}

void handlePostRiders() {
  sendJsonOperation(HTTP_POST, addRiderFromJson);
}

void handleDeleteRiders() {
  if (server.method() != HTTP_DELETE) {
    sendJsonError(405, "Method not allowed");
    return;
  }

  String tagId = server.arg("tagId");
  if (tagId.length() == 0) {
    String body = server.arg("plain");
    if (body.length() > 0) {
      JsonDocument doc;
      DeserializationError error = deserializeJson(doc, body);
      if (error) {
        sendJsonError(400, "Invalid JSON");
        return;
      }
      if (doc["tagId"].is<String>()) {
        tagId = doc["tagId"].as<String>();
      }
    }
  }
  // Bulk delete: {"all": true}
  if (tagId.length() == 0) {
    String body = server.arg("plain");
    if (body.length() > 0) {
      JsonDocument doc;
      if (deserializeJson(doc, body) == DeserializationError::Ok && doc["all"].is<bool>() && doc["all"].as<bool>()) {
        riderStore.clearAll();
        eventStore.logEvent("riders_cleared");
        eventStore.exportRiders(riderStore);
        broadcastRiders();
        sendJson(200, R"({"ok":true,"cleared":true})");
        return;
      }
    }
    sendJsonError(400, "tagId required (or {\"all\":true} to clear all)");
    return;
  }

  removeRiderByTag(tagId);
  sendJson(200, R"({"ok":true})");
}

void handlePostReboot() {
  sendJson(200, R"({"ok":true})");
  GateLog::info("REBOOT", "Reboot requested via API");
  delay(500);
  ESP.restart();
}

void handlePostFactoryReset() {
  sendJson(200, R"({"ok":true,"message":"Factory reset in progress"})");
  GateLog::info("RESET", "Factory reset requested via API");
  delay(500);

  // Clear config NVS namespace
  { Preferences prefs; prefs.begin("mtb-gate", false); prefs.clear(); prefs.end(); }
  FirmwareUpdates::clearConfiguration();
  // Clear riders NVS namespace
  { Preferences prefs; prefs.begin("riders", false); prefs.clear(); prefs.end(); }
  // Wipe LittleFS (events, sessions, rider exports)
  LittleFS.format();

  ESP.restart();
}

void handlePostPing() {
  sendEmptyBodyOperation(HTTP_POST, pingJson);
}

void handlePostPeerPing() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (!requireStartGateForPeerCommand() || !requireEspNowForPeerCommand()) return;
  sendPing();
  sendPeerCommandOk("ESP-NOW discovery ping broadcast");
}

void addReportedClockState(JsonDocument& doc, const char* syncedKey, const char* offsetKey) {
  if (config.role != GateRole::Start) {
    doc[syncedKey] = clockSynced;
    doc[offsetKey] = clockOffsetMs;
    return;
  }

  const auto acknowledgement = peerClockAcknowledgement();
  const bool synced = peerClockAcknowledgementIsCurrent(millis(), acknowledgement.receivedAtMs,
                                                         acknowledgement.differenceMs);
  doc[syncedKey] = synced;
  doc[offsetKey] = synced ? acknowledgement.appliedOffsetMs : 0;
}

void handlePostPeerTest() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (!requireStartGateForPeerCommand() || !requireEspNowForPeerCommand()) return;
  // Send sync request and return current connectivity state
  if (espNowReady) {
    sendSyncRequest();
  }
  JsonDocument doc;
  doc["ok"] = true;
  doc["peerMac"] = config.peerMac;
  doc["espNowReady"] = espNowReady;
  doc["wifiChannel"] = config.wifiChannel;
  doc["lastRttMs"] = lastRttMs;
  long syncAgo = lastSyncAtMs > 0 ? (long)(millis() - lastSyncAtMs) : -1;
  doc["lastSyncAgoMs"] = syncAgo;
  doc["reachable"] = syncAgo >= 0 && syncAgo < 60000;
  addReportedClockState(doc, "clockSynced", "clockOffsetMs");
  doc["message"] = (syncAgo >= 0 && syncAgo < 60000)
    ? "Peer reachable (RTT " + String(lastRttMs) + "ms)"
    : "Peer NOT reachable - check channel and distance";
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

void handlePostPeerSync() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (!requireStartGateForPeerCommand() || !requireEspNowForPeerCommand() || !requireConnectedPeerForPeerCommand()) return;

  const uint32_t requestStartedAt = millis();
  portENTER_CRITICAL(&peerClockLock);
  lastPeerClockAck = {};
  portEXIT_CRITICAL(&peerClockLock);

  sendSyncRequest();

  PeerClockAcknowledgement acknowledgement{};
  bool acceptable = false;
  while (true) {
    acknowledgement = peerClockAcknowledgement();
    acceptable = acknowledgement.receivedAtMs != 0 &&
      peerClockDifferenceWithinTolerance(acknowledgement.differenceMs);
    if (acceptable || millis() - requestStartedAt >= CLOCK_SYNC_ACK_TIMEOUT_MS) break;
    delay(10);
  }

  const bool initialCheckCompleted = lastSyncAtMs != 0 &&
    static_cast<int32_t>(lastSyncAtMs - requestStartedAt) >= 0;

  JsonDocument doc;
  doc["ok"] = acceptable;
  doc["message"] = acceptable
    ? "ESP-NOW clock sync confirmed within acceptable difference"
    : "ESP-NOW clock sync was sent but peer confirmation was missing or outside tolerance";
  doc["peerMac"] = config.peerMac;

  JsonObject initial = doc["initial"].to<JsonObject>();
  initial["checked"] = initialCheckCompleted;
  initial["rttMs"] = initialCheckCompleted ? lastRttMs : 0;
  initial["completedAgoMs"] = initialCheckCompleted ? (long)(millis() - lastSyncAtMs) : -1;

  JsonObject update = doc["update"].to<JsonObject>();
  update["sent"] = initialCheckCompleted;
  update["requestStartedAtMs"] = requestStartedAt;

  JsonObject confirmation = doc["confirmation"].to<JsonObject>();
  confirmation["confirmed"] = acceptable;
  confirmation["acceptable"] = acceptable;
  confirmation["acceptableDifferenceMs"] = CLOCK_SYNC_ACCEPTABLE_DIFF_MS;
  confirmation["peerMac"] = acknowledgement.receivedAtMs > 0 ? config.peerMac : "";
  confirmation["appliedOffsetMs"] = acknowledgement.appliedOffsetMs;
  confirmation["differenceMs"] = acknowledgement.differenceMs;
  confirmation["rttMs"] = acknowledgement.rttMs;
  confirmation["ackAgeMs"] = acknowledgement.receivedAtMs > 0
    ? (long)(millis() - acknowledgement.receivedAtMs) : -1;
  confirmation["timeoutMs"] = CLOCK_SYNC_ACK_TIMEOUT_MS;

  String payload;
  serializeJson(doc, payload);
  sendJson(acceptable ? 200 : 504, payload);
}

void handlePostPeerClock() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (!requireStartGateForPeerCommand() || !requireEspNowForPeerCommand()) return;
  sendSyncRequest();
  // Return last known sync data (new sync result will be available on next poll)
  JsonDocument doc;
  doc["ok"] = true;
  doc["message"] = "Clock sync request sent";
  doc["lastRttMs"] = lastRttMs;
  doc["lastSyncAgoMs"] = lastSyncAtMs > 0 ? millis() - lastSyncAtMs : -1;
  addReportedClockState(doc, "peerClockSynced", "peerClockOffset");
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

void handleGetPeerClock() {
  JsonDocument doc;
  doc["startGateMs"] = millis();
  doc["lastRttMs"] = lastRttMs;
  doc["lastSyncAgoMs"] = lastSyncAtMs > 0 ? (long)(millis() - lastSyncAtMs) : -1;
  addReportedClockState(doc, "peerClockSynced", "peerClockOffset");
  doc["role"] = gateRoleName(config.role);
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

void handlePostPeerRidersSync() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (!requireStartGateForPeerCommand() || !requireEspNowForPeerCommand()) return;

  pendingRiderSyncTotal = (uint8_t)riderStore.count();
  pendingRiderSyncChecksum = riderRosterChecksum();
  pendingRiderSyncValidated = false;
  pendingRiderSyncStartedAtMs = millis();
  lastRiderSyncAckMac = "";
  lastRiderSyncAckTotal = 0;
  lastRiderSyncAckChecksum = 0;
  lastRiderSyncAckAtMs = 0;

  broadcastRiders();

  while (!pendingRiderSyncValidated && millis() - pendingRiderSyncStartedAtMs < RIDER_SYNC_ACK_TIMEOUT_MS) {
    delay(10);
    yield();
  }

  JsonDocument doc;
  doc["ok"] = pendingRiderSyncValidated;
  doc["sent"] = true;
  doc["validated"] = pendingRiderSyncValidated;
  doc["expectedCount"] = pendingRiderSyncTotal;
  doc["expectedChecksum"] = pendingRiderSyncChecksum;
  doc["ackPeerMac"] = lastRiderSyncAckMac;
  doc["ackCount"] = lastRiderSyncAckTotal;
  doc["ackChecksum"] = lastRiderSyncAckChecksum;
  doc["ackAgeMs"] = lastRiderSyncAckAtMs > 0 ? (long)(millis() - lastRiderSyncAckAtMs) : -1;
  doc["timeoutMs"] = RIDER_SYNC_ACK_TIMEOUT_MS;
  doc["message"] = pendingRiderSyncValidated
    ? "ESP-NOW rider roster sync validated by peer"
    : "ESP-NOW rider roster sync was sent but no matching peer validation was received";
  if (config.peerMac.length() > 0) doc["peerMac"] = config.peerMac;

  String payload;
  serializeJson(doc, payload);
  sendJson(pendingRiderSyncValidated ? 200 : 504, payload);
}

void handleNfcStartListen() {
  if (server.method() != HTTP_POST) {
    server.send(405, "application/json", R"({"error":"Method not allowed"})");
    return;
  }
  if (activeRunId.length() > 0) {
    sendJsonError(409, "NFC unavailable during active run");
    return;
  }

  // Initialize NFC reader on first use (lazy init)
  if (!nfcReader.isInitialized()) {
    nfcReader.begin();
  }

  // Start listening for NFC tags for 15 seconds
  lastScannedNfcTag = "";
  if (nfcReader.isInitialized()) {
    nfcReader.startListening(15000);  // 15 second listen window
    server.send(200, "application/json", R"({"ok":true,"message":"Listening for NFC card..."})");
  } else {
    server.send(503, "application/json", R"({"error":"NFC reader not detected. Check power, SDA/SCL wiring: SDA=GPIO8, SCL=GPIO10"})");
  }
}

void handleNfcGetTag() {
  if (server.method() != HTTP_GET) {
    server.send(405, "application/json", R"({"error":"Method not allowed"})");
    return;
  }
  
  // Check for scanned tag
  String tagId;
  JsonDocument doc;
  if (nfcReader.getScannedTag(tagId)) {
    lastScannedNfcTag = tagId;
    doc["ok"] = true;
    doc["tagId"] = tagId;
  } else {
    doc["ok"] = false;
    doc["tagId"] = nullptr;
  }
  String payload;
  serializeJson(doc, payload);
  server.send(200, "application/json", payload);
}


void handleNfcDiagnostics() {
  if (activeRunId.length() > 0) {
    sendJsonError(409, "NFC unavailable during active run");
    return;
  }

  // Try to initialize NFC reader if not yet initialized
  if (!nfcReader.isInitialized()) {
    nfcReader.begin();
  }

  JsonDocument doc;
  doc["initialized"] = nfcReader.isInitialized();
  doc["message"] = nfcReader.isInitialized()
    ? "NFC reader initialized successfully"
    : "NFC reader not detected or not initialized. Check power and I2C wiring: SDA=GPIO8 (pin 5), SCL=GPIO10 (pin 4), GND, 3.3V";

  String payload;
  serializeJson(doc, payload);
  server.send(200, "application/json", payload);
}


void handleI2cScan() {
  if (activeRunId.length() > 0) {
    sendJsonError(409, "I2C scan unavailable during active run");
    return;
  }

  JsonDocument doc;
  JsonArray devices = doc["devices"].to<JsonArray>();

  for (uint8_t addr = 1; addr < 127; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      char hex[7];
      snprintf(hex, sizeof(hex), "0x%02x", addr);
      devices.add(hex);
    }
  }

  doc["message"] = devices.size() > 0
    ? "Found I2C device(s). If PN532 uses 0x24, it should be detected."
    : "No I2C devices found! Check power, GND, SDA/SCL connections.";

  String payload;
  serializeJson(doc, payload);
  server.send(200, "application/json", payload);
}


void handleGetEvents() {
  int limit = 50;
  if (server.hasArg("limit")) limit = server.arg("limit").toInt();
  if (limit < 1) limit = 1;
  if (limit > 50) limit = 50;
  sendJson(200, eventStore.getEventsJson(limit));
}

void handleGetRuns() {
  int limit = 50;
  if (server.hasArg("limit")) limit = server.arg("limit").toInt();
  if (limit < 1) limit = 1;
  if (limit > 50) limit = 50;
  sendJson(200, eventStore.getRunsJson(limit));
}

// --- /api/results: merged live queue + persisted runs ---

void handleGetResults() {
  int limit = 20;
  if (server.hasArg("limit")) limit = server.arg("limit").toInt();
  if (limit < 1) limit = 1;
  if (limit > 50) limit = 50;

  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();

  // Live queue runs (active/in-progress first)
  for (size_t i = 0; i < queue.size(); i++) {
    RunRecord* run = queue.at(i);
    if (!run) continue;
    JsonObject obj = arr.add<JsonObject>();
    obj["runId"] = run->runId;
    obj["riderId"] = run->riderId;
    obj["riderName"] = run->riderName;
    obj["status"] = runStatusName(run->status);
    obj["live"] = true;
    obj["queuedAtMs"] = run->queuedAtMs;
    obj["falseStart"] = run->runId == activeRunId && falseStartDetected;
    if (run->startTriggeredAtMs != 0) {
      obj["reactionMs"] = static_cast<int32_t>(run->startTriggeredAtMs - run->goAtMs);
      if (run->finishTriggeredAtMs != 0)
        obj["courseMs"] = run->finishTriggeredAtMs - run->startTriggeredAtMs;
    }
  }

  // Persisted runs (newest first, already JSON objects from getRunsJson)
  int persistedLimit = limit - (int)queue.size();
  if (persistedLimit > 0) {
    String persisted = eventStore.getRunsJson(persistedLimit);
    JsonDocument pdoc;
    deserializeJson(pdoc, persisted);
    JsonArray parr = pdoc.as<JsonArray>();
    for (JsonObject prun : parr) {
      // Skip duplicates (run might be in both queue and persisted)
      String pRunId = prun["runId"].as<String>();
      bool dup = false;
      for (size_t i = 0; i < queue.size(); i++) {
        RunRecord* qr = queue.at(i);
        if (qr && qr->runId == pRunId) { dup = true; break; }
      }
      if (!dup) {
        JsonObject obj = arr.add<JsonObject>();
        for (JsonPair kv : prun) obj[kv.key()] = kv.value();
        obj["live"] = false;
      }
    }
  }

  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

void handlePostResults() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (config.role != GateRole::Start) {
    sendJsonError(409, "Start gate only");
    return;
  }
  if (firmwareUpdates.blocksTiming()) {
    sendJsonError(409, "Firmware update in progress");
    return;
  }
  JsonDocument body;
  if (deserializeJson(body, server.arg("plain"))) {
    sendJsonError(400, "Invalid JSON");
    return;
  }
  String tagId = body["tagId"] | "";
  if (tagId.length() == 0) {
    sendJsonError(400, "tagId required");
    return;
  }
  startRunForRider(tagId);
  // Return current active run info
  if (activeRunId.length() > 0) {
    RunRecord* run = queue.find(activeRunId);
    if (run) {
      JsonDocument resp;
      resp["ok"] = true;
      resp["runId"] = run->runId;
      resp["riderName"] = run->riderName;
      resp["status"] = runStatusName(run->status);
      String out;
      serializeJson(resp, out);
      sendJson(200, out);
      return;
    }
  }
  sendJson(200, R"({"ok":true,"message":"Run started or re-scan cancelled previous"})");
}

void handlePostResultsStop() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  if (activeRunId.length() == 0) {
    sendJsonError(409, "No active run");
    return;
  }
  RunRecord* run = queue.find(activeRunId);
  if (run) {
    run->status = RunStatus::Cancelled;
    eventStore.logEvent("run_cancelled", activeRunId, run->riderId, millis());
    GateLog::info("RUN", "Run cancelled via API: " + activeRunId);
  }
  resetActiveRunState();
  queue.removeTerminal();
  sendJson(200, R"({"ok":true,"message":"Active run cancelled"})");
}

void handleDeleteResults() {
  if (server.method() != HTTP_DELETE) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  JsonDocument body;
  if (deserializeJson(body, server.arg("plain"))) {
    sendJsonError(400, "Invalid JSON");
    return;
  }
  if (body["all"] | false) {
    // Clear all live runs
    resetActiveRunState();
    queue.clear();
    eventStore.clearAllRuns();
    sendJson(200, R"({"ok":true,"cleared":"all"})");
    return;
  }
  String runId = body["runId"] | "";
  if (runId.length() == 0) {
    sendJsonError(400, "runId or all:true required");
    return;
  }
  // Check live queue first
  RunRecord* live = queue.find(runId);
  if (live) {
    if (live->runId == activeRunId) {
      resetActiveRunState();
    }
    queue.remove(runId);
    sendJson(200, R"({"ok":true,"source":"live"})");
    return;
  }
  // Try persisted
  if (eventStore.deleteRun(runId)) {
    sendJson(200, R"({"ok":true,"source":"persisted"})");
    return;
  }
  sendJsonError(404, "Run not found");
}

void handleGetStorage() {
  sendJson(200, eventStore.getStorageJson());
}

void handleGetSessions() {
  sendJson(200, eventStore.getSessionsJson());
}

bool storageClockReady() {
  return time(nullptr) >= static_cast<time_t>(MIN_STORAGE_UNIX_TIME);
}

bool storagePolicyReady() {
  return config.role == GateRole::Start ||
         (espNowReady && memcmp(storagePolicySource, peerMacBytes, sizeof(peerMacBytes)) == 0);
}

bool saveStoragePolicy(uint16_t days) {
  if (days == config.retentionDays) return true;
  if (!configStore.saveRetentionDays(days)) return false;
  config.retentionDays = days;
  storageCheckPending = true;
  return true;
}

bool validStorageTime(uint32_t unixTime) {
  return unixTime >= MIN_STORAGE_UNIX_TIME &&
         static_cast<uint64_t>(unixTime) <= static_cast<uint64_t>(std::numeric_limits<time_t>::max());
}

void receiveStoragePolicy() {
  StoragePolicyPacket packet{};
  if (xQueueReceive(storagePolicyQueue, &packet, 0) != pdTRUE ||
      !espNowReady || memcmp(packet.mac, peerMacBytes, sizeof(packet.mac)) != 0 ||
      packet.policy.retentionDays > MAX_RETENTION_DAYS ||
      !saveStoragePolicy(packet.policy.retentionDays)) return;

  if (!storagePolicyReady()) storageCheckPending = true;
  memcpy(storagePolicySource, packet.mac, sizeof(storagePolicySource));
  if (!storageClockReady() && validStorageTime(packet.policy.unixTime)) {
    const timeval clock = {static_cast<time_t>(packet.policy.unixTime), 0};
    if (settimeofday(&clock, nullptr) == 0) storageCheckPending = true;
  }
}

String storageConfigJson() {
  JsonDocument doc;
  doc["retentionDays"] = config.retentionDays;
  doc["clockReady"] = storageClockReady();
  doc["managedByStart"] = config.role != GateRole::Start;
  doc["retentionSynced"] = storagePolicyReady();
  String out;
  serializeJson(doc, out);
  return out;
}

void handleGetStorageConfig() {
  sendJson(200, storageConfigJson());
}

void handlePutStorageConfig() {
  if (config.role != GateRole::Start) {
    sendJsonError(403, "Change archive retention on the Start Gate");
    return;
  }
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) || !doc["retentionDays"].is<unsigned int>() ||
      doc["retentionDays"].as<unsigned int>() > MAX_RETENTION_DAYS) {
    sendJsonError(400, "retentionDays must be a whole number from 0 to 3650");
    return;
  }

  const uint16_t days = doc["retentionDays"].as<uint16_t>();
  if (!saveStoragePolicy(days)) {
    sendJsonError(500, "Could not save the retention setting");
    return;
  }
  sendStoragePolicy();
  sendJson(200, storageConfigJson());
}

void handlePutStorageClock() {
  JsonDocument doc;
  if (deserializeJson(doc, server.arg("plain")) || !doc["unixTime"].is<uint32_t>()) {
    sendJsonError(400, "unixTime must be a Unix timestamp in seconds");
    return;
  }
  const uint32_t unixTime = doc["unixTime"].as<uint32_t>();
  if (!validStorageTime(unixTime)) {
    sendJsonError(400, "unixTime is outside the supported date range");
    return;
  }

  if (!storageClockReady()) {
    const timeval clock = {static_cast<time_t>(unixTime), 0};
    if (settimeofday(&clock, nullptr) != 0) {
      sendJsonError(500, "Could not set the storage clock");
      return;
    }
    storageCheckPending = true;
    if (config.role == GateRole::Start) sendStoragePolicy();
  }
  sendJson(200, storageConfigJson());
}

void maintainStorage(unsigned long now) {
  if (config.role != GateRole::Start) receiveStoragePolicy();
  const bool connected = WiFi.status() == WL_CONNECTED && !firmwareUpdates.hasPairedWifi();
  if (connected && !stationClockRequested)
    configTime(0, 0, "pool.ntp.org", "time.google.com");
  stationClockRequested = connected;

  // Defer flash housekeeping while the start gate is timing a run.
  if (activeRunId.length() > 0 || !storageClockReady()) return;
  if (!storageCheckPending && static_cast<long>(now - nextStorageCheckMs) < 0) return;

  if (storageCheckPending) eventStore.restartExpirationScan();
  storageCheckPending = false;
  const auto unixTime = static_cast<uint32_t>(time(nullptr));
  eventStore.dateCurrentSession(unixTime);
  const bool moreArchives = storagePolicyReady() &&
      eventStore.pruneExpiredSessions(unixTime, config.retentionDays);
  nextStorageCheckMs = millis() + (moreArchives ? 500UL : STORAGE_CHECK_INTERVAL_MS);
}

bool normalizeLittleFsPath(const String& input, String& out) {
  out = input;
  out.trim();
  out.replace("\\", "/");
  if (out.length() == 0) out = "/";
  if (!out.startsWith("/")) out = "/" + out;
  while (out.indexOf("//") >= 0) out.replace("//", "/");
  if (out.indexOf("..") >= 0 || out.indexOf("/./") >= 0 || out.endsWith("/.")) return false;
  for (size_t i = 0; i < out.length(); ++i) {
    const unsigned char ch = out[i];
    if (ch < 32 || ch == 127 || ch == '"') return false;
  }
  if (out.length() > 1 && out.endsWith("/")) out.remove(out.length() - 1);
  return true;
}

String fileNameFromPath(const String& path) {
  if (path == "/") return "/";
  int slash = path.lastIndexOf('/');
  return slash >= 0 ? path.substring(slash + 1) : path;
}

String contentTypeForPath(const String& path) {
  if (path.endsWith(".json")) return "application/json; charset=utf-8";
  if (path.endsWith(".jsonl")) return "application/x-ndjson; charset=utf-8";
  if (path.endsWith(".txt") || path.endsWith(".log") || path.endsWith(".md")) return "text/plain; charset=utf-8";
  if (path.endsWith(".csv")) return "text/csv; charset=utf-8";
  return "text/plain; charset=utf-8";
}

void handleGetFiles() {
  String path;
  if (!normalizeLittleFsPath(server.arg("path"), path)) {
    sendJsonError(400, "Invalid path");
    return;
  }

  File dir = LittleFS.open(path);
  if (!dir) {
    sendJsonError(404, "Path not found");
    return;
  }
  if (!dir.isDirectory()) {
    dir.close();
    sendJsonError(400, "Path is not a directory");
    return;
  }

  JsonDocument doc;
  doc["path"] = path;
  doc["totalBytes"] = LittleFS.totalBytes();
  doc["usedBytes"] = LittleFS.usedBytes();
  JsonArray entries = doc["entries"].to<JsonArray>();

  bool isDirectory;
  String entryPath;
  while (!(entryPath = dir.getNextFileName(&isDirectory)).isEmpty()) {
    JsonObject obj = entries.add<JsonObject>();
    obj["name"] = fileNameFromPath(entryPath);
    obj["path"] = entryPath;
    obj["type"] = isDirectory ? "dir" : "file";
    obj["deletable"] = eventStore.canDeleteArchivePath(entryPath);
    if (isDirectory) {
      obj["size"] = 0;
      continue;
    }

    File file = LittleFS.open(entryPath, "r");
    if (!file) continue;
    obj["size"] = file.size();
    const time_t modifiedAt = file.getLastWrite();
    if (modifiedAt >= static_cast<time_t>(MIN_STORAGE_UNIX_TIME))
      obj["modifiedAt"] = static_cast<uint32_t>(modifiedAt);
  }
  dir.close();

  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

void handleGetFileView() {
  String path;
  if (!normalizeLittleFsPath(server.arg("path"), path)) {
    sendJsonError(400, "Invalid path");
    return;
  }

  File file = LittleFS.open(path, "r");
  if (!file) {
    sendJsonError(404, "File not found");
    return;
  }
  if (file.isDirectory()) {
    file.close();
    sendJsonError(400, "Path is a directory");
    return;
  }

  constexpr size_t kMaxFileViewBytes = 24576;
  size_t fileSize = file.size();
  bool truncated = fileSize > kMaxFileViewBytes;
  String body;
  body.reserve((truncated ? kMaxFileViewBytes : fileSize) + 1);
  size_t readBytes = 0;
  uint8_t buf[512];
  while (file.available() && readBytes < kMaxFileViewBytes) {
    size_t toRead = min((size_t)sizeof(buf), kMaxFileViewBytes - readBytes);
    size_t got = file.read(buf, toRead);
    if (got == 0) break;
    body.concat((const char*)buf, got);
    readBytes += got;
  }
  file.close();

  server.sendHeader("X-File-Size", String(fileSize));
  server.sendHeader("X-File-Truncated", truncated ? "true" : "false");
  sendNoCacheHeaders();
  server.send(200, contentTypeForPath(path), body);
}

void handleDownloadFile() {
  String path;
  if (!normalizeLittleFsPath(server.arg("path"), path)) {
    sendJsonError(400, "Invalid path");
    return;
  }
  File file = LittleFS.open(path, "r");
  if (!file || file.isDirectory()) {
    sendJsonError(404, "File not found");
    return;
  }
  server.sendHeader("Content-Disposition", "attachment; filename=\"" + fileNameFromPath(path) + "\"");
  sendNoCacheHeaders();
  server.streamFile(file, contentTypeForPath(path));
}

void handleDeleteFile() {
  String path;
  if (!server.hasArg("path") || !normalizeLittleFsPath(server.arg("path"), path)) {
    sendJsonError(400, "Invalid path");
    return;
  }
  if (!eventStore.canDeleteArchivePath(path)) {
    sendJsonError(409, "Only archived session files and folders can be deleted");
    return;
  }
  if (!LittleFS.exists(path)) {
    sendJsonError(404, "File or folder not found");
    return;
  }
  if (!eventStore.deleteArchivePath(path)) {
    sendJsonError(500, "Could not finish deleting the file or folder");
    return;
  }
  sendJson(200, R"({"ok":true})");
}

void handleGetSessionFile() {
  // URL: /api/sessions/<num>/<filename>
  // WebServer doesn't support path params, so we use query params
  if (!server.hasArg("num") || !server.hasArg("file")) {
    sendJsonError(400, "num and file query params required");
    return;
  }
  int num = server.arg("num").toInt();
  String filename = server.arg("file");

  // Only allow safe filenames
  if (filename != "events.jsonl" && filename != "runs.jsonl" &&
      filename != "manifest.json" && filename != "sync.json") {
    sendJsonError(400, "Invalid filename");
    return;
  }

  // Stream file directly from LittleFS — avoids buffering entire file in RAM
  char pathBuf[64];
  snprintf(pathBuf, sizeof(pathBuf), "/events/session-%03d/%s", num, filename.c_str());
  File f = LittleFS.open(String(pathBuf), "r");
  if (!f) {
    sendJsonError(404, "File not found");
    return;
  }

  String contentType = filename.endsWith(".json") ? "application/json" : "application/x-ndjson";
  server.streamFile(f, contentType);
  f.close();
}

void handlePostPrune() {
  if (server.method() != HTTP_POST) {
    sendJsonError(405, "Method not allowed");
    return;
  }
  eventStore.pruneOldSessions(5);
  sendJson(200, eventStore.getStorageJson());
}

void configureWebServer() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/styles.css", HTTP_GET, handleStylesCss);
  server.on("/main.js", HTTP_GET, handleMainJs);
  server.on("/docs/API.md", HTTP_GET, handleDocsApi);
  server.on("/docs/openapi.json", HTTP_GET, handleDocsOpenApiJson);
  server.on("/docs/CURL_EXAMPLES.md", HTTP_GET, handleDocsCurlExamples);
  server.on("/docs/API_STATUS.md", HTTP_GET, handleDocsApiStatus);
  server.on("/docs/API_RIDERS.md", HTTP_GET, handleDocsApiRiders);
  server.on("/docs/API_CONFIG.md", HTTP_GET, handleDocsApiConfig);
  server.on("/docs/API_WIFI.md", HTTP_GET, handleDocsApiWifi);
  server.on("/docs/API_TIME.md", HTTP_GET, handleDocsApiTime);
  server.on("/docs/API_MAC.md", HTTP_GET, handleDocsApiMac);
  server.on("/docs/USER_GUIDE.md", HTTP_GET, handleDocsUserGuide);

  // REST API endpoints
  registerGateApi(server, "/api/status", HTTP_GET, handleStatusApi);
  registerGateApi(server, "/api/config", HTTP_GET, handleGetConfig);
  registerGateApi(server, "/api/config/wifi", HTTP_PUT, handlePutConfigWifi);
  registerGateApi(server, "/api/config/storage", HTTP_GET, handleGetStorageConfig);
  registerGateApi(server, "/api/config/storage", HTTP_PUT, handlePutStorageConfig);
  registerGateApi(server, "/api/config/time", HTTP_PUT, handlePutConfigTime);
  registerGateApi(server, "/api/config/mac", HTTP_PUT, handlePutConfigMac);
  registerGateApi(server, "/api/riders", HTTP_GET, handleGetRiders);
  registerGateApi(server, "/api/riders", HTTP_POST, handlePostRiders);
  registerGateApi(server, "/api/riders", HTTP_DELETE, handleDeleteRiders);
  registerGateApi(server, "/api/ping", HTTP_POST, handlePostPing);
  registerGateApi(server, "/api/peer/ping", HTTP_POST, handlePostPeerPing);
  registerGateApi(server, "/api/peer/test", HTTP_POST, handlePostPeerTest);
  registerGateApi(server, "/api/peer/sync", HTTP_POST, handlePostPeerSync);
  registerGateApi(server, "/api/peer/clock", HTTP_POST, handlePostPeerClock);
  registerGateApi(server, "/api/peer/clock", HTTP_GET, handleGetPeerClock);

  registerGateApi(server, "/api/peer/riders/sync", HTTP_POST, handlePostPeerRidersSync);
  registerGateApi(server, "/api/reboot", HTTP_POST, handlePostReboot);
  registerGateApi(server, "/api/factory-reset", HTTP_POST, handlePostFactoryReset);

  // Event/storage endpoints
  registerGateApi(server, "/api/results", HTTP_GET, handleGetResults);
  registerGateApi(server, "/api/results", HTTP_POST, handlePostResults);
  registerGateApi(server, "/api/results/stop", HTTP_POST, handlePostResultsStop);
  registerGateApi(server, "/api/results", HTTP_DELETE, handleDeleteResults);
  registerGateApi(server, "/api/events", HTTP_GET, handleGetEvents);
  registerGateApi(server, "/api/runs", HTTP_GET, handleGetRuns);
  registerGateApi(server, "/api/storage", HTTP_GET, handleGetStorage);
  registerGateApi(server, "/api/storage/clock", HTTP_PUT, handlePutStorageClock);
  registerGateApi(server, "/api/files", HTTP_GET, handleGetFiles);
  registerGateApi(server, "/api/files", HTTP_DELETE, handleDeleteFile);
  registerGateApi(server, "/api/files/view", HTTP_GET, handleGetFileView);
  registerGateApi(server, "/api/files/download", HTTP_GET, handleDownloadFile);
  registerGateApi(server, "/api/sessions", HTTP_GET, handleGetSessions);
  registerGateApi(server, "/api/sessions/file", HTTP_GET, handleGetSessionFile);
  registerGateApi(server, "/api/storage/prune", HTTP_POST, handlePostPrune);

  // NFC endpoints
  registerGateApi(server, "/api/nfc/listen", HTTP_POST, handleNfcStartListen);
  registerGateApi(server, "/api/nfc/tag", HTTP_GET, handleNfcGetTag);
  registerGateApi(server, "/api/nfc/diagnostics", HTTP_GET, handleNfcDiagnostics);
  registerGateApi(server, "/api/i2c/scan", HTTP_GET, handleI2cScan);
  
  const char* headers[] = {"Host", "Origin", "X-MTB-Proof"};
  server.collectHeaders(headers, sizeof(headers) / sizeof(headers[0]));
  firmwareUpdates.registerRoutes(server);
  server.onNotFound([]() { sendJsonError(404, "Route not found"); });
  server.begin();
}

void handleSerialCommand(const String& rawCommand) {
  String command = rawCommand;
  command.trim();  // strips \r, \n, and leading/trailing spaces
  if (command.length() == 0) return;

  if (command.equalsIgnoreCase("api status")) {
    printApiResponse(statusJson());
    return;
  }

  if (command.equalsIgnoreCase("api config")) {
    printApiResponse(configJson(true));
    return;
  }

  if (command.startsWith("api config/wifi ")) {
    printApiResponse(updateWifiConfigFromJson(command.substring(16)));
    pendingNetworkRestart = true;
    return;
  }

  if (command.startsWith("api config/time ")) {
    printApiResponse(updateTimeConfigFromJson(command.substring(16)));
    return;
  }

  if (command.startsWith("api config/mac ")) {
    printApiResponse(updateMacConfigFromJson(command.substring(15)));
    return;
  }

  if (command.equalsIgnoreCase("api riders")) {
    printApiResponse(ridersJson());
    return;
  }

  if (command.startsWith("api riders/add ")) {
    printApiResponse(addRiderFromJson(command.substring(15)));
    return;
  }

  if (command.startsWith("api riders/delete ")) {
    printApiResponse(deleteRiderFromJson(command.substring(18)));
    return;
  }

  if (command.equalsIgnoreCase("api ping")) {
    printApiResponse(pingJson());
    return;
  }

  if (command.equalsIgnoreCase("api runs")) {
    printApiResponse(eventStore.getRunsJson(10));
    return;
  }

  if (command.equalsIgnoreCase("api storage")) {
    printApiResponse(eventStore.getStorageJson());
    return;
  }

  if (command.equalsIgnoreCase("status")) {
    printStatus();
    return;
  }

  if (command.startsWith("ota forget ")) {
    const String argument = command.substring(11);
    char* end = nullptr;
    const unsigned long gate = strtoul(argument.c_str(), &end, 10);
    const bool forgotten = argument.length() > 0 && end && *end == '\0' &&
        gate >= 2 && gate <= 12 && activeRunId.isEmpty() && firmwareUpdates.forgetGate(gate);
    GateLog::info("OTA", forgotten ? "Gate removed from the update roster"
                                    : "Run ota forget <gate number> on the idle Start Gate");
    return;
  }

  if (command.startsWith("ota trust ")) {
    const bool saved = activeRunId.isEmpty() && firmwareUpdates.trustKey(command.substring(10));
    GateLog::info("OTA", saved ? "Trusted firmware signing key saved"
                               : "Could not save the key. Use an idle gate and the package tool's public key.");
    return;
  }

  if (command.startsWith("ota pair ")) {
    const String argument = command.substring(9);
    char* end = nullptr;
    const unsigned long gate = strtoul(argument.c_str(), &end, 10);
    const String profile = argument.length() > 0 && end && *end == '\0' &&
        gate >= 2 && gate <= 12 && activeRunId.isEmpty() ? firmwareUpdates.pairWifi(gate, config) : "";
    if (profile.isEmpty()) {
      GateLog::info("OTA", "Pair from the idle Start Gate with a protected hotspot and a registered peer.");
    } else {
      GateLog::info("OTA", "Paste this private command into the peer's USB console.");
      GateLog::raw("ota join " + profile);
    }
    return;
  }

  if (command.startsWith("ota join ")) {
    const bool joined = activeRunId.isEmpty() && firmwareUpdates.joinWifi(command.substring(9), config);
    if (joined) pendingNetworkRestart = true;
    GateLog::info("OTA", joined ? "Paired Wi-Fi configured. Connecting to the Start Gate."
                               : "Pairing profile rejected. Check the gate number and configured Start Gate MAC.");
    return;
  }

  if (command.equalsIgnoreCase("ota leave")) {
    const bool left = activeRunId.isEmpty() && firmwareUpdates.leaveWifi();
    if (left) pendingNetworkRestart = true;
    GateLog::info("OTA", left ? "Paired Wi-Fi profile removed." : "Use ota leave on an idle peer gate.");
    return;
  }

  if (command.equalsIgnoreCase("sensor")) {
    GateLog::info("SENSOR", beamBlocked() ? "GPIO4: beam blocked (LOW)" : "GPIO4: beam clear (HIGH)");
    return;
  }

  if (command.startsWith("scan=")) {
    String tagId = command.substring(5);
    tagId.trim();
    if (tagId.length() > 0) {
      GateLog::info("SERIAL", "Simulated NFC scan: " + tagId);
      startRunForRider(tagId);
    } else {
      GateLog::print("Usage: scan=<tagId>");
    }
    return;
  }

  if (command.equalsIgnoreCase("wifi")) {
    printWifiStatus();
    printStatus();
    return;
  }

  if (command.equalsIgnoreCase("reboot")) {
    GateLog::print("Rebooting...");
    delay(500);
    ESP.restart();
    return;
  }

  printHelp();
}

void startRunForRider(const String& tagId) {
  if (firmwareUpdates.blocksTiming()) {
    GateLog::info("RUN", "Wait until the firmware update finishes or is paused");
    return;
  }
  RiderEntry* rider = nullptr;
  for (size_t i = 0; i < riderStore.count(); i++) {
    RiderEntry* e = riderStore.at(i);
    if (e && e->tagId == tagId) { rider = e; break; }
  }
  if (!rider) {
    GateLog::info("RUN", "Unknown tag " + tagId + " - register rider first");
    return;
  }
  if (activeRunId.length() > 0) {
    // Same rider re-scans -> stop and delete their active run immediately.
    RunRecord* activeRun = queue.find(activeRunId);
    if (activeRun && activeRun->riderId == rider->riderId) {
      const String cancelledRunId = activeRunId;
      GateLog::info("RUN", "Rider " + rider->displayName + " re-scanned - stopping and deleting run");
      eventStore.logEvent("run_cancelled", cancelledRunId, rider->riderId, millis());
      resetActiveRunState();
      queue.remove(cancelledRunId);
      return;
    }
    GateLog::info("RUN", "Run already active for another rider, ignoring scan");
    return;
  }

  RunRecord run;
  run.runId = config.deviceId + "-" + rider->riderId + "-" + String(millis());
  run.riderId = rider->riderId;
  run.riderName = rider->displayName;
  run.status = RunStatus::Queued;
  run.queuedAtMs = millis();
  run.countdownStartedAtMs = 0;
  run.goAtMs = 0;
  run.startTriggeredAtMs = 0;
  run.finishTriggeredAtMs = 0;

  if (!queue.enqueue(run)) {
    GateLog::info("RUN", "Queue full");
    return;
  }

  activeRunId = run.runId;
  lastAnnouncedSecond = -1;
  falseStartDetected = false;
  falseStartTriggeredAtMs = 0;

  eventStore.logEvent("run_created", run.runId, rider->riderId, millis());

  // Sync clocks with finish gate before countdown
  sendSyncRequest();

  playStartTune();
  GateLog::info("RUN", "Rider " + rider->displayName + " scanned");
  if (beamBlocked()) GateLog::info("RUN", "Clear the start beam to begin the countdown");
}


void timeOutRun(RunRecord& run, unsigned long now, const char* message) {
  run.status = RunStatus::TimedOut;
  GateLog::info("RUN", message);
  eventStore.logEvent("run_timed_out", run.runId, run.riderId, now);
  resetActiveRunState();
  queue.removeTerminal();
}

void handleStartGateLoop(unsigned long now, bool crossed, unsigned long crossedAt) {
  if (activeRunId.length() == 0) return;

  RunRecord* run = queue.find(activeRunId);
  if (!run) { resetActiveRunState(); return; }

  if (run->status == RunStatus::Queued) {
    if (beamBlocked()) {
      if (now - run->queuedAtMs >= START_WAIT_MS)
        timeOutRun(*run, now, "Start timed out: clear the start beam and scan again");
      return;
    }
    queue.updateStatus(run->runId, RunStatus::Countdown, now);
    lastAnnouncedSecond = config.countdownSeconds;
    eventStore.logEvent("countdown_started", run->runId, run->riderId, now);
    GateLog::info("RUN", "Countdown: " + String(config.countdownSeconds));
    return;
  }

  if (run->status == RunStatus::Countdown) {
    const unsigned long elapsed = now - run->countdownStartedAtMs;
    const bool newFalseStart = !falseStartDetected && crossed &&
      static_cast<long>(crossedAt - run->countdownStartedAtMs) >= 0;
    if (newFalseStart) {
      falseStartDetected = true;
      falseStartTriggeredAtMs = crossedAt;
    }

    if (elapsed >= static_cast<unsigned long>(config.countdownSeconds) * 1000UL) {
      const unsigned long goAtMs = buzzerTone(2000, 2000);
      queue.updateStatus(run->runId, RunStatus::AwaitingStart, goAtMs);
      if (falseStartDetected)
        queue.updateStatus(run->runId, RunStatus::OnCourse, falseStartTriggeredAtMs);
      if (newFalseStart)
        eventStore.logEvent("false_start", run->runId, run->riderId, crossedAt);
      eventStore.logEvent("go", run->runId, run->riderId, goAtMs);
      GateLog::info("RUN", falseStartDetected ? "GO! FALSE START - 5s penalty" : "GO!");
      return;
    }

    if (newFalseStart) {
      eventStore.logEvent("false_start", run->runId, run->riderId, crossedAt);
      GateLog::info("RUN", "FALSE START! Beam interrupted - 5s penalty");
    }
    const int secondsLeft = config.countdownSeconds - static_cast<int>(elapsed / 1000);
    if (secondsLeft != lastAnnouncedSecond) {
      lastAnnouncedSecond = secondsLeft;
      GateLog::info("RUN", "Countdown: " + String(secondsLeft));
      switch (secondsLeft) {
        case 10: buzzerTone(800, 500); break;
        case 5: case 4: case 3: case 2: case 1: buzzerTone(1000, 200); break;
      }
    }
    return;
  }

  if (run->status == RunStatus::AwaitingStart) {
    if (crossed && crossedAt - run->goAtMs <= START_WAIT_MS) {
      queue.updateStatus(run->runId, RunStatus::OnCourse, crossedAt);
      eventStore.logEvent("start_triggered", run->runId, run->riderId, crossedAt);
      const unsigned long reactionMs = crossedAt - run->goAtMs;
      GateLog::info("RUN", "Beam interrupted - Reaction: " + String(reactionMs / 1000.0F, 3) + "s");
    } else if (now - run->goAtMs >= START_WAIT_MS) {
      timeOutRun(*run, now, "Start timed out: no beam break after GO");
    }
    return;
  }

  if (run->status == RunStatus::OnCourse && now - run->startTriggeredAtMs > COURSE_TIMEOUT_MS) {
    timeOutRun(*run, now, "Course timed out: no finish reported");
  } else if (run->status == RunStatus::Finished || run->status == RunStatus::Cancelled) {
    resetActiveRunState(run->status != RunStatus::Finished);
    queue.removeTerminal();
  }
}

bool hasFinishCrossing = false;
unsigned long lastFinishCrossingMs;
constexpr unsigned long FINISH_COOLDOWN_MS = 5000;

void handleFinishCrossing(unsigned long crossedAt) {
  if (hasFinishCrossing && crossedAt - lastFinishCrossingMs < FINISH_COOLDOWN_MS) return;
  hasFinishCrossing = true;
  lastFinishCrossingMs = crossedAt;
  if (config.role == GateRole::Finish) queueFinishReport(crossedAt);
  buzzerTone(1500, 500);
  eventStore.logEvent("finish_sensor", "", "", crossedAt, clockOffsetMs);
  GateLog::info("FINISH", "Beam interrupted");
}

void setup() {
  GateLog::begin(115200);
  delay(250);

  GateLog::raw("");
  GateLog::raw("========================================");
  GateLog::raw("[BOOT] MTB Gate starting...");
  GateLog::raw("========================================");

  config = configStore.load();
  bootId = esp_random();
  if (bootId == 0) bootId = 1;
  finishInbox = xQueueCreateStatic(FINISH_INBOX_CAPACITY, sizeof(FinishPacket),
                                   finishInboxStorage, &finishInboxState);
  riderInbox = xQueueCreateStatic(RIDER_INBOX_CAPACITY, sizeof(RiderSyncPacket),
                                 riderInboxData, &riderInboxState);
  storagePolicyQueue = xQueueCreateStatic(1, sizeof(StoragePolicyPacket),
                                         storagePolicyQueueData, &storagePolicyQueueState);
  GateLog::setHost(config.deviceId);
  if (config.role == GateRole::Finish) loadFinishOutbox();

  firmwareUpdates.begin(config);
  esp_ota_img_states_t imageState;
  const bool pendingVerification =
    esp_ota_get_state_partition(esp_ota_get_running_partition(), &imageState) == ESP_OK &&
    imageState == ESP_OTA_IMG_PENDING_VERIFY;

  riderStore.loadAll();
  const bool storageReady = eventStore.begin(config.deviceId, config.gateNumber,
                                             gateRoleName(config.role), !pendingVerification);
  eventStore.exportRiders(riderStore);
  pinMode(BEAM_PIN, INPUT_PULLUP);
  ledcSetup(BUZZER_LEDC_CHAN, 1000, 8);
  ledcAttachPin(BUZZER_PIN, BUZZER_LEDC_CHAN);
  ledcWrite(BUZZER_LEDC_CHAN, 0);
  startWifi();
  initEspNow();
  configureWebServer();
  nfcInitAfterMs = millis() + 2000;

  GateLog::raw("========================================");
  GateLog::info("BOOT", "MTB Gate ready");
  GateLog::raw("========================================");
  printStatus();
  printWifiStatus();
  printHelp();

  beamEvents = xQueueCreateStatic(BEAM_EVENT_CAPACITY, sizeof(unsigned long), beamQueueStorage, &beamQueueState);
  beamClearedAtUs = micros();
  attachInterrupt(digitalPinToInterrupt(BEAM_PIN), captureBeamEdge, CHANGE);
  firmwareUpdates.confirmBoot(storageReady && apIp != IPAddress(0, 0, 0, 0) && beamEvents != nullptr &&
                              finishInbox != nullptr && riderInbox != nullptr && storagePolicyQueue != nullptr);
  GateLog::info("SENSOR", beamBlocked() ? "GPIO4: beam blocked (LOW)" : "GPIO4: beam clear (HIGH)");
}

void loop() {
  if (!nfcInitDone && config.role == GateRole::Start && millis() > nfcInitAfterMs) {
    nfcInitDone = true;
    nfcReader.begin();
    if (nfcReader.isInitialized()) {
      GateLog::info("NFC", "Reader initialized successfully");
    } else {
      GateLog::info("NFC", "Reader not detected - releasing I2C bus");
      Wire.end();
    }
  }

  // NFC listens while idle so rider reads and run timing stay independent.
  if (config.role == GateRole::Start && activeRunId.length() == 0) {
    nfcReader.poll();

    // Continuously scan NFC on the start gate. A tag is accepted only when it
    // newly appears so holding it in place does not start and immediately cancel.
    if (nfcReader.isInitialized()) {
      String tagId;
      if (nfcReader.readTag(tagId)) {
        const bool newPresentation = !nfcTagPresent || observedNfcTag != tagId;
        nfcTagPresent = true;
        observedNfcTag = tagId;
        if (newPresentation) {
          lastScannedNfcTag = tagId;
          GateLog::info("NFC", "Tag scanned: " + tagId);
          startRunForRider(tagId);
        }
      } else {
        nfcTagPresent = false;
        observedNfcTag = "";
      }
    }

    // Also check API-triggered listen window (for registration flow)
    String registeredTag;
    if (nfcReader.getScannedTag(registeredTag)) {
      lastScannedNfcTag = registeredTag;
    }
  }

  if (GateLog::available()) {
    handleSerialCommand(GateLog::readLine());
  }
  firmwareUpdates.tick(config.role == GateRole::Start, activeRunId.length() > 0, config);
  server.handleClient();

  if (buzzerStopAtMs > 0 && millis() >= buzzerStopAtMs) {
    buzzerOff();
  }

  if (pendingReboot) {
    pendingReboot = false;
    GateLog::info("REBOOT", "Config changed, rebooting...");
    delay(500);
    ESP.restart();
  }

  if (pendingNetworkRestart) {
    pendingNetworkRestart = false;
    delay(100);
    restartNetworking();
  }

  const unsigned long now = millis();
  // Start gate: broadcast ping every 10s for auto-discovery
  if (config.role == GateRole::Start && now - lastPingAt >= PING_INTERVAL_MS) {
    lastPingAt = now;
    sendPing();  // broadcast to FF:FF:FF:FF:FF:FF
    // Refresh the finish clock and recover queued events after the link returns.
    sendSyncRequest();
    // Riders are broadcast on add/delete/config change — no periodic sync needed
  }

  processFinishInbox();
  if (config.role != GateRole::Start && !firmwareUpdates.blocksTiming()) processRiderSyncInbox();
  const unsigned long timingNow = millis();
  unsigned long crossedAt = 0;
  const bool crossed = xQueueReceive(beamEvents, &crossedAt, 0) == pdTRUE;
  if (config.role == GateRole::Start) {
    handleStartGateLoop(timingNow, crossed, crossedAt);
  } else {
    if (crossed && !firmwareUpdates.blocksTiming()) handleFinishCrossing(crossedAt);
    if (config.role == GateRole::Finish) sendPendingFinish(timingNow);
  }
  if (!firmwareUpdates.blocksTiming()) maintainStorage(timingNow);
}
