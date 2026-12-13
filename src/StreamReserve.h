#pragma once
#include <stdint.h>
#include <stddef.h>

// Owned by the decoder task. Start the timeout on the first incoming bytes.
struct StreamReserve {
  bool waiting = true;
  bool timed = false;
  uint32_t since = 0;
  uint32_t underruns = 0;

  bool canPlay(size_t bytes, size_t capacity, uint16_t kbps, uint32_t now) {
    if (!waiting) {
      if (bytes) return true;
      ++underruns;
      waiting = true;
      timed = false;
    }
    if (!bytes) return false;
    if (!timed) {
      timed = true;
      since = now;
    }
    const uint32_t rate = kbps ? kbps : 128;
    const size_t wanted = rate * 125U * (underruns ? 3U : 2U);
    const size_t limit = capacity * 3 / 4;
    if (bytes < (wanted < limit ? wanted : limit) && now - since < 4000) return false;
    waiting = false;
    return true;
  }
};
