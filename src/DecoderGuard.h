#pragma once
#include <stdint.h>

// Owned by the VS1053 task. Measure feeding time, excluding network priming.
struct DecoderGuard {
  uint32_t started = 0, baseline = 0, suspectAt = 0, recoveredAt = 0;
  bool suspect = false, cooling = false;

  void start(uint32_t now, uint32_t bytes) {
    started = now;
    baseline = bytes;
  }

  bool drained(uint32_t now, uint32_t bytes, uint16_t kbps) {
    const uint32_t elapsed = now - started;
    const uint32_t sent = bytes - baseline;
    // Ignore short bursts, unknown rates and ordinary network starvation.
    const bool fast = kbps && elapsed >= 500 &&
        uint64_t(sent) * 800 > uint64_t(kbps) * 130 * (uint64_t(elapsed) + 100);
    if (!fast) {
      suspect = false;
      return false;
    }
    bool repeated = suspect && now - suspectAt <= 30000;
    suspect = true;
    suspectAt = now;
    return repeated && allowed(now);
  }

  bool allowed(uint32_t now) {
    if (cooling && now - recoveredAt >= 60000) cooling = false;
    return !cooling;
  }

  void recovered(uint32_t now) {
    suspect = false;
    cooling = true;
    recoveredAt = now;
  }
};
