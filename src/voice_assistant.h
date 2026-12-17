#pragma once

// ============================================================================
// voice_assistant.h/.cpp — приём push-to-talk аудио с кноба (KnobControl, esp32_link.cpp:
// esp32LinkStartAssistantAudio()/esp32LinkSendAudioChunk()/esp32LinkStopAssistantAudio()) по уже
// существующему WS82-сокету (handleLiveWsEvent(), web_control.cpp) — ни отдельного порта, ни
// отдельного соединения, ровно та же логика, что уже применена к "mirror:on"/"mirror:off"
// (простой текстовый протокольный сигнал вперемешку с JSON-статусом и "cmd:"-командами на одном
// и том же сокете).
//
// Формат аудио — 16кГц/16-бит моно PCM, как его реально пишет mic_driver.cpp на кнобе
// (ПОДТВЕРЖДЕНО на железе 2026-12-17, см. project_knobcontrol_voice_assistant_mic_pdm_fix в
// памяти — сэмплы живые, не заморожены). Companion просто складывает бинарные фреймы в один
// буфер в PSRAM между "assistant:start" и "assistant:stop", без какой-либо обработки на лету.
//
// STT/LLM-провайдер ЕЩЁ НЕ ВЫБРАН — это открытое решение, которое должен принять пользователь
// (нужен конкретный сервис + API-ключ), не то, что стоит угадывать заранее кодом, который потом
// придётся переписывать. transcribeAndRespond() (voice_assistant.cpp) — явная заглушка-точка
// подключения настоящего вызова: пока только печатает диагностику (байты, длительность, пиковая
// амплитуда) — тот же принцип "докажи, что данные реально дошли", что уже применялся на кнобе
// для самого микрофона, прежде чем доверять более сложному коду поверх него.
// ============================================================================

#include <Arduino.h>

void voiceAssistantBegin();

// Вызывать из handleLiveWsEvent() (web_control.cpp) при WStype_TEXT, в том же месте, что и
// существующую проверку "mirror:on"/"mirror:off" — до разбора префикса "cmd:". Возвращает true,
// если payload был "assistant:start"/"assistant:stop" и уже обработан (вызывающая сторона должна
// return'уться, не пытаться разобрать его как cmd:); false — не наше сообщение, разбирать дальше
// как обычно.
bool voiceAssistantHandleTextMessage(uint8_t clientNum, const uint8_t *payload, size_t length);

// Вызывать из handleLiveWsEvent() при WStype_BIN. Если clientNum сейчас не ведёт запись (не
// присылал "assistant:start" последним, либо это вообще не тот клиент) — тихо игнорирует, не
// падает на предположении, что любой бинарный фрейм обязательно голос (сейчас на практике
// больше неоткуда взяться входящему бинарному фрейму на этом сокете, но проверка дешёвая и не
// завязана на это допущение).
void voiceAssistantHandleBinaryChunk(uint8_t clientNum, const uint8_t *payload, size_t length);

// Вызывать из handleLiveWsEvent() при WStype_DISCONNECTED — обрывает запись, если именно этот
// клиент её вёл (кноб потерял WS посреди push-to-talk), вместо того чтобы молча ждать
// "assistant:stop", который теперь никогда не придёт.
void voiceAssistantHandleClientDisconnected(uint8_t clientNum);
