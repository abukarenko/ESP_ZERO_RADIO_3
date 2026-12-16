#pragma once

#include "main.h"

void initAudioBuffer();
void primeStreamBuffer();
void printBufferStatus();
bool requestDecoderReset();
struct BufferStats {
  uint32_t used, capacity, underruns;
  bool buffering;
  uint32_t decoderResets;
  const char *resetReason; // Static reason literals, valid across task snapshots.
};
BufferStats bufferStats();

void sendAudioToBuffer(const uint8_t *data, size_t length);
void vs1053Task(void *);
void startAudioTask();
void applyAudioSettings(const char *changedControl);
void resetVS1053AudioDecoder();
void loadVS1053UserCode(const uint16_t *plugin, uint16_t pluginSize);
bool beginRealtimeMIDI();
bool prepareRealtimeMIDI();
void sendRealtimeMIDI(uint8_t command, uint8_t data1, uint8_t data2);
void setMIDIChannelVolumes(uint8_t volume);
void silenceMIDIChannels();
void playMIDITest();
