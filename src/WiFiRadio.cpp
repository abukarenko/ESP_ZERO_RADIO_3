#include "WiFiRadio.h"
#include "Command.h"
#include "VS1053.h"
#include "SmartDisplay.h"
#include <mbedtls/base64.h>

namespace {
constexpr uint32_t STREAM_IDLE_MS = 4000;
uint32_t lastStreamReadAt = 0;
uint32_t streamStalls = 0;
bool streamFailed = false;
}

StreamStatus streamStatus(bool buffering) {
  if (!playbackRequested || sdFilePlayback) return StreamStatus::Stopped;
  if (streamFailed) return StreamStatus::Failed;
  if (!isPlaying || !bytesReceived || buffering || millis() - lastStreamReadAt >= 2000)
    return StreamStatus::Waiting;
  return StreamStatus::Receiving;
}

uint32_t streamStallCount() { return streamStalls; }

void printStreamHealth() {
  const uint32_t idle = isPlaying && !sdFilePlayback ? millis() - lastStreamReadAt : 0;
  Serial.printf("stream_idle_ms=%u stream_stalls=%u\r\n", unsigned(idle), unsigned(streamStalls));
}

Station &activeStation() {
  return isDirectStation ? directStation : stations[currentStation];
}

void setDefaultStation() {
  snprintf(stations[0].url, sizeof(stations[0].url), "http://stream.americanrootsradio.com:3035/stream");
  snprintf(stations[0].name, sizeof(stations[0].name), "American Roots");
}

bool writeStations(File &file) {
  if (file.write(reinterpret_cast<const uint8_t *>(&STATIONS_FILE_MAGIC), sizeof(STATIONS_FILE_MAGIC)) != sizeof(STATIONS_FILE_MAGIC) ||
      file.write(STATIONS_FILE_VERSION) != 1) return false;

  for (const Station &station : stations) {
    const uint8_t urlLength = strlen(station.url);
    const uint8_t nameLength = strlen(station.name);
    if (file.write(urlLength) != 1 || file.write(nameLength) != 1 ||
        file.write(reinterpret_cast<const uint8_t *>(station.url), urlLength) != urlLength ||
        file.write(reinterpret_cast<const uint8_t *>(station.name), nameLength) != nameLength) return false;
  }
  return true;
}

bool saveStations() {
  LittleFS.remove(STATIONS_TEMP_FILE);
  File file = LittleFS.open(STATIONS_TEMP_FILE, FILE_WRITE);
  if (!file) return false;
  const bool written = writeStations(file);
  file.close();
  if (!written) {
    LittleFS.remove(STATIONS_TEMP_FILE);
    return false;
  }

  LittleFS.remove(STATIONS_FILE);
  if (!LittleFS.rename(STATIONS_TEMP_FILE, STATIONS_FILE)) {
    LittleFS.remove(STATIONS_TEMP_FILE);
    return false;
  }
  return true;
}

bool loadStations() {
  File file = LittleFS.open(STATIONS_FILE, FILE_READ);
  if (!file) return false;

  uint32_t magic = 0;
  if (file.read(reinterpret_cast<uint8_t *>(&magic), sizeof(magic)) != sizeof(magic) ||
      file.read() != STATIONS_FILE_VERSION || magic != STATIONS_FILE_MAGIC) {
    file.close();
    return false;
  }

  memset(stations, 0, sizeof(stations));
  for (Station &station : stations) {
    const int urlLength = file.read();
    const int nameLength = file.read();
    if (urlLength < 0 || nameLength < 0 || urlLength >= STATION_URL_LEN || nameLength >= STATION_NAME_LEN ||
        file.readBytes(station.url, urlLength) != urlLength ||
        file.readBytes(station.name, nameLength) != nameLength) {
      file.close();
      memset(stations, 0, sizeof(stations));
      return false;
    }
    station.url[urlLength] = '\0';
    station.name[nameLength] = '\0';
  }
  file.close();
  return true;
}

namespace {
constexpr uint32_t AUDIO_SAVE_DELAY_MS = 3000;
uint32_t savedLevels, pendingLevels, levelsChangedAt;

// One NVS key keeps the three controls together. Radio pause uses a temporary volume.
uint32_t audioLevels() {
  return uint32_t(radioMuted ? volumeBeforeRadioMute : volumeLevel) |
         (uint32_t(bassLevel) << 8) | (uint32_t(trebleLevel) << 16);
}
}

void serviceAudioSave() {
  const uint32_t levels = audioLevels();
  if (levels != pendingLevels) {
    pendingLevels = levels;
    levelsChangedAt = millis();
    return;
  }
  if (levels == savedLevels || millis() - levelsChangedAt < AUDIO_SAVE_DELAY_MS) return;
  if (radioPrefs.putUInt("audio", levels) == sizeof(levels)) {
    savedLevels = levels;
    Serial.println("audio_settings=saved");
  } else {
    levelsChangedAt = millis();
    Serial.println("audio_settings=save_failed");
  }
}

void loadRadioState() {
  radioPrefs.begin("radio", false);
  const uint32_t levels = radioPrefs.getUInt("audio", audioLevels());
  if ((levels & 255) <= 100 && ((levels >> 8) & 255) <= 100 && (levels >> 16) <= 100) {
    volumeLevel = levels & 255;
    bassLevel = (levels >> 8) & 255;
    trebleLevel = levels >> 16;
  }
  savedLevels = pendingLevels = audioLevels();
  uint8_t restoredStation = radioPrefs.getUChar("station", 0);

  if (restoredStation >= STATION_COUNT || !stations[restoredStation].url[0]) {
    restoredStation = 0;
    for (uint8_t i = 0; i < STATION_COUNT; ++i) {
      if (stations[i].url[0]) {
        restoredStation = i;
        break;
      }
    }
  }

  currentStation = restoredStation;
  savedStation = currentStation;
  isDirectStation = false;
  Serial.printf("Restored station=%u\r\n", currentStation + 1);
}

void saveCurrentStation() {
  if (currentStation >= STATION_COUNT || !stations[currentStation].url[0] || savedStation == currentStation) return;
  radioPrefs.putUChar("station", currentStation);
  savedStation = currentStation;
  Serial.printf("saved_station=%u\r\n", currentStation + 1);
}

const char *cyrillicToAscii(uint32_t codepoint) {
  switch (codepoint) {
    case 0x0410: return "A";   case 0x0430: return "a";
    case 0x0411: return "B";   case 0x0431: return "b";
    case 0x0412: return "V";   case 0x0432: return "v";
    case 0x0413: return "G";   case 0x0433: return "g";
    case 0x0414: return "D";   case 0x0434: return "d";
    case 0x0415: return "E";   case 0x0435: return "e";
    case 0x0401: return "E";   case 0x0451: return "e";
    case 0x0416: return "Zh";  case 0x0436: return "zh";
    case 0x0417: return "Z";   case 0x0437: return "z";
    case 0x0418: return "I";   case 0x0438: return "i";
    case 0x0419: return "Y";   case 0x0439: return "y";
    case 0x041A: return "K";   case 0x043A: return "k";
    case 0x041B: return "L";   case 0x043B: return "l";
    case 0x041C: return "M";   case 0x043C: return "m";
    case 0x041D: return "N";   case 0x043D: return "n";
    case 0x041E: return "O";   case 0x043E: return "o";
    case 0x041F: return "P";   case 0x043F: return "p";
    case 0x0420: return "R";   case 0x0440: return "r";
    case 0x0421: return "S";   case 0x0441: return "s";
    case 0x0422: return "T";   case 0x0442: return "t";
    case 0x0423: return "U";   case 0x0443: return "u";
    case 0x0424: return "F";   case 0x0444: return "f";
    case 0x0425: return "H";   case 0x0445: return "h";
    case 0x0426: return "Ts";  case 0x0446: return "ts";
    case 0x0427: return "Ch";  case 0x0447: return "ch";
    case 0x0428: return "Sh";  case 0x0448: return "sh";
    case 0x0429: return "Sch"; case 0x0449: return "sch";
    case 0x042A: return "'";   case 0x044A: return "'";
    case 0x042B: return "Y";   case 0x044B: return "y";
    case 0x042C: return "'";   case 0x044C: return "'";
    case 0x042D: return "E";   case 0x044D: return "e";
    case 0x042E: return "Yu";  case 0x044E: return "yu";
    case 0x042F: return "Ya";  case 0x044F: return "ya";
    default: return nullptr;
  }
}

char utf8ascii(char ascii) {
  static const char lutC3[] = "AAAAAAACEEEEIIIIDNOOOOO#0UUUU###"
                              "aaaaaaaceeeeiiiidnooooo##uuuuyyy";
  static uint8_t previous = 0;
  const uint8_t current = static_cast<uint8_t>(ascii);
  char result = '\0';

  if (current <= 0x7F) {
    previous = 0;
    result = ascii;
  } else {
    switch (previous) {
      case 0xC2:
        if (current == 0xAC) result = 'E';
        else result = '~';
        break;
      case 0xC3:
        if (current >= 0x80 && current <= 0xBF) result = lutC3[current - 0x80];
        break;
    }
    previous = current;
  }

  return result == '#' || result == '0' ? '\0' : result;
}

void utf8ascii_ip(char *text) {
  size_t write = 0;
  for (size_t read = 0; text[read]; ++read) {
    const char converted = utf8ascii(text[read]);
    if (converted) text[write++] = converted;
  }
  text[write] = '\0';
}

String utf8ascii(const char *text) {
  String result;
  for (size_t i = 0; text && text[i]; ++i) {
    const char converted = utf8ascii(text[i]);
    if (converted) result += converted;
  }
  return result;
}

String displaySafeText(const char *text) {
  String result;
  if (!text) return result;

  for (size_t i = 0; text[i];) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    uint32_t codepoint = 0;
    size_t advance = 1;

    if (c < 0x80) {
      codepoint = c;
    } else if ((c & 0xE0) == 0xC0 && text[i + 1]) {
      codepoint = ((c & 0x1F) << 6) | (static_cast<uint8_t>(text[i + 1]) & 0x3F);
      advance = 2;
    } else if ((c & 0xF0) == 0xE0 && text[i + 1] && text[i + 2]) {
      codepoint = ((c & 0x0F) << 12) |
                  ((static_cast<uint8_t>(text[i + 1]) & 0x3F) << 6) |
                  (static_cast<uint8_t>(text[i + 2]) & 0x3F);
      advance = 3;
    } else {
      ++i;
      continue;
    }

    if (codepoint >= 32 && codepoint <= 126) {
      result += static_cast<char>(codepoint);
    } else if (const char *mapped = cyrillicToAscii(codepoint)) {
      result += mapped;
    } else if (codepoint >= 0x00C0 && codepoint <= 0x00FF) {
      const char latin = utf8ascii(static_cast<char>(0xC3));
      (void)latin;
      const char converted = utf8ascii(static_cast<char>(0x80 + (codepoint - 0x00C0)));
      if (converted) result += converted;
    } else if (codepoint == 0x20AC) {
      result += "E";
    }

    i += advance;
  }

  return result;
}

constexpr uint32_t OLED_BANNER_INTERVAL_MS = 2500;
char oledStatusLine1[32] = {};
char oledStatusLine2[META_TITLE_LEN] = {};
char oledStatusLine3[META_TITLE_LEN] = {};
uint8_t oledBannerPage = 0;
uint32_t nextOledBannerAt = 0;

void displayPrintSafe(const char *text) {
  display.println(displaySafeText(text));
}

void buildDisplayBanner(char *buffer, size_t size) {
  switch (oledBannerPage % 3) {
    case 0:
      snprintf(buffer, size, "ESP ZERO RADIO 3");
      break;
    case 1:
      if (WiFi.status() == WL_CONNECTED) {
        snprintf(buffer, size, "%s", WiFi.localIP().toString().c_str());
      } else {
        snprintf(buffer, size, "IP: --");
      }
      break;
    default:
      if (sdFilePlayback) {
        if (currentSDTrackIndex > 0) snprintf(buffer, size, "TRACK [%u]", currentSDTrackIndex);
        else snprintf(buffer, size, "TRACK");
      } else if (isDirectStation) {
        snprintf(buffer, size, "URL played");
      } else {
        snprintf(buffer, size, "SLOT [%u]", currentStation + 1);
      }
      break;
  }
}

void renderDisplayStatus() {
  char banner[24];
  buildDisplayBanner(banner, sizeof(banner));
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, OLED_LINE_Y[0]);
  displayPrintSafe(banner);
  display.setCursor(0, OLED_LINE_Y[1]);
  displayPrintSafe(oledStatusLine1);
  display.setCursor(0, OLED_LINE_Y[2]);
  displayPrintSafe(oledStatusLine2);
  display.setCursor(0, OLED_LINE_Y[3]);
  displayPrintSafe(oledStatusLine3);
  display.display();
}

void displayStatus(const char *line1, const char *line2, const char *line3) {
  snprintf(oledStatusLine1, sizeof(oledStatusLine1), "%s", line1 ? line1 : "");
  snprintf(oledStatusLine2, sizeof(oledStatusLine2), "%s", line2 ? line2 : "");
  snprintf(oledStatusLine3, sizeof(oledStatusLine3), "%s", line3 ? line3 : "");
  renderDisplayStatus();
  nextOledBannerAt = millis() + OLED_BANNER_INTERVAL_MS;
}

void serviceDisplayBanner() {
  if (millis() < nextOledBannerAt) return;
  oledBannerPage = (oledBannerPage + 1) % 3;
  renderDisplayStatus();
  nextOledBannerAt = millis() + OLED_BANNER_INTERVAL_MS;
}

void displayCurrentStation(const char *state) {
  char slot[20];
  if (sdFilePlayback) {
    if (currentSDTrackIndex > 0) snprintf(slot, sizeof(slot), "%s SD #%02u", state, currentSDTrackIndex);
    else snprintf(slot, sizeof(slot), "%s SD", state);
    displayStatus(slot, sdTrackTitle[0] ? sdTrackTitle : "SD audio", sdTrackArtist[0] ? sdTrackArtist : "microSD");
    return;
  } else if (isDirectStation) snprintf(slot, sizeof(slot), "%s URL", state);
  else snprintf(slot, sizeof(slot), "%s #%u", state, currentStation + 1);
  displayStatus(slot, activeStation().name, currentMetaTitle[0] ? currentMetaTitle : "Serial: help");
}


void printMeta() {
  Serial.printf("meta=%s\r\n", currentMetaTitle[0] ? currentMetaTitle : "<none>");
}

void clearMetadata() {
  currentMetaTitle[0] = '\0';
  icyMetaInterval = 0;
  bytesUntilMeta = 0;
}

void updateMetaTitle(const char *title) {
  char cleaned[META_TITLE_LEN];
  snprintf(cleaned, sizeof(cleaned), "%s", title ? title : "");
  trimInPlace(cleaned);
  if (!cleaned[0] || strcmp(cleaned, currentMetaTitle) == 0) return;

  snprintf(currentMetaTitle, sizeof(currentMetaTitle), "%s", cleaned);
  printMeta();
  if (isPlaying) displayCurrentStation("PLAYING");
}

void processIcyMetadata(const char *metadata) {
  const char *key = strstr(metadata, "StreamTitle='");
  if (!key) key = strstr(metadata, "StreamTitle=\"");
  if (!key) return;

  const char quote = key[12];
  const char *begin = key + 13;
  const char *end = strchr(begin, quote);
  if (!end || end <= begin) return;

  char title[META_TITLE_LEN];
  const size_t length = min(sizeof(title) - 1, static_cast<size_t>(end - begin));
  memcpy(title, begin, length);
  title[length] = '\0';
  updateMetaTitle(title);
}

void processIcyMetadataBlock(const char *metadata, size_t length) {
  if (length == 0) return;

  char text[META_BUFFER_LEN];
  const size_t copyLength = min(sizeof(text) - 1, length);
  memcpy(text, metadata, copyLength);
  text[copyLength] = '\0';
  processIcyMetadata(text);
}


const char *wifiSsidKey(uint8_t slot) {
  switch (slot) {
    case 0: return "ssid1";
    case 1: return "ssid2";
    default: return "ssid3";
  }
}

const char *wifiPassKey(uint8_t slot) {
  switch (slot) {
    case 0: return "pass1";
    case 1: return "pass2";
    default: return "pass3";
  }
}

void loadWiFiCredentials() {
  wifiPrefs.begin("wifi", false);

  for (uint8_t i = 0; i < WIFI_SLOT_COUNT; i++) {
    wifiSsids[i] = wifiPrefs.getString(wifiSsidKey(i), "");
    wifiPasses[i] = wifiPrefs.getString(wifiPassKey(i), "");
  }

  activeWifiSlot = wifiPrefs.getUChar("active", 0);
  if (activeWifiSlot >= WIFI_SLOT_COUNT) activeWifiSlot = 0;
  lastConnectedWifiSsid = wifiPrefs.getString("last_ssid", "");
  if (!lastConnectedWifiSsid.isEmpty()) {
    for (uint8_t i = 0; i < WIFI_SLOT_COUNT; ++i) {
      if (wifiSsids[i] == lastConnectedWifiSsid) {
        activeWifiSlot = i;
        break;
      }
    }
  }

  if (wifiSsids[0].isEmpty() && strlen(WIFI_SSID) > 0) {
    wifiSsids[0] = WIFI_SSID;
    wifiPasses[0] = WIFI_PASS;
  }
}

void saveWiFiSlot(uint8_t slot) {
  if (slot >= WIFI_SLOT_COUNT) return;
  wifiPrefs.putString(wifiSsidKey(slot), wifiSsids[slot]);
  wifiPrefs.putString(wifiPassKey(slot), wifiPasses[slot]);
}

void saveActiveWiFiSlot(uint8_t slot) {
  if (slot >= WIFI_SLOT_COUNT) return;
  activeWifiSlot = slot;
  wifiPrefs.putUChar("active", activeWifiSlot);
  lastConnectedWifiSsid = wifiSsids[slot];
  wifiPrefs.putString("last_ssid", lastConnectedWifiSsid);
}

void printWiFiCredentials() {
  Serial.println("WiFi accounts:");
  for (uint8_t i = 0; i < WIFI_SLOT_COUNT; i++) {
    Serial.printf("%u. %s=", i + 1, wifiSsidKey(i));
    Serial.print(wifiSsids[i].isEmpty() ? "<empty>" : wifiSsids[i]);
    Serial.printf(" %s=", wifiPassKey(i));
    Serial.print(wifiPasses[i].isEmpty() ? "<empty>" : "<set>");
    if (i == activeWifiSlot) Serial.print(" active");
    Serial.print("\r\n");
  }
}

bool connectWiFiSlot(uint8_t slot) {
  if (slot >= WIFI_SLOT_COUNT || wifiSsids[slot].isEmpty()) return false;

  Serial.printf("WiFi try slot %u SSID=%s\r\n", slot + 1, wifiSsids[slot].c_str());
  displayStatus("WiFi", wifiSsids[slot].c_str(), "Connecting...");

  WiFi.disconnect(false, false);
  delay(200);
  WiFi.begin(wifiSsids[slot].c_str(), wifiPasses[slot].c_str());
  const uint32_t startedAt = millis();

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print('.');
    if (millis() - startedAt > 15000) {
      Serial.printf("\r\nWiFi slot %u timeout\r\n", slot + 1);
      WiFi.disconnect(false, false);
      delay(200);
      return false;
    }
  }

  saveActiveWiFiSlot(slot);
  Serial.printf("\r\nWiFi connected slot=%u IP=%s\r\n", slot + 1, WiFi.localIP().toString().c_str());
  displayStatus("WiFi OK", wifiSsids[slot].c_str(), WiFi.localIP().toString().c_str());
  return true;
}
bool connectWiFi() {
  wifiManuallyStopped = false;
  displayStatus("WiFi", "Connecting...");
  Serial.println("WiFi connecting...");

  WiFi.setHostname("Radio-Z3");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);

  for (uint8_t attempt = 0; attempt < WIFI_SLOT_COUNT; attempt++) {
    const uint8_t slot = (activeWifiSlot + attempt) % WIFI_SLOT_COUNT;
    if (connectWiFiSlot(slot)) return true;
  }

  Serial.println("WiFi timeout: no saved account connected");
  displayStatus("WiFi ERROR", "No account");
  return false;
}

bool parseStreamUrl(const char *url, char *host, size_t hostSize, uint16_t &port,
                    char *path, size_t pathSize, bool &useHttps) {
  constexpr const char *HTTP_PREFIX = "http://";
  constexpr const char *HTTPS_PREFIX = "https://";

  const char *authority = nullptr;
  if (strncmp(url, HTTP_PREFIX, strlen(HTTP_PREFIX)) == 0) {
    authority = url + strlen(HTTP_PREFIX);
    port = 80;
    useHttps = false;
  } else if (strncmp(url, HTTPS_PREFIX, strlen(HTTPS_PREFIX)) == 0) {
    authority = url + strlen(HTTPS_PREFIX);
    port = 443;
    useHttps = true;
  } else {
    return false;
  }

  const char *pathStart = strchr(authority, '/');
  const size_t authorityLength = pathStart ? static_cast<size_t>(pathStart - authority) : strlen(authority);
  if (authorityLength == 0 || authorityLength >= 96) return false;

  char authorityCopy[96];
  memcpy(authorityCopy, authority, authorityLength);
  authorityCopy[authorityLength] = '\0';

  char *portSeparator = strrchr(authorityCopy, ':');
  if (portSeparator) {
    *portSeparator++ = '\0';
    char *end = nullptr;
    const long parsedPort = strtol(portSeparator, &end, 10);
    if (*portSeparator == '\0' || *end != '\0' || parsedPort < 1 || parsedPort > 65535) return false;
    port = static_cast<uint16_t>(parsedPort);
  }

  if (authorityCopy[0] == '\0' || strlen(authorityCopy) >= hostSize) return false;
  strcpy(host, authorityCopy);
  snprintf(path, pathSize, "%s", pathStart ? pathStart : "/");
  return true;
}

static bool openStream() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Cannot play: WiFi is disconnected");
    displayStatus("WiFi ERROR", "Disconnected");
    return false;
  }

  char host[96];
  char path[STATION_URL_LEN];
  uint16_t port = 80;
  bool useHttps = false;
  if (!parseStreamUrl(activeStation().url, host, sizeof(host), port, path, sizeof(path), useHttps)) {
    Serial.println("Only valid http:// or https:// URLs are supported");
    displayStatus("URL ERROR", "Use http/https URL");
    return false;
  }

  displayCurrentStation("Connecting");
  Serial.printf("Connecting to %s: %s\r\n", isDirectStation ? "direct URL" : "station", activeStation().url);
  radioHttpClient.stop();
  radioHttpsClient.stop();
  streamUsesHttps = useHttps;
  if (useHttps) {
    radioHttpsClient.setInsecure();
    radioClient = &radioHttpsClient;
  } else {
    radioClient = &radioHttpClient;
  }
  clearMetadata();
  currentBitrateKbps = 0;

  if (!radioClient->connect(host, port)) {
    Serial.println("Stream connection failed");
    displayStatus("RADIO ERROR", "Connect failed");
    return false;
  }

  radioClient->printf("GET %s HTTP/1.0\r\n", path);
  radioClient->printf("Host: %s\r\n", host);
  radioClient->print("User-Agent: ESP32S3-VS1053\r\n");
  radioClient->print("Icy-MetaData: 1\r\n");
  radioClient->print("Connection: close\r\n\r\n");

  bool headerDone = false;
  bool responseOk = false;
  const uint32_t startedAt = millis();
  while (radioClient->connected() && millis() - startedAt < 10000) {
    String line = radioClient->readStringUntil('\n');
    line.trim();
    if (line.startsWith("HTTP/1.") || line.startsWith("ICY")) {
      responseOk = line.indexOf(" 200 ") >= 0;
    }
    String lowerLine = line;
    lowerLine.toLowerCase();
    if (lowerLine.startsWith("icy-metaint:")) {
      icyMetaInterval = static_cast<uint32_t>(lowerLine.substring(12).toInt());
      bytesUntilMeta = icyMetaInterval;
    }
    if (lowerLine.startsWith("icy-br:")) {
      currentBitrateKbps = static_cast<uint16_t>(lowerLine.substring(7).toInt());
    }
    if (line.length() == 0) {
      headerDone = true;
      break;
    }
  }

  if (!headerDone || !responseOk) {
    Serial.println("Invalid or unsuccessful stream response");
    displayStatus("RADIO ERROR", "Bad HTTP response");
    radioClient->stop();
    return false;
  }

  xStreamBufferReset(audioBuffer);
  bytesReceived = 0;
  bytesPlayed = 0;
  nextSDProgressAt = millis() + 3000;
  primeStreamBuffer();
  lastStreamReadAt = millis();
  isPlaying = true;
  playbackPaused = radioMuted;
  displayCurrentStation(radioMuted ? "MUTED" : "PLAYING");
  Serial.printf("Stream started%s\r\n", icyMetaInterval ? " with metadata" : "");
  if (currentBitrateKbps > 0) Serial.printf("bitrate=%u kbps\r\n", currentBitrateKbps);
  Serial.printf("station_changed=%s\r\n", activeStation().name);
  printMeta();
  return true;
}

bool connectStream() {
  // Socket setup may block the loop. Publish before it, retaining red on retries.
  publishSmartDisplay();
  const bool started = openStream();
  streamFailed = !started;
  publishSmartDisplay();
  return started;
}

bool startRadioPlayback() {
  streamControlBusy = true;
  stopPlayback();
  resetVS1053AudioDecoder();
  playbackRequested = true;
  const bool started = connectStream();
  if (started) {
    startAudioTask();
  } else {
    nextReconnectAt = millis() + 5000;
  }
  streamControlBusy = false;
  return started;
}

bool startAdjacentRadioStation(int8_t direction) {
  if (direction == 0) return false;
  if (isDirectStation) {
    Serial.println("Direct URL has no station slot. Use slot <n> first.");
    return false;
  }

  const int step = direction > 0 ? 1 : -1;
  for (size_t offset = 1; offset <= STATION_COUNT; ++offset) {
    int candidate = static_cast<int>(currentStation) + step * static_cast<int>(offset);
    while (candidate < 0) candidate += STATION_COUNT;
    candidate %= STATION_COUNT;
    if (!stations[candidate].url[0]) continue;

    currentStation = static_cast<uint8_t>(candidate);
    saveCurrentStation();
    Serial.printf("station=%u\r\n", currentStation + 1);
    Serial.printf("station_changed=%s\r\n", stations[currentStation].name);
    return startRadioPlayback();
  }

  Serial.println("No configured station slots found.");
  return false;
}

void stopPlayback() {
  streamFailed = false;
  if (radioMuted) {
    volumeLevel = volumeBeforeRadioMute;
    radioMuted = false;
    applyAudioSettings();
  }
  const bool wasMIDIPlayback = midiSequencerActive || (sdFilePlayback && isMIDIFileName(sdAudioFileName));
  if (wasMIDIPlayback) silenceMIDIChannels();
  playbackPaused = false;
  playbackPausedAt = 0;
  playbackRequested = false;
  isPlaying = false;
  radioHttpClient.stop();
  radioHttpsClient.stop();
  if (sdAudioFile) sdAudioFile.close();
  sdFilePlayback = false;
  sdAudioFileName[0] = '\0';
  sdTrackTitle[0] = '\0';
  sdTrackArtist[0] = '\0';
  currentSDTrackIndex = 0;
  sdAudioFileSize = 0;
  nextSDProgressAt = 0;
  sdAudioHoldUntil = 0;
  sdMidiDurationMs = 0;
  resetMIDISequencer();
  currentBitrateKbps = 0;
  xStreamBufferReset(audioBuffer);
  displayCurrentStation("STOPPED");
  Serial.println("Playback stopped");
}


void readStreamToBuffer() {
  if (streamControlBusy) return;

  static uint8_t networkBuffer[2048];

  if (!isPlaying) return;

  // Return to loop() between chunks even when the stream never runs dry.
  int count = 0;
  if (radioClient->available() > 0) {
    serviceTCPCommands();
    if (!isPlaying || sdFilePlayback) return;
    count = radioClient->read(networkBuffer, sizeof(networkBuffer));
  }
  if (count <= 0) {
    // A half-open TCP socket can stay connected indefinitely. Drain audio first.
    if (!playbackRequested || xStreamBufferBytesAvailable(audioBuffer)) return;
    const bool connected = radioClient->connected();
    if (connected && millis() - lastStreamReadAt < STREAM_IDLE_MS) return;
    if (connected) ++streamStalls;
    Serial.printf("Stream %s; reconnecting\r\n", connected ? "stalled" : "disconnected");
    streamFailed = true;
    isPlaying = false;
    nextReconnectAt = millis() + (!connected && !bytesReceived ? 2000U : 0U);
    return;
  }
  lastStreamReadAt = millis();
  bytesReceived += count;

  {
    size_t offset = 0;
    while (isPlaying && offset < static_cast<size_t>(count)) {
      serviceTCPCommands();
      if (icyMetaInterval == 0) {
        sendAudioToBuffer(networkBuffer + offset, count - offset);
        break;
      }

      if (icyReadingMetadata) {
        const size_t remainingInPacket = static_cast<size_t>(count) - offset;
        const size_t remainingMeta = icyMetaBytesExpected - icyMetaBytesRead;
        const size_t take = min(remainingInPacket, remainingMeta);
        for (size_t i = 0; i < take; i++) {
          if (icyMetaBytesRead < sizeof(icyMetaBuffer) - 1) icyMetaBuffer[icyMetaBytesRead] = static_cast<char>(networkBuffer[offset + i]);
          icyMetaBytesRead++;
        }
        offset += take;

        if (icyMetaBytesRead >= icyMetaBytesExpected) {
          const size_t stored = min(static_cast<size_t>(icyMetaBytesExpected), sizeof(icyMetaBuffer) - 1);
          icyMetaBuffer[stored] = '\0';
          processIcyMetadataBlock(icyMetaBuffer, stored);
          icyReadingMetadata = false;
          icyMetaBytesExpected = 0;
          icyMetaBytesRead = 0;
          bytesUntilMeta = icyMetaInterval;
        }
        continue;
      }

      if (bytesUntilMeta == 0) {
        const uint8_t metadataLengthByte = networkBuffer[offset++];
        icyMetaBytesExpected = static_cast<uint16_t>(metadataLengthByte) * 16;
        icyMetaBytesRead = 0;
        if (icyMetaBytesExpected == 0) {
          bytesUntilMeta = icyMetaInterval;
        } else {
          icyReadingMetadata = true;
        }
        continue;
      }

      const size_t audioBytes = min(static_cast<size_t>(count) - offset, static_cast<size_t>(bytesUntilMeta));
      sendAudioToBuffer(networkBuffer + offset, audioBytes);
      offset += audioBytes;
      bytesUntilMeta -= audioBytes;
    }
  }
}


void resetMIDISequencer() {
  memset(midiTracks, 0, sizeof(midiTracks));
  midiTrackCount = 0;
  midiTicksPerQuarter = 0;
  midiTempoUsPerQuarter = 500000;
  midiTempoAnchorTick = 0;
  midiTempoAnchorMs = 0;
  midiSequencerActive = false;
}

const char *sdCardTypeName(uint8_t cardType) {
  switch (cardType) {
    case CARD_MMC: return "MMC";
    case CARD_SD: return "SDSC";
    case CARD_SDHC: return "SDHC/SDXC";
    default: return "UNKNOWN";
  }
}

bool mountSDCard() {
  if (sdMounted) return true;
  sdMounted = SD.begin(SD_CS, SPI);
  return sdMounted;
}

const char *baseFileName(const char *path) {
  const char *slash = strrchr(path, '/');
  return slash ? slash + 1 : path;
}

bool isMP3FileName(const char *name) {
  const char *dot = strrchr(name, '.');
  return dot && strcasecmp(dot, ".mp3") == 0;
}

bool isMIDIFileName(const char *name) {
  const char *dot = strrchr(name, '.');
  return dot && (strcasecmp(dot, ".mid") == 0 || strcasecmp(dot, ".midi") == 0);
}

bool isSDAudioFileName(const char *name) {
  return isMP3FileName(name) || isMIDIFileName(name);
}

void printSDTrackLine(uint16_t index, const char *name, uint64_t sizeBytes) {
  Serial.printf("[%02u]   %s   %.1f mb\r\n", index, baseFileName(name), sizeBytes / 1000000.0);
}

void printSDRootFiles() {
  File root = SD.open("/");
  if (!root) {
    Serial.println("sd_root=open_failed");
    return;
  }
  if (!root.isDirectory()) {
    Serial.println("sd_root=not_directory");
    root.close();
    return;
  }

  size_t count = 0;
  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    if (!file.isDirectory() && isSDAudioFileName(file.name())) {
      ++count;
      printSDTrackLine(count, file.name(), file.size());
    }
    file.close();
    if (count >= 32) {
      Serial.println("  ...");
      break;
    }
  }
  if (count == 0) Serial.println("  <no mp3/midi files>");
  root.close();
}

void printSDInfo() {
  if (!mountSDCard()) {
    Serial.printf("sd=not_mounted\r\n");
    Serial.printf("sd_cs=GPIO%u\r\n", SD_CS);
    Serial.println("Check microSD card, 3.3V power, common GND, SPI pins, and CS wire.");
    return;
  }

  const uint8_t cardType = SD.cardType();
  if (cardType == CARD_NONE) {
    Serial.println("sd=no_card");
    return;
  }

  Serial.println("sd=mounted");
  Serial.printf("sd_cs=GPIO%u\r\n", SD_CS);
  Serial.printf("sd_type=%s\r\n", sdCardTypeName(cardType));
  Serial.printf("sd_size_mb=%llu\r\n", static_cast<unsigned long long>(SD.cardSize() / (1024ULL * 1024ULL)));
  Serial.println("sd_root:");
  printSDRootFiles();
}

bool openSDFilePath(const char *requestedPath) {
  char path[128];
  snprintf(path, sizeof(path), "%s", requestedPath);
  trimInPlace(path);
  if (!path[0]) return false;

  char normalized[128];
  if (path[0] == '/') snprintf(normalized, sizeof(normalized), "%s", path);
  else snprintf(normalized, sizeof(normalized), "/%s", path);

  sdAudioFile = SD.open(normalized, FILE_READ);
  if (!sdAudioFile || sdAudioFile.isDirectory()) {
    if (sdAudioFile) sdAudioFile.close();
    return false;
  }

  snprintf(sdAudioFileName, sizeof(sdAudioFileName), "%s", normalized);
  sdAudioFileSize = sdAudioFile.size();
  return true;
}

uint32_t readSynchsafeUInt32(const uint8_t *bytes) {
  return (static_cast<uint32_t>(bytes[0] & 0x7F) << 21) |
         (static_cast<uint32_t>(bytes[1] & 0x7F) << 14) |
         (static_cast<uint32_t>(bytes[2] & 0x7F) << 7) |
         static_cast<uint32_t>(bytes[3] & 0x7F);
}

uint32_t readBigEndianUInt32(const uint8_t *bytes) {
  return (static_cast<uint32_t>(bytes[0]) << 24) |
         (static_cast<uint32_t>(bytes[1]) << 16) |
         (static_cast<uint32_t>(bytes[2]) << 8) |
         static_cast<uint32_t>(bytes[3]);
}

uint16_t readBigEndianUInt16(const uint8_t *bytes) {
  return (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1];
}

bool skipFileBytes(File &file, uint32_t count) {
  const uint32_t next = file.position() + count;
  return next <= file.size() && file.seek(next);
}

uint32_t readMIDIVarLen(File &file, uint32_t trackEnd, bool &ok) {
  uint32_t value = 0;
  ok = false;

  for (uint8_t i = 0; i < 4 && file.position() < trackEnd; ++i) {
    const int byteValue = file.read();
    if (byteValue < 0) return 0;
    value = (value << 7) | (byteValue & 0x7F);
    if ((byteValue & 0x80) == 0) {
      ok = true;
      return value;
    }
  }

  return 0;
}

uint8_t midiChannelDataLength(uint8_t status) {
  const uint8_t type = status & 0xF0;
  if (type == 0xC0 || type == 0xD0) return 1;
  if (type >= 0x80 && type <= 0xE0) return 2;
  return 0;
}

bool scheduleNextMIDIEvent(MIDITrackState &track) {
  if (!track.active) return false;
  if (!sdAudioFile.seek(track.pos)) {
    track.active = false;
    return false;
  }

  bool ok = false;
  const uint32_t delta = readMIDIVarLen(sdAudioFile, track.end, ok);
  if (!ok) {
    track.active = false;
    return false;
  }

  track.nextTick += delta;
  track.pos = sdAudioFile.position();
  return true;
}

uint32_t currentMIDITick() {
  if (!midiSequencerActive || midiTicksPerQuarter == 0) return 0;
  const uint32_t elapsedMs = millis() - midiTempoAnchorMs;
  const uint64_t elapsedTicks = (static_cast<uint64_t>(elapsedMs) * 1000ULL * midiTicksPerQuarter) / midiTempoUsPerQuarter;
  return midiTempoAnchorTick + static_cast<uint32_t>(elapsedTicks);
}

void updateMIDITempo(uint32_t tick, uint32_t tempoUsPerQuarter) {
  if (tempoUsPerQuarter == 0) return;
  midiTempoAnchorTick = tick;
  midiTempoAnchorMs = millis();
  midiTempoUsPerQuarter = tempoUsPerQuarter;
}

void sendMIDIChannelEvent(uint8_t status, uint8_t data1, uint8_t data2) {
  sendRealtimeMIDI(status, data1, data2);
  bytesPlayed += midiChannelDataLength(status) + 1;
}

bool processMIDIEvent(MIDITrackState &track) {
  if (!track.active || !sdAudioFile.seek(track.pos)) {
    track.active = false;
    return false;
  }

  const int statusOrData = sdAudioFile.read();
  if (statusOrData < 0) {
    track.active = false;
    return false;
  }

  uint8_t status = static_cast<uint8_t>(statusOrData);
  uint8_t data1 = 0;
  bool hasData1 = false;

  if (status < 0x80) {
    if (track.runningStatus == 0) {
      track.active = false;
      return false;
    }
    data1 = status;
    hasData1 = true;
    status = track.runningStatus;
  } else if (status < 0xF0) {
    track.runningStatus = status;
  }

  if (status == 0xFF) {
    const int metaTypeValue = sdAudioFile.read();
    if (metaTypeValue < 0) {
      track.active = false;
      return false;
    }
    bool ok = false;
    const uint32_t metaLength = readMIDIVarLen(sdAudioFile, track.end, ok);
    if (!ok || sdAudioFile.position() + metaLength > track.end) {
      track.active = false;
      return false;
    }

    if (metaTypeValue == 0x51 && metaLength == 3) {
      uint8_t tempoBytes[3];
      if (sdAudioFile.read(tempoBytes, sizeof(tempoBytes)) != sizeof(tempoBytes)) {
        track.active = false;
        return false;
      }
      const uint32_t tempo = (static_cast<uint32_t>(tempoBytes[0]) << 16) |
                             (static_cast<uint32_t>(tempoBytes[1]) << 8) |
                             tempoBytes[2];
      updateMIDITempo(track.nextTick, tempo);
    } else {
      if (!skipFileBytes(sdAudioFile, metaLength)) {
        track.active = false;
        return false;
      }
    }

    if (metaTypeValue == 0x2F) {
      track.active = false;
      return false;
    }
  } else if (status == 0xF0 || status == 0xF7) {
    bool ok = false;
    const uint32_t sysexLength = readMIDIVarLen(sdAudioFile, track.end, ok);
    if (!ok || !skipFileBytes(sdAudioFile, sysexLength)) {
      track.active = false;
      return false;
    }
  } else {
    const uint8_t dataLength = midiChannelDataLength(status);
    if (dataLength == 0) {
      track.active = false;
      return false;
    }
    if (!hasData1) {
      const int value = sdAudioFile.read();
      if (value < 0) {
        track.active = false;
        return false;
      }
      data1 = static_cast<uint8_t>(value);
    }

    uint8_t data2 = 0;
    if (dataLength == 2) {
      const int value = sdAudioFile.read();
      if (value < 0) {
        track.active = false;
        return false;
      }
      data2 = static_cast<uint8_t>(value);
    }
    sendMIDIChannelEvent(status, data1, data2);
  }

  track.pos = sdAudioFile.position();
  return scheduleNextMIDIEvent(track);
}

bool anyMIDITrackActive() {
  for (uint8_t i = 0; i < midiTrackCount; ++i) {
    if (midiTracks[i].active) return true;
  }
  return false;
}

bool startMIDISequencer() {
  resetMIDISequencer();

  uint8_t header[14];
  if (!sdAudioFile.seek(0) || sdAudioFile.read(header, sizeof(header)) != sizeof(header)) return false;
  if (memcmp(header, "MThd", 4) != 0) return false;

  const uint32_t headerLength = readBigEndianUInt32(header + 4);
  const uint16_t fileTrackCount = readBigEndianUInt16(header + 10);
  const uint16_t division = readBigEndianUInt16(header + 12);
  if (headerLength < 6 || fileTrackCount == 0 || (division & 0x8000) || division == 0) return false;

  midiTicksPerQuarter = division;
  midiTrackCount = min(static_cast<uint16_t>(MIDI_TRACK_LIMIT), fileTrackCount);
  if (headerLength > 6 && !skipFileBytes(sdAudioFile, headerLength - 6)) return false;

  uint8_t storedTracks = 0;
  for (uint16_t trackIndex = 0; trackIndex < fileTrackCount && sdAudioFile.position() + 8 <= sdAudioFile.size(); ++trackIndex) {
    uint8_t trackHeader[8];
    if (sdAudioFile.read(trackHeader, sizeof(trackHeader)) != sizeof(trackHeader)) break;
    if (memcmp(trackHeader, "MTrk", 4) != 0) break;
    const uint32_t trackLength = readBigEndianUInt32(trackHeader + 4);
    const uint32_t trackStart = sdAudioFile.position();
    const uint32_t trackEnd = min(static_cast<uint32_t>(sdAudioFile.size()), trackStart + trackLength);

    if (storedTracks < MIDI_TRACK_LIMIT) {
      MIDITrackState &track = midiTracks[storedTracks++];
      track.pos = trackStart;
      track.end = trackEnd;
      track.nextTick = 0;
      track.runningStatus = 0;
      track.active = true;
      scheduleNextMIDIEvent(track);
    }
    sdAudioFile.seek(trackEnd);
  }

  midiTrackCount = storedTracks;
  if (midiTrackCount == 0) return false;
  if (!prepareRealtimeMIDI()) return false;

  midiTempoUsPerQuarter = 500000;
  midiTempoAnchorTick = 0;
  midiTempoAnchorMs = millis();
  midiSequencerActive = true;
  Serial.printf("midi_tracks=%u ppq=%u\r\n", midiTrackCount, midiTicksPerQuarter);
  return true;
}

void serviceMIDISequencer() {
  if (!midiSequencerActive || playbackPaused) return;

  uint8_t guard = 0;
  while (guard++ < 48) {
    const uint32_t dueTick = currentMIDITick();
    MIDITrackState *nextTrack = nullptr;
    for (uint8_t i = 0; i < midiTrackCount; ++i) {
      if (!midiTracks[i].active || midiTracks[i].nextTick > dueTick) continue;
      if (!nextTrack || midiTracks[i].nextTick < nextTrack->nextTick) nextTrack = &midiTracks[i];
    }

    if (!nextTrack) break;
    processMIDIEvent(*nextTrack);
  }

  if (!anyMIDITrackActive()) {
    finishSDAudioPlayback();
  }
}

uint32_t readMIDIDurationMs(File &file) {
  uint8_t header[14];
  if (!file.seek(0) || file.read(header, sizeof(header)) != sizeof(header)) return 0;
  if (memcmp(header, "MThd", 4) != 0) return 0;

  const uint32_t headerLength = readBigEndianUInt32(header + 4);
  if (headerLength < 6) return 0;

  const uint16_t trackCount = readBigEndianUInt16(header + 10);
  const uint16_t division = readBigEndianUInt16(header + 12);
  if (trackCount == 0 || (division & 0x8000)) return 0;

  const uint16_t ticksPerQuarter = division;
  if (ticksPerQuarter == 0) return 0;
  if (headerLength > 6 && !skipFileBytes(file, headerLength - 6)) return 0;

  uint64_t maxTrackUs = 0;

  for (uint16_t track = 0; track < trackCount && file.position() + 8 <= file.size(); ++track) {
    uint8_t trackHeader[8];
    if (file.read(trackHeader, sizeof(trackHeader)) != sizeof(trackHeader)) break;
    if (memcmp(trackHeader, "MTrk", 4) != 0) break;

    const uint32_t trackLength = readBigEndianUInt32(trackHeader + 4);
    const uint32_t trackStart = file.position();
    const uint32_t trackEnd = min(static_cast<uint32_t>(file.size()), trackStart + trackLength);
    uint32_t tempoUsPerQuarter = 500000;
    uint64_t elapsedUs = 0;
    uint8_t runningStatus = 0;

    while (file.position() < trackEnd) {
      bool ok = false;
      const uint32_t delta = readMIDIVarLen(file, trackEnd, ok);
      if (!ok) break;
      elapsedUs += (static_cast<uint64_t>(delta) * tempoUsPerQuarter) / ticksPerQuarter;

      const int statusOrData = file.read();
      if (statusOrData < 0) break;

      uint8_t status = static_cast<uint8_t>(statusOrData);
      uint8_t dataAlreadyRead = 0;
      if (status < 0x80) {
        if (runningStatus == 0) break;
        status = runningStatus;
        dataAlreadyRead = 1;
      } else if (status < 0xF0) {
        runningStatus = status;
      }

      if (status == 0xFF) {
        const int metaTypeValue = file.read();
        if (metaTypeValue < 0) break;
        const uint8_t metaType = static_cast<uint8_t>(metaTypeValue);
        const uint32_t metaLength = readMIDIVarLen(file, trackEnd, ok);
        if (!ok || file.position() + metaLength > trackEnd) break;

        if (metaType == 0x51 && metaLength == 3) {
          uint8_t tempoBytes[3];
          if (file.read(tempoBytes, sizeof(tempoBytes)) != sizeof(tempoBytes)) break;
          tempoUsPerQuarter = (static_cast<uint32_t>(tempoBytes[0]) << 16) |
                              (static_cast<uint32_t>(tempoBytes[1]) << 8) |
                              tempoBytes[2];
        } else {
          if (!skipFileBytes(file, metaLength)) break;
        }

        if (metaType == 0x2F) break;
        continue;
      }

      if (status == 0xF0 || status == 0xF7) {
        const uint32_t sysexLength = readMIDIVarLen(file, trackEnd, ok);
        if (!ok || !skipFileBytes(file, sysexLength)) break;
        continue;
      }

      const uint8_t dataLength = midiChannelDataLength(status);
      if (dataLength == 0 || dataAlreadyRead > dataLength) break;
      if (!skipFileBytes(file, dataLength - dataAlreadyRead)) break;
    }

    if (elapsedUs > maxTrackUs) maxTrackUs = elapsedUs;
    file.seek(trackEnd);
  }

  file.seek(0);
  if (maxTrackUs == 0) return 0;
  const uint64_t durationWithTail = (maxTrackUs / 1000ULL) + 1500ULL;
  return durationWithTail > 0xFFFFFFFFULL ? 0xFFFFFFFFUL : static_cast<uint32_t>(durationWithTail);
}

uint16_t mp3BitrateFromHeader(uint32_t header) {
  if ((header & 0xFFE00000UL) != 0xFFE00000UL) return 0;

  const uint8_t versionId = (header >> 19) & 0x03;
  const uint8_t layerId = (header >> 17) & 0x03;
  const uint8_t bitrateIndex = (header >> 12) & 0x0F;
  if (versionId == 1 || layerId == 0 || bitrateIndex == 0 || bitrateIndex == 0x0F) return 0;

  static const uint16_t mpeg1Layer1[] = {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0};
  static const uint16_t mpeg1Layer2[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
  static const uint16_t mpeg1Layer3[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
  static const uint16_t mpeg2Layer1[] = {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0};
  static const uint16_t mpeg2Layer23[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};

  if (versionId == 3) {
    if (layerId == 3) return mpeg1Layer1[bitrateIndex];
    if (layerId == 2) return mpeg1Layer2[bitrateIndex];
    return mpeg1Layer3[bitrateIndex];
  }

  if (layerId == 3) return mpeg2Layer1[bitrateIndex];
  return mpeg2Layer23[bitrateIndex];
}

uint32_t mp3DataStartOffset(File &file) {
  uint8_t header[10];
  if (!file.seek(0) || file.read(header, sizeof(header)) != sizeof(header)) return 0;
  if (memcmp(header, "ID3", 3) != 0) return 0;

  uint32_t offset = 10 + readSynchsafeUInt32(header + 6);
  if (header[5] & 0x10) offset += 10;  // footer present
  return offset < file.size() ? offset : 0;
}

uint16_t readMP3BitrateKbps(File &file) {
  uint32_t pos = mp3DataStartOffset(file);
  const uint32_t maxScanEnd = min(static_cast<uint32_t>(file.size()), static_cast<uint32_t>(pos + 4096UL));

  if (!file.seek(pos)) return 0;
  uint8_t window[4] = {};
  size_t filled = 0;

  while (pos < maxScanEnd) {
    const int byteValue = file.read();
    if (byteValue < 0) break;
    ++pos;
    window[0] = window[1];
    window[1] = window[2];
    window[2] = window[3];
    window[3] = static_cast<uint8_t>(byteValue);
    if (filled < 4) {
      ++filled;
      continue;
    }

    const uint32_t header = (static_cast<uint32_t>(window[0]) << 24) |
                            (static_cast<uint32_t>(window[1]) << 16) |
                            (static_cast<uint32_t>(window[2]) << 8) |
                            static_cast<uint32_t>(window[3]);
    const uint16_t bitrate = mp3BitrateFromHeader(header);
    if (bitrate > 0) return bitrate;
  }

  return 0;
}

void cleanID3Text(char *text) {
  char *write = text;
  bool previousSpace = false;
  for (char *read = text; *read; ++read) {
    const unsigned char c = static_cast<unsigned char>(*read);
    if (c < 32) {
      if (!previousSpace && write != text) {
        *write++ = ' ';
        previousSpace = true;
      }
      continue;
    }
    if (isspace(c)) {
      if (!previousSpace && write != text) {
        *write++ = ' ';
        previousSpace = true;
      }
      continue;
    }
    *write++ = static_cast<char>(c);
    previousSpace = false;
  }
  *write = '\0';
  trimInPlace(text);
}

void appendUtf8Codepoint(char *dest, size_t destSize, size_t &out, uint32_t codepoint) {
  if (out >= destSize - 1 || codepoint == 0) return;

  if (codepoint < 0x80) {
    dest[out++] = static_cast<char>(codepoint);
  } else if (codepoint < 0x800 && out + 2 < destSize) {
    dest[out++] = static_cast<char>(0xC0 | (codepoint >> 6));
    dest[out++] = static_cast<char>(0x80 | (codepoint & 0x3F));
  } else if (out + 3 < destSize) {
    dest[out++] = static_cast<char>(0xE0 | (codepoint >> 12));
    dest[out++] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
    dest[out++] = static_cast<char>(0x80 | (codepoint & 0x3F));
  }
}

void copyID3TextFrame(const uint8_t *data, size_t length, char *dest, size_t destSize) {
  if (!data || length == 0 || destSize == 0) return;

  dest[0] = '\0';
  const uint8_t encoding = data[0];
  size_t out = 0;

  if (encoding == 1 || encoding == 2) {
    size_t pos = 1;
    if (length >= 3 && ((data[1] == 0xFF && data[2] == 0xFE) || (data[1] == 0xFE && data[2] == 0xFF))) pos = 3;
    const bool littleEndian = length >= 3 && data[1] == 0xFF && data[2] == 0xFE;
    for (; pos + 1 < length && out < destSize - 1; pos += 2) {
      const uint16_t code = littleEndian
                                ? (static_cast<uint16_t>(data[pos]) | (static_cast<uint16_t>(data[pos + 1]) << 8))
                                : ((static_cast<uint16_t>(data[pos]) << 8) | data[pos + 1]);
      if (code == 0) continue;
      appendUtf8Codepoint(dest, destSize, out, code);
    }
  } else {
    for (size_t pos = 1; pos < length && out < destSize - 1; ++pos) {
      if (data[pos] == 0) continue;
      dest[out++] = static_cast<char>(data[pos]);
    }
  }

  dest[out] = '\0';
  cleanID3Text(dest);
}

bool readID3v1Metadata(File &file) {
  if (file.size() < 128) return false;

  uint8_t tag[128];
  if (!file.seek(file.size() - 128) || file.read(tag, sizeof(tag)) != sizeof(tag)) return false;
  if (memcmp(tag, "TAG", 3) != 0) return false;

  char title[31] = {};
  char artist[31] = {};
  memcpy(title, tag + 3, 30);
  memcpy(artist, tag + 33, 30);
  cleanID3Text(title);
  cleanID3Text(artist);

  if (title[0]) snprintf(sdTrackTitle, sizeof(sdTrackTitle), "%s", title);
  if (artist[0]) snprintf(sdTrackArtist, sizeof(sdTrackArtist), "%s", artist);
  return sdTrackTitle[0] || sdTrackArtist[0];
}

bool readID3v2Metadata(File &file) {
  uint8_t header[10];
  if (!file.seek(0) || file.read(header, sizeof(header)) != sizeof(header)) return false;
  if (memcmp(header, "ID3", 3) != 0) return false;

  const uint8_t version = header[3];
  if (version < 3 || version > 4) return false;

  const uint32_t tagSize = readSynchsafeUInt32(header + 6);
  const uint32_t tagEnd = 10 + tagSize;
  uint32_t pos = 10;

  while (pos + 10 <= tagEnd && pos + 10 <= file.size()) {
    uint8_t frameHeader[10];
    if (!file.seek(pos) || file.read(frameHeader, sizeof(frameHeader)) != sizeof(frameHeader)) break;
    if (frameHeader[0] == 0) break;

    char frameId[5] = {};
    memcpy(frameId, frameHeader, 4);
    const uint32_t frameSize = version == 4 ? readSynchsafeUInt32(frameHeader + 4) : readBigEndianUInt32(frameHeader + 4);
    pos += 10;
    if (frameSize == 0 || pos + frameSize > tagEnd || pos + frameSize > file.size()) break;

    const bool wantedTitle = strcmp(frameId, "TIT2") == 0;
    const bool wantedArtist = strcmp(frameId, "TPE1") == 0;
    if ((wantedTitle && !sdTrackTitle[0]) || (wantedArtist && !sdTrackArtist[0])) {
      const size_t readLength = min(static_cast<size_t>(frameSize), static_cast<size_t>(160));
      uint8_t frameData[160];
      if (file.seek(pos) && file.read(frameData, readLength) == readLength) {
        copyID3TextFrame(frameData, readLength, wantedTitle ? sdTrackTitle : sdTrackArtist, META_TITLE_LEN);
      }
      if (sdTrackTitle[0] && sdTrackArtist[0]) return true;
    }

    pos += frameSize;
  }

  return sdTrackTitle[0] || sdTrackArtist[0];
}

void loadSDAudioMetadata() {
  sdTrackTitle[0] = '\0';
  sdTrackArtist[0] = '\0';

  if (isMP3FileName(sdAudioFileName)) {
    readID3v2Metadata(sdAudioFile);
    if (!sdTrackTitle[0] || !sdTrackArtist[0]) readID3v1Metadata(sdAudioFile);
  }

  if (!sdTrackTitle[0]) snprintf(sdTrackTitle, sizeof(sdTrackTitle), "%s", baseFileName(sdAudioFileName));
  if (!sdTrackArtist[0]) snprintf(sdTrackArtist, sizeof(sdTrackArtist), "%s", isMIDIFileName(sdAudioFileName) ? "MIDI file" : "Unknown artist");
  sdAudioFile.seek(0);
}

bool findSDTrackPathByIndex(uint16_t requestedIndex, char *path, size_t pathSize) {
  if (requestedIndex == 0) return false;

  File root = SD.open("/");
  if (!root || !root.isDirectory()) {
    if (root) root.close();
    return false;
  }

  uint16_t index = 0;
  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    if (!file.isDirectory() && isSDAudioFileName(file.name())) {
      ++index;
      if (index == requestedIndex) {
        snprintf(path, pathSize, "/%s", baseFileName(file.name()));
        file.close();
        root.close();
        return true;
      }
    }
    file.close();
  }

  root.close();
  return false;
}

namespace {

constexpr uint32_t MAX_ID3_COVER_BYTES = 1024UL * 1024UL;
constexpr size_t COVER_RAW_CHUNK_BYTES = 144;

bool skipID3TerminatedText(File &file, uint32_t &position, uint32_t end, uint8_t encoding) {
  const bool twoByte = encoding == 1 || encoding == 2;
  while (position < end) {
    const int value = file.read();
    if (value < 0) return false;
    ++position;
    if (!twoByte && value == 0) return true;
    if (twoByte) {
      if (position >= end) return false;
      int second = file.read();
      if (second < 0) return false;
      ++position;
      if (!value && !second) return true;
    }
  }
  return false;
}

}  // namespace

bool findID3Cover(File &file, uint32_t &dataOffset, uint32_t &dataSize,
                  char *mime, size_t mimeSize) {
  uint8_t header[10];
  if (!file.seek(0) || file.read(header, sizeof(header)) != sizeof(header)) return false;
  if (memcmp(header, "ID3", 3) != 0 || header[3] < 3 || header[3] > 4) return false;

  const uint8_t version = header[3];
  const uint32_t tagEnd = min(static_cast<uint32_t>(file.size()),
                              static_cast<uint32_t>(10 + readSynchsafeUInt32(header + 6)));
  uint32_t position = 10;
  while (position + 10 <= tagEnd) {
    uint8_t frameHeader[10];
    if (!file.seek(position) || file.read(frameHeader, sizeof(frameHeader)) != sizeof(frameHeader)) return false;
    if (frameHeader[0] == 0) return false;
    const uint32_t frameSize = version == 4
                                   ? readSynchsafeUInt32(frameHeader + 4)
                                   : readBigEndianUInt32(frameHeader + 4);
    const uint32_t frameData = position + 10;
    const uint32_t frameEnd = frameData + frameSize;
    if (frameSize == 0 || frameEnd > tagEnd || frameEnd > file.size()) return false;
    if (memcmp(frameHeader, "APIC", 4) != 0) {
      position = frameEnd;
      continue;
    }

    if (!file.seek(frameData)) return false;
    const int encodingValue = file.read();
    if (encodingValue < 0) return false;
    uint32_t cursor = frameData + 1;
    size_t mimeLength = 0;
    while (cursor < frameEnd) {
      const int value = file.read();
      if (value < 0) return false;
      ++cursor;
      if (value == 0) break;
      if (mimeLength + 1 < mimeSize) mime[mimeLength++] = static_cast<char>(value);
    }
    mime[mimeLength] = '\0';
    if (cursor >= frameEnd || file.read() < 0) return false;  // picture type
    ++cursor;
    if (!skipID3TerminatedText(file, cursor, frameEnd, static_cast<uint8_t>(encodingValue))) return false;
    if (cursor >= frameEnd) return false;
    dataOffset = cursor;
    dataSize = frameEnd - cursor;
    return dataSize > 0 && dataSize <= MAX_ID3_COVER_BYTES;
  }
  return false;
}

void printSDCover(uint16_t trackIndex) {
  if (!mountSDCard()) {
    Serial.printf("COVER|ERR|%u|SD_NOT_MOUNTED\r\n", trackIndex);
    return;
  }

  char path[128];
  if (!findSDTrackPathByIndex(trackIndex, path, sizeof(path))) {
    Serial.printf("COVER|ERR|%u|TRACK_NOT_FOUND\r\n", trackIndex);
    return;
  }

  File file = SD.open(path, FILE_READ);
  if (!file || file.isDirectory()) {
    if (file) file.close();
    Serial.printf("COVER|ERR|%u|OPEN_FAILED\r\n", trackIndex);
    return;
  }

  uint32_t dataOffset = 0;
  uint32_t dataSize = 0;
  char mime[32] = {};
  if (!findID3Cover(file, dataOffset, dataSize, mime, sizeof(mime))) {
    file.close();
    Serial.printf("COVER|NONE|%u\r\n", trackIndex);
    return;
  }

  streamControlBusy = true;
  Serial.printf("COVER|BEGIN|%u|%s|%lu\r\n", trackIndex, mime[0] ? mime : "image/unknown",
                static_cast<unsigned long>(dataSize));
  uint8_t input[COVER_RAW_CHUNK_BYTES];
  uint8_t encoded[4 * ((COVER_RAW_CHUNK_BYTES + 2) / 3) + 1];
  uint32_t transferred = 0;
  bool failed = !file.seek(dataOffset);
  while (!failed && transferred < dataSize) {
    const size_t wanted = min(static_cast<uint32_t>(sizeof(input)), dataSize - transferred);
    const size_t count = file.read(input, wanted);
    if (count != wanted) {
      failed = true;
      break;
    }
    size_t encodedLength = 0;
    if (mbedtls_base64_encode(encoded, sizeof(encoded), &encodedLength, input, count) != 0) {
      failed = true;
      break;
    }
    encoded[encodedLength] = '\0';
    Serial.printf("COVER|DATA|%lu|%s\r\n", static_cast<unsigned long>(transferred), encoded);
    transferred += count;
    serviceTCPCommands();
    delay(1);
  }
  file.close();
  streamControlBusy = false;
  if (failed) Serial.printf("COVER|ERR|%u|READ_FAILED\r\n", trackIndex);
  else Serial.printf("COVER|END|%u|%lu\r\n", trackIndex, static_cast<unsigned long>(transferred));
}

uint16_t findSDTrackIndexByPath(const char *requestedPath) {
  if (!requestedPath || !requestedPath[0]) return 0;
  const char *requestedName = baseFileName(requestedPath);

  File root = SD.open("/");
  if (!root || !root.isDirectory()) {
    if (root) root.close();
    return 0;
  }

  uint16_t index = 0;
  for (File file = root.openNextFile(); file; file = root.openNextFile()) {
    if (!file.isDirectory() && isSDAudioFileName(file.name())) {
      ++index;
      if (strcasecmp(baseFileName(file.name()), requestedName) == 0) {
        file.close();
        root.close();
        return index;
      }
    }
    file.close();
  }

  root.close();
  return 0;
}

bool startSDAudioPlayback(char *path, bool announceStop) {
  if (!mountSDCard()) {
    Serial.println("sd=not_mounted");
    Serial.println("Use sd to check the microSD card.");
    return false;
  }

  if (announceStop) stopPlayback();

  if (!openSDFilePath(path)) {
    Serial.println("SD audio file not found. Example: mp3 test.mp3, midi song.mid, or mp3 /music/test.mp3");
    return false;
  }

  sdFilePlayback = true;
  playbackPaused = false;
  currentSDTrackIndex = findSDTrackIndexByPath(sdAudioFileName);
  loadSDAudioMetadata();
  currentBitrateKbps = isMP3FileName(sdAudioFileName) ? readMP3BitrateKbps(sdAudioFile) : 0;
  sdMidiDurationMs = isMIDIFileName(sdAudioFileName) ? readMIDIDurationMs(sdAudioFile) : 0;
  sdAudioFile.seek(0);
  isDirectStation = false;
  playbackRequested = false;
  clearMetadata();
  xStreamBufferReset(audioBuffer);
  bytesReceived = 0;
  bytesPlayed = 0;
  sdAudioHoldUntil = sdMidiDurationMs > 0 ? millis() + sdMidiDurationMs : 0;
  isPlaying = true;
  displayCurrentStation("PLAYING");
  Serial.printf("Playing SD audio: %s\r\n", sdAudioFileName);
  if (currentBitrateKbps > 0) Serial.printf("bitrate=%u kbps\r\n", currentBitrateKbps);
  if (sdMidiDurationMs > 0) Serial.printf("midi_duration_ms=%lu\r\n", static_cast<unsigned long>(sdMidiDurationMs));
  if (isMIDIFileName(sdAudioFileName)) {
    if (!startMIDISequencer()) {
      Serial.println("MIDI sequencer start failed");
      finishSDAudioPlayback();
      return false;
    }
  } else {
    resetVS1053AudioDecoder();
    startAudioTask();
  }
  if (currentSDTrackIndex && radioPrefs.getUShort("sdTrack", 0) != currentSDTrackIndex) {
    if (!radioPrefs.putUShort("sdTrack", currentSDTrackIndex)) Serial.println("SD track save failed");
  }
  return true;
}

void startSDAudioPlaybackByIndex(uint16_t trackIndex, bool fallbackToFirst) {
  if (!mountSDCard()) {
    Serial.println("sd=not_mounted");
    Serial.println("Use sd to check the microSD card.");
    return;
  }

  char path[128];
  if (!findSDTrackPathByIndex(trackIndex, path, sizeof(path))) {
    if (!fallbackToFirst || trackIndex == 1 || !findSDTrackPathByIndex(1, path, sizeof(path))) {
      Serial.println("Track number not found. Use sd to show the audio file list.");
      return;
    }
    trackIndex = 1;
  }

  if (startSDAudioPlayback(path)) currentSDTrackIndex = trackIndex;
}

bool startNextSDTrack() {
  if (!mountSDCard()) return false;

  uint16_t nextTrack = currentSDTrackIndex == 0 ? 1 : currentSDTrackIndex + 1;
  char path[128];
  if (!findSDTrackPathByIndex(nextTrack, path, sizeof(path))) {
    nextTrack = 1;
    if (!findSDTrackPathByIndex(nextTrack, path, sizeof(path))) return false;
  }

  Serial.printf("Auto next SD track: [%02u]\r\n", nextTrack);
  if (!startSDAudioPlayback(path, false)) return false;
  currentSDTrackIndex = nextTrack;
  return true;
}

bool startPreviousSDTrack() {
  if (!mountSDCard()) return false;

  uint16_t previousTrack = currentSDTrackIndex == 0 ? 1 : currentSDTrackIndex;
  char path[128];
  for (uint16_t attempt = 0; attempt < 999; ++attempt) {
    previousTrack = previousTrack <= 1 ? 999 : previousTrack - 1;
    if (!findSDTrackPathByIndex(previousTrack, path, sizeof(path))) continue;

    Serial.printf("Previous SD track: [%02u]\r\n", previousTrack);
    if (!startSDAudioPlayback(path, false)) return false;
    currentSDTrackIndex = previousTrack;
    return true;
  }

  return false;
}

bool finishSDAudioPlayback() {
  char finishedName[sizeof(sdAudioFileName)];
  snprintf(finishedName, sizeof(finishedName), "%s", sdAudioFileName);
  sdAudioFile.close();
  sdAudioHoldUntil = 0;
  sdMidiDurationMs = 0;
  resetMIDISequencer();
  isPlaying = false;
  sdFilePlayback = false;
  sdAudioFileName[0] = '\0';
  Serial.printf("SD audio finished: %s\r\n", finishedName);
  if (startNextSDTrack()) return true;
  currentSDTrackIndex = 0;
  displayStatus("STOPPED SD", finishedName, "Serial: help");
  return false;
}

uint32_t currentPlaybackPercent() {
  if (sdFilePlayback && sdAudioFileSize > 0) {
    uint32_t percent = static_cast<uint32_t>((static_cast<uint64_t>(bytesPlayed) * 100ULL) / sdAudioFileSize);
    return percent > 100 ? 100 : percent;
  }

  if (isPlaying || playbackRequested || playbackPaused) return 100;
  return 0;
}

void printPlaybackPercent() {
  uint32_t percent = currentPlaybackPercent();
  if (percent > 100) percent = 100;
  if (sdFilePlayback) Serial.printf("track [%02u] %lu%%\r\n", currentSDTrackIndex, static_cast<unsigned long>(percent));
  else Serial.printf("track [radio] %lu%%\r\n", static_cast<unsigned long>(percent));
}

void printSDPlaybackProgress() {
  if (!progressAutoPrint || !sdFilePlayback || !isPlaying || playbackPaused || sdAudioFileSize == 0) return;
  const uint32_t now = millis();
  if (now < nextSDProgressAt) return;

  nextSDProgressAt = now + 3000;
  printPlaybackPercent();
}

void readSDFileToBuffer() {
  static uint8_t sdBuffer[512];
  if (!isPlaying || !sdFilePlayback || playbackPaused) return;

  if (isMIDIFileName(sdAudioFileName)) {
    serviceMIDISequencer();
    return;
  }

  while (isPlaying && sdFilePlayback &&
         xStreamBufferBytesAvailable(audioBuffer) <= AUDIO_BUFFER_SIZE - sizeof(sdBuffer) &&
         xStreamBufferSpacesAvailable(audioBuffer) >= sizeof(sdBuffer)) {
    const int count = sdAudioFile.read(sdBuffer, sizeof(sdBuffer));
    if (count > 0) {
      bytesReceived += count;
      sendAudioToBuffer(sdBuffer, static_cast<size_t>(count));
      continue;
    }

    if (xStreamBufferBytesAvailable(audioBuffer) > 0) return;
    if (sdAudioHoldUntil > 0 && millis() < sdAudioHoldUntil) return;

    finishSDAudioPlayback();
    break;
  }
}

void pausePlayback() {
  if (playbackPaused) {
    Serial.println("Already paused");
    return;
  }

  if (sdFilePlayback && sdAudioFile) {
    if (!isMIDIFileName(sdAudioFileName)) {
      const size_t bufferedBytes = xStreamBufferBytesAvailable(audioBuffer);
      const uint32_t filePosition = sdAudioFile.position();
      sdAudioFile.seek(bufferedBytes < filePosition ? filePosition - bufferedBytes : 0);
      xStreamBufferReset(audioBuffer);
    }
    if (midiSequencerActive) silenceMIDIChannels();
    playbackPaused = true;
    playbackPausedAt = millis();
    isPlaying = false;
    displayCurrentStation("PAUSED");
    Serial.printf("Paused SD audio: %s\r\n", sdAudioFileName);
    return;
  }

  if (isPlaying || playbackRequested) {
    volumeBeforeRadioMute = volumeLevel;
    volumeLevel = 2;
    radioMuted = true;
    playbackPaused = true;
    applyAudioSettings("volume");
    displayCurrentStation("MUTED");
    Serial.printf("Radio muted: volume 2 (saved %u)\r\n", volumeBeforeRadioMute);
    return;
  }

  Serial.println("Nothing to pause");
}

void resumePlayback() {
  if (sdFilePlayback && sdAudioFile) {
    if (midiSequencerActive) {
      setMIDIChannelVolumes(127);
      const uint32_t pausedMs = playbackPausedAt > 0 ? millis() - playbackPausedAt : 0;
      midiTempoAnchorMs += pausedMs;
    }
    playbackPaused = false;
    playbackPausedAt = 0;
    isPlaying = true;
    displayCurrentStation("PLAYING");
    Serial.printf("Resumed SD audio: %s\r\n", sdAudioFileName);
    if (!isMIDIFileName(sdAudioFileName)) startAudioTask();
    return;
  }

  if (radioMuted) {
    volumeLevel = volumeBeforeRadioMute;
    radioMuted = false;
    playbackPaused = false;
    applyAudioSettings("volume");
    displayCurrentStation("PLAYING");
    Serial.printf("Radio volume restored: %u\r\n", volumeLevel);
    return;
  }

  if (!activeStation().url[0]) {
    Serial.println("No radio station selected. Use slot <n> or url <url> first.");
    return;
  }

  playbackPaused = false;
  Serial.println("Resuming radio...");
  startRadioPlayback();
}


