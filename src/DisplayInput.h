#pragma once

#include <cstring>
#include <cstdint>

namespace displayInput {
struct Input { int id, value; };

inline bool parse(const char *line, Input &out) {
  // The display appends touch coordinates after the action or slider value.
  if (!strncmp(line, "EV|BT|", 6) &&
      ((line[6] == '1' && line[7] >= '0' && line[7] <= '4') ||
       (line[6] == '3' && line[7] >= '0' && line[7] <= '9') ||
       (line[6] == '4' && line[7] == '3')) &&
      !strncmp(line + 8, "|CLICK", 6) && (!line[14] || line[14] == '|')) {
    out = {(line[6]-'0')*10 + line[7]-'0', 0};
    return true;
  }
  if (strncmp(line, "EV|TR|2", 7) || line[7] < '0' || line[7] > '2' ||
      strncmp(line + 8, "|CHANGE|", 8)) return false;
  const char *p = line + 16;
  if (*p < '0' || *p > '9') return false;
  int value = 0;
  while (*p >= '0' && *p <= '9') {
    value = 10 * value + *p++ - '0';
    if (value > 100) return false;
  }
  if (*p && *p != '|') return false;
  out = {20 + line[7] - '0', value};
  return true;
}

class Filter {
  int previous = -1;
  uint32_t lastClick = 0;
public:
  bool accept(const char *line, uint32_t now, Input &out) {
    if (!parse(line,out)) return false;
    if (out.id < 20 || out.id >= 30) {
      if (previous == out.id && now - lastClick < 300) return false;
      previous = out.id;
      lastClick = now;
    }
    return true;
  }
};
}
