#pragma once

#include "main.h"

Station &activeStation();
void setDefaultStation();
bool saveStations();
bool loadStations();
void loadRadioState();
void saveCurrentStation();
String utf8ascii(const char *text);
String displaySafeText(const char *text);
void displayPrintSafe(const char *text);
void displayStatus(const char *line1, const char *line2, const char *line3);
void displayCurrentStation(const char *state);
void printMeta();
void clearMetadata();
void updateMetaTitle(const char *title);
void processIcyMetadata(const char *metadata);
void processIcyMetadataBlock(const char *metadata, size_t length);
void loadWiFiCredentials();
void saveWiFiSlot(uint8_t slot);
void saveActiveWiFiSlot(uint8_t slot);
void printWiFiCredentials();
bool connectWiFiSlot(uint8_t slot);
bool connectWiFi();
bool parseStreamUrl(const char *url, char *host, size_t hostSize, uint16_t &port,
                    char *path, size_t pathSize, bool &useHttps);
bool connectStream();
enum class StreamStatus { Stopped, Waiting, Receiving, Failed };
StreamStatus streamStatus(bool buffering);
void printStreamHealth();
uint32_t streamStallCount();
bool startRadioPlayback();
bool startAdjacentRadioStation(int8_t direction);
void stopPlayback();
void readStreamToBuffer();
void resetMIDISequencer();
bool startMIDISequencer();
void serviceMIDISequencer();
bool finishSDAudioPlayback();
bool mountSDCard();
void printSDInfo();
void printSDRootFiles();
void printSDCover(uint16_t trackIndex);
bool isMP3FileName(const char *name);
bool isMIDIFileName(const char *name);
bool isSDAudioFileName(const char *name);
bool findID3Cover(File &file, uint32_t &offset, uint32_t &size, char *mime, size_t mimeSize);
bool startSDAudioPlayback(char *path, bool announceStop);
void startSDAudioPlaybackByIndex(uint16_t trackIndex, bool fallbackToFirst = false);
bool startNextSDTrack();
bool startPreviousSDTrack();
uint32_t currentPlaybackPercent();
void printPlaybackPercent();
void printSDPlaybackProgress();
void readSDFileToBuffer();
void pausePlayback();
void resumePlayback();
