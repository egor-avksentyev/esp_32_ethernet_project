#include "mega_link.h"
#include "config.h"
#include "web_control.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>
#include <stdlib.h>

static HardwareSerial MegaSerial(2);

// 32 байт было достаточно для POWER:/TEMP:/VOLT:, но KnobControl Фаза 4 добавила SETTINGS:
// (8 чисел через двоеточие, до ~31 символа без учёта префикса) — почти впритык к старому
// размеру, рискуя молча обрезать строку при малейшем будущем расширении формата. Увеличено с
// запасом, тем же размером, что приёмный буфер на стороне Mega (esp32_link.cpp:lineBuf[64])
static char lineBuf[64];
static uint8_t lineLen = 0;

static bool megaPowerKnown = false;
static bool megaPoweredOn = false;
static float megaTemps[3] = {-127.0f, -127.0f, -127.0f}; // TEMP_SENSOR_INVALID на стороне Mega
static bool megaVoltageKnown = false;
static int megaVoltage = 0;

// Кэш последнего SETTINGS: (голосовой ассистент, 2026-12-18) — та же строка, что уже
// безусловно пробрасывается дальше на WS83 как есть (webControlBroadcastText("settings", ...)
// ниже), здесь ДОПОЛНИТЕЛЬНО разбирается на поля, чтобы voice_assistant.cpp могло дать Claude
// текущее состояние Bass/High/Volume/Source/EQ/Color/Bypass/VU Meter в контексте (см.
// esp32_link.cpp Mega-репозитория, SETTINGS: — командная цель каждого пункта, не живые
// показания потенциометра — ровно то, что нужно для контекста "сейчас стоит X")
static bool megaSettingsKnown = false;
static int megaBassDb = 0, megaHighDb = 0, megaVolumePercent = 0;
static int megaSourceIdx = 0, megaEqIdx = 0, megaColorIdx = 0;
static bool megaBypassOn = false, megaVuMeterOn = false;

// rgb_status.cpp — живой индикатор "связь с Mega сейчас есть", см. megaLinkIsAlive() ниже
static unsigned long lastMegaLineMillis = 0;
static bool megaLineEverSeen = false;

// Построчный приём — тот же приём, что esp32LinkPoll() на стороне Mega (esp32_link.cpp):
// копим байты в статический буфер, разбираем по '\n', отбрасываем '\r'
static void handleMegaLine(char* line) {
  megaLineEverSeen = true;
  lastMegaLineMillis = millis(); // любая строка, не только распознанный префикс ниже
  if (strncmp(line, "POWER:", 6) == 0 && (line[6] == '0' || line[6] == '1') && line[7] == '\0') {
    megaPowerKnown = true;
    megaPoweredOn = (line[6] == '1');
    // Реальное состояние с пульта/энкодера самой Mega — та же точка входа, что у кнопки
    // Power на этой веб-странице (см. applyWebPowerState() в web_control.cpp)
    applyWebPowerState(!megaPoweredOn);
  } else if (strncmp(line, "TEMP:", 5) == 0) {
    char* p = line + 5;
    for (uint8_t i = 0; i < 3; i++) {
      char* sep = (i < 2) ? strchr(p, ':') : nullptr;
      if (i < 2 && !sep) {
        return; // битая строка — не полагаемся на частично разобранные значения
      }
      if (sep) {
        *sep = '\0';
      }
      megaTemps[i] = atof(p);
      if (sep) {
        p = sep + 1;
      }
    }
  } else if (strncmp(line, "VOLT:", 5) == 0) {
    megaVoltageKnown = true;
    megaVoltage = atoi(line + 5);
  } else if (strncmp(line, "MENU:", 5) == 0) {
    // KnobControl Фаза 4 — чистый проброс дальше по Wi-Fi, без своей логики (см. mega_link.h/
    // esp32_link.h Mega-репозитория за полным форматом каждой телеграммы). ESP32 не парсит
    // содержимое — тот же приём, что уже есть у "arylic" (raw text field, не структурные поля)
    webControlBroadcastText("menu", line + 5);
  } else if (strncmp(line, "SETTINGS:", 9) == 0) {
    webControlBroadcastText("settings", line + 9);
    // Голосовой ассистент (2026-12-18) — тот же парсинг восьми чисел, что уже делает
    // handleSettingsMessage() на кнобе (esp32_link.cpp KnobControl-репозитория), но здесь, на
    // компаньоне, чтобы voice_assistant.cpp's buildContextBlock() могло дать Claude текущее
    // состояние без похода на кноб. Разобранное целиком, без частичного состояния при битой
    // строке — тот же принцип, что у TEMP: выше
    {
      int values[8];
      bool ok = true;
      char* p = line + 9;
      for (uint8_t i = 0; i < 8 && ok; i++) {
        char* sep = (i < 7) ? strchr(p, ':') : nullptr;
        if (i < 7 && !sep) {
          ok = false;
          break;
        }
        if (sep) {
          *sep = '\0';
        }
        values[i] = atoi(p);
        if (sep) {
          p = sep + 1;
        }
      }
      if (ok) {
        megaSettingsKnown = true;
        megaBassDb = values[0];
        megaHighDb = values[1];
        megaVolumePercent = values[2];
        megaSourceIdx = values[3];
        megaEqIdx = values[4];
        megaColorIdx = values[5];
        megaBypassOn = values[6] != 0;
        megaVuMeterOn = values[7] != 0;
      }
    }
  } else if (strncmp(line, "MUTE:", 5) == 0) {
    webControlBroadcastText("mute", line + 5);
  } else if (strncmp(line, "STREAMER:", 9) == 0) {
    webControlBroadcastText("streamer", line + 9);
  }
}

// Каждая send*() ниже — это несколько ОТДЕЛЬНЫХ MegaSerial.print(), которые вместе должны
// попасть на UART одной строкой. Раньше единственным вызывающим был основной loop() (веб-сервер
// + периодическая отправка IP), но теперь опрос Arylic (arylic_metadata.cpp) крутится в своей
// задаче на втором ядре и тоже шлёт сюда — без мьютекса куски двух вызовов могли бы перемежаться
// и Mega получила бы битую строку. Критическая секция короткая — просто несколько print()
static SemaphoreHandle_t megaMutex = nullptr;

struct MegaMutexGuard {
  MegaMutexGuard() { xSemaphoreTake(megaMutex, portMAX_DELAY); }
  ~MegaMutexGuard() { xSemaphoreGive(megaMutex); }
};

void megaLinkBegin() {
  megaMutex = xSemaphoreCreateMutex();
  MegaSerial.begin(MEGA_LINK_BAUD, SERIAL_8N1, MEGA_LINK_RX_PIN, MEGA_LINK_TX_PIN);
}

void megaLinkSendCommand(char actionLetter) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:");
  MegaSerial.print(actionLetter);
  MegaSerial.print('\n');
}

void megaLinkSendJump(int index) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:J");
  MegaSerial.print(index);
  MegaSerial.print('\n');
}

void megaLinkSendVolumeSeek(int percent) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:V");
  MegaSerial.print(percent);
  MegaSerial.print('\n');
}

void megaLinkSendBassSeek(int db) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:B");
  MegaSerial.print(db);
  MegaSerial.print('\n');
}

void megaLinkSendHighSeek(int db) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:H");
  MegaSerial.print(db);
  MegaSerial.print('\n');
}

void megaLinkSendSourceSelect(int index) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:O");
  MegaSerial.print(index);
  MegaSerial.print('\n');
}

void megaLinkSendEqSelect(int index) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:Q");
  MegaSerial.print(index);
  MegaSerial.print('\n');
}

void megaLinkSendColorSelect(const char* name) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:C");
  MegaSerial.print(name);
  MegaSerial.print('\n');
}

void megaLinkSendVuMeter(bool on) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:N");
  MegaSerial.print(on ? '1' : '0');
  MegaSerial.print('\n');
}

void megaLinkSendBypass(bool on) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:Y");
  MegaSerial.print(on ? '1' : '0');
  MegaSerial.print('\n');
}

void megaLinkSendRingBrightness(int percent) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:G");
  MegaSerial.print(percent);
  MegaSerial.print('\n');
}

void megaLinkSendDisplayBrightness(int percent) {
  MegaMutexGuard g;
  MegaSerial.print("CMD:I");
  MegaSerial.print(percent);
  MegaSerial.print('\n');
}

void megaLinkSendPowerSet(bool on) {
  if (!megaPowerKnown || megaPoweredOn == on) {
    return; // Уже в нужном состоянии (или оно ещё не известно) — не дёргаем переключатель
  }
  megaLinkSendCommand('P');
}

void megaLinkSendMetadata(const char* text) {
  MegaMutexGuard g;
  MegaSerial.print("META:");
  size_t len = strlen(text);
  if (len > MEGA_LINK_META_MAX_LEN) {
    len = MEGA_LINK_META_MAX_LEN;
  }
  MegaSerial.write((const uint8_t*)text, len);
  MegaSerial.print('\n');
}

void megaLinkSendIp(const IPAddress& ip) {
  MegaMutexGuard g;
  MegaSerial.print("IP:");
  MegaSerial.print(ip);
  MegaSerial.print('\n');
}

void megaLinkSendPlayState(bool playing) {
  MegaMutexGuard g;
  MegaSerial.print("PLAY:");
  MegaSerial.print(playing ? '1' : '0');
  MegaSerial.print('\n');
}

void megaLinkSendArylicStatus(bool ok) {
  MegaMutexGuard g;
  MegaSerial.print("ARYLIC:");
  MegaSerial.print(ok ? "OK" : "FAIL");
  MegaSerial.print('\n');
}

void megaLinkSendSource(const char* name) {
  MegaMutexGuard g;
  MegaSerial.print("SRC:");
  MegaSerial.print(name); // короткое (см. computeSourceName), MEGA_LINK_META_MAX_LEN не нужен
  MegaSerial.print('\n');
}

void megaLinkSendPosition(long posMs, long lenMs) {
  MegaMutexGuard g;
  MegaSerial.print("POS:");
  MegaSerial.print(posMs);
  MegaSerial.print(':');
  MegaSerial.print(lenMs);
  MegaSerial.print('\n');
}

// Приём не требует MegaMutexGuard — тот защищает только запись (несколько задач шлют
// одновременно, см. комментарий у megaMutex выше), читает всегда один и тот же вызывающий
// (loop() на первом ядре), гонки с этой стороны нет
void megaLinkPoll() {
  while (MegaSerial.available()) {
    char c = MegaSerial.read();
    if (c == '\r') {
      continue;
    }
    if (c == '\n') {
      if (lineLen > 0) {
        lineBuf[lineLen] = '\0';
        handleMegaLine(lineBuf);
      }
      lineLen = 0;
      continue;
    }
    if (lineLen < sizeof(lineBuf) - 1) {
      lineBuf[lineLen++] = c;
    }
  }
}

bool megaLinkPowerKnown() {
  return megaPowerKnown;
}

bool megaLinkIsAlive() {
  return megaLineEverSeen && (millis() - lastMegaLineMillis < MEGA_LINK_ALIVE_TIMEOUT_MS);
}

unsigned long megaLinkMsSinceLastLine() {
  if (!megaLineEverSeen) return 0xFFFFFFFFUL;
  return millis() - lastMegaLineMillis;
}

bool megaLinkIsPoweredOn() {
  return megaPoweredOn;
}

float megaLinkTemp(uint8_t index) {
  if (index >= 3) {
    return -127.0f;
  }
  return megaTemps[index];
}

bool megaLinkVoltageKnown() {
  return megaVoltageKnown;
}

int megaLinkVoltage() {
  return megaVoltage;
}

bool megaLinkSettingsKnown() { return megaSettingsKnown; }
int megaLinkBassDb() { return megaBassDb; }
int megaLinkHighDb() { return megaHighDb; }
int megaLinkVolumePercent() { return megaVolumePercent; }
int megaLinkSourceIdx() { return megaSourceIdx; }
int megaLinkEqIdx() { return megaEqIdx; }
int megaLinkColorIdx() { return megaColorIdx; }
bool megaLinkBypassOn() { return megaBypassOn; }
bool megaLinkVuMeterOn() { return megaVuMeterOn; }
