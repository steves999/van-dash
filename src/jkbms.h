#pragma once
#include <Arduino.h>

// JK BMS BLE client (JK02 protocol, B1A8S10P uses the 32-cell frame layout).
// READ-ONLY: the only frames ever written are the "send device info" (0x97) and
// "send cell info" (0x96) requests. No settings register is ever written.

void jkInit();
// Create / forget the BLE client around each NimBLE init/deinit.
void jkBleUp();
void jkBleDown();
// Battery mode: connect, read one cell-info frame, disconnect.
bool jkFetchOnce(uint32_t timeoutMs);
// millis() when the JK's advert was last heard (0 = never).
uint32_t jkLastSeen();
// Drive connection state; call from loop(). A connect attempt blocks for up to
// ~8 s and pauses the Victron scan meanwhile.
void jkLoop();

// Release the BMS so the phone app can connect. Stays released for `ms`
// (0 = until jkReclaim()).
void jkRelease(uint32_t ms);
void jkReclaim();
bool jkIsReleased();
uint32_t jkReleaseRemainingMs();
bool jkIsConnected();
void jkSetDebug(bool on);
// Feed every BLE advert here (address bytes in NimBLE order, type, RSSI).
void jkOnAdvert(const uint8_t *addrVal, uint8_t addrType, int rssi);
// One-line link status for the screen.
void jkStatusText(char *out, size_t n);
