#include "../src/DecoderGuard.h"
#include <cassert>
#include <cstdio>

int main() {
  DecoderGuard g;
  g.start(0, 0);
  assert(!g.drained(3000, 120000, 320)); // Normal 40 kB/s, input stalled.
  assert(!g.drained(3000, 184000, 0));
  assert(!g.drained(250, 60000, 128));
  assert(!g.suspect);

  // The observed decoder consumed 189792 bytes in 3140 ms at 320 kbps.
  g.start(5000, 3612235);
  assert(!g.drained(8140, 3802027, 320));
  assert(g.suspect);
  g.start(11140, 3802027);
  assert(g.drained(14280, 3991819, 320));
  g.recovered(14280);
  assert(!g.allowed(74279));
  assert(g.allowed(74280));

  g.start(75000, 0);
  assert(!g.drained(76000, 60000, 128));
  g.start(110000, 60000);
  assert(!g.drained(111000, 120000, 128)); // Previous incident expired.
  g.start(112000, 120000);
  assert(!g.drained(113000, 136000, 128));
  assert(!g.suspect);

  g.start(UINT32_MAX-999, UINT32_MAX-15999);
  assert(!g.drained(0, 0, 128));
  assert(!g.suspect);
  g.recovered(UINT32_MAX-1000);
  assert(!g.allowed(500));
  assert(g.allowed(59000));
  puts("Decoder guard tests passed");
}
