#include "Command.h"
#include "WiFiRadio.h"
#include "VS1053.h"
#include "SmartDisplay.h"
#include <esp_netif.h>


void trimInPlace(char *text) {
  char *begin = text;
  while (*begin && isspace(static_cast<unsigned char>(*begin))) ++begin;
  if (begin != text) memmove(text, begin, strlen(begin) + 1);

  size_t len = strlen(text);
  while (len > 0 && isspace(static_cast<unsigned char>(text[len - 1]))) {
    text[--len] = '\0';
  }
}

void serialTask(void *) {
  while (true) {
    readSerialCommands();
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

void startSerialTask() {
  if (serialTaskHandle) return;
  xTaskCreatePinnedToCore(serialTask, "serialTask", SERIAL_TASK_STACK_SIZE, nullptr, 2, &serialTaskHandle, ARDUINO_RUNNING_CORE);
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
  Serial.printf("per_auto=%u\r\n", progressAutoPrint ? 1 : 0);
  Serial.printf("wifi=%s\r\n", wifiManuallyStopped ? "off" : (WiFi.status() == WL_CONNECTED ? "connected" : "disconnected"));
  Serial.printf("wifi_slot=%u\r\n", activeWifiSlot + 1);
  const char *host = nullptr;
  auto *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
  if (sta && esp_netif_get_hostname(sta, &host) == ESP_OK && host)
    Serial.printf("hostname=%s\r\n", host);
  Serial.printf("wifi_ssid=%s\r\n", wifiSsids[activeWifiSlot].isEmpty() ? "<empty>" : wifiSsids[activeWifiSlot].c_str());
  printBufferStatus();
  if (!sdFilePlayback) printStreamHealth();
  Serial.printf("ota=Radio-Z3.local:3232 ip=%s\r\n", WiFi.localIP().toString().c_str());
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
  Serial.printf("%s %u\r\n", name, level);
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
  if (command == "display" || command.startsWith("display ")) {
    displayCommand(command);
    return;
  }
  if (command == "help") { printHelp(); return; }
  if (command == "info") { printInfo(); return; }
  if (command == "decoder reset") {
    Serial.println(requestDecoderReset() ? "decoder=reset_requested" : "decoder=radio_inactive");
    return;
  }
  if (command == "meta") { printMeta(); return; }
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
  if (command == "next") {
    if (sdFilePlayback) {
      if (!startNextSDTrack()) Serial.println("No next SD track.");
    } else {
      startAdjacentRadioStation(1);
    }
    return;
  }
  if (command == "prev") {
    if (sdFilePlayback) {
      if (!startPreviousSDTrack()) Serial.println("No previous SD track.");
    } else {
      startAdjacentRadioStation(-1);
    }
    return;
  }
  if (command == "miditest") { playMIDITest(); return; }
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

  uint8_t &userVolume = radioMuted ? volumeBeforeRadioMute : volumeLevel;
  if (setLevelCommand(command, "volume", userVolume) ||
      setLevelCommand(command, "vol", userVolume) ||
      setLevelCommand(command, "bass", bassLevel) ||
      setLevelCommand(command, "treble", trebleLevel) ||
      setLevelCommand(command, "trebl", trebleLevel)) return;

  if (command.startsWith("set ")) {
    processSet(line + 4);
    return;
  }

  if (command == "play last") {
    startSDAudioPlaybackByIndex(radioPrefs.getUShort("sdTrack", 1), true);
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
    startSDAudioPlaybackByIndex(static_cast<uint16_t>(track));
    return;
  }

  if (command.startsWith("cover ")) {
    char *value = line + 6;
    trimInPlace(value);
    char *end = nullptr;
    const long track = strtol(value, &end, 10);
    if (value[0] == '\0' || *end != '\0' || track < 1 || track > 999) {
      Serial.println("Usage: cover <track number>");
      return;
    }
    printSDCover(static_cast<uint16_t>(track));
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
    if (sdFilePlayback) stopPlayback();
    if (!stations[currentStation].url[0]) {
      Serial.println("No station selected. Use set first.");
      return;
    }
    isDirectStation = false;
    saveCurrentStation();
    startRadioPlayback();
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
    if (sdFilePlayback) stopPlayback();
    snprintf(directStation.url, sizeof(directStation.url), "%s", url);
    snprintf(directStation.name, sizeof(directStation.name), "%s", host);
    isDirectStation = true;
    startRadioPlayback();
    return;
  }

  if (command.startsWith("mp3 ") || command.startsWith("midi ")) {
    startSDAudioPlayback(line + (command.startsWith("mp3 ") ? 4 : 5));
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

void startTCPCommandServer() {
  if (tcpCommandServerStarted || WiFi.status() != WL_CONNECTED) return;
  tcpCommandServer.begin(TCP_COMMAND_PORT, 2);
  tcpCommandServer.setNoDelay(true);
  tcpCommandServerStarted = true;
  Serial.printf("tcp_command_port=%u\r\n", TCP_COMMAND_PORT);
}

void serviceTCPCommands() {
  if (WiFi.status() != WL_CONNECTED) {
    if (tcpCommandClient) {
      Serial.detachTcpClient(&tcpCommandClient);
      tcpCommandClient.stop();
    }
    tcpCommandServerStarted = false;
    tcpLineLength = 0;
    return;
  }

  startTCPCommandServer();

  if (tcpCommandServer.hasClient()) {
    if (tcpCommandClient) {
      Serial.detachTcpClient(&tcpCommandClient);
      tcpCommandClient.stop();
    }

    WiFiClient candidate = tcpCommandServer.available();
    if (candidate) {
      tcpCommandClient = candidate;
      tcpCommandClient.setNoDelay(true);
      Serial.attachTcpClient(&tcpCommandClient);
      tcpLineLength = 0;
      Serial.println("tcp_client=connected");
      printHelp();
    }
  }

  if (!tcpCommandClient || !tcpCommandClient.connected()) {
    if (tcpCommandClient) {
      Serial.detachTcpClient(&tcpCommandClient);
      tcpCommandClient.stop();
    }
    return;
  }

  while (tcpCommandClient.available() > 0) {
    const char character = static_cast<char>(tcpCommandClient.read());
    if (character == '\r') continue;
    if (character == '\n') {
      tcpLine[tcpLineLength] = '\0';
      processCommand(tcpLine);
      Serial.flush();
      tcpLineLength = 0;
    } else if (tcpLineLength < sizeof(tcpLine) - 1) {
      tcpLine[tcpLineLength++] = character;
    } else {
      tcpLineLength = 0;
      Serial.println("TCP command too long");
    }
  }
}

