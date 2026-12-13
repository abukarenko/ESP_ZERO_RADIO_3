#include "../src/StreamReserve.h"
#include <cassert>
#include <cstdio>

int main() {
  constexpr size_t large = 512 * 1024;
  StreamReserve s;
  assert(!s.canPlay(0,large,320,0));
  assert(!s.canPlay(79999,large,320,9000));
  assert(s.canPlay(80000,large,320,9010));
  assert(s.canPlay(32,large,320,9500));
  assert(!s.canPlay(0,large,320,9501));
  assert(!s.canPlay(0,large,320,9700));
  assert(s.underruns==1);
  assert(!s.canPlay(119999,large,320,9800));
  assert(s.canPlay(120000,large,320,9810));
  s = {};
  assert(!s.canPlay(49151,65536,320,0));
  assert(s.canPlay(49152,65536,320,1));
  s = {};
  assert(!s.canPlay(32,large,0,UINT32_MAX-2000));
  assert(s.canPlay(32,large,0,1999));
  s = {};
  assert(s.canPlay(32000,large,128,1));
  puts("Stream reserve tests passed");
}
