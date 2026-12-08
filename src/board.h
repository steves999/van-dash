#pragma once
#include <Arduino.h>

// Xteink X3 hardware: e-ink panel, buttons, DS3231 RTC, BQ27220 fuel gauge.

namespace board {

enum Button : uint8_t { BACK = 0, CONFIRM = 1, LEFT = 2, RIGHT = 3, UP = 4, DOWN = 5, POWER = 6 };

void begin();
void update();  // poll buttons; call often
bool wasPressed(Button b);
bool isPressed(Button b);

// Power off: panel to sleep, battery switch (GPIO13) off, chip into deep sleep
// until the power button is pressed. Draw the "off" screen first. Never returns.
[[noreturn]] void powerOff();

uint8_t *frameBuffer();  // 792x528, 1 bpp, MSB first, bit 1 = white
constexpr int W = 792;
constexpr int H = 528;
constexpr int STRIDE = W / 8;

enum class Refresh { Fast, Full };
// panelOff: power the panel's driving circuits down after the refresh.
void show(Refresh mode, bool panelOff = false);
// True when a USB host (PC) is attached; false on battery or a plain USB charger.
bool usbHost();
// Light sleep (RAM kept) for up to ms; wakes early on the power button.
// Returns true if the power button woke it.
bool lightSleep(uint32_t ms);
// Raw power-button level (not debounced).
bool powerHeld();
// X3's own average current in mA (negative = discharging), or 0 if unavailable.
int gaugeAvgCurrent();
const char *panelController();

// UTC time from the RTC. Returns false if absent or implausible.
bool rtcEpoch(time_t &utc);
// X3's own battery, 0..100, or -1 if unavailable.
int gaugePercent();
// X3 battery RemainingCapacity / FullChargeCapacity in mAh, or -1.
int gaugeRemainingMah();
int gaugeFullMah();

}  // namespace board
