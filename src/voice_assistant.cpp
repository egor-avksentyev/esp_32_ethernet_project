#include "voice_assistant.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <cstring>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <strings.h>

#include "arylic_metadata.h"
#include "mega_link.h"
#include "secrets.h"
#include "weather.h"
#include "web_control.h"

namespace {

// Источники/EQ-пресеты — те же имена и тот же порядок, что sourceNames[]/eqPresets[] в
// hardware_settings.h Mega-репозитория (единый источник истины по индексации — см.
// megaLinkSendSourceSelect()/megaLinkSendEqSelect() в mega_link.h). Ручная синхронизация
// между репозиториями, тот же риск, что у позиционных массивов i18n.cpp в KnobControl —
// если на Меге поменяется список/порядок, эти два массива надо поправить тоже.
constexpr const char *kSourceNames[] = {"AUX", "CD", "DAT"};
constexpr int kSourceCount = sizeof(kSourceNames) / sizeof(kSourceNames[0]);
constexpr const char *kEqPresetNames[] = {"Flat",     "Jazz",      "Rock",     "Pop",    "Classical",
                                           "Vocal",    "Electronic", "Hip-Hop", "Acoustic", "Lounge"};
constexpr int kEqPresetCount = sizeof(kEqPresetNames) / sizeof(kEqPresetNames[0]);

int indexOfNameIgnoreCase(const char *name, const char *const *names, int count) {
  for (int i = 0; i < count; i++) {
    if (strcasecmp(name, names[i]) == 0) return i;
  }
  return -1;
}

// 16кГц * 2 байта/сэмпл * 15с = 480000 байт — щедрый потолок на одно push-to-talk произношение
// (ни один реальный STT-сервис не ждёт дольше, да и диктовать с зажатой кнопкой дольше 15с
// неестественно). PSRAM, не внутренняя RAM — у этой платы 8МБ octal PSRAM специально под такие
// буферы (см. platformio.ini).
constexpr size_t kMaxRecordingBytes = 480000;
constexpr uint32_t kSampleRateHz = 16000; // должно совпадать с кнобом (mic_driver.cpp)

// STT — Deepgram (prerecorded, raw headerless linear16 PCM). encoding=linear16&sample_rate=16000
// — ОБЯЗАТЕЛЬНЫ в query для headerless-аудио (найдено живьём 2026-12-18: без них Deepgram не
// может распознать формат вообще и отвечает 400 — Content-Type заголовка для этого недостаточно,
// сам он почти не валидируется). detect_language — а не жёсткий "ru": кноб сам поддерживает
// uk/ru/ro/en (см. i18n.h в KnobControl), голосовой ввод не обязан быть только русским.
constexpr const char *kDeepgramHost = "api.deepgram.com"; // для ручного connect() — см. deepgramTranscribe()
constexpr const char *kDeepgramUrl =
    "https://api.deepgram.com/v1/listen?encoding=linear16&sample_rate=16000&channels=1&model=nova-3&detect_language=true&punctuate=true&smart_format=true";

// LLM — Claude Messages API. Короткие, разговорные ответы: это голосовой ассистент на крошечном
// круглом экране кноба, не чат с простынями текста.
constexpr const char *kAnthropicUrl = "https://api.anthropic.com/v1/messages";
constexpr const char *kAnthropicVersion = "2026-10-21";
constexpr const char *kSystemPrompt =
    "You are a voice assistant embedded in a smart audio-control knob with a tiny round screen. "
    "Reply in 1-3 short sentences, plain text only (no markdown, no lists, no code blocks). "
    "Always reply in the same language the user's message is written in. "
    "You have tools to control the amplifier (volume, mute, full power on/off, play/pause, "
    "next/previous track), the tone block (bass/treble in dB), input source, EQ preset, ring "
    "color/brightness and display brightness, the VU meter and bypass relays, and the knob's "
    "own display language — "
    "use them when the user asks for an action, don't just describe what you would do. For a "
    "relative request (\"turn the bass up a bit\", \"a little brighter\") use the current device "
    "state below to compute the new absolute value yourself — every one of these tools takes an "
    "absolute target, not a delta.";

// Не более стольких раундов "Claude просит вызвать инструмент -> мы выполняем -> возвращаем
// результат" за один голосовой запрос — ограничивает и задержку, и стоимость одного push-to-talk
// произношения; обычный случай (0-1 вызов инструмента) укладывается далеко до этого потолка.
constexpr int kMaxToolIterations = 4;

uint8_t *gRecordingBuf = nullptr;
size_t gRecordingLen = 0;
bool gRecording = false;
uint8_t gRecordingClientNum = 0; // имеет смысл только пока gRecording == true

// Диагностика живого бага (2026-12-31) — кноб стабильно упирается в затор при отправке звука
// (~7КБ/с реально доходит против нужных ~32КБ/с), независимо от размера куска. Раз это,
// возможно, компаньон не успевает ВЫЧИТЫВАТЬ входящие бинарные фреймы достаточно часто — меряем
// здесь реальную скорость приёма и, отдельно, разрывы между соседними чанками (если где-то между
// двумя чанками внезапно проходит гораздо больше времени, чем обычно — это укажет ровно на то
// место в коде компаньона, где он завис и не вызывал liveWsServer.loop())
unsigned long gRecordingStartMs = 0;
unsigned long gLastChunkMs = 0;
unsigned int gChunkCount = 0;

// Живой тайминг (2026-12-20) показал ~2.9с хендшейка внутри claudeRespond() — эта часть
// (переиспользование соединения МЕЖДУ итерациями ОДНОГО tool-use цикла, см. там же) безопасна
// и уже подтверждена. Попытка расширить реюз ещё и МЕЖДУ отдельными голосовыми запросами (статики
// на уровне файла, живущие вечно) — ОТКАЧЕНА тем же вечером: живой лог показал (а) для Deepgram
// это вообще не сработало ни разу (сервер сам закрывает соединение после каждого ответа — connect()
// каждый раз с нуля), и (б) для Claude, где реюз между запросами РЕАЛЬНО срабатывал, два постоянно
// открытых TLS-буфера начали вытеснять память у НЕЗАВИСИМОГО TLS-клиента (arylic_metadata.cpp) —
// "SSL - Memory allocation failed" и реальная потеря связи с Arylic в живом логе. Цена оказалась
// выше выгоды — сломанная рабочая функция хуже медленного голосового ответа.

// Найдено живьём (2026-12-18): voiceAssistantIsRecordingClient() (и с ней — пропуск обычной
// рассылки статуса/меню этому клиенту, см. dispatchLiveWsMsg() в web_control.cpp) переставала
// защищать клиента ровно в момент "assistant:stop" — а сам пайплайн (Deepgram, потом Claude,
// возможно несколько раундов tool use) после этого ещё секунды держит ту же задачу занятой
// HTTPS-вызовами. gPipelineBusy продлевает защиту на всё это время, не только на саму запись.
volatile bool gPipelineBusy = false;
uint8_t gPipelineBusyClientNum = 0; // имеет смысл только пока gPipelineBusy == true

struct PipelineParams {
  uint8_t clientNum;
  uint8_t *pcm; // heap_caps_malloc'd copy, PSRAM — freed by assistantPipelineTaskFn() itself
  size_t len;
};

// Пререкордед-STT: тело запроса — сырой PCM, без обёртки. Пустая строка — любая ошибка (сеть,
// HTTP-код, разбор JSON) ИЛИ честно пустая транскрипция (тишина/шум) — вызывающая сторона не
// различает эти случаи, ей в обоих важно только "текста нет, дальше Claude не дёргаем".
String deepgramTranscribe(const uint8_t *pcm, size_t len) {
  // Тайминг (2026-12-20, живая жалоба "фикс TLS-реюза в claudeRespond() не изменил 6-9с") — тот
  // реюз помогает только МЕЖДУ итерациями одного tool-use цикла к Claude, а Deepgram — отдельный
  // HTTPS-вызов со своим TLS-рукопожатием, которого правка вообще не касалась. Вместо ещё одной
  // догадки меряем по месту: рукопожатие+отправка аудио+ожидание транскрипции отдельно от всего,
  // что делает claudeRespond() ниже — следующий живой лог покажет, где реально 6-9с
  // Локальные, НЕ статические (2026-12-20, откат межзапросного реюза — см. комментарий у
  // объявления статиков дальше по файлу: для Deepgram реюз всё равно ни разу не срабатывал
  // (сервер сам закрывает соединение), только держал занятой память зря) — разрываются сразу
  // после каждого вызова, как было исходно. Коннект+хендшейк по-прежнему замеряется отдельно от
  // самого POST — эта часть диагностики осталась полезной и ничего не стоит.
  unsigned long tStart = millis();
  WiFiClientSecure client;
  client.setInsecure(); // тот же приём, что везде в этом проекте — нет CA pinning нигде
  client.setHandshakeTimeout(8); // секунды — см. arylic_metadata.cpp за историей этого фикса

  unsigned long tConnectStart = millis();
  client.connect(kDeepgramHost, 443);
  unsigned long tConnectDone = millis();

  HTTPClient http;
  http.setTimeout(15000); // до 15с аудио на распознавание — даём STT время
  if (!http.begin(client, kDeepgramUrl)) {
    Serial.println("[voice] deepgram http.begin() failed");
    return "";
  }
  http.addHeader("Authorization", String("Token ") + kDeepgramApiKey);
  http.addHeader("Content-Type", "audio/raw");

  int code = http.POST((uint8_t *)pcm, len);
  Serial.printf("[voice] deepgram connect=%lums + upload/STT=%lums, total %lums\n",
                tConnectDone - tConnectStart, millis() - tConnectDone, millis() - tStart);
  if (code != HTTP_CODE_OK) {
    Serial.printf("[voice] deepgram POST -> %d, body: %s\n", code, http.getString().c_str());
    http.end();
    client.stop(); // http.end() сам зовёт client->stop() только если connected() — см.
                   // arylic_metadata.cpp за тем же приёмом на случай сбоя внутри рукопожатия
    return "";
  }
  String body = http.getString();
  http.end();
  client.stop();

  JsonDocument doc;
  // Найдено живьём (2026-12-18): дефолтный лимит вложенности ArduinoJson (10) — мало для полного
  // ответа Deepgram (words[]-массив с таймкодами/confidence на каждое слово вкладывается глубже)
  // — deserializeJson() молча падал с "TooDeep", даже когда HTTP-код был честные 200.
  DeserializationError err =
      deserializeJson(doc, body, DeserializationOption::NestingLimit(20));
  if (err != DeserializationError::Ok) {
    Serial.printf("[voice] deepgram JSON parse failed: %s\n", err.c_str());
    return "";
  }
  const char *transcript = doc["results"]["channels"][0]["alternatives"][0]["transcript"] | "";
  Serial.printf("[voice] deepgram total (incl. JSON parse) %lums\n", millis() - tStart);
  return String(transcript);
}

// Текущее состояние системы — вставляется в system prompt КАЖДОГО запроса к Claude, чтобы он мог
// отвечать на вопросы про сам девайс ("что сейчас играет", "какая погода", "какая громкость"),
// а не только на общие. Только то, что компаньон и так уже знает/опрашивает — никаких новых
// запросов ради этого.
String buildContextBlock() {
  String ctx = "\n\nCurrent device state:\n";
  if (weatherKnown()) {
    ctx += "- Weather in " + weatherCity() + ": " + String(weatherTempC()) +
           "°C, WMO weather code " + String(weatherWmoCode()) +
           " (interpret per the standard WMO weather interpretation codes table).\n";
  } else {
    ctx += "- Weather: not known yet.\n";
  }
  if (arylicTrackIsPlaying()) {
    String track = arylicTrackText();
    String source = arylicTrackSourceName();
    ctx += "- Now playing: " + (track.length() ? track : String("(unknown title)")) +
           (source.length() ? " via " + source : "") + ".\n";
  } else {
    ctx += "- Nothing is currently playing.\n";
  }
  // Две РАЗНЫЕ громкости в системе, легко перепутать (живая жалоба 2026-12-20 — Claude путал
  // их при относительных запросах вроде "+30 процентов"): это — digital/streaming volume
  // самого Arylic (сетевой модуль), set_volume её НЕ трогает вообще. Та единственная громкость,
  // которой управляет set_volume — это физический мотор на Меге, помечена явно ниже как
  // "ANALOG volume knob" с тем же словом, что в описании самого инструмента (см. addTools())
  int vol = arylicCurrentVolume();
  if (vol >= 0) {
    ctx += "- Arylic streaming module's own DIGITAL volume (separate from the amplifier, "
           "set_volume does NOT control this): " + String(vol) + "%.\n";
  }
  ctx += String("- Amplifier power: ") +
         (megaLinkPowerKnown() ? (megaLinkIsPoweredOn() ? "on" : "off") : "unknown") + ".\n";
  if (megaLinkSettingsKnown()) {
    int srcIdx = megaLinkSourceIdx();
    int eqIdx = megaLinkEqIdx();
    ctx += "- Bass: " + String(megaLinkBassDb()) + "dB, Treble: " + String(megaLinkHighDb()) +
           "dB, amplifier's own physical ANALOG volume knob (this is what set_volume "
           "controls): " + String(megaLinkVolumePercent()) + "%.\n";
    ctx += "- Input source: " +
           (srcIdx >= 0 && srcIdx < kSourceCount ? String(kSourceNames[srcIdx]) : String("unknown")) +
           ", EQ preset: " +
           (eqIdx >= 0 && eqIdx < kEqPresetCount ? String(kEqPresetNames[eqIdx]) : String("unknown")) +
           ".\n";
    ctx += String("- VU meter: ") + (megaLinkVuMeterOn() ? "on" : "off") +
           ", Bypass: " + (megaLinkBypassOn() ? "on" : "off") + ".\n";
  }
  return ctx;
}

// Выполняет один вызов инструмента и возвращает текст для tool_result — у всех этих действий
// (UART к Меге, HTTPS к Arylic) нет осмысленного "успех/неудача" с точки зрения голосового
// ответа: Mega-команды fire-and-forget без ack, а сбой Arylic Claude и так увидит по описанию
// текущего состояния на следующем ходу, если спросит снова.
String executeToolCall(const char *name, JsonObjectConst input, uint8_t clientNum) {
  if (strcmp(name, "set_volume") == 0) {
    int percent = input["percent"] | -1;
    if (percent < 0 || percent > 100) return "error: percent must be 0-100";
    megaLinkSendVolumeSeek(percent);
    return "ok";
  }
  if (strcmp(name, "toggle_play_pause") == 0) {
    return arylicSendPlayerCommand("onepause") ? "ok" : "error: amplifier source unreachable";
  }
  if (strcmp(name, "next_track") == 0) {
    return arylicSendPlayerCommand("next") ? "ok" : "error: amplifier source unreachable";
  }
  if (strcmp(name, "previous_track") == 0) {
    return arylicSendPlayerCommand("prev") ? "ok" : "error: amplifier source unreachable";
  }
  if (strcmp(name, "toggle_mute") == 0) {
    megaLinkSendCommand('M');
    return "ok";
  }
  if (strcmp(name, "set_power") == 0) {
    megaLinkSendPowerSet(input["on"] | false);
    return "ok";
  }
  if (strcmp(name, "set_bass") == 0) {
    int db = input["db"] | -999;
    if (db < -10 || db > 10) return "error: db must be -10 to 10";
    megaLinkSendBassSeek(db);
    return "ok";
  }
  if (strcmp(name, "set_treble") == 0) {
    int db = input["db"] | -999;
    if (db < -10 || db > 10) return "error: db must be -10 to 10";
    megaLinkSendHighSeek(db);
    return "ok";
  }
  if (strcmp(name, "set_source") == 0) {
    const char *source = input["source"] | "";
    int idx = indexOfNameIgnoreCase(source, kSourceNames, kSourceCount);
    if (idx < 0) return "error: unknown source";
    megaLinkSendSourceSelect(idx);
    return "ok";
  }
  if (strcmp(name, "set_eq_preset") == 0) {
    const char *preset = input["preset"] | "";
    int idx = indexOfNameIgnoreCase(preset, kEqPresetNames, kEqPresetCount);
    if (idx < 0) return "error: unknown EQ preset";
    megaLinkSendEqSelect(idx);
    return "ok";
  }
  if (strcmp(name, "set_color") == 0) {
    const char *color = input["color"] | "";
    if (color[0] == '\0') return "error: color must not be empty";
    megaLinkSendColorSelect(color);
    return "ok";
  }
  if (strcmp(name, "set_vu_meter") == 0) {
    megaLinkSendVuMeter(input["on"] | false);
    return "ok";
  }
  if (strcmp(name, "set_bypass") == 0) {
    megaLinkSendBypass(input["on"] | false);
    return "ok";
  }
  if (strcmp(name, "set_ring_brightness") == 0) {
    int percent = input["percent"] | -1;
    if (percent < 0 || percent > 100) return "error: percent must be 0-100";
    megaLinkSendRingBrightness(percent);
    return "ok";
  }
  if (strcmp(name, "set_display_brightness") == 0) {
    int percent = input["percent"] | -1;
    if (percent < 0 || percent > 100) return "error: percent must be 0-100";
    megaLinkSendDisplayBrightness(percent);
    return "ok";
  }
  if (strcmp(name, "set_knob_language") == 0) {
    const char *lang = input["language"] | "";
    if (strcmp(lang, "uk") != 0 && strcmp(lang, "en") != 0 && strcmp(lang, "ro") != 0 &&
        strcmp(lang, "ru") != 0) {
      return "error: unknown language";
    }
    // Не через Mega — это чисто экранная настройка самого кноба (i18nSetLanguage(),
    // KnobControl-репозиторий), компаньон просто просит ЕГО ЖЕ клиента (тот же clientNum,
    // что вёл запись) переключиться, тем же принципом точечной доставки, что уже есть у
    // "assistant_answer" (webControlSendToClient(), не широковещательно)
    webControlSendToClient(clientNum, "set_language", lang);
    return "ok";
  }
  return "error: unknown tool";
}

// web_search (серверный инструмент Anthropic) + управление усилителем — см. executeToolCall()
// выше за тем, что каждый из них реально делает. Добавляется в каждый запрос цикла ниже (включая
// повторные после tool_result) — Claude должен видеть один и тот же набор инструментов на каждом
// ходу одного и того же разговора.
void addTools(JsonDocument &reqDoc) {
  JsonArray tools = reqDoc["tools"].to<JsonArray>();

  JsonObject webSearch = tools.add<JsonObject>();
  webSearch["type"] = "web_search_20260209";
  webSearch["name"] = "web_search";
  webSearch["max_uses"] = 3; // ограничивает и задержку, и стоимость одного голосового запроса

  struct SimpleTool {
    const char *name;
    const char *description;
  };
  static const SimpleTool kSimpleTools[] = {
      {"toggle_play_pause", "Toggle play/pause on the currently playing audio source."},
      {"next_track", "Skip to the next track."},
      {"previous_track", "Go back to the previous track."},
      {"toggle_mute", "Toggle mute on the amplifier."},
  };
  for (const auto &t : kSimpleTools) {
    JsonObject tool = tools.add<JsonObject>();
    tool["name"] = t.name;
    tool["description"] = t.description;
    tool["strict"] = true;
    JsonObject schema = tool["input_schema"].to<JsonObject>();
    schema["type"] = "object";
    schema["properties"].to<JsonObject>();
    schema["additionalProperties"] = false;
    schema["required"].to<JsonArray>();
  }

  JsonObject setVolume = tools.add<JsonObject>();
  setVolume["name"] = "set_volume";
  setVolume["description"] =
      "Set the amplifier's own physical ANALOG volume knob (motorized, on the amplifier itself) "
      "to an absolute percentage from 0 to 100 (not a relative change). This is distinct from "
      "the Arylic streaming module's own separate DIGITAL volume — use the device state's "
      "'ANALOG volume knob' value, not its 'DIGITAL volume' value, when computing a relative "
      "change for this tool.";
  setVolume["strict"] = true;
  JsonObject setVolumeSchema = setVolume["input_schema"].to<JsonObject>();
  setVolumeSchema["type"] = "object";
  JsonObject percentProp = setVolumeSchema["properties"]["percent"].to<JsonObject>();
  percentProp["type"] = "integer";
  // Найдено живьём (2026-12-18): "minimum"/"maximum" на integer-свойстве — 400 ("not supported
  // for this model") именно в strict-режиме. Диапазон описан только текстом в description выше
  // и проверяется вручную в executeToolCall(). Та же оговорка применяется ниже у каждого
  // нового integer-свойства (db/percent) — не добавлять minimum/maximum обратно.
  setVolumeSchema["additionalProperties"] = false;
  setVolumeSchema["required"].to<JsonArray>().add("percent");

  JsonObject setBass = tools.add<JsonObject>();
  setBass["name"] = "set_bass";
  setBass["description"] =
      "Set the tone block's Bass level to an absolute target in dB, from -10 to +10 (not a "
      "relative change).";
  setBass["strict"] = true;
  JsonObject setBassSchema = setBass["input_schema"].to<JsonObject>();
  setBassSchema["type"] = "object";
  setBassSchema["properties"]["db"]["type"] = "integer";
  setBassSchema["additionalProperties"] = false;
  setBassSchema["required"].to<JsonArray>().add("db");

  JsonObject setTreble = tools.add<JsonObject>();
  setTreble["name"] = "set_treble";
  setTreble["description"] =
      "Set the tone block's Treble (High) level to an absolute target in dB, from -10 to +10 "
      "(not a relative change).";
  setTreble["strict"] = true;
  JsonObject setTrebleSchema = setTreble["input_schema"].to<JsonObject>();
  setTrebleSchema["type"] = "object";
  setTrebleSchema["properties"]["db"]["type"] = "integer";
  setTrebleSchema["additionalProperties"] = false;
  setTrebleSchema["required"].to<JsonArray>().add("db");

  JsonObject setSource = tools.add<JsonObject>();
  setSource["name"] = "set_source";
  setSource["description"] = "Select the amplifier's input source.";
  setSource["strict"] = true;
  JsonObject setSourceSchema = setSource["input_schema"].to<JsonObject>();
  setSourceSchema["type"] = "object";
  JsonObject sourceProp = setSourceSchema["properties"]["source"].to<JsonObject>();
  sourceProp["type"] = "string";
  JsonArray sourceEnum = sourceProp["enum"].to<JsonArray>();
  for (const char *n : kSourceNames) sourceEnum.add(n);
  setSourceSchema["additionalProperties"] = false;
  setSourceSchema["required"].to<JsonArray>().add("source");

  JsonObject setEq = tools.add<JsonObject>();
  setEq["name"] = "set_eq_preset";
  setEq["description"] = "Select one of the amplifier's built-in EQ presets.";
  setEq["strict"] = true;
  JsonObject setEqSchema = setEq["input_schema"].to<JsonObject>();
  setEqSchema["type"] = "object";
  JsonObject eqProp = setEqSchema["properties"]["preset"].to<JsonObject>();
  eqProp["type"] = "string";
  JsonArray eqEnum = eqProp["enum"].to<JsonArray>();
  for (const char *n : kEqPresetNames) eqEnum.add(n);
  setEqSchema["additionalProperties"] = false;
  setEqSchema["required"].to<JsonArray>().add("preset");

  JsonObject setColor = tools.add<JsonObject>();
  setColor["name"] = "set_color";
  setColor["description"] =
      "Set the NeoPixel ring color scheme. Must be exactly one of (case-insensitive): White, "
      "Orange, Yellow, Blue, Pink, Turquoise, Red, Green, Purple, Cyan, Lime, Magenta, Gold, "
      "Indigo, Coral, Violet, Amber, Mint, Salmon, SkyBlue, Lavender, Crimson, Chartreuse, Teal, "
      "Maroon, Navy, Olive, Orchid, Peach, Rose, Emerald, Sapphire, Ruby, Bronze, Steel, Plum, "
      "Mustard, Periwinkle, Fuchsia, Aquamarine, Tangerine.";
  setColor["strict"] = true;
  JsonObject setColorSchema = setColor["input_schema"].to<JsonObject>();
  setColorSchema["type"] = "object";
  setColorSchema["properties"]["color"]["type"] = "string";
  setColorSchema["additionalProperties"] = false;
  setColorSchema["required"].to<JsonArray>().add("color");

  JsonObject setVu = tools.add<JsonObject>();
  setVu["name"] = "set_vu_meter";
  setVu["description"] = "Turn the VU meter relay on or off.";
  setVu["strict"] = true;
  JsonObject setVuSchema = setVu["input_schema"].to<JsonObject>();
  setVuSchema["type"] = "object";
  setVuSchema["properties"]["on"]["type"] = "boolean";
  setVuSchema["additionalProperties"] = false;
  setVuSchema["required"].to<JsonArray>().add("on");

  JsonObject setBypass = tools.add<JsonObject>();
  setBypass["name"] = "set_bypass";
  setBypass["description"] = "Turn the Bypass relay on or off.";
  setBypass["strict"] = true;
  JsonObject setBypassSchema = setBypass["input_schema"].to<JsonObject>();
  setBypassSchema["type"] = "object";
  setBypassSchema["properties"]["on"]["type"] = "boolean";
  setBypassSchema["additionalProperties"] = false;
  setBypassSchema["required"].to<JsonArray>().add("on");

  JsonObject setRingBrightness = tools.add<JsonObject>();
  setRingBrightness["name"] = "set_ring_brightness";
  setRingBrightness["description"] =
      "Set the NeoPixel ring brightness (the Dimmer menu's 'LED' row) to an absolute "
      "percentage from 0 to 100.";
  setRingBrightness["strict"] = true;
  JsonObject setRingBrightnessSchema = setRingBrightness["input_schema"].to<JsonObject>();
  setRingBrightnessSchema["type"] = "object";
  setRingBrightnessSchema["properties"]["percent"]["type"] = "integer";
  setRingBrightnessSchema["additionalProperties"] = false;
  setRingBrightnessSchema["required"].to<JsonArray>().add("percent");

  JsonObject setDisplayBrightness = tools.add<JsonObject>();
  setDisplayBrightness["name"] = "set_display_brightness";
  setDisplayBrightness["description"] =
      "Set the OLED display brightness (the Dimmer menu's 'Display' row) to an absolute "
      "percentage from 0 to 100.";
  setDisplayBrightness["strict"] = true;
  JsonObject setDisplayBrightnessSchema = setDisplayBrightness["input_schema"].to<JsonObject>();
  setDisplayBrightnessSchema["type"] = "object";
  setDisplayBrightnessSchema["properties"]["percent"]["type"] = "integer";
  setDisplayBrightnessSchema["additionalProperties"] = false;
  setDisplayBrightnessSchema["required"].to<JsonArray>().add("percent");

  JsonObject setPower = tools.add<JsonObject>();
  setPower["name"] = "set_power";
  setPower["description"] =
      "Turn the amplifier fully on or off (the same as the remote's Power button — full "
      "shutdown/startup sequence, not mute).";
  setPower["strict"] = true;
  JsonObject setPowerSchema = setPower["input_schema"].to<JsonObject>();
  setPowerSchema["type"] = "object";
  setPowerSchema["properties"]["on"]["type"] = "boolean";
  setPowerSchema["additionalProperties"] = false;
  setPowerSchema["required"].to<JsonArray>().add("on");

  JsonObject setLanguage = tools.add<JsonObject>();
  setLanguage["name"] = "set_knob_language";
  setLanguage["description"] = "Change the knob's own display language.";
  setLanguage["strict"] = true;
  JsonObject setLanguageSchema = setLanguage["input_schema"].to<JsonObject>();
  setLanguageSchema["type"] = "object";
  JsonObject langProp = setLanguageSchema["properties"]["language"].to<JsonObject>();
  langProp["type"] = "string";
  JsonArray langEnum = langProp["enum"].to<JsonArray>();
  langEnum.add("uk");
  langEnum.add("en");
  langEnum.add("ro");
  langEnum.add("ru");
  setLanguageSchema["additionalProperties"] = false;
  setLanguageSchema["required"].to<JsonArray>().add("language");

  // cache_control на ПОСЛЕДНЕМ инструменте — кэширует весь блок tools целиком (2026-12-18, после
  // находки "$6 за 50 голосовых команд" — без кэша этот блок, ~1.5К токенов из-за перечисления 41
  // цвета у set_color, пересылался и оплачивался заново на каждой итерации tool-use цикла, хотя
  // между запросами не меняется ни байта)
  setLanguage["cache_control"]["type"] = "ephemeral";
}

// Возвращает текст ответа, или "" при любой ошибке/отказе — пайплайн сам подставляет
// пользователю понятное сообщение вместо пустоты. Ручной agentic-цикл (нет официального C++ SDK
// с готовым tool runner'ом, см. claude-api skill) — Claude может попросить вызвать инструмент
// (stop_reason:"tool_use"), мы выполняем его локально и шлём результат обратно, пока не получим
// обычный текстовый ответ или не упрёмся в kMaxToolIterations.
String claudeRespond(const String &userText, uint8_t clientNum) {
  // Живёт только на время этого вызова — растущая история сообщений одного голосового запроса
  // (user -> assistant tool_use -> user tool_result -> ...), не разговор между запросами.
  JsonDocument conversation;
  JsonArray messages = conversation["messages"].to<JsonArray>();
  JsonObject firstUserMsg = messages.add<JsonObject>();
  firstUserMsg["role"] = "user";
  firstUserMsg["content"] = userText;

  // Снэпшот на весь голосовой запрос (не обновляется между итерациями tool-use цикла) — состояние
  // устройства не должно "плыть" посреди одной фразы, только между разными фразами
  String contextBlock = buildContextBlock();

  // Одно TLS-соединение на ВЕСЬ голосовой запрос (все итерации tool-use цикла), не по новому на
  // каждую — ЭТА часть реюза безопасна и подтверждена (iteration 1 "reused" стабильно в разы
  // быстрее iteration 0). Локальные, НЕ статические на уровне файла — попытка расширить реюз ещё
  // и МЕЖДУ отдельными голосовыми запросами откачена тем же вечером (см. комментарий у статиков
  // дальше по файлу — держала чужую память занятой и уронила Arylic). api.anthropic.com держит
  // соединение keep-alive, пока тело предыдущего ответа прочитано целиком (http.getString() ниже)
  // и само соединение явно не закрыто — HTTPClient сам переподключится, если сервер всё же
  // разорвал связь между итерациями
  unsigned long tClaudeStart = millis();
  WiFiClientSecure client;
  client.setInsecure();
  client.setHandshakeTimeout(8);

  HTTPClient http;
  http.setTimeout(30000); // поднято с 20000 — web_search может добавить несколько секунд
  if (!http.begin(client, kAnthropicUrl)) {
    Serial.println("[voice] anthropic http.begin() failed");
    return "";
  }
  http.addHeader("Content-Type", "application/json");
  http.addHeader("x-api-key", kAnthropicApiKey);
  http.addHeader("anthropic-version", kAnthropicVersion);
  // Отказ классификатора безопасности — не ошибка сети, а обычный 200 с stop_reason:"refusal";
  // этот флаг просит API самостоятельно повторить тот же запрос на модели-запасном варианте
  // внутри того же вызова, прежде чем вернуть отказ как окончательный.
  http.addHeader("anthropic-beta", "server-side-fallback-2026-07-01");

  for (int iteration = 0; iteration < kMaxToolIterations; iteration++) {
    unsigned long tIterStart = millis();
    JsonDocument reqDoc;
    // Haiku 5.5, не Opus (2026-12-18, после находки "$6 за 50-60 голосовых команд" — Opus
    // $4/$20 за млн токенов против $0.10/$0.50 у Haiku, разница 40x). Для этой задачи (распознать
    // команду -> вызвать инструмент -> ответить 1-3 короткими фразами, фиксированный набор из
    // ~15 инструментов с чёткими схемами) Opus был избыточен — проверить живьём, что Haiku тянет
    // tool-use так же надёжно, прежде чем полагаться на неё для команд, реально двигающих моторы/реле
    reqDoc["model"] = "claude-haiku-5-5";
    reqDoc["max_tokens"] = 1024;
    reqDoc["output_config"]["effort"] = "low"; // короткий разговорный ответ — не агентная задача
    reqDoc["fallbacks"] = "default";
    // Системный промпт разбит на два блока: статичный (кэшируется — не меняется между запросами) и
    // динамический контекст устройства (меняется каждый раз, в кэш не идёт). cache_control на
    // статичном блоке — конец кэшируемого сегмента, следующий блок уже читается заново
    JsonArray systemBlocks = reqDoc["system"].to<JsonArray>();
    JsonObject staticSystemBlock = systemBlocks.add<JsonObject>();
    staticSystemBlock["type"] = "text";
    staticSystemBlock["text"] = kSystemPrompt;
    staticSystemBlock["cache_control"]["type"] = "ephemeral";
    JsonObject dynamicSystemBlock = systemBlocks.add<JsonObject>();
    dynamicSystemBlock["type"] = "text";
    dynamicSystemBlock["text"] = contextBlock;
    reqDoc["messages"] = messages; // глубокая копия между документами (ArduinoJson v7)
    addTools(reqDoc);

    String reqBody;
    serializeJson(reqDoc, reqBody);

    int code = http.POST(reqBody);
    Serial.printf("[voice] anthropic iteration %d POST (TLS%s + request + generation) took %lums\n",
                  iteration, iteration == 0 ? " handshake" : " reused", millis() - tIterStart);
    if (code != HTTP_CODE_OK) {
      Serial.printf("[voice] anthropic POST -> %d, body: %s\n", code, http.getString().c_str());
      http.end();
      client.stop();
      return "";
    }
    String respBody = http.getString(); // Дочитывает тело целиком — обязательно для keep-alive

    JsonDocument respDoc;
    DeserializationError err =
        deserializeJson(respDoc, respBody, DeserializationOption::NestingLimit(20));
    if (err != DeserializationError::Ok) {
      Serial.printf("[voice] anthropic JSON parse failed: %s\n", err.c_str());
      http.end();
      client.stop();
      return "";
    }
    // Диагностика (2026-12-18, после находки "$6 за 50-60 команд" на Opus) — печатает, какая
    // модель РЕАЛЬНО ответила (поле в самом JSON-ответе, не то, что мы запросили в reqDoc) и расход
    // токенов, включая кэш: cache_read>0 на второй+ итерации/команде доказывает, что cache_control
    // на системном промпте и блоке tools (addTools()) реально работает, а не просто прописан в коде
    Serial.printf("[voice] anthropic model=%s, usage: in=%d out=%d cache_read=%d cache_write=%d\n",
                  (const char *)(respDoc["model"] | "?"),
                  (int)(respDoc["usage"]["input_tokens"] | 0),
                  (int)(respDoc["usage"]["output_tokens"] | 0),
                  (int)(respDoc["usage"]["cache_read_input_tokens"] | 0),
                  (int)(respDoc["usage"]["cache_creation_input_tokens"] | 0));

    const char *stopReason = respDoc["stop_reason"] | "";
    if (strcmp(stopReason, "refusal") == 0) {
      Serial.println("[voice] anthropic declined the request (refusal, even after fallback)");
      http.end();
      client.stop();
      return "";
    }

    if (strcmp(stopReason, "tool_use") == 0) {
      JsonObject assistantMsg = messages.add<JsonObject>();
      assistantMsg["role"] = "assistant";
      assistantMsg["content"] = respDoc["content"]; // deep copy — Claude's own turn, incl. text

      JsonObject toolResultsMsg = messages.add<JsonObject>();
      toolResultsMsg["role"] = "user";
      JsonArray toolResultsContent = toolResultsMsg["content"].to<JsonArray>();
      for (JsonObject block : respDoc["content"].as<JsonArray>()) {
        if (strcmp(block["type"] | "", "tool_use") == 0) {
          const char *toolName = block["name"] | "";
          const char *toolUseId = block["id"] | "";
          Serial.printf("[voice] tool_use: %s\n", toolName);
          String resultText = executeToolCall(toolName, block["input"], clientNum);
          JsonObject toolResult = toolResultsContent.add<JsonObject>();
          toolResult["type"] = "tool_result";
          toolResult["tool_use_id"] = toolUseId;
          toolResult["content"] = resultText;
        }
      }
      continue; // следующая итерация — отдаём Claude результат(ы), ждём его продолжения
    }

    String text;
    for (JsonObject block : respDoc["content"].as<JsonArray>()) {
      if (strcmp(block["type"] | "", "text") == 0) {
        text += (const char *)(block["text"] | "");
      }
    }
    http.end();
    client.stop();
    Serial.printf("[voice] anthropic total (%d iteration(s)) %lums\n", iteration + 1,
                  millis() - tClaudeStart);
    return text;
  }
  http.end();
  client.stop();
  Serial.printf("[voice] anthropic total (exceeded max iterations) %lums\n",
                millis() - tClaudeStart);
  Serial.println("[voice] anthropic tool-use loop exceeded max iterations");
  return "Не получилось выполнить команду полностью, попробуй ещё раз.";
}

// Весь сетевой пайплайн — вызывается ТОЛЬКО с собственной выделенной задачи
// (assistantPipelineTaskFn), никогда с liveWsTaskFn: два последовательных HTTPS-вызова (Deepgram,
// потом Claude, возможно несколько раз из-за tool use) могут вместе занять несколько секунд, а
// liveWsTaskFn — единственный владелец liveWsServer (см. web_control.cpp) и не должен простаивать
// настолько долго, иначе вся рассылка статуса/меню/зеркала всем клиентам встанет на это время.
void runAssistantPipeline(const uint8_t *pcm, size_t len, uint8_t clientNum) {
  unsigned long tPipelineStart = millis();
  // Диагностика (унаследована от прежней заглушки) — доказывает, что запись реально целиком
  // дошла и это не тишина/шум, тем же приёмом, что уже применён на кнобе для самого микрофона.
  int16_t peak = 0;
  const int16_t *samples = (const int16_t *)pcm;
  size_t sampleCount = len / sizeof(int16_t);
  for (size_t i = 0; i < sampleCount; i++) {
    int16_t v = samples[i];
    int16_t mag = v < 0 ? (int16_t)(-v) : v;
    if (mag > peak) peak = mag;
  }
  Serial.printf("[voice] recording complete — %u bytes (~%.1fs), peak=%d (of 32767)\n",
                (unsigned)len, sampleCount / (float)kSampleRateHz, (int)peak);

  String transcript = deepgramTranscribe(pcm, len);
  if (transcript.length() == 0) {
    Serial.println("[voice] empty/failed transcript — skipping Claude call");
    webControlSendToClient(clientNum, "assistant_answer", "Не расслышал, попробуй ещё раз.");
    return;
  }
  Serial.printf("[voice] transcript: %s\n", transcript.c_str());

  String answer = claudeRespond(transcript, clientNum);
  if (answer.length() == 0) {
    answer = "Не получилось ответить, попробуй ещё раз.";
  }
  Serial.printf("[voice] answer: %s\n", answer.c_str());
  Serial.printf("[voice] pipeline total (STT+LLM, excl. recording itself) %lums\n",
                millis() - tPipelineStart);
  webControlSendToClient(clientNum, "assistant_answer", answer.c_str());
}

void assistantPipelineTaskFn(void *arg) {
  PipelineParams *params = (PipelineParams *)arg;
  runAssistantPipeline(params->pcm, params->len, params->clientNum);
  gPipelineBusy = false;
  heap_caps_free(params->pcm);
  delete params;
  vTaskDelete(nullptr);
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
    // Найдено живьём (2026-12-31): WiFi.setSleep(false) на компаньоне (wifi_setup.cpp) вызывается
    // РОВНО ОДИН РАЗ, при подключении — без периодического переприменения, в отличие от кноба
    // (wifi_driver.cpp, там его переприменяют каждые 30с именно из-за того, что оно может
    // незаметно включиться обратно само). За долгий аптайм сон вполне мог тихо вернуться и
    // остаться — стабильные ~160мс на КАЖДОЙ попытке отправки аудио-кадра на стороне кноба (не
    // изредка, а постоянно, весь сеанс) — классический почерк именно этого. Переприменяем явно
    // здесь же, в момент начала записи — симметрично фиксу на кнобе.
    WiFi.setSleep(false);
    gRecording = true;
    gRecordingClientNum = clientNum;
    gRecordingLen = 0;
    gRecordingStartMs = millis();
    gLastChunkMs = gRecordingStartMs;
    gChunkCount = 0;
    Serial.printf("[voice] client #%u started an assistant recording\n", clientNum);
    return true;
  }
  if (length == 14 && memcmp(payload, "assistant:stop", 14) == 0) {
    if (gRecording && clientNum == gRecordingClientNum) {
      gRecording = false;
      // Копия в отдельный буфер — gRecordingBuf освобождается для СЛЕДУЮЩЕЙ записи немедленно,
      // не дожидаясь, пока этот пайплайн (секунды — несколько HTTPS-вызовов) закончит работу.
      uint8_t *copy = (uint8_t *)heap_caps_malloc(gRecordingLen, MALLOC_CAP_SPIRAM);
      if (!copy) {
        Serial.println("[voice] failed to allocate pipeline copy buffer, dropping recording");
        return true;
      }
      memcpy(copy, gRecordingBuf, gRecordingLen);
      gPipelineBusy = true;
      gPipelineBusyClientNum = clientNum;
      auto *params = new PipelineParams{clientNum, copy, gRecordingLen};
      // 16384 — несколько последовательных mbedTLS-рукопожатий (Deepgram, потом Claude — иногда
      // не один раз из-за tool use), что и везде в этом проекте (см. arylic_metadata.cpp/live_ws
      // за историей фикса 6144->12288 для ОДНОГО такого вызова), плюс разбор потенциально более
      // крупного JSON-ответа Claude (web_search результаты, растущая история сообщений) — запас
      // взят немного выше вместо гонки за живым стек-overflow.
      xTaskCreatePinnedToCore(assistantPipelineTaskFn, "assistant_pipeline", 16384, params, 1,
                               nullptr, 0);
    }
    return true;
  }
  return false;
}

void voiceAssistantHandleBinaryChunk(uint8_t clientNum, const uint8_t *payload, size_t length) {
  if (!gRecording || clientNum != gRecordingClientNum) {
    return; // не активная запись этого клиента — например, случайный бинарный фрейм откуда-то ещё
  }
  unsigned long now = millis();
  unsigned long gap = now - gLastChunkMs;
  gChunkCount++;
  // Ожидаемый шаг между чанками — ~32-64мс (зависит от размера чанка на кнобе); что-то заметно
  // большее — признак, что КОМПАНЬОН сам не вызывал liveWsServer.loop() (а значит и не читал
  // этот сокет) всё это время, не кноб тормозит с отправкой
  if (gap > 150) {
    Serial.printf("[voice] gap %lums before chunk #%u (компаньон не вычитывал сокет это время?)\n",
                  gap, gChunkCount);
  }
  gLastChunkMs = now;
  if (gChunkCount % 10 == 0) {
    unsigned long elapsed = now - gRecordingStartMs;
    float kbps = elapsed > 0 ? (gRecordingLen / 1024.0f) / (elapsed / 1000.0f) : 0;
    Serial.printf("[voice] throughput so far: %u bytes over %lums = %.1f KB/s\n",
                  (unsigned)gRecordingLen, elapsed, kbps);
  }
  size_t spaceLeft = kMaxRecordingBytes - gRecordingLen;
  if (spaceLeft == 0) {
    return; // уже на потолке — молча не дописываем дальше; "assistant:stop" всё равно отработает
            // с тем, что успело накопиться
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

bool voiceAssistantIsRecordingClient(uint8_t clientNum) {
  return (gRecording && clientNum == gRecordingClientNum) ||
         (gPipelineBusy && clientNum == gPipelineBusyClientNum);
}

bool voiceAssistantIsAnyBusy() {
  return gRecording || gPipelineBusy;
}
