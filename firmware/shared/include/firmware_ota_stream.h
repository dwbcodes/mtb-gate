#pragma once

#include <stddef.h>
#include <stdint.h>

namespace firmware_ota {
constexpr size_t kMaxPacketSize = 250;

struct __attribute__((packed)) Position {
  uint8_t type;
  uint32_t job;
  uint32_t offset;
};

constexpr uint32_t kChunkBytes = 240;

struct __attribute__((packed)) Chunk {
  Position position;
  uint8_t data[kChunkBytes];
};

static_assert(sizeof(Chunk) <= kMaxPacketSize, "ESP-NOW v1 frame limit");

// The stream is the signed header followed by the exact running app bytes.
inline uint32_t chunkSize(uint32_t total, uint32_t offset) {
  if (offset >= total || offset % kChunkBytes != 0) return 0;
  const uint32_t remaining = total - offset;
  return remaining < kChunkBytes ? remaining : kChunkBytes;
}
}
