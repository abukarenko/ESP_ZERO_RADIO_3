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
String wifiSsids[WIFI_SLOT_COUNT];
String wifiPasses[WIFI_SLOT_COUNT];
uint8_t activeWifiSlot = 0;

// ---------- OLED ----------
#define SDA_PIN 8
#define SCL_PIN 9
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);

const uint8_t OLED_LINE_Y[] = {0, 18, 27, 36};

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
constexpr size_t AUDIO_BUFFER_SIZE = 49152;
constexpr size_t VS1053_CHUNK_SIZE = 32;
constexpr size_t SERIAL_LINE_LEN = 384;
constexpr size_t META_TITLE_LEN = 128;
constexpr size_t META_BUFFER_LEN = 512;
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
uint8_t bassLevel = 0;     // 0 = flat, 100 = maximum boost
uint8_t trebleLevel = 50;  // 50 = flat, 0..100 = -12..+10.5 dB

WiFiClient radioHttpClient;
WiFiClientSecure radioHttpsClient;
Client *radioClient = &radioHttpClient;
StreamBufferHandle_t audioBuffer = nullptr;
TaskHandle_t audioTaskHandle = nullptr;
bool isPlaying = false;
bool playbackRequested = false;
uint32_t bytesReceived = 0;
uint32_t bytesPlayed = 0;
uint32_t nextReconnectAt = 0;
uint32_t icyMetaInterval = 0;
uint32_t bytesUntilMeta = 0;
bool streamUsesHttps = false;
char currentMetaTitle[META_TITLE_LEN] = {};
char icyMetaBuffer[META_BUFFER_LEN] = {};
uint16_t icyMetaBytesExpected = 0;
uint16_t icyMetaBytesRead = 0;
bool icyReadingMetadata = false;
bool sdMounted = false;

char serialLine[SERIAL_LINE_LEN];
size_t serialLineLength = 0;

void readSerialCommands();
void trimInPlace(char *text);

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

void displayStatus(const char *line1, const char *line2 = "", const char *line3 = "") {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, OLED_LINE_Y[0]);
  display.println("ESP ZERO RADIO 3");
  display.setCursor(0, OLED_LINE_Y[1]);
  display.println(line1);
  display.setCursor(0, OLED_LINE_Y[2]);
  display.println(line2);
  display.setCursor(0, OLED_LINE_Y[3]);
  display.println(line3);
  display.display();
}

void displayCurrentStation(const char *state) {
  char slot[20];
  if (isDirectStation) snprintf(slot, sizeof(slot), "%s URL", state);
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

void sendAudioToBuffer(const uint8_t *data, size_t length) {
  size_t sent = 0;
  while (isPlaying && sent < length) {
    const size_t written = xStreamBufferSend(audioBuffer, data + sent, length - sent, pdMS_TO_TICKS(100));
    readSerialCommands();
    if (written == 0) continue;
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
  isPlaying = true;
  displayCurrentStation("PLAYING");
  Serial.printf("Stream started%s\r\n", icyMetaInterval ? " with metadata" : "");
  Serial.printf("station_changed=%s\r\n", activeStation().name);
  printMeta();
  return true;
}

void stopPlayback() {
  playbackRequested = false;
  isPlaying = false;
  radioHttpClient.stop();
  radioHttpsClient.stop();
  xStreamBufferReset(audioBuffer);
  displayCurrentStation("STOPPED");
  Serial.println("Playback stopped");
}

void vs1053Task(void *) {
  uint8_t chunk[VS1053_CHUNK_SIZE];
  while (true) {
    const size_t count = xStreamBufferReceive(audioBuffer, chunk, sizeof(chunk), pdMS_TO_TICKS(100));
    if (count == 0) continue;
    while (!musicPlayer.readyForData()) vTaskDelay(1);
    musicPlayer.playData(chunk, count);
    bytesPlayed += count;
  }
}

void startAudioTask() {
  if (audioTaskHandle) return;
  xTaskCreate(vs1053Task, "vs1053Task", 4096, nullptr, 2, &audioTaskHandle);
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
        readSerialCommands();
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

void applyAudioSettings() {
  // VS1053 uses 0.5 dB attenuation steps: 0 is maximum volume and 255 is mute.
  // Convert the user percentage to amplitude first, so 50% is about -6 dB,
  // not an almost inaudible midpoint of the chip's 0..127.5 dB range.
  const uint8_t chipVolume = volumeLevel == 0
                                 ? 255
                                 : static_cast<uint8_t>(roundf(-40.0f * log10f(volumeLevel / 100.0f)));
  musicPlayer.setVolume(chipVolume, chipVolume);

  const uint8_t bassAmplitude = (static_cast<uint16_t>(bassLevel) * 15 + 50) / 100;
  const int8_t trebleAmplitude = static_cast<int8_t>((static_cast<int>(trebleLevel) * 15 + 50) / 100) - 8;
  const uint8_t bassRegister = (bassAmplitude << 4) | 6;  // boost below 60 Hz
  const uint8_t trebleRegister = (static_cast<uint8_t>(trebleAmplitude) & 0x0F) << 4 | 8; // from 8 kHz
  musicPlayer.sciWrite(VS1053_REG_BASS, (static_cast<uint16_t>(trebleRegister) << 8) | bassRegister);
}

void printHelp() {
  Serial.println("Commands:");
  Serial.println("  help");
  Serial.println("  info");
  Serial.println("  meta");
  Serial.println("  sd  (show microSD status and root files)");
  Serial.println("  set <1..64> <station name> : <http(s)://url>");
  Serial.println("      (the reverse URL : name order also works)");
  Serial.println("  play [1..64]");
  Serial.println("  pu <http(s)://url>  (play URL without saving it)");
  Serial.println("  stop");
  Serial.println("  restart");
  Serial.println("  wifi  (show saved WiFi accounts)");
  Serial.println("  ssid1 <name>, ssid2 <name>, ssid3 <name>");
  Serial.println("  pass1 <password>, pass2 <password>, pass3 <password>");
  Serial.println("  vol=<0..100>, vol+, vol-");
  Serial.println("  bass=<0..100>, bass+, bass-");
  Serial.println("  trebl=<0..100>, trebl+, trebl-");
  Serial.println("  stations (show configured slots)");
}

void printInfo() {
  Serial.printf("state=%s\r\n", isPlaying ? "PLAYING" : "STOPPED");
  if (isDirectStation) Serial.println("station=direct");
  else Serial.printf("station=%u\r\n", currentStation + 1);
  Serial.printf("name=%s\r\n", activeStation().name);
  Serial.printf("url=%s\r\n", activeStation().url);
  Serial.printf("vol=%u\r\n", volumeLevel);
  Serial.printf("bass=%u\r\n", bassLevel);
  Serial.printf("trebl=%u\r\n", trebleLevel);
  Serial.printf("wifi_slot=%u\r\n", activeWifiSlot + 1);
  Serial.printf("wifi_ssid=%s\r\n", wifiSsids[activeWifiSlot].isEmpty() ? "<empty>" : wifiSsids[activeWifiSlot].c_str());
  Serial.printf("buffer=%u/%u\r\n", static_cast<unsigned>(xStreamBufferBytesAvailable(audioBuffer)), AUDIO_BUFFER_SIZE);
  Serial.printf("received=%lu\r\n", static_cast<unsigned long>(bytesReceived));
  Serial.printf("played=%lu\r\n", static_cast<unsigned long>(bytesPlayed));
  Serial.printf("https=%s\r\n", streamUsesHttps ? "yes" : "no");
  Serial.printf("icy_metaint=%lu\r\n", static_cast<unsigned long>(icyMetaInterval));
  Serial.printf("meta=%s\r\n", currentMetaTitle[0] ? currentMetaTitle : "<none>");
  Serial.printf("sd=%s\r\n", sdMounted ? "mounted" : "not_mounted");
}

void printStations() {
  for (size_t i = 0; i < STATION_COUNT; ++i) {
    if (stations[i].url[0]) Serial.printf("%2u. %s вЂ” %s\r\n", i + 1, stations[i].name, stations[i].url);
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
    Serial.printf("  %s%s", file.name(), file.isDirectory() ? "/" : "");
    if (!file.isDirectory()) Serial.printf("  %lu bytes", static_cast<unsigned long>(file.size()));
    Serial.print("\r\n");
    file.close();
    ++count;
    if (count >= 32) {
      Serial.println("  ...");
      break;
    }
  }
  if (count == 0) Serial.println("  <empty>");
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

bool setLevelCommand(const String &command, const char *name, uint8_t &level) {
  const String prefix(name);
  if (!command.startsWith(prefix)) return false;
  const String value = command.substring(prefix.length());
  if (value.length() == 0) {
    Serial.printf("%s=%u\r\n", name, level);
    return true;
  }
  if (value == "+") level = min(100, level + 5);
  else if (value == "-") level = max(0, level - 5);
  else if (value.startsWith("=")) {
    const long parsed = value.substring(1).toInt();
    if (parsed < 0 || parsed > 100 || String(parsed) != value.substring(1)) {
      Serial.printf("%s must be in range 0..100\r\n", name);
      return true;
    }
    level = static_cast<uint8_t>(parsed);
  } else return false;
  applyAudioSettings();
  Serial.printf("%s = %u\r\n", name, level);
  return true;
}

bool parseWiFiCommandSlot(const String &command, const char *prefix, uint8_t &slot) {
  if (!command.startsWith(prefix) || command.length() < 5) return false;
  const char slotChar = command.charAt(4);
  if (slotChar < '1' || slotChar > '3') return false;
  if (command.length() > 5 && command.charAt(5) != ' ' && command.charAt(5) != '=') return false;
  slot = static_cast<uint8_t>(slotChar - '1');
  return true;
}

bool processWiFiCommand(char *line, const String &command) {
  if (command == "wifi") {
    printWiFiCredentials();
    return true;
  }

  uint8_t slot = 0;
  const bool isSsid = parseWiFiCommandSlot(command, "ssid", slot);
  const bool isPass = parseWiFiCommandSlot(command, "pass", slot);
  if (!isSsid && !isPass) return false;

  char *value = line + 5;
  while (*value == ' ' || *value == '=') ++value;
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
  if (command == "sd") { printSDInfo(); return; }
  if (command == "set") { printFreeStationSlots(); return; }
  if (command == "stations") { printStations(); return; }
  if (processWiFiCommand(line, command)) return;
  if (command == "stop") { stopPlayback(); return; }
  if (command == "restart") {
    Serial.println("Restarting...");
    Serial.flush();
    delay(100);
    ESP.restart();
    return;
  }

  if (setLevelCommand(command, "vol", volumeLevel) ||
      setLevelCommand(command, "bass", bassLevel) ||
      setLevelCommand(command, "trebl", trebleLevel)) return;

  if (command.startsWith("set ")) {
    processSet(line + 4);
    return;
  }

  if (command == "play" || command.startsWith("play ")) {
    if (command.length() > 4) {
      const long slot = command.substring(5).toInt();
      if (slot < 1 || slot > STATION_COUNT || stations[slot - 1].url[0] == '\0') {
        Serial.println("Usage: play [configured station 1..64]");
        return;
      }
      currentStation = static_cast<uint8_t>(slot - 1);
    }
    if (!stations[currentStation].url[0]) {
      Serial.println("No station selected. Use set first.");
      return;
    }
    isDirectStation = false;
    playbackRequested = true;
    if (connectStream()) startAudioTask();
    return;
  }

  if (command.startsWith("pu ")) {
    char *url = line + 3;
    trimInPlace(url);
    char host[96], path[STATION_URL_LEN];
    uint16_t port;
  bool useHttps = false;
    if (!parseStreamUrl(url, host, sizeof(host), port, path, sizeof(path), useHttps)) {
      Serial.println("Usage: pu <http(s)://host[:port]/path>");
      return;
    }
    snprintf(directStation.url, sizeof(directStation.url), "%s", url);
    snprintf(directStation.name, sizeof(directStation.name), "%s", host);
    isDirectStation = true;
    playbackRequested = true;
    if (connectStream()) startAudioTask();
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
  if (mountSDCard()) {
    Serial.println("microSD mounted");
  } else {
    Serial.println("microSD not mounted");
  }
  applyAudioSettings();
  printHelp();

  playbackRequested = true;
  if (connectWiFi() && connectStream()) startAudioTask();
  else nextReconnectAt = millis() + 5000;
}

void loop() {
  readSerialCommands();
  readStreamToBuffer();

  if (playbackRequested && WiFi.status() != WL_CONNECTED && millis() >= nextReconnectAt) {
    nextReconnectAt = millis() + 5000;
    if (connectWiFi()) return;
  }
  if (playbackRequested && !isPlaying && activeStation().url[0] && millis() >= nextReconnectAt && WiFi.status() == WL_CONNECTED) {
    nextReconnectAt = millis() + 5000;
    if (connectStream()) startAudioTask();
  }
  vTaskDelay(1);
}











