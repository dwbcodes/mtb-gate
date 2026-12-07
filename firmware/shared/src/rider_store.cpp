#include "rider_store.h"
#include <ArduinoJson.h>
#include <memory>
#include <Preferences.h>

namespace {
constexpr char kRosterKey[] = "roster";
}

void RiderStore::loadAll() {
  Preferences prefs;
  if (!prefs.begin("riders", true)) return;

  const size_t stored = prefs.getBytesLength(kRosterKey);
  if (stored) {
    std::unique_ptr<char[]> data(new (std::nothrow) char[stored]);
    JsonDocument doc;
    if (!data || prefs.getBytes(kRosterKey, data.get(), stored) != stored ||
        deserializeJson(doc, data.get(), stored)) return;
    const auto roster = doc.as<JsonArrayConst>();
    if (roster.isNull() || roster.size() > kCapacity) return;
    count_ = 0;
    for (JsonObjectConst rider : roster) {
      entries_[count_++] = {rider["id"].as<String>(), rider["name"].as<String>(), rider["tag"].as<String>()};
    }
    return;
  }

  count_ = min<size_t>(prefs.getUChar("count", 0), kCapacity);
  for (size_t i = 0; i < count_; i++) {
    char keyId[32];
    char keyName[32];
    char keyTag[32];
    snprintf(keyId, sizeof(keyId), "r%u_id", (unsigned)i);
    snprintf(keyName, sizeof(keyName), "r%u_name", (unsigned)i);
    snprintf(keyTag, sizeof(keyTag), "r%u_tag", (unsigned)i);

    entries_[i].riderId = prefs.getString(keyId, "");
    entries_[i].displayName = prefs.getString(keyName, "");
    entries_[i].tagId = prefs.getString(keyTag, "");
  }

  prefs.end();
}

RiderEntry* RiderStore::findByTagId(const String& tagId) {
  for (size_t i = 0; i < count_; i++) {
    if (entries_[i].tagId == tagId) {
      return &entries_[i];
    }
  }
  return nullptr;
}

void RiderStore::save(const RiderEntry& entry) {
  // Try to find and update existing
  for (size_t i = 0; i < count_; i++) {
    if (entries_[i].tagId == entry.tagId) {
      RiderEntry previous = entries_[i];
      entries_[i] = entry;
      if (!persist(entries_, count_)) entries_[i] = previous;
      return;
    }
  }

  // Add new entry if capacity allows
  if (count_ < kCapacity) {
    entries_[count_] = entry;
    if (persist(entries_, count_ + 1)) ++count_;
  }
}

RiderEntry* RiderStore::at(size_t index) {
  if (index >= count_) {
    return nullptr;
  }
  return &entries_[index];
}

void RiderStore::clearAll() {
  if (persist(entries_, 0)) count_ = 0;
}

bool RiderStore::remove(const String& tagId) {
  for (size_t i = 0; i < count_; i++) {
    if (entries_[i].tagId == tagId) {
      const RiderEntry removed = entries_[i];
      for (size_t j = i; j < count_ - 1; j++) entries_[j] = entries_[j+1];
      if (persist(entries_, count_ - 1)) {
        --count_;
        entries_[count_] = {};
        return true;
      }
      for (size_t j = count_ - 1; j > i; --j) entries_[j] = entries_[j - 1];
      entries_[i] = removed;
      return false;
    }
  }
  return false;
}

bool RiderStore::replaceAll(const RiderEntry* entries, size_t count, bool& changed) {
  if (count > kCapacity) return false;
  changed = count != count_;
  for (size_t i = 0; !changed && i < count; i++) {
    changed = entries_[i].tagId != entries[i].tagId ||
              entries_[i].displayName != entries[i].displayName;
  }
  if (!changed) return true;
  if (!persist(entries, count)) return false;
  for (size_t i = 0; i < count; i++) entries_[i] = entries[i];
  count_ = count;
  return true;
}

bool RiderStore::persist(const RiderEntry* entries, size_t count) {
  JsonDocument doc;
  auto roster = doc.to<JsonArray>();
  for (size_t i = 0; i < count; ++i) {
    auto rider = roster.add<JsonObject>();
    rider["id"] = entries[i].riderId;
    rider["name"] = entries[i].displayName;
    rider["tag"] = entries[i].tagId;
  }
  if (doc.overflowed()) return false;
  const size_t size = measureJson(doc);
  String encoded;
  if (!encoded.reserve(size) || serializeJson(doc, encoded) != size) return false;

  Preferences prefs;
  if (!prefs.begin("riders", false) || prefs.putBytes(kRosterKey, encoded.c_str(), size) != size) return false;
  const size_t legacyCount = min<size_t>(prefs.getUChar("count", 0), kCapacity);
  for (size_t i = 0; i < legacyCount; ++i) {
    char keyId[32];
    char keyName[32];
    char keyTag[32];
    snprintf(keyId, sizeof(keyId), "r%u_id", (unsigned)i);
    snprintf(keyName, sizeof(keyName), "r%u_name", (unsigned)i);
    snprintf(keyTag, sizeof(keyTag), "r%u_tag", (unsigned)i);

    prefs.remove(keyId);
    prefs.remove(keyName);
    prefs.remove(keyTag);
  }
  if (prefs.isKey("count")) prefs.remove("count");
  return true;
}
