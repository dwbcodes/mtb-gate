#pragma once

#include <cstdint>

constexpr uint32_t START_WAIT_MS = 15000;
constexpr uint32_t COURSE_TIMEOUT_MS = 5 * 60 * 1000;
constexpr uint32_t FINISH_CLOCK_TOLERANCE_MS = 25;
constexpr int32_t CLOCK_SYNC_ACCEPTABLE_DIFF_MS = 25;
constexpr uint32_t CLOCK_SYNC_MAX_AGE_MS = 60000;

constexpr bool peerClockDifferenceWithinTolerance(int32_t differenceMs) {
  return differenceMs >= -CLOCK_SYNC_ACCEPTABLE_DIFF_MS &&
    differenceMs <= CLOCK_SYNC_ACCEPTABLE_DIFF_MS;
}

constexpr bool peerClockAcknowledgementIsCurrent(uint32_t now, uint32_t receivedAt,
                                                 int32_t differenceMs) {
  return receivedAt != 0 && now - receivedAt < CLOCK_SYNC_MAX_AGE_MS &&
    peerClockDifferenceWithinTolerance(differenceMs);
}

inline int32_t finishClockOffset(uint32_t requestSentAt, uint32_t responseReceivedAt,
                                 uint32_t peerReceivedAt) {
  const uint32_t midpoint = requestSentAt + (responseReceivedAt - requestSentAt) / 2;
  return static_cast<int32_t>(midpoint - peerReceivedAt);
}

inline bool finishTimeInCourse(uint32_t crossing, uint32_t start) {
  return crossing - start <= COURSE_TIMEOUT_MS;
}

inline bool finishTimeAheadOfReceiver(uint32_t crossing, uint32_t receivedAt) {
  return static_cast<int32_t>(crossing - receivedAt) > static_cast<int32_t>(FINISH_CLOCK_TOLERANCE_MS);
}
