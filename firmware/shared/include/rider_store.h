#pragma once

#include <Arduino.h>

struct RiderEntry {
  String riderId;
  String displayName;
  String tagId;
};

// NVS-backed rider roster, keyed by tagId. A single committed snapshot
// replaces the roster after every edit or complete peer sync.
class RiderStore {
public:
  static constexpr size_t kCapacity = 32;

  void loadAll();
  RiderEntry* findByTagId(const String& tagId);
  void save(const RiderEntry& entry);
  bool remove(const String& tagId);
  bool replaceAll(const RiderEntry* entries, size_t count, bool& changed);

  void clearAll();
  size_t count() const { return count_; }
  RiderEntry* at(size_t index);

private:
  RiderEntry entries_[kCapacity];
  size_t count_ = 0;

  static bool persist(const RiderEntry* entries, size_t count);
};
