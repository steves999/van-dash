#pragma once
#include <Arduino.h>
#include <string>

// Victron "Instant Readout" (Extra Manufacturer Data) decoder.
// Passive: only reads BLE advertisements, never connects to Victron devices.

enum class VicKind : uint8_t { Shunt, Solar, Dcdc, Charger };

struct VicDevice {
  VicKind kind;
  const char *name;
  std::string mac;  // lowercase "aa:bb:cc:dd:ee:ff"
  uint8_t key[16];
  bool enabled;
  uint16_t lastCounter;
  bool haveCounter;
  uint32_t lastKeyWarn;
};

void victronInit();
// Call for every advertisement. Returns true if it belonged to a configured device.
bool victronOnAdvert(const std::string &macLower, const std::string &mfgData);
const char *victronStateName(uint8_t state);
void victronSetDebug(bool on);
bool victronEnabled(VicKind k);
