#include "main.h"
#include "VS1053.h"
#include "WiFiRadio.h"
#include "Command.h"
#include "SmartDisplay.h"
#include <ArduinoOTA.h>

static void serviceOTA() {
  static bool running = false;
  if (WiFi.status() != WL_CONNECTED) {
    if (running) ArduinoOTA.end();
    running = false;
    return;
  }
  if (!running) {
    ArduinoOTA.setHostname("Radio-Z3");
    ArduinoOTA.setPasswordHash(RADIO_OTA_HASH);
    ArduinoOTA.onStart([] {
      stopPlayback();
      displayStatus("OTA", "Updating...");
    });
    ArduinoOTA.onError([](ota_error_t error) {
      Serial.printf("OTA error %u\r\n", unsigned(error));
      if (error != OTA_AUTH_ERROR && error != OTA_BEGIN_ERROR) ESP.restart();
    });
    ArduinoOTA.begin();
    running = true;
  }
  ArduinoOTA.handle();
}

Preferences wifiPrefs;
Preferences radioPrefs;
RadioConsole Console;
String wifiSsids[WIFI_SLOT_COUNT];
String wifiPasses[WIFI_SLOT_COUNT];
String lastConnectedWifiSsid;
uint8_t activeWifiSlot = 0;

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
const uint8_t OLED_LINE_Y[] = {0, 18, 27, 36};
Adafruit_VS1053 musicPlayer(VS1053_RST, VS1053_XCS, VS1053_XDCS, VS1053_DREQ);

Station stations[STATION_COUNT];
Station directStation;
uint8_t currentStation = 0;
bool isDirectStation = false;
uint8_t volumeLevel = 30;
uint8_t bassLevel = 0;
uint8_t trebleLevel = 0;
bool debugEnabled = false;
uint8_t volumeBeforeRadioMute = 30;
bool radioMuted = false;

WiFiClient radioHttpClient;
WiFiClientSecure radioHttpsClient;
Client *radioClient = &radioHttpClient;
WiFiServer tcpCommandServer(TCP_COMMAND_PORT);
WiFiClient tcpCommandClient;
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
uint32_t playbackPausedAt = 0;
bool wifiManuallyStopped = false;
bool progressAutoPrint = false;
volatile bool streamControlBusy = false;
uint16_t currentSDTrackIndex = 0;
uint32_t sdAudioFileSize = 0;
uint32_t nextSDProgressAt = 0;
uint32_t sdAudioHoldUntil = 0;
uint32_t sdMidiDurationMs = 0;
MIDITrackState midiTracks[MIDI_TRACK_LIMIT];
uint8_t midiTrackCount = 0;
uint16_t midiTicksPerQuarter = 0;
uint32_t midiTempoUsPerQuarter = 500000;
uint32_t midiTempoAnchorTick = 0;
uint32_t midiTempoAnchorMs = 0;
bool midiSequencerActive = false;
File sdAudioFile;
char sdAudioFileName[96] = {};
char sdTrackTitle[META_TITLE_LEN] = {};
char sdTrackArtist[META_TITLE_LEN] = {};
char currentMetaTitle[META_TITLE_LEN] = {};
char icyMetaBuffer[META_BUFFER_LEN] = {};
uint16_t icyMetaBytesExpected = 0;
uint16_t icyMetaBytesRead = 0;
bool icyReadingMetadata = false;
bool sdMounted = false;
uint8_t savedStation = 0xFF;

char serialLine[SERIAL_LINE_LEN];
size_t serialLineLength = 0;
char tcpLine[SERIAL_LINE_LEN];
size_t tcpLineLength = 0;
bool tcpCommandServerStarted = false;
void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.print("\r\n");
  Serial.println("ESP ZERO RADIO 3 starting");
  loadWiFiCredentials();
  printWiFiCredentials();

  Wire.begin(SDA_PIN, SCL_PIN);
  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    Serial.println("SSD1306 not found");
  //  while (true) delay(1000);
  }

  SPI.begin(VS1053_SCK, VS1053_MISO, VS1053_MOSI);
  pinMode(SD_CS, OUTPUT);
  digitalWrite(SD_CS, HIGH);
  if (!musicPlayer.begin()) {
    Serial.println("VS1053 not found");
    displayStatus("VS1053 ERROR", "Not found");
   // while (true) delay(1000);
  }

  vs1053Mutex = xSemaphoreCreateMutex();
  if (!vs1053Mutex) {
    Serial.println("VS1053 mutex creation failed");
    displayStatus("VS1053 ERROR", "No mutex");
  //  while (true) delay(1000);
  }

  initAudioBuffer();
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
  startSmartDisplay();
  startSerialTask();

  playbackRequested = true;
  if (connectWiFi() && connectStream()) startAudioTask();
  else nextReconnectAt = millis() + 5000;
}

void loop() {
  serviceOTA();
  serviceTCPCommands();
  serviceSmartDisplay();
  serviceAudioSave();
  serviceDisplayBanner();

  if (sdFilePlayback) {
    readSDFileToBuffer();
    printSDPlaybackProgress();
  }
  else readStreamToBuffer();

  if (!streamControlBusy && !wifiManuallyStopped && playbackRequested && WiFi.status() != WL_CONNECTED && millis() >= nextReconnectAt) {
    nextReconnectAt = millis() + 5000;
    if (connectWiFi()) return;
  }
  if (!streamControlBusy && !wifiManuallyStopped && playbackRequested && !isPlaying && activeStation().url[0] && millis() >= nextReconnectAt && WiFi.status() == WL_CONNECTED) {
    nextReconnectAt = millis() + 5000;
    if (connectStream()) startAudioTask();
  }
  vTaskDelay(1);
}
