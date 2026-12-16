#include "../src/DisplayInput.h"
#include <cassert>
#include <cstdio>

int main() {
  displayInput::Input event{};
  displayInput::Filter filter;
  for (int id = 10; id <= 43; ++id) {
    if ((id > 14 && id < 30) || (id > 39 && id < 43)) continue;
    char line[64];
    snprintf(line,sizeof(line),"EV|BT|%d|CLICK|120|160",id);
    assert(filter.accept(line,100,event) && event.id == id);
    assert(!filter.accept(line,150,event));
    assert(filter.accept(line,400,event));
  }
  for (int id = 20; id <= 22; ++id) {
    for (int v = 0; v <= 100; ++v) {
      char line[64];
      snprintf(line,sizeof(line),"EV|TR|%d|CHANGE|%d|150|246",id,v);
      assert(filter.accept(line,500,event) && event.id == id && event.value == v);
    }
  }
  const char *invalid[] = {
    "", "EV|BT|1", "EV|BT|10|DOWN", "EV|BT|10|CLICKED", "EV|BT|15|CLICK", "EV|BT|40|CLICK",
    "EV|TR|20|CHANGE|", "EV|TR|20|CHANGE|-1", "EV|TR|20|CHANGE|101",
    "EV|TR|20|CHANGE|5x", "EV|TR|23|CHANGE|1", "restart"
  };
  for (auto line : invalid) assert(!filter.accept(line,600,event));
  puts("Display input tests passed");
}
