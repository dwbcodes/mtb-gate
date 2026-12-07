#include "event_store.h"
#include "rider_store.h"
#include "gate_log.h"
#include "storage_retention.h"
#include <ctime>
#include <WiFi.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <ArduinoJson.h>

static constexpr const char* kNvsNamespace = "mtb-gate";
static constexpr const char* kSeqKey = "evtSeq";
static constexpr const char* kSessionKey = "sessNum";
static constexpr uint32_t SEQ_PERSIST_INTERVAL = 10;

namespace {
constexpr size_t kMaxJsonlLineBytes = 32 * 1024;
constexpr size_t kMaxHistoryBytes = 48 * 1024;

enum class LineResult { Record, End, TooLong, ReadError };

class JsonlReader {
public:
  explicit JsonlReader(File& file) : file_(file), size_(file.size()), position_(file.position()) {}

  size_t position() const { return position_; }

  LineResult next(String& line) {
    line = "";
    if (position_ == size_) return LineResult::End;
    bool tooLong = false;
    while (position_ < size_) {
      if (cursor_ == buffered_) {
        const size_t count = min(sizeof(buffer_), size_ - position_);
        if (file_.read(buffer_, count) != count) return LineResult::ReadError;
        cursor_ = 0;
        buffered_ = count;
      }
      const auto* nextByte = buffer_ + cursor_;
      const auto* newline = static_cast<const uint8_t*>(memchr(nextByte, '\n', buffered_ - cursor_));
      const size_t length = newline ? newline - nextByte + 1 : buffered_ - cursor_;
      if (!tooLong) {
        tooLong = line.length() + length > kMaxJsonlLineBytes;
        if (!tooLong && !line.concat(reinterpret_cast<const char*>(nextByte), length))
          return LineResult::ReadError;
      }
      cursor_ += length;
      position_ += length;
      if (newline) break;
    }
    return tooLong ? LineResult::TooLong : LineResult::Record;
  }

private:
  File& file_;
  const size_t size_;
  size_t position_;
  uint8_t buffer_[512];
  size_t cursor_ = 0;
  size_t buffered_ = 0;
};

int appendRecentLines(const String& path, int limit, bool newestFirst, String& output, bool& complete) {
  File file = LittleFS.open(path, "r");
  if (!file) {
    if (LittleFS.exists(path)) complete = false;
    return 0;
  }
  if (file.size() == 0) return 0;

  // Keep file positions instead of both a whole-file copy and a ring of strings.
  struct RecordLocation { size_t offset; size_t length; };
  RecordLocation locations[50];
  int total = 0;
  String line;
  JsonlReader reader(file);
  while (true) {
    const auto offset = reader.position();
    const auto status = reader.next(line);
    if (status == LineResult::End) break;
    if (status == LineResult::ReadError) {
      complete = false;
      break;
    }
    if (status == LineResult::TooLong) continue;
    line.trim();
    if (!line.isEmpty()) locations[total++ % limit] = {offset, line.length()};
  }

  int appended = 0;
  int count = min(total, limit);
  if (!newestFirst) {
    // Select the newest records that fit before returning them in time order.
    size_t available = kMaxHistoryBytes - output.length() - 1;
    int kept = 0;
    for (; kept < count; ++kept) {
      const size_t needed = locations[(total - 1 - kept) % limit].length + 1;
      if (needed > available) break;
      available -= needed;
    }
    count = kept;
  }
  for (int i = 0; i < count; ++i) {
    const int index = newestFirst ? total - 1 - i : total - count + i;
    if (!file.seek(locations[index % limit].offset)) {
      complete = false;
      break;
    }
    JsonlReader selected(file);
    if (selected.next(line) != LineResult::Record) {
      complete = false;
      break;
    }
    line.trim();
    JsonDocument doc;
    if (deserializeJson(doc, line) || !doc.is<JsonObject>()) continue;
    if (output.length() + line.length() + 2 > kMaxHistoryBytes) break;
    if (!output.reserve(output.length() + line.length() + 2)) {
      complete = false;
      break;
    }
    if (output.length() > 1) output += ',';
    output += line;
    ++appended;
  }
  return appended;
}
}

bool EventStore::begin(const String& deviceId, uint8_t gateNumber, const String& role, bool formatIfMissing) {
  deviceId_ = deviceId;

  // Extract last 4 hex of MAC for eventId prefix
  String mac = WiFi.macAddress();  // "AA:BB:CC:DD:EE:FF"
  mac.replace(":", "");
  mac4_ = mac.substring(mac.length() - 4);
  mac4_.toLowerCase();

  if (!LittleFS.begin(formatIfMissing)) {
    GateLog::info("EVENTS", "LittleFS mount failed");
    return false;
  }
  mounted_ = true;
  GateLog::info("EVENTS", "LittleFS mounted");

  // Load and bump session number
  {
    Preferences prefs;
    prefs.begin(kNvsNamespace, false);
    sessionNum_ = prefs.getUShort(kSessionKey, 0) + 1;
    prefs.putUShort(kSessionKey, sessionNum_);
    prefs.end();
  }

  // Load and gap-protect sequence counter
  seq_ = loadAndBumpSeq();
  seqAtLastPersist_ = seq_;

  // Create session directory
  char dirBuf[32];
  snprintf(dirBuf, sizeof(dirBuf), "/events/session-%03d", sessionNum_);
  sessionDir_ = String(dirBuf);

  LittleFS.mkdir("/events");
  LittleFS.mkdir(sessionDir_);
  cachedSessionCount_ = -1;  // new session dir added, invalidate cache
  invalidateRunsCache();

  writeManifest(gateNumber, role);
  writeSyncJson();

  // Create empty JSONL files for current session so reads don't error
  for (const char* name : {"/events.jsonl", "/runs.jsonl"}) {
    File f = LittleFS.open(sessionDir_ + name, "w");
    if (f) f.close();
  }

  // Auto-prune if low on space
  size_t totalBytes = LittleFS.totalBytes();
  size_t usedBytes = LittleFS.usedBytes();
  if (formatIfMissing && totalBytes > 0 && usedBytes > totalBytes * 80 / 100) {
    GateLog::info("EVENTS", "Low space, pruning old sessions");
    pruneOldSessions(5);
  }

  GateLog::info("EVENTS", "Session " + String(sessionNum_) + " started, seq=" + String(seq_));
  return true;
}

uint32_t EventStore::loadAndBumpSeq() {
  Preferences prefs;
  prefs.begin(kNvsNamespace, false);
  uint32_t stored = prefs.getULong(kSeqKey, 0);
  // Gap safety: skip ahead by persist interval to cover any unpersisted events from crash
  uint32_t next = stored + SEQ_PERSIST_INTERVAL;
  prefs.putULong(kSeqKey, next);
  prefs.end();
  return next;
}

void EventStore::persistSeq() {
  if (seq_ - seqAtLastPersist_ >= SEQ_PERSIST_INTERVAL) {
    Preferences prefs;
    prefs.begin(kNvsNamespace, false);
    prefs.putULong(kSeqKey, seq_);
    prefs.end();
    seqAtLastPersist_ = seq_;
  }
}

String EventStore::nextEventId() {
  seq_++;
  persistSeq();
  return "gate-" + mac4_ + "-" + String(seq_);
}

bool EventStore::appendJsonl(const String& path, const String& line) {
  if (!mounted_) return false;
  File f = LittleFS.open(path, "a");
  if (!f) {
    GateLog::info("EVENTS", "Failed to open " + path);
    return false;
  }
  const bool written = f.println(line) == line.length() + 2;
  f.close();
  if (!written) GateLog::info("EVENTS", "Incomplete write to " + path);
  return written;
}

void EventStore::writeManifest(uint8_t gateNumber, const String& role) {
  JsonDocument doc;
  doc["deviceId"] = deviceId_;
  doc["gateNumber"] = gateNumber;
  doc["role"] = role;
  doc["sessionNum"] = sessionNum_;
  doc["startedAtMs"] = millis();
  doc["startSeq"] = seq_;

  String payload;
  serializeJson(doc, payload);

  File f = LittleFS.open(sessionDir_ + "/manifest.json", "w");
  if (f) {
    f.print(payload);
    f.close();
  }
}

void EventStore::writeSyncJson() {
  File f = LittleFS.open(sessionDir_ + "/sync.json", "w");
  if (f) {
    f.print(R"({"status":"pending"})");
    f.close();
  }
}

void EventStore::logEvent(const String& type, const String& runId,
                          const String& riderId, unsigned long localMs,
                          long clockOffsetMs) {
  if (!mounted_) return;

  const uint32_t nextSeq = seq_ + 1;  // capture before nextEventId() increments seq_
  JsonDocument doc;
  doc["seq"] = nextSeq;
  doc["eventId"] = nextEventId();
  doc["type"] = type;
  if (runId.length() > 0) doc["runId"] = runId;
  if (riderId.length() > 0) doc["riderId"] = riderId;
  doc["localMs"] = localMs > 0 ? localMs : millis();
  if (clockOffsetMs != 0) doc["clockOffsetMs"] = clockOffsetMs;

  String line;
  serializeJson(doc, line);
  appendJsonl(sessionDir_ + "/events.jsonl", line);
}

bool EventStore::logRunSummary(const RunRecord& run, bool hadFalseStart) {
  if (!mounted_) return false;

  JsonDocument doc;
  doc["runId"] = run.runId;
  doc["riderId"] = run.riderId;
  doc["riderName"] = run.riderName;

  doc["reactionMs"] = static_cast<int32_t>(run.startTriggeredAtMs - run.goAtMs);
  doc["courseMs"] = run.finishTriggeredAtMs - run.startTriggeredAtMs;

  doc["falseStart"] = hadFalseStart;
  doc["queuedAtMs"] = run.queuedAtMs;
  doc["completedAtMs"] = run.finishTriggeredAtMs;

  String line;
  serializeJson(doc, line);
  invalidateRunsCache();
  return appendJsonl(sessionDir_ + "/runs.jsonl", line);
}

void EventStore::exportRiders(RiderStore& store) {
  if (!mounted_) return;

  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();
  for (size_t i = 0; i < store.count(); i++) {
    RiderEntry* entry = store.at(i);
    if (entry) {
      JsonObject rider = arr.add<JsonObject>();
      rider["riderId"] = entry->riderId;
      rider["displayName"] = entry->displayName;
      rider["tagId"] = entry->tagId;
    }
  }

  String payload;
  serializeJson(doc, payload);

  File f = LittleFS.open("/riders.json", "w");
  if (f) {
    f.print(payload);
    f.close();
  }
}

String EventStore::getEventsJson(int limit) {
  if (!mounted_) return "[]";
  String result = "[";
  bool complete = true;
  appendRecentLines(sessionDir_ + "/events.jsonl", constrain(limit, 1, 50), false, result, complete);
  result += ']';
  return result;
}

int EventStore::listSessions(int* out, int max, bool descending) {
  // Rebuild cache if stale
  if (cachedSessionCount_ < 0) {
    cachedSessionCount_ = 0;
    File eventsDir = LittleFS.open("/events");
    if (eventsDir && eventsDir.isDirectory()) {
      File entry = eventsDir.openNextFile();
      while (entry && cachedSessionCount_ < 100) {
        if (entry.isDirectory()) {
          String name = String(entry.name());
          int dashIdx = name.lastIndexOf('-');
          if (dashIdx >= 0)
            cachedSessions_[cachedSessionCount_++] = name.substring(dashIdx + 1).toInt();
        }
        entry = eventsDir.openNextFile();
      }
    }
    // Sort descending (newest first) as the default cached order
    for (int i = 0; i < cachedSessionCount_ - 1; i++)
      for (int j = i + 1; j < cachedSessionCount_; j++)
        if (cachedSessions_[j] > cachedSessions_[i]) {
          int tmp = cachedSessions_[i];
          cachedSessions_[i] = cachedSessions_[j];
          cachedSessions_[j] = tmp;
        }
  }

  int count = cachedSessionCount_ < max ? cachedSessionCount_ : max;
  if (descending) {
    // Cache is already descending
    for (int i = 0; i < count; i++) out[i] = cachedSessions_[i];
  } else {
    // Copy in reverse for ascending
    for (int i = 0; i < count; i++) out[i] = cachedSessions_[cachedSessionCount_ - 1 - i];
  }
  return count;
}

String EventStore::getRunsJson(int limit) {
  if (!mounted_) return "[]";
  limit = constrain(limit, 1, 50);
  if (limit == cachedRunsLimit_) return cachedRunsJson_;

  String result = "[";
  int sessions[100];
  const int sessionCount = listSessions(sessions, 100, true);
  int remaining = limit;
  bool complete = true;
  for (int i = 0; i < sessionCount && remaining > 0; ++i) {
    char path[64];
    snprintf(path, sizeof(path), "/events/session-%03d/runs.jsonl", sessions[i]);
    remaining -= appendRecentLines(path, remaining, true, result, complete);
  }
  result += ']';
  if (complete && cachedRunsJson_.reserve(result.length())) {
    cachedRunsJson_ = result;
    cachedRunsLimit_ = limit;
  }
  return result;
}

String EventStore::getStorageJson() {
  JsonDocument doc;
  if (mounted_) {
    doc["totalBytes"] = LittleFS.totalBytes();
    doc["usedBytes"] = LittleFS.usedBytes();
    doc["freeBytes"] = LittleFS.totalBytes() - LittleFS.usedBytes();
    doc["currentSession"] = sessionNum_;
  } else {
    doc["error"] = "LittleFS not mounted";
  }

  String payload;
  serializeJson(doc, payload);
  return payload;
}

String EventStore::getSessionsJson() {
  if (!mounted_) return "[]";

  JsonDocument doc;
  JsonArray arr = doc.to<JsonArray>();

  File eventsDir = LittleFS.open("/events");
  if (!eventsDir || !eventsDir.isDirectory()) {
    String payload;
    serializeJson(doc, payload);
    return payload;
  }

  File entry = eventsDir.openNextFile();
  while (entry) {
    if (entry.isDirectory()) {
      String name = String(entry.name());
      // Parse session number from directory name "session-NNN"
      int dashIdx = name.lastIndexOf('-');
      if (dashIdx >= 0) {
        int num = name.substring(dashIdx + 1).toInt();
        JsonObject sess = arr.add<JsonObject>();
        sess["sessionNum"] = num;
        sess["dir"] = "/events/" + name;

        // Read manifest if exists
        String manifestPath = "/events/" + name + "/manifest.json";
        File mf = LittleFS.open(manifestPath, "r");
        if (mf) {
          JsonDocument mdoc;
          deserializeJson(mdoc, mf);
          mf.close();
          sess["manifest"] = mdoc;
        }

        // Read sync status if exists
        String syncPath = "/events/" + name + "/sync.json";
        File sf = LittleFS.open(syncPath, "r");
        if (sf) {
          JsonDocument sdoc;
          deserializeJson(sdoc, sf);
          sf.close();
          sess["sync"] = sdoc;
        }
      }
    }
    entry = eventsDir.openNextFile();
  }

  String payload;
  serializeJson(doc, payload);
  return payload;
}


bool EventStore::canDeleteArchivePath(const String& path) const {
  if (!mounted_) return false;
  constexpr char prefix[] = "/events/session-";
  if (!path.startsWith(prefix)) return false;

  const int nameStart = sizeof(prefix) - 1;
  int childSlash = path.indexOf('/', nameStart);
  if (childSlash < 0) childSlash = path.length();
  const String sessionPath = path.substring(0, childSlash);
  if (sessionPath == sessionDir_ || childSlash - nameStart < 3 || childSlash - nameStart > 5) return false;

  unsigned int number = 0;
  for (int i = nameStart; i < childSlash; ++i) {
    const char digit = path[i];
    if (digit < '0' || digit > '9') return false;
    number = number * 10 + (digit - '0');
  }
  if (number > UINT16_MAX) return false;
  char canonical[32];
  snprintf(canonical, sizeof(canonical), "/events/session-%03u", number);
  if (sessionPath != canonical) return false;

  if (childSlash == static_cast<int>(path.length())) return true;
  const String name = path.substring(childSlash + 1);
  return name == "events.jsonl" || name == "runs.jsonl" ||
         name == "manifest.json" || name == "sync.json";
}

bool EventStore::deleteArchivePath(const String& path) {
  if (!canDeleteArchivePath(path)) return false;
  File entry = LittleFS.open(path);
  if (!entry) return false;
  const bool isDir = entry.isDirectory();
  const bool isSession = path.indexOf('/', sizeof("/events/session-") - 1) < 0;
  if (isDir != isSession) return false;
  invalidateRunsCache();

  if (!isDir) {
    entry.close();
    return LittleFS.remove(path);
  }

  // Read each name before removing it, then reopen the directory to avoid
  // invalidating its iterator. Delete direct files only in managed sessions.
  while (File child = entry.openNextFile()) {
    const String childPath = path + "/" + child.name();
    if (child.isDirectory()) return false;
    child.close();
    entry.close();
    if (!LittleFS.remove(childPath)) return false;
    entry = LittleFS.open(path);
    if (!entry) return false;
  }
  entry.close();
  if (!LittleFS.rmdir(path)) return false;
  cachedSessionCount_ = -1;
  return true;
}

uint32_t EventStore::sessionModifiedAt(const String& path) {
  File session = LittleFS.open(path);
  if (!session || !session.isDirectory()) return 0;
  uint32_t latest = 0;
  while (File file = session.openNextFile()) {
    if (file.isDirectory()) continue;
    const time_t modified = file.getLastWrite();
    if (modified >= static_cast<time_t>(MIN_STORAGE_UNIX_TIME) && static_cast<uint32_t>(modified) > latest)
      latest = modified;
  }
  return latest;
}

void EventStore::dateCurrentSession(uint32_t now) {
  if (!mounted_ || currentSessionDated_ || now < MIN_STORAGE_UNIX_TIME) return;

  // The manifest was created before the clock was available. Updating it once
  // gives this boot's session a reliable date even if there are no later runs.
  const String path = sessionDir_ + "/manifest.json";
  File manifest = LittleFS.open(path, "r");
  JsonDocument doc;
  if (!manifest || deserializeJson(doc, manifest)) return;
  manifest.close();

  doc["clockSetAtUnix"] = now;
  const String temporary = path + ".tmp";
  File dated = LittleFS.open(temporary, "w");
  if (!dated) return;
  const bool written = serializeJson(doc, dated) == measureJson(doc);
  dated.close();
  if (written && LittleFS.rename(temporary, path)) {
    currentSessionDated_ = true;
  } else {
    LittleFS.remove(temporary);
  }
}

bool EventStore::pruneExpiredSessions(uint32_t now, uint16_t days) {
  if (!mounted_ || days == 0 || now < MIN_STORAGE_UNIX_TIME) return false;
  File root = LittleFS.open("/events");
  if (!root || !root.isDirectory()) return false;

  // Select a small batch in filename order without opening every archive.
  constexpr size_t batchSize = 4;
  String candidates[batchSize + 1];
  bool isDir;
  String path;
  while (!(path = root.getNextFileName(&isDir)).isEmpty()) {
    if (!isDir || path <= expirationCursor_ || !canDeleteArchivePath(path)) continue;
    for (auto& candidate : candidates) {
      if (candidate.isEmpty() || path < candidate) std::swap(path, candidate);
      if (path.isEmpty()) break;
    }
  }
  root.close();

  for (size_t i = 0; i < batchSize && !candidates[i].isEmpty(); ++i) {
    const String& candidate = candidates[i];
    if (archivedSessionExpired(sessionModifiedAt(candidate), now, days) &&
        deleteArchivePath(candidate)) {
      GateLog::info("EVENTS", "Expired " + candidate);
    }
  }

  const bool more = !candidates[batchSize].isEmpty();
  expirationCursor_ = more ? candidates[batchSize - 1] : "";
  return more;
}

void EventStore::pruneOldSessions(size_t keepCount) {
  if (!mounted_) return;

  int sessions[100];
  const int count = listSessions(sessions, 100, false);
  if (static_cast<size_t>(count) <= keepCount) return;
  const int toDelete = count - static_cast<int>(keepCount);
  for (int i = 0; i < toDelete; ++i) {
    char dir[32];
    snprintf(dir, sizeof(dir), "/events/session-%03d", sessions[i]);
    if (deleteArchivePath(dir)) GateLog::info("EVENTS", "Pruned session " + String(sessions[i]));
  }
}

void EventStore::clearAllRuns() {
  if (!mounted_) return;
  File eventsDir = LittleFS.open("/events");
  if (!eventsDir || !eventsDir.isDirectory()) return;
  invalidateRunsCache();
  File entry = eventsDir.openNextFile();
  while (entry) {
    if (entry.isDirectory()) {
      String path = String("/events/") + entry.name() + "/runs.jsonl";
      File f = LittleFS.open(path, "w");
      if (f) f.close();
    }
    entry = eventsDir.openNextFile();
  }
  GateLog::info("EVENTS", "Cleared all runs");
}

bool EventStore::deleteRun(const String& runId) {
  if (!mounted_ || runId.isEmpty()) return false;

  int sessions[100];
  const int sessionCount = listSessions(sessions, 100, true);
  for (int i = 0; i < sessionCount; ++i) {
    char path[64];
    snprintf(path, sizeof(path), "/events/session-%03d/runs.jsonl", sessions[i]);
    File original = LittleFS.open(path, "r");
    if (!original || original.size() == 0) continue;

    String line;
    bool found = false;
    {
      JsonlReader scan(original);
      while (true) {
        const auto status = scan.next(line);
        if (status == LineResult::End) break;
        if (status == LineResult::ReadError) return false;
        if (status != LineResult::Record) continue;
        JsonDocument doc;
        if (!deserializeJson(doc, line) && doc["runId"].as<String>() == runId) {
          found = true;
          break;
        }
      }
    }
    if (!found) continue;
    if (!original.seek(0)) return false;

    const String temporary = String(path) + ".tmp";
    File replacement = LittleFS.open(temporary, "w");
    if (!replacement) return false;

    JsonlReader reader(original);
    size_t written = 0;
    bool complete = false;
    while (true) {
      const auto status = reader.next(line);
      if (status == LineResult::End) {
        complete = true;
        break;
      }
      if (status != LineResult::Record) break;

      JsonDocument doc;
      if (!deserializeJson(doc, line) && doc["runId"].as<String>() == runId) {
        continue;
      }
      if (replacement.write(reinterpret_cast<const uint8_t*>(line.c_str()), line.length()) != line.length()) break;
      written += line.length();
    }
    original.close();
    replacement.close();

    if (complete) {
      File check = LittleFS.open(temporary, "r");
      const bool stored = check && check.size() == written;
      check.close();
      if (stored && LittleFS.rename(temporary, path)) {
        invalidateRunsCache();
        GateLog::info("EVENTS", "Deleted run " + runId);
        return true;
      }
    }
    LittleFS.remove(temporary);
    return false;
  }
  return false;
}
