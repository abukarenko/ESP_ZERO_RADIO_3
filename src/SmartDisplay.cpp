#include "SmartDisplay.h"
#include "AlbumArt.h"
#include <memory>
#include "DisplayInput.h"
#include "Command.h"
#include "WiFiRadio.h"
#include "VS1053.h"
#include <WiFiUdp.h>
#include <ESPmDNS.h>
#include <atomic>

namespace {
struct Config {
  uint32_t ip;
  uint16_t port;
  bool enabled;
  bool automatic;
};
constexpr int rows = 5;
struct Page {
  bool open, sd;
  int number, count;
  uint16_t ids[rows];
  char labels[rows][38];
};
Page page{};
enum class View { Player, Settings, Stats };
View view = View::Player;
std::atomic<int> viewRequest(0);
struct State {
  View view;
  StreamStatus stream;
  BufferStats buffer;
  uint32_t stalls;
  uint16_t kbps;
  char path[sizeof(sdAudioFileName)];
  Page list;
  uint16_t selected;
  char name[38], title[39];
  bool playing, paused, sd;
  uint8_t levels[3];
};
using displayInput::Input;
struct TimedInput { Input event; uint32_t at; };
QueueHandle_t states, inputs[4], configs;
Preferences prefs;
std::atomic<bool> online(false);
std::atomic<uint32_t> activeIP(0);
std::atomic<bool> resolved(false);
WiFiUDP udp;
Config peer;
bool ready;
const char *levels[] = {"volume", "bass", "treble"};

void touch(const char *line) {
  if (!ready) return;
  TimedInput e{{},millis()};
  static displayInput::Filter filter;
  if (filter.accept(line,e.at,e.event)) {
    int slot = e.event.id >= 20 && e.event.id <= 22 ? e.event.id - 19 : 0;
    xQueueOverwrite(inputs[slot], &e);
  }
}

void disconnectPanel() {
  online = false;
  ready = false;
  for (auto q : inputs) xQueueReset(q);
  udp.stop();
}

// Events and replies share the same UDP endpoint.
bool receive(const char *expected) {
  int size = udp.parsePacket();
  if (!size) return false;
  char buf[256];
  int len = udp.read(buf, sizeof(buf)-1);
  udp.flush();
  if (len <= 0 || size != len || udp.remoteIP() != IPAddress(peer.ip) ||
      udp.remotePort() != peer.port) return false;
  buf[len] = 0;
  char *ctx = nullptr;
  bool ack = false;
  for (char *s = strtok_r(buf, "\r\n", &ctx); s; s = strtok_r(nullptr, "\r\n", &ctx)) {
    if (!strncmp(s, "EV|", 3)) touch(s);
    else if (expected && !strcmp(s,expected)) ack = true;
    else if (expected && !strcmp(expected,"SHOWIP") && !strncmp(s,"IP|",3)) {
      const char *host = strstr(s,"|HOST|");
      ack = host && !strcasecmp(host+6,"Smart-Display");
    }
  }
  return ack;
}

bool sendDisplay(const String &cmd, String expected = "") {
  if (!expected.length()) expected = cmd == "?" ? String("ready") : "OK|" + cmd;
  for (int attempt = 0; attempt < 2; ++attempt) {
    if (!udp.beginPacket(IPAddress(peer.ip), peer.port)) return false;
    udp.print(cmd);
    if (!udp.endPacket()) return false;
    uint32_t start = millis();
    while (millis() - start < 450) {
      if (uxQueueMessagesWaiting(configs)) return false;
      if (receive(expected.c_str())) return true;
      delay(5);
    }
  }
  return false;
}

// Send one offset-addressed block per pass so touch events and heartbeat keep running.
void serviceArt(const State &s, bool refresh) {
  static std::unique_ptr<AlbumArt> art;
  static size_t offset;
  static const char path[] = "/images/esp_zero_now.jpg";
  static char cached[sizeof(s.path)]{};
  const char *show = "JPG|51|372|201|/images/esp_zero_now.jpg|1/1|0|0|96|96";
  if (art && refresh) {
    sendDisplay("FP",String("OK|FP|")+path+"|"+String(offset)+"|"+String(art->size));
    art.reset();
  }
  if (!s.sd || s.list.open || s.view != View::Player) return;
  if (refresh) {
    if (*cached && !strcmp(cached,s.path) && sendDisplay(show)) return;
    cached[0] = 0;
    sendDisplay("TX|50|372|201|LOADING|0xBDF7|0x0000|2|96|96|C|C");
    art.reset(new(std::nothrow) AlbumArt);
    offset = 0;
    if (!art || !art->load(s.path)) {
      art.reset();
      sendDisplay("TX|50|372|201|NO COVER|0xBDF7|0x2104|2|96|96|C|C");
      return;
    }
    if (sendDisplay(String("FW|")+path+"|"+String(art->size))) return;
  } else if (!art) return;
  else if (offset < art->size) {
    const char hex[] = "0123456789ABCDEF";
    String cmd = "FDO|" + String(offset) + "|";
    cmd.reserve(150);
    size_t end = min(offset+64,art->size);
    while (offset<end) {
      uint8_t b = art->jpeg[offset++];
      cmd += hex[b>>4];
      cmd += hex[b&15];
    }
    if (sendDisplay(cmd,"OK|FDO|"+String(offset))) return;
    sendDisplay("FP",String("OK|FP|")+path+"|"+String(offset)+"|"+String(art->size));
  } else if (sendDisplay("FE",String("OK|FE|")+path+"|"+String(art->size)) &&
             sendDisplay(show)) {
    strlcpy(cached,s.path,sizeof(cached));
    art.reset();
    return;
  }
  art.reset();
  sendDisplay("TX|50|372|201|SD ERROR|0xF800|0x2104|2|96|96|C|C");
}

bool drawList(const State &s) {
  const Page &p = s.list;
  String title = p.sd ? "SD FILES  " : "STATIONS  ";
  title += String(p.number+1) + "/" + String((p.count+rows-1)/rows);
  if (!sendDisplay("BT|37|216|6|98|38|BACK|0x1947|0x4D7F|0xFFFF|2|2|C|C") ||
      !sendDisplay("BT|35|328|8|66|56|<<|0x1947|0x4D7F|0xFFFF|2|2|C|C") ||
      !sendDisplay("BT|36|402|8|66|56|>>|0x1947|0x4D7F|0xFFFF|2|2|C|C")) return false;
  if (!p.count) title = p.sd ? "NO SD FILES" : "NO STATIONS";
  if (!sendDisplay("TX|2|12|48|" + title + "|0xFFE0|0x0000|2|178|24|L|C")) return false;
  for (int i=0; i<rows && p.ids[i]; ++i) {
    String label = String(p.ids[i]) + "   " + p.labels[i];
    bool active = s.sd == p.sd && s.selected == p.ids[i];
    if (!sendDisplay("BT|" + String(30+i) + "|12|" + String(78+i*48) +
                     "|456|43|" + label + (active ? "|0x036C" : "|0x1947") +
                     "|0x4D7F|0xFFFF|2|2|L|C")) return false;
  }
  return true;
}

bool drawSettings(const State &s, const State &old) {
  const char *scene[] = {
    "TX|6|12|300|SETTINGS|0x4D7F|0x0000|1|150|15|L|C",
    "BT|38|180|6|176|40|DIAGNOSTICS|0x036C|0x07E0|0xFFFF|2|2|C|C",
    "BT|39|370|6|98|40|BACK|0x1947|0x4D7F|0xFFFF|2|2|C|C",
    "TX|7|12|57|BRIGHTNESS|0xFFFF|0x0000|2|320|24|L|C",
    "TX|8|12|134|BACKLIGHT TIMER|0xFFFF|0x0000|2|456|24|L|C",
    "TX|41|10|222|BASS|0xBDF7|0x0000|2|84|28|L|C",
    "TX|42|10|262|TREBLE|0xBDF7|0x0000|2|84|28|L|C"
  };
  if (!ready) {
    for (auto cmd : scene) if (!sendDisplay(cmd)) return false;
    if (!sendDisplay("BLUI") &&
        !sendDisplay("TX|9|12|164|UPDATE SMART DISPLAY|0xFFE0|0x0000|2|456|44|C|C")) return false;
  }
  for (int i=1; i<=2; ++i) {
    if (ready && s.levels[i] == old.levels[i]) continue;
    if (!sendDisplay("TR|" + String(20+i) + "|100|" + String(i == 1 ? 222 : 262) +
                     "|368|28|" + String(s.levels[i]) + "|100|0x2104|0xFFFF|0x07E0")) return false;
  }
  return true;
}

// Both screens sweep once a minute, updating only the last two columns.
bool drawBufferGraph(const State &s, unsigned percent) {
  static unsigned column, previous;
  if (!ready) column = 0;
  const bool full = s.view == View::Stats;
  const unsigned left = full ? 48 : 12;
  const unsigned width = full ? 420 : s.sd ? 346 : 456;
  auto bar = [=](unsigned index, unsigned level, bool current) {
    const unsigned offset = index * width / 60;
    const unsigned w = (index+1) * width / 60 - offset;
    const char *color = level < 10 ? "0xF800" : level < 25 ? "0xFFE0" : "0x07E0";
    return sendDisplay("VP|" + String(100+index) + "|" + String(left+offset) +
                       (full ? "|90|" : "|240|") + String(w) + (full ? "|128|" : "|52|") +
                       level + "|" + color + "|0x1082|" + (current ? "0xFFFF" : "0x1082"));
  };
  if (ready && !bar((column+59)%60,previous,false)) return false;
  if (!bar(column,percent,true)) return false;
  previous = percent;
  column = (column+1)%60;
  return true;
}

bool drawStats(const State &s, unsigned percent) {
  static uint16_t lastSelected;
  static uint32_t lastResets;
  static const char *lastReason;
  if (!ready) {
    const char *labels[] = {
      "BT|37|370|6|98|40|BACK|0x1947|0x4D7F|0xFFFF|2|2|C|C",
      "TX|6|180|10|DIAGNOSTICS|0x4D7F|0x0000|2|180|26|C|C",
      "TX|7|4|86|100%|0xBDF7|0x0000|1|38|12|R|C",
      "TX|8|4|148|50%|0xBDF7|0x0000|1|38|12|R|C",
      "TX|9|4|208|0%|0xBDF7|0x0000|1|38|12|R|C",
      "TX|15|48|220|0s                15s              30s              45s            60s|0xBDF7|0x0000|1|420|14|L|C"
    };
    for (auto cmd : labels) if (!sendDisplay(cmd)) return false;
  }
  const auto &b = s.buffer;
  String fill = String("BUFFER ") + percent + "%   " + (b.used/1024) + "/" + (b.capacity/1024) + " KiB";
  if (!sendDisplay("TX|16|12|52|" + fill + "|0x07E0|0x0000|2|330|28|L|C")) return false;
  if (!ready || s.selected != lastSelected) {
    String source = s.sd ? String("TRACK ") + s.selected :
                    s.selected ? String("SLOT ") + s.selected : String("DIRECT");
    if (!sendDisplay("TX|19|344|52|" + source + "|0x4D7F|0x0000|2|124|28|R|C")) return false;
    lastSelected = s.selected;
  }

  String rate = s.kbps ? String(s.kbps) : String("--");
  String seconds = s.kbps ? String(b.used*0.008f/s.kbps,1) : String("--");
  String metrics = s.sd ? String("SD   LOCAL PLAYBACK") : rate + " kbps     RESERVE " + seconds + " s";
  String counts = String("UNDERRUNS ") + (s.sd ? String("--") : String(b.underruns)) + "    STALLS " + s.stalls;
  const char *status = s.paused ? "PAUSED" : !s.playing ? "STOPPED" :
                       s.sd ? "SD PLAYING" : b.buffering ? "BUFFERING" : "RADIO PLAYING";
  if (!ready || lastResets != b.decoderResets || lastReason != b.resetReason) {
    String reason = b.decoderResets ? b.resetReason : "--";
    reason.replace('_', ' ');
    reason.toUpperCase();
    String resets = String("DECODER RESETS ") + b.decoderResets + "   LAST: " + reason;
    if (!sendDisplay("TX|23|12|276|" + resets + "|0x4D7F|0x0000|2|456|20|L|C")) return false;
    lastResets = b.decoderResets;
    lastReason = b.resetReason;
  }
  return sendDisplay("TX|17|12|234|" + metrics + "|0xFFFF|0x0000|2|456|20|L|C") &&
         sendDisplay("TX|18|12|255|" + counts + "|0xFFE0|0x0000|2|456|20|L|C") &&
         sendDisplay(String("TX|2|10|300|") + status + "|0x07E0|0x0000|1|150|15|L|C");
}

bool draw(const State &s, const State &old) {
  if (!ready) {
    if (!sendDisplay("CL|0x0000") || !sendDisplay("SW|0") ||
        !sendDisplay(s.list.open ? "TX|1|12|8|ESP ZERO RADIO 3|0xFFFF|0x0000|2|300|34|L|C" :
                                   "TX|1|12|10|ESP ZERO RADIO 3|0xFFFF|0x0000|100|155|26|L|C")) return false;
    if (s.list.open) return drawList(s);
    if (s.view == View::Settings) return drawSettings(s,old);
    if (s.view == View::Stats) return true;
    const char *scene[] = {
      "BT|14|317|8|72|36|LIST|0x036C|0x07E0|0xFFFF|2|2|C|C",
      "BR|43|417|67|50|49|SET|0x0000|0x0000|0x0000|8|1|2|C|C",
      "BT|10|12|144|130|48|<<|0x1947|0x4D7F|0xFFFF|2|2|C|C",
      "BT|12|338|144|130|48|>>|0x1947|0x4D7F|0xFFFF|2|2|C|C",
      "TX|40|10|208|VOLUME|0xBDF7|0x0000|2|84|24|L|C"
    };
    for (auto cmd : scene) if (!sendDisplay(cmd)) return false;
    if (!sendDisplay("JPG|44|417|67|/images/gear1.jpg|1/1|0|0|50|49") &&
        !sendDisplay("BR|43|417|67|50|49|SET|0x1947|0x4D7F|0xFFFF|8|1|2|C|C")) return false;
  }
  if (s.view == View::Settings) return drawSettings(s,old);
  if (s.view != View::Player) return true;
  if (s.list.open) return s.selected == old.selected && s.sd == old.sd ? true : drawList(s);
  if (!ready || s.paused != old.paused || s.playing != old.playing || s.sd != old.sd) {
    String status = s.sd ? "SD  " : "RADIO  ";
    status += s.paused ? "PAUSED" : s.playing ? "PLAYING" : "STOPPED";
    if (!sendDisplay("TX|2|10|300|" + status + "|0x07E0|0x0000|1|129|19|L|C") ||
        !sendDisplay(String("BT|13|402|8|70|36|") + (s.sd ? "RADIO" : "SD") +
                     "|0x8200|0xFC10|0xFFFF|2|2|C|C") ||
        !sendDisplay(String("BT|11|156|144|168|48|") + (s.paused ? "RESUME" : "PAUSE") +
                     "|0x034C|0x07E0|0xFFFF|2|2|C|C")) return false;
  }
  if (!s.sd && (!ready || s.stream != old.stream)) {
    const char *colors = "0x8410|0x4208";
    switch (s.stream) {
      case StreamStatus::Failed: colors = "0xF800|0x4800"; break;
      case StreamStatus::Waiting: colors = "0xFFE0|0x6300"; break;
      case StreamStatus::Receiving: colors = "0x07E0|0x0200"; break;
      case StreamStatus::Stopped: break;
    }
    if (!sendDisplay(String("CC|45|20|106|16|") + colors + "|1")) return false;
  }
  if (!ready || strcmp(s.name,old.name)) {
    String line = s.sd ? "TX|3|14|106|" : "TX|3|42|106|";
    if (!sendDisplay(line + s.name + "|0xFFE0|0x0000|2|" + (s.sd ? "354" : "326") + "|16|L|C")) return false;
  }
  if ((!ready || strcmp(s.title,old.title)) &&
      !sendDisplay(String("TX|4|14|127|") + s.title + "|0xFFFF|0x0000|2|355|16|L|C")) return false;
  if (ready && s.levels[0] == old.levels[0]) return true;
  return sendDisplay(String("TR|20|100|208|") + (s.sd ? "258" : "368") +
                     "|24|" + String(s.levels[0]) + "|100|0x2104|0xFFFF|0x07E0");
}

bool connectPanel(const Config &cfg) {
  if (!udp.begin(0)) return false;
  peer = cfg;
  resolved = false;
  if (cfg.automatic) {
    // ArduinoOTA starts mDNS. Only resolve while disconnected, never on heartbeat.
    IPAddress found = MDNS.queryHost("Smart-Display",1200);
    if (uxQueueMessagesWaiting(configs)) return false;
    if (uint32_t(found) && found[0] && found[0] < 224) {
      peer.ip = uint32_t(found);
      resolved = true;
    }
    // A DHCP lease may have been reassigned. Check identity before clearing the screen.
    if (!peer.ip || !sendDisplay("SHOWIP","SHOWIP")) return false;
    if (peer.ip != cfg.ip) prefs.putUInt("lastIP",peer.ip);
  } else if (!sendDisplay("?")) return false;
  activeIP = peer.ip;
  return true;
}

void displayTask(void *) {
  Config cfg{};
  State old{}, s{};
  bool pulse = false;
  uint32_t heartbeat = 0;
  for (;;) {
    if (xQueueReceive(configs, &cfg, 0) || WiFi.status() != WL_CONNECTED || !cfg.enabled) {
      disconnectPanel();
      delay(200);
      continue;
    }
    if (!xQueuePeek(states, &s, 0)) { delay(20); continue; }
    if (!ready) {
      if (!connectPanel(cfg)) {
        disconnectPanel();
        delay(500);
        continue;
      }
      cfg.ip = peer.ip;
    }
    receive(nullptr);
    if (s.view != old.view || s.list.open != old.list.open || s.list.number != old.list.number ||
        s.list.sd != old.list.sd || s.sd != old.sd) {
      ready = false;
      for (auto q : inputs) xQueueReset(q);
    }
    bool ok = draw(s, old);
    if (ok && (!ready || millis() - heartbeat >= 1000)) {
      pulse = !pulse;
      heartbeat = millis();
      if (s.list.open) {
        ok = sendDisplay(pulse ? "TX|5|194|48|CONNECT *|0x07E0|0x0000|2|124|24|C|C"
                               : "TX|5|194|48|CONNECT -|0x07E0|0x0000|2|124|24|C|C");
      } else {
        ok = sendDisplay(String("TX|5|273|300|CONNECT ") + (pulse ? "* " : "- ") +
                         IPAddress(peer.ip).toString() + "|0x07E0|0x0000|1|188|15|R|C");
        if (ok && s.view != View::Settings) {
          const auto &b = s.buffer;
          unsigned percent = (b.used*100U + b.capacity/2) / b.capacity;
          ok = drawBufferGraph(s,percent);
          if (ok && s.view == View::Stats) ok = drawStats(s,percent);
        }
      }
    }
    if (!ok) {
      disconnectPanel();
      delay(500);
      continue;
    }
    serviceArt(s,!ready || strcmp(s.path,old.path));
    old = s;
    ready = true;
    online = true;
    delay(3);
  }
}

void copyLabel(char *out, size_t capacity, const char *src) {
  size_t i = 0;
  while (i+1 < capacity && src[i]) {
    char c = src[i];
    out[i++] = c >= 32 && c <= 126 && c != '|' ? c : ' ';
  }
  if (!i) out[i++] = '-';
  out[i] = 0;
}

// Keep only one page in RAM. IDs follow the existing slot and play commands.
void loadPage(bool sd, int number) {
  page = {};
  page.open = true;
  page.sd = sd;
  page.number = number;
  auto add = [&](uint16_t id, const char *name) {
    int row = page.count++ - number * rows;
    if (row < 0 || row >= rows) return;
    page.ids[row] = id;
    copyLabel(page.labels[row],sizeof(page.labels[row]),name);
  };
  if (sd && sdMounted) {
    File root = SD.open("/");
    if (root && root.isDirectory()) {
      for (File f = root.openNextFile(); f && page.count < 999; f = root.openNextFile()) {
        if (!f.isDirectory() && isSDAudioFileName(f.name())) add(page.count+1,f.name());
        f.close();
      }
    }
  } else if (!sd) {
    for (size_t i=0; i<STATION_COUNT; ++i) {
      if (stations[i].url[0]) add(i+1,stations[i].name);
    }
  }
  if (number && !page.ids[0]) loadPage(sd,0);
}

void openList(bool sd) {
  int offset = 0;
  if (sd && sdFilePlayback && currentSDTrackIndex) offset = currentSDTrackIndex-1;
  if (!sd && !sdFilePlayback && !isDirectStation) {
    for (int i=0; i<currentStation; ++i) if (stations[i].url[0]) ++offset;
  }
  loadPage(sd,offset/rows);
}

void handleList(int id) {
  if (id == 37) page = {};
  else if (id == 35 || id == 36) {
    int pages = (page.count+rows-1)/rows;
    if (pages > 1) loadPage(page.sd,(page.number+pages+(id==35 ? -1 : 1))%pages);
  } else if (id >= 30 && id < 30+rows && page.ids[id-30]) {
    char cmd[24];
    snprintf(cmd,sizeof(cmd),"%s %u",page.sd ? "play" : "slot",page.ids[id-30]);
    page = {};
    processCommand(cmd);
  }
}

Config settings() {
  bool automatic = prefs.getBool("auto",true);
  uint32_t ip = prefs.getUInt("ip",0);
  return {automatic ? prefs.getUInt("lastIP",ip) : ip,
          prefs.getUShort("port",4210), prefs.getBool("on",true), automatic};
}
}

void startSmartDisplay() {
  if (!prefs.begin("smartdisplay",false)) return;
  states = xQueueCreate(1,sizeof(State));
  for (auto &q : inputs) {
    q = xQueueCreate(1,sizeof(TimedInput));
    if (!q) return;
  }
  configs = xQueueCreate(1,sizeof(Config));
  if (!states || !configs ||
      xTaskCreatePinnedToCore(displayTask,"smartDisplay",10240,nullptr,1,nullptr,ARDUINO_RUNNING_CORE) != pdPASS) {
    configs = nullptr;
    return;
  }
  Config cfg = settings();
  xQueueOverwrite(configs,&cfg);
}

void displayCommand(const String &cmd) {
  if (!configs) { Serial.println("Display unavailable"); return; }
  if (cmd == "display stations") { viewRequest = 1; return; }
  if (cmd == "display files") { viewRequest = 2; return; }
  if (cmd == "display back") { viewRequest = 3; return; }
  if (cmd == "display stats") { viewRequest = 4; return; }
  if (cmd == "display settings") { viewRequest = 5; return; }
  IPAddress addr;
  String port = cmd.substring(13);
  if (cmd == "display on" || cmd == "display off") prefs.putBool("on",cmd == "display on");
  else if (cmd == "display auto") prefs.putBool("auto",true);
  else if (cmd.startsWith("display ip ") && addr.fromString(cmd.substring(11)) && addr[0] && addr[0]<224) {
    prefs.putUInt("ip",uint32_t(addr));
    prefs.putBool("auto",false);
  }
  else if (cmd.startsWith("display port ") && port.toInt()>0 && port.toInt()<=65535 && String(port.toInt())==port)
    prefs.putUShort("port",port.toInt());
  else if (cmd != "display" && cmd != "display status" && cmd != "display reload") {
    Serial.println("display status|on|off|reload|auto|ip <IPv4>|port <1..65535>|settings|stats|back");
    return;
  }
  Config cfg = settings();
  if (cmd != "display" && cmd != "display status") {
    online = false;
    xQueueOverwrite(configs,&cfg);
  }
  bool connected = online.load();
  const char *mode = !cfg.automatic ? "manual" : !connected ? "auto" : resolved ? "mDNS" : "cache";
  Serial.printf("Display %s %s:%u mode=%s%s\r\n", !cfg.enabled ? "OFF" : connected ? "ONLINE" : "OFFLINE",
                IPAddress(connected ? activeIP.load() : cfg.ip).toString().c_str(),cfg.port,
                mode,cfg.automatic ? " host=Smart-Display.local" : "");
}

// Run commands in the same context as TCP. Only pass copied data to the UDP task.
void serviceSmartDisplay() {
  if (!configs) return;
  static uint32_t last;
  if (millis()-last < 100) return;
  last = millis();
  int request = viewRequest.exchange(0);
  if (request) view = request == 4 ? View::Stats : request == 5 ? View::Settings : View::Player;
  if (request >= 3) page = {};
  else if (request) openList(request == 2);
  for (int i=0; i<4 && online; ++i) {
    TimedInput input;
    if (!xQueueReceive(inputs[i],&input,0) || millis()-input.at > 400) continue;
    const Input &e = input.event;
    if (view == View::Stats) {
      if (e.id == 37) view = View::Player;
      break;
    }
    if (view == View::Settings && !i) {
      if (e.id == 38) view = View::Stats;
      if (e.id == 39) view = View::Player;
      break;
    }
    if (page.open) { handleList(e.id); break; }
    if (i && (view == View::Settings ? i == 1 : i != 1)) continue;
    if (e.id == 43) { view = View::Settings; break; }
    if (e.id == 14) { openList(sdFilePlayback); break; }
    if (e.id >= 30) continue;
    char cmd[24];
    if (i) snprintf(cmd,sizeof(cmd),"%s %d",levels[i-1],e.value);
    else {
      strcpy(cmd,e.id == 13 ? (sdFilePlayback ? "slot" : "play last") :
             e.id == 10 ? "prev" : e.id == 12 ? "next" :
             (playbackPaused || radioMuted) ? "resume" : "pause");
    }
    processCommand(cmd);
  }
  publishSmartDisplay();
}

void publishSmartDisplay() {
  if (!configs) return;
  State s{};
  s.view = view;
  if (!page.open && view != View::Settings) s.buffer = bufferStats();
  s.stream = streamStatus(s.buffer.buffering);
  if (view == View::Stats) {
    s.stalls = streamStallCount();
    s.kbps = currentBitrateKbps;
  }
  s.list = page;
  s.selected = sdFilePlayback ? currentSDTrackIndex : isDirectStation ? 0 : currentStation+1;
  s.sd = sdFilePlayback;
  if (s.sd) strlcpy(s.path,sdAudioFileName,sizeof(s.path));
  s.playing = isPlaying;
  s.paused = playbackPaused || radioMuted;
  s.levels[0] = radioMuted ? volumeBeforeRadioMute : volumeLevel;
  s.levels[1] = bassLevel;
  s.levels[2] = trebleLevel;
  size_t prefix = 0;
  if (s.selected) {
    prefix = snprintf(s.name,sizeof(s.name),"[%02u] ",unsigned(s.selected));
  }
  copyLabel(s.name+prefix,sizeof(s.name)-prefix,s.sd ? sdTrackTitle : activeStation().name);
  copyLabel(s.title,sizeof(s.title),s.sd ? "microSD" : currentMetaTitle);
  xQueueOverwrite(states,&s);
}
