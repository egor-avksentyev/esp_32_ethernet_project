#include "rgb_status.h"

#include <cstring>

#include "arylic_metadata.h"
#include "config.h"
#include "mega_link.h"
#include "voice_assistant.h"
#include "wifi_provisioning.h"

namespace {

// Общая яркость всех состояний — полные 255 на канал слепят на столе рядом с платой, этого
// достаточно, чтобы цвет был однозначно виден
constexpr uint8_t kBrightness = 50;

constexpr unsigned long kWhiteBlinkPeriodMs = 500; // медленно — "жду, пока заполнят форму"
constexpr unsigned long kBlueBlinkPeriodMs = 150;  // быстро — "активно что-то делаю прямо сейчас"

// Найдено живьём (2026-12-31): если слать RMT-кадр ТОЛЬКО по смене решения (как было раньше) —
// любая разовая помеха/дребезг на самой первой передаче после подачи питания (известная
// особенность WS2812 — первый кадр иногда ловится неправильно) защёлкивает неверный цвет
// НАВСЕГДА, если дальше решение больше не меняется (живая жалоба: лог стабильно "green" весь
// сеанс, светодиод при этом стабильно красный). Периодический принудительный повтор — дешёвая
// страховка (24 бита по RMT, ~30мкс) вместо того, чтобы доверять одной-единственной передаче
constexpr unsigned long kForceResendIntervalMs = 1000;

uint8_t gLastR = 0, gLastG = 0, gLastB = 0;
bool gEverWritten = false;
unsigned long gLastWriteMillis = 0;

void writeColor(uint8_t r, uint8_t g, uint8_t b) {
  unsigned long now = millis();
  bool changed = !gEverWritten || r != gLastR || g != gLastG || b != gLastB;
  bool dueForResend = now - gLastWriteMillis >= kForceResendIntervalMs;
  if (!changed && !dueForResend) return;
  // Найдено живьём (2026-12-31): принудительный повтор раз в секунду (выше) не исправил
  // "зелёное решение в логе — красный на светодиоде" — то есть сигнал доходит стабильно, просто
  // не тот цвет, который мы просим. Это ровно симптом перепутанных местами каналов R/G на самом
  // чипе светодиода (встречается на некоторых клонах WS2812 — физически RGB-порядок, а не
  // стандартный GRB, на который рассчитана neopixelWrite()). Меняю местами здесь, в одном
  // месте — остальной код продолжает думать в обычных R/G/B терминах.
  neopixelWrite(RGB_STATUS_PIN, g, r, b);
  gLastR = r;
  gLastG = g;
  gLastB = b;
  gLastWriteMillis = now;
  gEverWritten = true;
}

// Диагностика живого бага (2026-12-31, пользователь сообщил: "система работает нормально, а
// RGB постоянно красный") — печатает только при смене МАКРО-состояния (игнорирует фазу
// мигания самого по себе), чтобы не спамить лог во время бело/синих состояний, но всё равно
// поймать "застрял в красном" сразу же, одной строкой со всеми вводными сразу
const char *gLastStateName = "";
void logStateIfChanged(const char *name) {
  if (strcmp(name, gLastStateName) == 0) return;
  gLastStateName = name;
  Serial.printf(
      "[rgb] -> %s (megaAlive=%d sinceLastMegaLine=%lums arylicOk=%d voiceBusy=%d "
      "provActive=%d provSharing=%d)\n",
      name, (int)megaLinkIsAlive(), megaLinkMsSinceLastLine(), (int)arylicIsReachable(),
      (int)voiceAssistantIsAnyBusy(), (int)wifiProvisioningIsActive(),
      (int)wifiProvisioningIsSharingArylicCreds());
}

} // namespace

void rgbStatusBegin() {
  neopixelWrite(RGB_STATUS_PIN, 0, 0, 0); // выключен, пока rgbStatusPoll() не примет первое решение
}

void rgbStatusPoll() {
  // Приоритет сверху вниз — первое совпавшее условие решает, остальные не проверяются.
  if (voiceAssistantIsAnyBusy()) {
    logStateIfChanged("purple (voice busy)");
    writeColor(kBrightness, 0, kBrightness); // фиолетовый
    return;
  }

  // Провижининг и обычная работа взаимоисключающие — см. wifi_provisioning.h, поэтому
  // достаточно всего двух проверок на весь этот режим
  if (wifiProvisioningIsSharingArylicCreds()) {
    logStateIfChanged("blue blink (sharing Arylic creds)");
    bool on = (millis() / kBlueBlinkPeriodMs) % 2 == 0;
    writeColor(0, 0, on ? kBrightness : 0);
    return;
  }
  if (wifiProvisioningIsActive()) {
    logStateIfChanged("white blink (provisioning)");
    bool on = (millis() / kWhiteBlinkPeriodMs) % 2 == 0;
    uint8_t v = on ? kBrightness : 0;
    writeColor(v, v, v);
    return;
  }

  if (!megaLinkIsAlive()) {
    logStateIfChanged("red (Mega link down)");
    writeColor(kBrightness, 0, 0); // красный — самое критичное состояние
    return;
  }
  if (!arylicIsReachable()) {
    logStateIfChanged("yellow (Arylic unreachable)");
    writeColor(kBrightness, kBrightness, 0); // жёлтый
    return;
  }
  logStateIfChanged("green (all ok)");
  writeColor(0, kBrightness, 0); // зелёный — всё штатно
}
