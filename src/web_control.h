#pragma once

// ============================================================================
// web_control.h/.cpp — простая веб-страница управления (телефон/браузер в локальной
// сети), портирована из experiment/ethernet-arylic-webctl (Mega-репозиторий,
// src/web_control.cpp). Разница с той версией: там кнопки напрямую дёргали
// executeMenuCommand() (сервер жил на той же Mega, что и вся логика меню) — здесь
// ESP32 не знает о меню вообще, кнопка лишь шлёт однобуквенную команду на Mega через
// megaLinkSendCommand() (mega_link.h). Сама HTML-страница и словарь действий
// (right/left/enter/up/down/mute/power/set) — тот же.
//
// Использует штатный WebServer.h (arduino-esp32) вместо ручного разбора сокета,
// как было на W5500/EthernetServer — на ESP32 в этом нет нужды, библиотека уже
// неблокирующая на уровне handleClient().
// ============================================================================

#include <Arduino.h>

void webControlBegin();
void webControlPoll(); // вызывать из loop() каждую итерацию

// Гасит/зажигает веб-страницу и ставит/снимает паузу через локальный Arylic API — общая точка
// для кнопки "Power" на самой странице (handleCmd()) и настоящего сигнала POWER: от Mega по
// UART (см. mega_link.cpp). off — новое состояние (true = выключено); вызов с уже текущим
// значением ничего не делает (см. определение в web_control.cpp)
void applyWebPowerState(bool off);

// Рассылает сырой бинарный кадр (128x64/8 = 1024 байта, tile-формат u8g2) всем клиентам,
// подключённым к тому же live-WebSocket (LIVE_WS_PORT, config.h), что уже используется для
// push статуса/трека — см. frame_mirror.h/.cpp за источником данных. Ничего не делает, если
// ни один клиент не подключён (см. определение в web_control.cpp)
void webControlBroadcastFrame(const uint8_t* buf, size_t len);

// Рассылает "{"type":"<type>","text":"<text>"}" всем клиентам того же live-WebSocket — тот же
// приём, что уже есть у "arylic" (raw text field, не структурные поля). Используется
// mega_link.cpp для чистого проброса MENU:/SETTINGS:/MUTE:/STREAMER: от Mega (KnobControl
// Фаза 4, см. mega_link.h) сразу по получении, не дожидаясь следующего тика
// liveWsBroadcastPoll(). Ничего не делает, если ни один клиент не подключён
void webControlBroadcastText(const char* type, const char* text);

// Тот же приём JSON, что webControlBroadcastText(), но ТОЛЬКО одному клиенту (по clientNum), не
// всем подключённым разом — используется голосовым ассистентом (voice_assistant.cpp), чтобы
// ответ увидел только тот клиент, что вёл конкретную запись. Ничего не делает, если этот клиент
// уже не подключён.
void webControlSendToClient(uint8_t clientNum, const char* type, const char* text);
