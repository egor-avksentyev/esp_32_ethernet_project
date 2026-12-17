#include "voice_assistant.h"

#include <cstring>
#include <esp_heap_caps.h>

namespace {

// 16кГц * 2 байта/сэмпл * 15с = 480000 байт — щедрый потолок на одно push-to-talk произношение
// (ни один реальный STT-сервис не ждёт дольше, да и диктовать с зажатой кнопкой дольше 15с
// неестественно). PSRAM, не внутренняя RAM — у этой платы 8МБ octal PSRAM специально под такие
// буферы (см. platformio.ini).
constexpr size_t kMaxRecordingBytes = 480000;
constexpr uint32_t kSampleRateHz = 16000; // должно совпадать с кнобом (mic_driver.cpp)

uint8_t *gRecordingBuf = nullptr;
size_t gRecordingLen = 0;
bool gRecording = false;
uint8_t gRecordingClientNum = 0; // имеет смысл только пока gRecording == true

void transcribeAndRespond(const uint8_t *pcm, size_t len) {
  // TODO(voice assistant): здесь будет настоящий вызов STT/LLM, когда провайдер будет выбран
  // (открытое решение, см. voice_assistant.h). Пока — только диагностика, доказывающая, что
  // запись реально целиком дошла и это не тишина/шум, тем же приёмом, что уже применён на кнобе
  // для самого микрофона (peak amplitude, не просто счётчик байт).
  int16_t peak = 0;
  const int16_t *samples = (const int16_t *)pcm;
  size_t sampleCount = len / sizeof(int16_t);
  for (size_t i = 0; i < sampleCount; i++) {
    int16_t v = samples[i];
    int16_t mag = v < 0 ? (int16_t)(-v) : v;
    if (mag > peak) peak = mag;
  }
  float durationS = sampleCount / (float)kSampleRateHz;
  Serial.printf(
      "[voice] recording complete — %u bytes (~%.1fs), peak=%d (of 32767) — STT/LLM provider "
      "not yet chosen, see voice_assistant.cpp\n",
      (unsigned)len, durationS, (int)peak);
}

} // namespace

void voiceAssistantBegin() {
  gRecordingBuf = (uint8_t *)heap_caps_malloc(kMaxRecordingBytes, MALLOC_CAP_SPIRAM);
  if (!gRecordingBuf) {
    Serial.println("[voice] failed to allocate recording buffer, voice assistant disabled");
  }
}

bool voiceAssistantHandleTextMessage(uint8_t clientNum, const uint8_t *payload, size_t length) {
  if (length == 15 && memcmp(payload, "assistant:start", 15) == 0) {
    if (!gRecordingBuf) {
      Serial.println("[voice] assistant:start ignored — no recording buffer (alloc failed)");
      return true;
    }
    gRecording = true;
    gRecordingClientNum = clientNum;
    gRecordingLen = 0;
    Serial.printf("[voice] client #%u started an assistant recording\n", clientNum);
    return true;
  }
  if (length == 14 && memcmp(payload, "assistant:stop", 14) == 0) {
    if (gRecording && clientNum == gRecordingClientNum) {
      gRecording = false;
      transcribeAndRespond(gRecordingBuf, gRecordingLen);
    }
    return true;
  }
  return false;
}

void voiceAssistantHandleBinaryChunk(uint8_t clientNum, const uint8_t *payload, size_t length) {
  if (!gRecording || clientNum != gRecordingClientNum) {
    return; // не активная запись этого клиента — например, случайный бинарный фрейм откуда-то ещё
  }
  size_t spaceLeft = kMaxRecordingBytes - gRecordingLen;
  if (spaceLeft == 0) {
    return; // уже на потолке — молча не дописываем дальше; transcribeAndRespond() всё равно
            // отработает по "assistant:stop" с тем, что успело накопиться
  }
  size_t toCopy = length < spaceLeft ? length : spaceLeft;
  memcpy(gRecordingBuf + gRecordingLen, payload, toCopy);
  gRecordingLen += toCopy;
}

void voiceAssistantHandleClientDisconnected(uint8_t clientNum) {
  if (gRecording && clientNum == gRecordingClientNum) {
    Serial.printf("[voice] client #%u disconnected mid-recording, discarding\n", clientNum);
    gRecording = false;
  }
}
