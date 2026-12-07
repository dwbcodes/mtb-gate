#pragma once

#include <stdint.h>

namespace gate_network {
// Inputs and result use host byte order. Zero means the offset is unavailable.
inline uint32_t hostAddress(uint32_t gateway, uint32_t mask, uint32_t host) {
  const uint32_t hostMask = ~mask;
  if (gateway == 0 || mask == 0 || (hostMask & (hostMask + 1)) != 0 ||
      host == 0 || host >= hostMask || (gateway & hostMask) == 0 ||
      (gateway & hostMask) == hostMask || (gateway & hostMask) == host) return 0;
  return (gateway & mask) | host;
}
}
