#pragma once

#include <cstdint>

constexpr uint16_t MAX_RETENTION_DAYS = 3650;
constexpr uint32_t MIN_STORAGE_UNIX_TIME = 1704067200;  // 2024-01-01 UTC
constexpr uint32_t SECONDS_PER_DAY = 86400;

inline bool archivedSessionExpired(uint32_t modifiedAt, uint32_t now, uint16_t days) {
  return days > 0 && days <= MAX_RETENTION_DAYS && modifiedAt >= MIN_STORAGE_UNIX_TIME &&
         modifiedAt <= now && now - modifiedAt >= uint32_t(days) * SECONDS_PER_DAY;
}
