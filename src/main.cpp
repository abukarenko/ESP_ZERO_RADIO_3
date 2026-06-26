#include <Arduino.h>
#include <math.h>
#include <SPI.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <SD.h>

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <freertos/stream_buffer.h>

#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <Adafruit_VS1053.h>

// ---------- Wi-Fi ----------
#if __has_include("local_config.h")
#include "local_config.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif

#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif

// ---------- Wi-Fi credentials storage ----------
constexpr uint8_t WIFI_SLOT_COUNT = 3;

Preferences wifiPrefs;
Preferences radioPrefs;
String wifiSsids[WIFI_SLOT_COUNT];
String wifiPasses[WIFI_SLOT_COUNT];
String lastConnectedWifiSsid;
uint8_t activeWifiSlot = 0;

// ---------- OLED ----------
#define SDA_PIN 8
#define SCL_PIN 9
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

const uint8_t OLED_LINE_Y[] = {3, 16, 26, 42};

// ---------- VS1053 ----------
#define VS1053_MISO 10
#define VS1053_MOSI 11
#define VS1053_SCK 12
#define VS1053_XCS 7
#define VS1053_RST 4
#define VS1053_XDCS 6
#define VS1053_DREQ 5
#define SD_CS 13

Adafruit_VS1053 musicPlayer(VS1053_RST, VS1053_XCS, VS1053_XDCS, VS1053_DREQ);

// ---------- Radio ----------
constexpr size_t STATION_COUNT = 64;
constexpr size_t STATION_URL_LEN = 192;
constexpr size_t STATION_NAME_LEN = 49;
constexpr size_t AUDIO_BUFFER_SIZE = 64 * 1024;
constexpr size_t VS1053_CHUNK_SIZE = 32;
constexpr size_t SERIAL_LINE_LEN = 384;
constexpr size_t META_TITLE_LEN = 128;
constexpr size_t META_BUFFER_LEN = 512;
constexpr size_t ICY_FIELD_LEN = 128;
constexpr const char *STATIONS_FILE = "/stations.dat";
constexpr const char *STATIONS_TEMP_FILE = "/stations.tmp";
constexpr uint32_t STATIONS_FILE_MAGIC = 0x52534432;  // "RSD2"
constexpr uint8_t STATIONS_FILE_VERSION = 1;

struct Station {
  char url[STATION_URL_LEN] = {};
  char name[STATION_NAME_LEN] = {};
};

Station stations[STATION_COUNT];
Station directStation;
uint8_t currentStation = 0;
bool isDirectStation = false;
uint8_t volumeLevel = 30;  // 0 = mute, 100 = maximum
uint8_t bassLevel = 0;     // 0 = flat, 100 = +15 dB; VS1053 cannot cut bass
uint8_t trebleLevel = 0;   // 0 = flat, 100 = +10.5 dB
uint16_t toneRegisterValue = 0;
bool debugEnabled = false;
uint8_t volumeBeforeRadioMute = 30;
bool radioMuted = false;

WiFiClient radioHttpClient;
WiFiClientSecure radioHttpsClient;
Client *radioClient = &radioHttpClient;
StreamBufferHandle_t audioBuffer = nullptr;
TaskHandle_t audioTaskHandle = nullptr;
TaskHandle_t serialTaskHandle = nullptr;
SemaphoreHandle_t vs1053Mutex = nullptr;
bool isPlaying = false;
bool playbackRequested = false;
uint32_t bytesReceived = 0;
uint32_t bytesPlayed = 0;
uint32_t nextReconnectAt = 0;
uint32_t icyMetaInterval = 0;
uint32_t bytesUntilMeta = 0;
uint16_t currentBitrateKbps = 0;
bool streamUsesHttps = false;
bool sdFilePlayback = false;
bool playbackPaused = false;
bool wifiManuallyStopped = false;
bool progressAutoPrint = false;
uint16_t currentSDTrackIndex = 0;
uint32_t sdAudioFileSize = 0;
uint32_t nextSDProgressAt = 0;
File sdAudioFile;
char sdAudioFileName[96] = {};
char sdTrackTitle[META_TITLE_LEN] = {};
char sdTrackArtist[META_TITLE_LEN] = {};
char currentMetaTitle[META_TITLE_LEN] = {};
char icyName[ICY_FIELD_LEN] = {};
char icyGenre[ICY_FIELD_LEN] = {};
char icyUrl[STATION_URL_LEN] = {};
char icyPub[16] = {};
char icyDescription[ICY_FIELD_LEN] = {};
char icySampleRate[24] = {};
char icyAudioInfo[ICY_FIELD_LEN] = {};
char coverArtUrl[STATION_URL_LEN] = {};
char icyMetaBuffer[META_BUFFER_LEN] = {};
uint16_t icyMetaBytesExpected = 0;
uint16_t icyMetaBytesRead = 0;
bool icyReadingMetadata = false;
bool sdMounted = false;
uint8_t savedStation = 0xFF;

char serialLine[SERIAL_LINE_LEN];
size_t serialLineLength = 0;

void readSerialCommands();
void trimInPlace(char *text);
void applyAudioSettings(const char *changedControl = nullptr);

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

void loadRadioState() {
  radioPrefs.begin("radio", false);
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

void displayPrintSafe(const char *text) {
  display.println(displaySafeText(text));
}

void displayStatus(const char *line1, const char *line2 = "", const char *line3 = "") {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, OLED_LINE_Y[0]);
  display.println("ESP ZERO RADIO 3");
  display.setCursor(0, OLED_LINE_Y[1]);
  displayPrintSafe(line1);
  display.setCursor(0, OLED_LINE_Y[2]);
  displayPrintSafe(line2);
  display.setCursor(0, OLED_LINE_Y[3]);
  displayPrintSafe(line3);
  display.display();
}

void displayCurrentStation(const char *state) {
  char slot[20];
  if (sdFilePlayback) {
    if (currentSDTrackIndex > 0) snprintf(slot, sizeof(slot), "%s SD #%02u", state, currentSDTrackIndex);
    else snprintf(slot, sizeof(slot), "%s SD", state);
    displayStatus(slot, sdTrackTitle[0] ? sdTrackTitle : "MP3 track", sdTrackArtist[0] ? sdTrackArtist : "Unknown artist");
    return;
  } else if (isDirectStation) snprintf(slot, sizeof(slot), "%s URL", state);
  else snprintf(slot, sizeof(slot), "%s #%u", state, currentStation + 1);
  displayStatus(slot, activeStation().name, currentMetaTitle[0] ? currentMetaTitle : "Serial: help");
}


void printMeta() {
  Serial.printf("meta=%s\r\n", currentMetaTitle[0] ? currentMetaTitle : "<none>");
}

void clearIcyExtendedMetadata() {
  icyName[0] = '\0';
  icyGenre[0] = '\0';
  icyUrl[0] = '\0';
  icyPub[0] = '\0';
  icyDescription[0] = '\0';
  icySampleRate[0] = '\0';
  icyAudioInfo[0] = '\0';
  coverArtUrl[0] = '\0';
}

void clearMetadata() {
  currentMetaTitle[0] = '\0';
  icyMetaInterval = 0;
  bytesUntilMeta = 0;
  clearIcyExtendedMetadata();
}

void printMetaExt() {
  Serial.printf("icy-name=%s\r\n", icyName[0] ? icyName : "<none>");
  Serial.printf("icy-genre=%s\r\n", icyGenre[0] ? icyGenre : "<none>");
  Serial.printf("icy-url=%s\r\n", icyUrl[0] ? icyUrl : "<none>");
  if (!sdFilePlayback && currentBitrateKbps > 0) Serial.printf("icy-br=%u\r\n", currentBitrateKbps);
  else Serial.println("icy-br=<unknown>");
  Serial.printf("icy-pub=%s\r\n", icyPub[0] ? icyPub : "<none>");
  Serial.printf("icy-metaint=%lu\r\n", static_cast<unsigned long>(icyMetaInterval));
  Serial.printf("icy-description=%s\r\n", icyDescription[0] ? icyDescription : "<none>");
  Serial.printf("icy-sr=%s\r\n", icySampleRate[0] ? icySampleRate : "<none>");
  Serial.printf("icy-audio-info=%s\r\n", icyAudioInfo[0] ? icyAudioInfo : "<none>");
  Serial.printf("cover=%s\r\n", coverArtUrl[0] ? coverArtUrl : "<none>");
}

void copyHeaderValue(const String &line, const char *prefix, char *dest, size_t destSize) {
  String value = line.substring(strlen(prefix));
  value.trim();
  snprintf(dest, destSize, "%s", value.c_str());
}

void processIcyHeaderLine(const String &line, const String &lowerLine) {
  if (lowerLine.startsWith("icy-name:")) copyHeaderValue(line, "icy-name:", icyName, sizeof(icyName));
  else if (lowerLine.startsWith("icy-genre:")) copyHeaderValue(line, "icy-genre:", icyGenre, sizeof(icyGenre));
  else if (lowerLine.startsWith("icy-url:")) copyHeaderValue(line, "icy-url:", icyUrl, sizeof(icyUrl));
  else if (lowerLine.startsWith("icy-pub:")) copyHeaderValue(line, "icy-pub:", icyPub, sizeof(icyPub));
  else if (lowerLine.startsWith("icy-description:")) copyHeaderValue(line, "icy-description:", icyDescription, sizeof(icyDescription));
  else if (lowerLine.startsWith("icy-sr:")) copyHeaderValue(line, "icy-sr:", icySampleRate, sizeof(icySampleRate));
  else if (lowerLine.startsWith("icy-audio-info:")) copyHeaderValue(line, "icy-audio-info:", icyAudioInfo, sizeof(icyAudioInfo));
}

bool extractMetadataValue(const char *metadata, const char *name, char *dest, size_t destSize) {
  if (!metadata || !name || !dest || destSize == 0) return false;

  char prefix[32];
  for (const char quote : {'\'', '"'}) {
    snprintf(prefix, sizeof(prefix), "%s=%c", name, quote);
    const char *begin = strcasestr(metadata, prefix);
    if (!begin) continue;

    begin += strlen(prefix);
    const char *end = strchr(begin, quote);
    const size_t length = min(destSize - 1, end ? static_cast<size_t>(end - begin) : strlen(begin));
    memcpy(dest, begin, length);
    dest[length] = '\0';
    trimInPlace(dest);
    return dest[0] != '\0';
  }

  return false;
}

bool isImageUrl(const char *url) {
  if (!url || (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)) return false;

  const char *query = strchr(url, '?');
  const char *end = query ? query : url + strlen(url);
  const char *dot = nullptr;
  for (const char *cursor = url; cursor < end; ++cursor) {
    if (*cursor == '.') dot = cursor;
  }
  if (!dot) return false;

  const size_t extLen = static_cast<size_t>(end - dot);
  return (extLen == 4 && strncasecmp(dot, ".jpg", extLen) == 0) ||
         (extLen == 5 && strncasecmp(dot, ".jpeg", extLen) == 0) ||
         (extLen == 4 && strncasecmp(dot, ".png", extLen) == 0) ||
         (extLen == 5 && strncasecmp(dot, ".webp", extLen) == 0);
}

void updateCoverArtUrlFromMetadata(const char *metadata) {
  static const char *const candidates[] = {
      "CoverArtUrl", "CoverArtURL", "AlbumArtUrl", "AlbumArtURL",
      "ArtworkUrl", "ArtworkURL", "ImageUrl", "ImageURL"};

  char found[STATION_URL_LEN];
  for (const char *candidate : candidates) {
    if (extractMetadataValue(metadata, candidate, found, sizeof(found))) {
      snprintf(coverArtUrl, sizeof(coverArtUrl), "%s", found);
      return;
    }
  }

  if (extractMetadataValue(metadata, "StreamUrl", found, sizeof(found)) && isImageUrl(found)) {
    snprintf(coverArtUrl, sizeof(coverArtUrl), "%s", found);
  }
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
  updateCoverArtUrlFromMetadata(metadata);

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

void sendAudioToBuffer(const uint8_t *data, size_t length) {
  size_t sent = 0;
  while (isPlaying && sent < length) {
    const size_t written = xStreamBufferSend(audioBuffer, data + sent, length - sent, pdMS_TO_TICKS(5));
    if (written == 0) {
      vTaskDelay(1);
      continue;
    }
    sent += written;
  }
}
void trimInPlace(char *text) {
  char *begin = text;
  while (*begin && isspace(static_cast<unsigned char>(*begin))) ++begin;
  if (begin != text) memmove(text, begin, strlen(begin) + 1);

  size_t len = strlen(text);
  while (len > 0 && isspace(static_cast<unsigned char>(text[len - 1]))) {
    text[--len] = '\0';
  }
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

bool connectStream() {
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
    processIcyHeaderLine(line, lowerLine);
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
  isPlaying = true;
  playbackPaused = false;
  displayCurrentStation("PLAYING");
  Serial.printf("Stream started%s\r\n", icyMetaInterval ? " with metadata" : "");
  if (currentBitrateKbps > 0) Serial.printf("bitrate=%u kbps\r\n", currentBitrateKbps);
  Serial.printf("station_changed=%s\r\n", activeStation().name);
  printMeta();
  return true;
}

void stopPlayback() {
  if (radioMuted) {
    volumeLevel = volumeBeforeRadioMute;
    radioMuted = false;
    applyAudioSettings();
  }
  playbackPaused = false;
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
  currentBitrateKbps = 0;
  xStreamBufferReset(audioBuffer);
  displayCurrentStation("STOPPED");
  Serial.println("Playback stopped");
}

void vs1053Task(void *) {
  uint8_t chunk[VS1053_CHUNK_SIZE];
  while (true) {
    const size_t count = xStreamBufferReceive(audioBuffer, chunk, sizeof(chunk), pdMS_TO_TICKS(100));
    if (count == 0) continue;
    bool played = false;
    while (!played) {
      while (!musicPlayer.readyForData()) vTaskDelay(1);
      xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
      if (musicPlayer.readyForData()) {
        musicPlayer.playData(chunk, count);
        played = true;
      }
      xSemaphoreGive(vs1053Mutex);
    }
    bytesPlayed += count;
  }
}

void startAudioTask() {
  if (audioTaskHandle) return;
  xTaskCreate(vs1053Task, "vs1053Task", 4096, nullptr, 2, &audioTaskHandle);
}

void serialTask(void *) {
  while (true) {
    readSerialCommands();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void startSerialTask() {
  if (serialTaskHandle) return;
  xTaskCreatePinnedToCore(serialTask, "serialTask", 4096, nullptr, 2, &serialTaskHandle, ARDUINO_RUNNING_CORE);
}

void readStreamToBuffer() {
  static uint8_t networkBuffer[2048];

  if (!isPlaying) return;

  if (!radioClient->connected() && radioClient->available() == 0) {
    Serial.println("Stream disconnected; retrying in 2 seconds");
    isPlaying = false;
    nextReconnectAt = millis() + 2000;
    return;
  }

  while (isPlaying && radioClient->available() > 0) {
    const int count = radioClient->read(networkBuffer, sizeof(networkBuffer));
    if (count <= 0) break;
    bytesReceived += count;

    size_t offset = 0;
    while (isPlaying && offset < static_cast<size_t>(count)) {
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

void applyAudioSettings(const char *changedControl) {
  // VS1053 uses 0.5 dB attenuation steps: 0 is maximum volume and 255 is mute.
  // Convert the user percentage to amplitude first, so 50% is about -6 dB,
  // not an almost inaudible midpoint of the chip's 0..127.5 dB range.
  const uint8_t chipVolume = volumeLevel == 0
                                 ? 255
                                 : static_cast<uint8_t>(roundf(-40.0f * log10f(volumeLevel / 100.0f)));
  // SCI_BASS has no negative bass setting: amplitude 0 is flat and 1..15 is
  // +1..+15 dB. Map the complete 0..100 user scale to that range.
  const uint8_t bassAmplitude = static_cast<uint8_t>((static_cast<uint16_t>(bassLevel) * 15 + 50) / 100);
  const int8_t trebleAmplitude = static_cast<int8_t>((static_cast<uint16_t>(trebleLevel) * 7 + 50) / 100);
  const uint8_t bassRegister = (bassAmplitude << 4) | 6;  // boost below 60 Hz
  const uint8_t trebleRegister = (static_cast<uint8_t>(trebleAmplitude) & 0x0F) << 4 | 8; // from 8 kHz

  const uint16_t volumeRegister = (static_cast<uint16_t>(chipVolume) << 8) | chipVolume;
  const uint16_t toneRegister = (static_cast<uint16_t>(trebleRegister) << 8) | bassRegister;
  toneRegisterValue = toneRegister;

  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  musicPlayer.setVolume(chipVolume, chipVolume);
  musicPlayer.sciWrite(VS1053_REG_BASS, toneRegister);
  xSemaphoreGive(vs1053Mutex);

  if (!debugEnabled || !changedControl) return;
  if (strcmp(changedControl, "volume") == 0 || strcmp(changedControl, "vol") == 0) {
    Serial.printf("debug volume %u SCI_VOL=0x%04X attenuation=%.1f dB\r\n",
                  volumeLevel, volumeRegister, chipVolume * 0.5f);
  } else {
    Serial.printf("debug bass %u treble %u SCI_BASS=0x%04X (bass=%u dB, treble=%d x 1.5 dB; treble=0x%02X bass=0x%02X)\r\n",
                  bassLevel, trebleLevel, toneRegister, bassAmplitude, trebleAmplitude, trebleRegister, bassRegister);
  }
}

void printHelp() {
  Serial.println("Commands:");
  Serial.println("  help                         show this command list");
  Serial.println("  info                         show player, buffer and WiFi status");
  Serial.println("  meta                         show current stream title");
  Serial.println("  metaext                      show extended ICY stream headers");
  Serial.println("  sd                           show microSD status and MP3 files");
  Serial.println("  mp3 <file.mp3>               play an SD file by name or path");
  Serial.println("  play <track number>          play an MP3 by its number from sd");
  Serial.println("  set <1..64> <name> : <url>   save a radio station (URL:name also works)");
  Serial.println("  slot [1..64]                 play a saved radio station");
  Serial.println("  url <http(s)://url>          play a direct stream without saving it");
  Serial.println("  pause                        SD: pause; radio: mute at volume 2");
  Serial.println("  resume                       SD: continue; radio: restore volume");
  Serial.println("  stop                         stop SD playback or radio stream");
  Serial.println("  per | per 0 | per 1          show | disable | enable progress output");
  Serial.println("  stations                     list saved station slots");
  Serial.println("  wifi                         list saved WiFi accounts");
  Serial.println("  wifi start | wifi stop        connect or turn WiFi off");
  Serial.println("  ssid1 <name>                 set WiFi name (slots 1..3)");
  Serial.println("  pass1 <password>             set WiFi password (slots 1..3)");
  Serial.println("  volume <0..100> | volume +|- set volume (vol is an alias)");
  Serial.println("  bass <0..100> | bass +|-     0=flat, 100=+15 dB at 60 Hz");
  Serial.println("  treble <0..100> | treble +|- 0=flat, 100=+10.5 dB at 8 kHz");
  Serial.println("  debug 0 | debug 1            hide or show VS1053 register writes");
  Serial.println("  restart                      reboot the ESP32");
}

void printInfo() {
  Serial.printf("state=%s\r\n", playbackPaused ? "PAUSED" : (isPlaying ? "PLAYING" : "STOPPED"));
  if (sdFilePlayback) Serial.printf("station=sd:%s\r\n", sdAudioFileName);
  else if (isDirectStation) Serial.println("station=direct");
  else Serial.printf("station=%u\r\n", currentStation + 1);
  Serial.printf("name=%s\r\n", sdFilePlayback ? sdTrackTitle : activeStation().name);
  if (sdFilePlayback) Serial.printf("artist=%s\r\n", sdTrackArtist);
  Serial.printf("url=%s\r\n", sdFilePlayback ? "<microSD>" : activeStation().url);
  Serial.printf("vol=%u\r\n", volumeLevel);
  Serial.printf("bass=%u\r\n", bassLevel);
  Serial.printf("trebl=%u\r\n", trebleLevel);
  Serial.printf("tone_reg=0x%04X\r\n", toneRegisterValue);
  Serial.printf("per_auto=%u\r\n", progressAutoPrint ? 1 : 0);
  Serial.printf("wifi=%s\r\n", wifiManuallyStopped ? "off" : (WiFi.status() == WL_CONNECTED ? "connected" : "disconnected"));
  Serial.printf("wifi_slot=%u\r\n", activeWifiSlot + 1);
  Serial.printf("wifi_ssid=%s\r\n", wifiSsids[activeWifiSlot].isEmpty() ? "<empty>" : wifiSsids[activeWifiSlot].c_str());
  Serial.printf("buffer=%u/%u\r\n", static_cast<unsigned>(xStreamBufferBytesAvailable(audioBuffer)), AUDIO_BUFFER_SIZE);
  Serial.printf("heap_free=%lu\r\n", static_cast<unsigned long>(ESP.getFreeHeap()));
  Serial.printf("heap_min_free=%lu\r\n", static_cast<unsigned long>(ESP.getMinFreeHeap()));
  Serial.printf("heap_max_alloc=%lu\r\n", static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  Serial.printf("received=%lu\r\n", static_cast<unsigned long>(bytesReceived));
  Serial.printf("played=%lu\r\n", static_cast<unsigned long>(bytesPlayed));
  Serial.printf("bitrate=%s", currentBitrateKbps > 0 ? "" : "<unknown>");
  if (currentBitrateKbps > 0) Serial.printf("%u kbps", currentBitrateKbps);
  Serial.print("\r\n");
  Serial.printf("https=%s\r\n", streamUsesHttps ? "yes" : "no");
  Serial.printf("icy_metaint=%lu\r\n", static_cast<unsigned long>(icyMetaInterval));
  Serial.printf("meta=%s\r\n", currentMetaTitle[0] ? currentMetaTitle : "<none>");
  Serial.printf("sd=%s\r\n", sdMounted ? "mounted" : "not_mounted");
}

void printStations() {
  for (size_t i = 0; i < STATION_COUNT; ++i) {
    if (stations[i].url[0]) Serial.printf("%2u. %s — %s\r\n", i + 1, stations[i].name, stations[i].url);
  }
}

void printFreeStationSlots() {
  size_t freeSlots = 0;
  for (const Station &station : stations) {
    if (station.url[0] == '\0') ++freeSlots;
  }
  Serial.printf("Free station slots: %u/%u\r\n", static_cast<unsigned>(freeSlots), STATION_COUNT);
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
    if (!file.isDirectory() && isMP3FileName(file.name())) {
      ++count;
      printSDTrackLine(count, file.name(), file.size());
    }
    file.close();
    if (count >= 32) {
      Serial.println("  ...");
      break;
    }
  }
  if (count == 0) Serial.println("  <no mp3 files>");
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

void loadSDMP3Metadata() {
  sdTrackTitle[0] = '\0';
  sdTrackArtist[0] = '\0';

  readID3v2Metadata(sdAudioFile);
  if (!sdTrackTitle[0] || !sdTrackArtist[0]) readID3v1Metadata(sdAudioFile);

  if (!sdTrackTitle[0]) snprintf(sdTrackTitle, sizeof(sdTrackTitle), "Track %02u", currentSDTrackIndex > 0 ? currentSDTrackIndex : 0);
  if (!sdTrackArtist[0]) snprintf(sdTrackArtist, sizeof(sdTrackArtist), "Unknown artist");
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
    if (!file.isDirectory() && isMP3FileName(file.name())) {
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
    if (!file.isDirectory() && isMP3FileName(file.name())) {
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

bool startSDMP3Playback(char *path, bool announceStop = true) {
  if (!mountSDCard()) {
    Serial.println("sd=not_mounted");
    Serial.println("Use sd to check the microSD card.");
    return false;
  }

  if (announceStop) stopPlayback();

  if (!openSDFilePath(path)) {
    Serial.println("MP3 file not found. Example: mp3 test.mp3 or mp3 /music/test.mp3");
    return false;
  }

  sdFilePlayback = true;
  playbackPaused = false;
  currentSDTrackIndex = findSDTrackIndexByPath(sdAudioFileName);
  loadSDMP3Metadata();
  currentBitrateKbps = readMP3BitrateKbps(sdAudioFile);
  sdAudioFile.seek(0);
  isDirectStation = false;
  playbackRequested = false;
  clearMetadata();
  xStreamBufferReset(audioBuffer);
  bytesReceived = 0;
  bytesPlayed = 0;
  isPlaying = true;
  displayCurrentStation("PLAYING");
  Serial.printf("Playing SD MP3: %s\r\n", sdAudioFileName);
  if (currentBitrateKbps > 0) Serial.printf("bitrate=%u kbps\r\n", currentBitrateKbps);
  startAudioTask();
  return true;
}

void startSDMP3PlaybackByIndex(uint16_t trackIndex) {
  if (!mountSDCard()) {
    Serial.println("sd=not_mounted");
    Serial.println("Use sd to check the microSD card.");
    return;
  }

  char path[128];
  if (!findSDTrackPathByIndex(trackIndex, path, sizeof(path))) {
    Serial.println("Track number not found. Use sd to show the MP3 list.");
    return;
  }

  if (startSDMP3Playback(path)) currentSDTrackIndex = trackIndex;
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
  if (!startSDMP3Playback(path, false)) return false;
  currentSDTrackIndex = nextTrack;
  return true;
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

  while (isPlaying && sdFilePlayback && xStreamBufferSpacesAvailable(audioBuffer) >= sizeof(sdBuffer)) {
    const int count = sdAudioFile.read(sdBuffer, sizeof(sdBuffer));
    if (count > 0) {
      bytesReceived += count;
      sendAudioToBuffer(sdBuffer, static_cast<size_t>(count));
      continue;
    }

    if (xStreamBufferBytesAvailable(audioBuffer) > 0) return;

    char finishedName[sizeof(sdAudioFileName)];
    snprintf(finishedName, sizeof(finishedName), "%s", sdAudioFileName);
    sdAudioFile.close();
    Serial.printf("SD MP3 finished: %s\r\n", finishedName);
    isPlaying = false;
    sdFilePlayback = false;
    sdAudioFileName[0] = '\0';
    if (startNextSDTrack()) break;
    currentSDTrackIndex = 0;
    displayStatus("STOPPED SD", finishedName, "Serial: help");
    break;
  }
}

void pausePlayback() {
  if (playbackPaused) {
    Serial.println("Already paused");
    return;
  }

  if (sdFilePlayback && sdAudioFile) {
    const size_t bufferedBytes = xStreamBufferBytesAvailable(audioBuffer);
    const uint32_t filePosition = sdAudioFile.position();
    sdAudioFile.seek(bufferedBytes < filePosition ? filePosition - bufferedBytes : 0);
    xStreamBufferReset(audioBuffer);
    playbackPaused = true;
    isPlaying = false;
    displayCurrentStation("PAUSED");
    Serial.printf("Paused SD MP3: %s\r\n", sdAudioFileName);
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
    playbackPaused = false;
    isPlaying = true;
    displayCurrentStation("PLAYING");
    Serial.printf("Resumed SD MP3: %s\r\n", sdAudioFileName);
    startAudioTask();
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
  playbackRequested = true;
  Serial.println("Resuming radio...");
  if (connectStream()) startAudioTask();
}

bool setLevelCommand(const String &command, const char *name, uint8_t &level) {
  const String prefix(name);
  if (!command.startsWith(prefix)) return false;
  if (command.length() > prefix.length() && !isspace(static_cast<unsigned char>(command.charAt(prefix.length())))) return false;

  String value = command.substring(prefix.length());
  value.trim();
  if (value.length() == 0) {
    Serial.printf("%s %u\r\n", name, level);
    return true;
  }
  if (value == "+") level = min(100, level + 5);
  else if (value == "-") level = max(0, level - 5);
  else {
    const long parsed = value.toInt();
    if (parsed < 0 || parsed > 100 || String(parsed) != value) {
      Serial.printf("%s must be in range 0..100\r\n", name);
      return true;
    }
    level = static_cast<uint8_t>(parsed);
  }
  applyAudioSettings(name);
  if (strcmp(name, "bass") == 0 || strcmp(name, "treble") == 0 || strcmp(name, "trebl") == 0) {
    Serial.printf("%s %u tone_reg=0x%04X\r\n", name, level, toneRegisterValue);
  } else {
    Serial.printf("%s %u\r\n", name, level);
  }
  return true;
}

bool parseWiFiCommandSlot(const String &command, const char *prefix, uint8_t &slot) {
  if (!command.startsWith(prefix) || command.length() < 5) return false;
  const char slotChar = command.charAt(4);
  if (slotChar < '1' || slotChar > '3') return false;
  if (command.length() > 5 && !isspace(static_cast<unsigned char>(command.charAt(5)))) return false;
  slot = static_cast<uint8_t>(slotChar - '1');
  return true;
}

bool processWiFiCommand(char *line, const String &command) {
  if (command == "wifi") {
    printWiFiCredentials();
    return true;
  }

  if (command == "wifi stop") {
    wifiManuallyStopped = true;
    if (!sdFilePlayback) {
      isPlaying = false;
      playbackRequested = false;
      playbackPaused = false;
      radioHttpClient.stop();
      radioHttpsClient.stop();
      xStreamBufferReset(audioBuffer);
    }
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    displayStatus("WiFi OFF", "Radio stopped", "SD is available");
    Serial.println("WiFi stopped");
    return true;
  }

  if (command == "wifi start") {
    wifiManuallyStopped = false;
    Serial.println("WiFi starting...");
    if (connectWiFi()) {
      Serial.println("WiFi started");
      if (!sdFilePlayback && playbackRequested && activeStation().url[0]) {
        if (connectStream()) startAudioTask();
      }
    } else {
      Serial.println("WiFi start failed");
    }
    return true;
  }

  uint8_t slot = 0;
  const bool isSsid = parseWiFiCommandSlot(command, "ssid", slot);
  const bool isPass = parseWiFiCommandSlot(command, "pass", slot);
  if (!isSsid && !isPass) return false;

  char *value = line + 5;
  while (*value == ' ') ++value;
  trimInPlace(value);

  if (isSsid) {
    if (!value[0]) {
      Serial.printf("ssid%u=%s\r\n", slot + 1, wifiSsids[slot].isEmpty() ? "<empty>" : wifiSsids[slot].c_str());
      return true;
    }
    wifiSsids[slot] = value;
    saveWiFiSlot(slot);
    Serial.printf("ssid%u=%s\r\n", slot + 1, wifiSsids[slot].c_str());
    Serial.println("Use restart to reconnect with updated WiFi settings");
    return true;
  }

  if (!value[0]) {
    Serial.printf("pass%u=%s\r\n", slot + 1, wifiPasses[slot].isEmpty() ? "<empty>" : "<set>");
    return true;
  }
  wifiPasses[slot] = value;
  saveWiFiSlot(slot);
  Serial.printf("pass%u=<set>\r\n", slot + 1);
  Serial.println("Use restart to reconnect with updated WiFi settings");
  return true;
}
void processSet(char *arguments) {
  trimInPlace(arguments);
  char *slotEnd = nullptr;
  const long slot = strtol(arguments, &slotEnd, 10);
  if (slot < 1 || slot > STATION_COUNT || slotEnd == arguments || !isspace(static_cast<unsigned char>(*slotEnd))) {
    Serial.println("Usage: set <1..64> <station name> : <http(s)://url>");
    return;
  }

  while (isspace(static_cast<unsigned char>(*slotEnd))) ++slotEnd;
  char *separator = strstr(slotEnd, " : ");
  if (!separator) {
    Serial.println("Usage: set <1..64> <station name> : <http(s)://url>");
    return;
  }
  *separator = '\0';
  char *left = slotEnd;
  char *right = separator + 3;
  trimInPlace(left);
  trimInPlace(right);
  char *url = nullptr;
  char *name = nullptr;
  if ((strncmp(left, "http://", 7) == 0 || strncmp(left, "https://", 8) == 0)) {
    url = left;
    name = right;
  } else if ((strncmp(right, "http://", 7) == 0 || strncmp(right, "https://", 8) == 0)) {
    url = right;
    name = left;
  }
  if (!url || !name) {
    Serial.println("Usage: set <1..64> <station name> : <http(s)://url>");
    return;
  }
  if (!url[0] || !name[0] || strlen(url) >= STATION_URL_LEN || strlen(name) >= STATION_NAME_LEN) {
    Serial.println("Invalid URL or station name (URL < 192 chars, name < 49 chars)");
    return;
  }

  char host[96], path[STATION_URL_LEN];
  uint16_t port;
  bool useHttps = false;
  if (!parseStreamUrl(url, host, sizeof(host), port, path, sizeof(path), useHttps)) {
    Serial.println("Only http:// or https:// host[:port]/path URLs are supported");
    return;
  }

  Station &station = stations[slot - 1];
  snprintf(station.url, sizeof(station.url), "%s", url);
  snprintf(station.name, sizeof(station.name), "%s", name);
  if (saveStations()) Serial.printf("Saved station #%ld: %s\r\n", slot, station.name);
  else Serial.println("Station saved in RAM, but flash write failed");
}

void processCommand(char *line) {
  trimInPlace(line);
  if (!line[0]) return;

  String command(line);
  command.trim();
  command.toLowerCase();
  if (command == "help") { printHelp(); return; }
  if (command == "info") { printInfo(); return; }
  if (command == "meta") { printMeta(); return; }
  if (command == "metaext") { printMetaExt(); return; }
  if (command == "sd") { printSDInfo(); return; }
  if (command == "set") { printFreeStationSlots(); return; }
  if (command == "stations") { printStations(); return; }
  if (processWiFiCommand(line, command)) return;
  if (command == "per") {
    printPlaybackPercent();
    return;
  }
  if (command == "per 0") {
    progressAutoPrint = false;
    Serial.println("per_auto=0");
    return;
  }
  if (command == "per 1") {
    progressAutoPrint = true;
    nextSDProgressAt = millis() + 3000;
    Serial.println("per_auto=1");
    return;
  }
  if (command == "pause") { pausePlayback(); return; }
  if (command == "resume") { resumePlayback(); return; }
  if (command == "stop") { stopPlayback(); return; }
  if (command == "restart") {
    Serial.println("Restarting...");
    Serial.flush();
    delay(100);
    ESP.restart();
    return;
  }
  if (command == "debug" || command == "debug 0" || command == "debug 1") {
    if (command.length() > 5) debugEnabled = command == "debug 1";
    Serial.printf("debug %u\r\n", debugEnabled ? 1 : 0);
    return;
  }
  if (command.startsWith("debug")) {
    Serial.println("Usage: debug 0 or debug 1");
    return;
  }

  if (setLevelCommand(command, "volume", volumeLevel) ||
      setLevelCommand(command, "vol", volumeLevel) ||
      setLevelCommand(command, "bass", bassLevel) ||
      setLevelCommand(command, "treble", trebleLevel) ||
      setLevelCommand(command, "trebl", trebleLevel)) return;

  if (command.startsWith("set ")) {
    processSet(line + 4);
    return;
  }

  if (command.startsWith("play ") || command.startsWith("playf ")) {
    char *value = line + 6;
    if (command.startsWith("play ")) value = line + 5;
    trimInPlace(value);
    char *end = nullptr;
    const long track = strtol(value, &end, 10);
    if (value[0] == '\0' || *end != '\0' || track < 1 || track > 999) {
      Serial.println("Usage: play <track number>");
      return;
    }
    startSDMP3PlaybackByIndex(static_cast<uint16_t>(track));
    return;
  }

  if (command == "slot" || command.startsWith("slot ")) {
    if (command.length() > 4) {
      const long slot = command.substring(5).toInt();
      if (slot < 1 || slot > STATION_COUNT || stations[slot - 1].url[0] == '\0') {
        Serial.println("Usage: slot [configured station 1..64]");
        return;
      }
      currentStation = static_cast<uint8_t>(slot - 1);
    }
    if (sdFilePlayback || isPlaying || playbackRequested || playbackPaused) stopPlayback();
    if (!stations[currentStation].url[0]) {
      Serial.println("No station selected. Use set first.");
      return;
    }
    isDirectStation = false;
    saveCurrentStation();
    playbackRequested = true;
    if (connectStream()) startAudioTask();
    return;
  }

  if (command.startsWith("url ") || command.startsWith("pu ")) {
    char *url = command.startsWith("url ") ? line + 4 : line + 3;
    trimInPlace(url);
    char host[96], path[STATION_URL_LEN];
    uint16_t port;
  bool useHttps = false;
    if (!parseStreamUrl(url, host, sizeof(host), port, path, sizeof(path), useHttps)) {
      Serial.println("Usage: url <http(s)://host[:port]/path>");
      return;
    }
    if (sdFilePlayback || isPlaying || playbackRequested || playbackPaused) stopPlayback();
    snprintf(directStation.url, sizeof(directStation.url), "%s", url);
    snprintf(directStation.name, sizeof(directStation.name), "%s", host);
    isDirectStation = true;
    playbackRequested = true;
    if (connectStream()) startAudioTask();
    return;
  }

  if (command.startsWith("mp3 ")) {
    startSDMP3Playback(line + 4);
    return;
  }

  Serial.println("Unknown command. Type help.");
}

void readSerialCommands() {
  while (Serial.available() > 0) {
    const char character = static_cast<char>(Serial.read());
    if (character == '\r') continue;
    if (character == '\n') {
      serialLine[serialLineLength] = '\0';
      processCommand(serialLine);
      Serial.flush();
      serialLineLength = 0;
    } else if (serialLineLength < sizeof(serialLine) - 1) {
      serialLine[serialLineLength++] = character;
    } else {
      serialLineLength = 0;
      Serial.println("Command too long");
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.print("\r\n");
  Serial.println("ESP ZERO RADIO 3 starting");
  loadWiFiCredentials();
  printWiFiCredentials();

  Wire.begin(SDA_PIN, SCL_PIN);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 not found");
    while (true) delay(1000);
  }

  SPI.begin(VS1053_SCK, VS1053_MISO, VS1053_MOSI);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  if (!musicPlayer.begin()) {
    Serial.println("VS1053 not found");
    displayStatus("VS1053 ERROR", "Not found");
    while (true) delay(1000);
  }

  vs1053Mutex = xSemaphoreCreateMutex();
  if (!vs1053Mutex) {
    Serial.println("VS1053 mutex creation failed");
    displayStatus("VS1053 ERROR", "No mutex");
    while (true) delay(1000);
  }

  audioBuffer = xStreamBufferCreate(AUDIO_BUFFER_SIZE, VS1053_CHUNK_SIZE);
  if (!audioBuffer) {
    Serial.println("Audio buffer creation failed");
    displayStatus("BUFFER ERROR", "No RAM");
    while (true) delay(1000);
  }

  if (!LittleFS.begin(true)) {
    Serial.println("LittleFS mount failed; station list will not persist");
  }
  if (loadStations()) {
    Serial.println("Station list restored from flash");
  } else {
    memset(stations, 0, sizeof(stations));
    setDefaultStation();
    Serial.println("Using default station list");
  }
  loadRadioState();
  if (mountSDCard()) {
    Serial.println("microSD mounted");
  } else {
    Serial.println("microSD not mounted");
  }
  applyAudioSettings();
  printHelp();
  startSerialTask();

  playbackRequested = true;
  if (connectWiFi() && connectStream()) startAudioTask();
  else nextReconnectAt = millis() + 5000;
}

void loop() {
  if (sdFilePlayback) {
    readSDFileToBuffer();
    printSDPlaybackProgress();
  }
  else readStreamToBuffer();

  if (!wifiManuallyStopped && playbackRequested && WiFi.status() != WL_CONNECTED && millis() >= nextReconnectAt) {
    nextReconnectAt = millis() + 5000;
    if (connectWiFi()) return;
  }
  if (!wifiManuallyStopped && playbackRequested && !isPlaying && activeStation().url[0] && millis() >= nextReconnectAt && WiFi.status() == WL_CONNECTED) {
    nextReconnectAt = millis() + 5000;
    if (connectStream()) startAudioTask();
  }
  vTaskDelay(1);
}


