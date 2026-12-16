#include "VS1053.h"
#include "WiFiRadio.h"
#include "StreamReserve.h"
#include "DecoderGuard.h"
#include <atomic>

namespace {
size_t capacity = AUDIO_BUFFER_SIZE;
bool externalBuffer = false;
std::atomic<bool> primeRequested(false);
std::atomic<bool> buffering(false);
std::atomic<uint32_t> underruns(0);
std::atomic<bool> resetRequested(false);
std::atomic<uint32_t> decoderResets(0);
std::atomic<const char *> resetReason("none");
}

void initAudioBuffer() {
  static StaticStreamBuffer_t control;
  constexpr size_t large = 512 * 1024;
  if (psramFound()) {
    auto *storage = static_cast<uint8_t *>(ps_malloc(large + 1));
    if (storage) {
      audioBuffer = xStreamBufferCreateStatic(large + 1, VS1053_CHUNK_SIZE, storage, &control);
      if (audioBuffer) {
        capacity = large;
        externalBuffer = true;
        return;
      }
      free(storage);
    }
  }
  audioBuffer = xStreamBufferCreate(AUDIO_BUFFER_SIZE, VS1053_CHUNK_SIZE);
}

void primeStreamBuffer() {
  resetRequested = false;
  primeRequested = true;
}

bool requestDecoderReset() {
  if (!isPlaying || sdFilePlayback || streamControlBusy) return false;
  resetRequested = true;
  return true;
}

BufferStats bufferStats() {
  return {uint32_t(xStreamBufferBytesAvailable(audioBuffer)), uint32_t(capacity),
          underruns.load(), buffering.load(), decoderResets.load(), resetReason.load()};
}

void printBufferStatus() {
  Serial.printf("decoder_resets=%u decoder_reason=%s\r\n", unsigned(decoderResets.load()), resetReason.load());
  unsigned used = xStreamBufferBytesAvailable(audioBuffer);
  Serial.printf("buffer=%u/%u\r\n", used, unsigned(capacity));
  Serial.printf("buffer_memory=%s psram=%u\r\n", externalBuffer ? "PSRAM" : "RAM", ESP.getPsramSize());
  if (!sdFilePlayback && isPlaying) {
    Serial.printf("buffering=%u underruns=%u\r\n", unsigned(buffering.load()), unsigned(underruns.load()));
    if (currentBitrateKbps) Serial.printf("buffer_ms=%u\r\n", used * 8U / currentBitrateKbps);
  }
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

// Only the audio task runs this: the network can keep filling the same buffer.
static void recoverDecoder(DecoderGuard &guard, const char *reason) {
  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  if (!isPlaying || sdFilePlayback || streamControlBusy || primeRequested.load()) {
    xSemaphoreGive(vs1053Mutex);
    return;
  }
  musicPlayer.reset();
  xSemaphoreGive(vs1053Mutex);
  applyAudioSettings();
  guard.recovered(millis());
  guard.start(millis(), bytesPlayed);
  resetReason = reason;
  ++decoderResets;
}

void vs1053Task(void *) {
  uint8_t chunk[VS1053_CHUNK_SIZE];
  StreamReserve reserve;
  DecoderGuard guard;
  while (true) {
    if (!isPlaying) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
    if (primeRequested.exchange(false)) {
      reserve = {};
      guard.suspect = false;
      underruns = 0;
    }
    if (!sdFilePlayback) {
      if (resetRequested.exchange(false)) recoverDecoder(guard, "manual");
      const uint32_t now = millis();
      const bool feeding = !reserve.waiting;
      if (!reserve.canPlay(xStreamBufferBytesAvailable(audioBuffer),capacity,currentBitrateKbps,now)) {
        buffering = true;
        underruns = reserve.underruns;
        if (feeding && guard.drained(now, bytesPlayed, currentBitrateKbps))
          recoverDecoder(guard, "fast_drain");
        vTaskDelay(pdMS_TO_TICKS(5));
        continue;
      }
      if (reserve.timed) {
        guard.start(now, bytesPlayed);
        buffering = false;
        reserve.timed = false;
      }
    }
    const size_t count = xStreamBufferReceive(audioBuffer, chunk, sizeof(chunk), 0);
    if (count == 0) { vTaskDelay(1); continue; }
    bool played = false;
    const uint32_t waitingSince = millis();
    while (!played && isPlaying && !primeRequested.load()) {
      if (!musicPlayer.readyForData()) {
        if (!sdFilePlayback && !streamControlBusy) {
          const uint32_t now = millis();
          if (resetRequested.exchange(false)) recoverDecoder(guard, "manual");
          else if (now - waitingSince >= 3000 && guard.allowed(now))
            recoverDecoder(guard, "dreq_timeout");
        }
        vTaskDelay(1);
        continue;
      }
      xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
      if (isPlaying && !primeRequested.load() && musicPlayer.readyForData()) {
        musicPlayer.playData(chunk, count);
        played = true;
      }
      xSemaphoreGive(vs1053Mutex);
    }
    if (played) bytesPlayed += count;
  }
}

void startAudioTask() {
  if (audioTaskHandle) return;
  xTaskCreate(vs1053Task, "vs1053Task", 4096, nullptr, 2, &audioTaskHandle);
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

void resetVS1053AudioDecoder() {
  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  musicPlayer.softReset();
  delay(100);
  xSemaphoreGive(vs1053Mutex);
  applyAudioSettings();
}

void loadVS1053UserCode(const uint16_t *plugin, uint16_t pluginSize) {
  uint16_t i = 0;
  while (i < pluginSize) {
    uint16_t addr = pgm_read_word(plugin + i++);
    uint16_t n = pgm_read_word(plugin + i++);
    if (n & 0x8000U) {
      n &= 0x7FFF;
      const uint16_t val = pgm_read_word(plugin + i++);
      while (n--) musicPlayer.sciWrite(addr, val);
    } else {
      while (n--) musicPlayer.sciWrite(addr, pgm_read_word(plugin + i++));
    }
  }
}

bool beginRealtimeMIDI() {
  stopPlayback();

  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  musicPlayer.softReset();
  delay(100);
  loadVS1053UserCode(MIDI1053, MIDI1053_SIZE);
  musicPlayer.sciWrite(VS1053_SCI_AIADDR, 0x50);
  delay(500);
  const uint16_t audata = musicPlayer.sciRead(VS1053_REG_AUDATA);
  xSemaphoreGive(vs1053Mutex);
  applyAudioSettings();

  Serial.printf("midi_audata=0x%04X\r\n", audata);
  return audata == 0xAC45;
}

bool prepareRealtimeMIDI() {

  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  musicPlayer.softReset();
  delay(100);
  loadVS1053UserCode(MIDI1053, MIDI1053_SIZE);
  musicPlayer.sciWrite(VS1053_SCI_AIADDR, 0x50);
  delay(500);
  const uint16_t audata = musicPlayer.sciRead(VS1053_REG_AUDATA);
  xSemaphoreGive(vs1053Mutex);
  applyAudioSettings();

  Serial.printf("midi_audata=0x%04X\r\n", audata);
  return audata == 0xAC45;
}

void sendRealtimeMIDI(uint8_t command, uint8_t data1, uint8_t data2) {
  uint8_t message[6] = {0x00, command, 0x00, data1, 0x00, data2};
  uint8_t length = 4;
  const uint8_t type = command & 0xF0;
  if (type <= 0xB0 || type >= 0xE0) length = 6;

  xSemaphoreTake(vs1053Mutex, portMAX_DELAY);
  while (!musicPlayer.readyForData()) vTaskDelay(1);
  musicPlayer.playData(message, length);
  xSemaphoreGive(vs1053Mutex);
}

void setMIDIChannelVolumes(uint8_t volume) {
  for (uint8_t channel = 0; channel < 16; ++channel) {
    sendRealtimeMIDI(0xB0 | channel, 0x07, volume);
  }
}

void silenceMIDIChannels() {
  for (uint8_t channel = 0; channel < 16; ++channel) {
    sendRealtimeMIDI(0xB0 | channel, 0x78, 0);
    sendRealtimeMIDI(0xB0 | channel, 0x7B, 0);
    sendRealtimeMIDI(0xB0 | channel, 0x07, 0);
  }
}

void playMIDITest() {
  Serial.println("MIDI test starting...");
  if (!beginRealtimeMIDI()) {
    Serial.println("MIDI plugin did not start");
    return;
  }

  const uint8_t channel = 0;
  sendRealtimeMIDI(0xB0 | channel, 0x07, 127);
  sendRealtimeMIDI(0xC0 | channel, 0);

  const uint8_t notes[] = {60, 62, 64, 65, 67, 69, 71};
  const char *names[] = {"C", "D", "E", "F", "G", "A", "H"};
  for (uint8_t i = 0; i < sizeof(notes); ++i) {
    const uint8_t note = notes[i];
    Serial.printf("note=%s midi=%u\r\n", names[i], note);
    sendRealtimeMIDI(0x90 | channel, note, 110);
    delay(300);
    sendRealtimeMIDI(0x80 | channel, note, 0);
    delay(40);
  }
  Serial.println("MIDI test done");
}


