#pragma once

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

#include "rtmidi1053b.h"

#if __has_include("local_config.h")
#include "local_config.h"
#endif

#ifndef WIFI_SSID
#define WIFI_SSID ""
#endif

#ifndef WIFI_PASS
#define WIFI_PASS ""
#endif

constexpr uint8_t WIFI_SLOT_COUNT = 3;

#define SDA_PIN 8
#define SCL_PIN 9
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDR 0x3C

#define VS1053_MISO 10
#define VS1053_MOSI 11
#define VS1053_SCK 12
#define VS1053_XCS 7
#define VS1053_RST 4
#define VS1053_XDCS 6
#define VS1053_DREQ 5
#define SD_CS 13

constexpr size_t STATION_COUNT = 64;
constexpr size_t STATION_URL_LEN = 192;
constexpr size_t STATION_NAME_LEN = 49;
constexpr size_t AUDIO_BUFFER_SIZE = 64 * 1024;
constexpr size_t VS1053_CHUNK_SIZE = 32;
constexpr size_t SERIAL_LINE_LEN = 384;
constexpr uint32_t SERIAL_TASK_STACK_SIZE = 12288;
constexpr size_t META_TITLE_LEN = 128;
constexpr size_t META_BUFFER_LEN = 512;
constexpr uint16_t TCP_COMMAND_PORT = 2323;
constexpr const char *STATIONS_FILE = "/stations.dat";
constexpr const char *STATIONS_TEMP_FILE = "/stations.tmp";
constexpr uint32_t STATIONS_FILE_MAGIC = 0x52534432;
constexpr uint8_t STATIONS_FILE_VERSION = 1;
constexpr uint8_t MIDI_TRACK_LIMIT = 16;

struct Station {
  char url[STATION_URL_LEN] = {};
  char name[STATION_NAME_LEN] = {};
};

struct MIDITrackState {
  uint32_t pos = 0;
  uint32_t end = 0;
  uint32_t nextTick = 0;
  uint8_t runningStatus = 0;
  bool active = false;
};

class RadioConsole {
public:
  void begin(unsigned long baud) {
    ::Serial.begin(baud);
  }

  int available() {
    return ::Serial.available();
  }

  int read() {
    return ::Serial.read();
  }

  void flush() {
    ::Serial.flush();
    if (_tcpClient && _tcpClient->connected()) _tcpClient->flush();
  }

  void attachTcpClient(WiFiClient *client) {
    _tcpClient = client;
  }

  void detachTcpClient(WiFiClient *client) {
    if (_tcpClient == client) _tcpClient = nullptr;
  }

  size_t write(uint8_t value) {
    const size_t written = ::Serial.write(value);
    if (_tcpClient && _tcpClient->connected()) writeTcp(&value, 1);
    return written;
  }

  size_t write(const uint8_t *buffer, size_t size) {
    const size_t written = ::Serial.write(buffer, size);
    if (_tcpClient && _tcpClient->connected()) writeTcp(buffer, size);
    return written;
  }

  template <typename T>
  size_t print(const T &value) {
    const size_t written = ::Serial.print(value);
    if (_tcpClient && _tcpClient->connected()) _tcpClient->print(value);
    return written;
  }

  template <typename T>
  size_t println(const T &value) {
    const size_t written = ::Serial.println(value);
    if (_tcpClient && _tcpClient->connected()) _tcpClient->println(value);
    return written;
  }

  size_t println() {
    const size_t written = ::Serial.println();
    if (_tcpClient && _tcpClient->connected()) _tcpClient->println();
    return written;
  }

  template <typename... Args>
  size_t printf(const char *format, Args... args) {
    char buffer[256];
    const int length = snprintf(buffer, sizeof(buffer), format, args...);
    if (length <= 0) return 0;
    const size_t size = static_cast<size_t>(min(length, static_cast<int>(sizeof(buffer) - 1)));
    write(reinterpret_cast<const uint8_t *>(buffer), size);
    return size;
  }

private:
  size_t writeTcp(const uint8_t *buffer, size_t size) {
    if (!_tcpClient || !_tcpClient->connected() || size == 0) return 0;

    size_t sent = 0;
    const uint32_t deadline = millis() + 1000;
    while (sent < size && _tcpClient->connected() && millis() < deadline) {
      const size_t written = _tcpClient->write(buffer + sent, size - sent);
      if (written > 0) {
        sent += written;
        continue;
      }
      delay(1);
    }
    return sent;
  }

  WiFiClient *_tcpClient = nullptr;
};

extern RadioConsole Console;
#define Serial Console

extern Preferences wifiPrefs;
extern Preferences radioPrefs;
extern String wifiSsids[WIFI_SLOT_COUNT];
extern String wifiPasses[WIFI_SLOT_COUNT];
extern String lastConnectedWifiSsid;
extern uint8_t activeWifiSlot;
extern Adafruit_SSD1306 display;
extern const uint8_t OLED_LINE_Y[];
extern Adafruit_VS1053 musicPlayer;
extern Station stations[STATION_COUNT];
extern Station directStation;
extern uint8_t currentStation;
extern bool isDirectStation;
extern uint8_t volumeLevel;
extern uint8_t bassLevel;
extern uint8_t trebleLevel;
extern bool debugEnabled;
extern uint8_t volumeBeforeRadioMute;
extern bool radioMuted;
extern WiFiClient radioHttpClient;
extern WiFiClientSecure radioHttpsClient;
extern Client *radioClient;
extern WiFiServer tcpCommandServer;
extern WiFiClient tcpCommandClient;
extern StreamBufferHandle_t audioBuffer;
extern TaskHandle_t audioTaskHandle;
extern TaskHandle_t serialTaskHandle;
extern SemaphoreHandle_t vs1053Mutex;
extern bool isPlaying;
extern bool playbackRequested;
extern uint32_t bytesReceived;
extern uint32_t bytesPlayed;
extern uint32_t nextReconnectAt;
extern uint32_t icyMetaInterval;
extern uint32_t bytesUntilMeta;
extern uint16_t currentBitrateKbps;
extern bool streamUsesHttps;
extern bool sdFilePlayback;
extern bool playbackPaused;
extern uint32_t playbackPausedAt;
extern bool wifiManuallyStopped;
extern bool progressAutoPrint;
extern volatile bool streamControlBusy;
extern uint16_t currentSDTrackIndex;
extern uint32_t sdAudioFileSize;
extern uint32_t nextSDProgressAt;
extern uint32_t sdAudioHoldUntil;
extern uint32_t sdMidiDurationMs;
extern MIDITrackState midiTracks[MIDI_TRACK_LIMIT];
extern uint8_t midiTrackCount;
extern uint16_t midiTicksPerQuarter;
extern uint32_t midiTempoUsPerQuarter;
extern uint32_t midiTempoAnchorTick;
extern uint32_t midiTempoAnchorMs;
extern bool midiSequencerActive;
extern File sdAudioFile;
extern char sdAudioFileName[96];
extern char sdTrackTitle[META_TITLE_LEN];
extern char sdTrackArtist[META_TITLE_LEN];
extern char currentMetaTitle[META_TITLE_LEN];
extern char icyMetaBuffer[META_BUFFER_LEN];
extern uint16_t icyMetaBytesExpected;
extern uint16_t icyMetaBytesRead;
extern bool icyReadingMetadata;
extern bool sdMounted;
extern uint8_t savedStation;
extern char serialLine[SERIAL_LINE_LEN];
extern size_t serialLineLength;
extern char tcpLine[SERIAL_LINE_LEN];
extern size_t tcpLineLength;
extern bool tcpCommandServerStarted;

void displayStatus(const char *line1, const char *line2 = "", const char *line3 = "");
void serviceDisplayBanner();
void applyAudioSettings(const char *changedControl = nullptr);
void sendRealtimeMIDI(uint8_t command, uint8_t data1, uint8_t data2 = 0);
bool startSDAudioPlayback(char *path, bool announceStop = true);
void startTCPCommandServer();
void serviceTCPCommands();

inline void printHelp() {
  Serial.println("Commands:");
  Serial.println("  display status|on|off|reload|auto|ip <IPv4>|port <1..65535>");
  Serial.println("  display stations|files|settings|stats|back");
  Serial.println("  help                         show this command list");
  Serial.println("  info                         show player, buffer and WiFi status");
  Serial.println("  decoder reset                hardware reset VS1053 during radio playback");
  Serial.println("  meta                         show current stream title");
  Serial.println("  sd                           show microSD status and MP3 files");
  Serial.println("  mp3 <file.mp3|.mid>          play an SD audio file by name or path");
  Serial.println("  midi <file.mid>              play an SD MIDI file by name or path");
  Serial.println("  miditest                     play a short real-time MIDI test");
  Serial.println("  play <track number>          play an SD audio file by its number");
  Serial.println("  cover <track number>         send embedded ID3 cover to the TCP/serial client");
  Serial.println("  set <1..64> <name> : <url>   save a radio station (URL:name also works)");
  Serial.println("  slot [1..64]                 play a saved radio station");
  Serial.println("  url <http(s)://url>          play a direct stream without saving it");
  Serial.println("  pause                        SD: pause; radio: mute at volume 2");
  Serial.println("  resume                       SD: continue; radio: restore volume");
  Serial.println("  stop                         stop SD playback or radio stream");
  Serial.println("  next | prev                  play next or previous station/SD track");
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

