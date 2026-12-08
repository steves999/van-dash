#pragma once
#include <Arduino.h>
#include <math.h>

// All values written from the NimBLE host task and read from loop().
// Take a copy under stateLock before using.

// Not-available values are NAN (floats) or -1 (ints).
// t == 0 means "never heard".

struct ShuntData {
  uint32_t t = 0;
  float volts = NAN, amps = NAN, soc = NAN, consumedAh = NAN, aux = NAN;
  int ttgMin = -1;
  uint8_t auxType = 3;  // 0 starter V, 1 midpoint V, 2 temperature C, 3 none
  uint16_t alarm = 0;
};

struct SolarData {
  uint32_t t = 0;
  uint8_t state = 0xFF, error = 0;
  float volts = NAN, amps = NAN, yieldKwh = NAN, loadAmps = NAN;
  int pvWatts = -1;
};

// Orion-Tr Smart instant readout carries no current field.
struct DcdcData {
  uint32_t t = 0;
  uint8_t state = 0xFF, error = 0;
  float vin = NAN, vout = NAN;
  uint32_t offReason = 0;
};

struct ChargerData {
  uint32_t t = 0;
  uint8_t state = 0xFF, error = 0;
  float volts[3] = {NAN, NAN, NAN};
  float amps[3] = {NAN, NAN, NAN};
  int tempC = -1000;
};

struct JkData {
  uint32_t t = 0;  // last cell-info frame
  float volts = NAN, amps = NAN, soc = NAN, remainAh = NAN;
  float cellMin = NAN, cellMax = NAN;
  uint8_t cellMinIdx = 0, cellMaxIdx = 0, cells = 0;
  float t1 = NAN, t2 = NAN, tMos = NAN;
  char sw[9] = {0};
  char model[17] = {0};
};

struct AllData {
  ShuntData shunt;
  SolarData solar;
  DcdcData dcdc;
  ChargerData charger;
  JkData jk;
};

extern AllData g_data;
extern portMUX_TYPE stateLock;
extern volatile bool g_scanHold;  // set while JK connect has the scan paused

inline AllData snapshot() {
  portENTER_CRITICAL(&stateLock);
  AllData c = g_data;
  portEXIT_CRITICAL(&stateLock);
  return c;
}
