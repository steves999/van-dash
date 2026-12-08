#pragma once
// Copy this file to include/secrets.h (git-ignored) and fill in your values.
//
// MACs: lowercase or uppercase, colon separated.
// Victron keys: the 32-hex-char "encryption key" from VictronConnect:
//   device -> cog -> Product info -> Instant readout via Bluetooth -> Show
// Leave a MAC as "" to disable that device.

#define SHUNT_MAC    "00:00:00:00:00:00"
#define SHUNT_KEY    "00000000000000000000000000000000"

#define SOLAR_MAC    ""
#define SOLAR_KEY    ""

#define DCDC_MAC     ""
#define DCDC_KEY     ""

#define CHARGER_MAC  ""
#define CHARGER_KEY  ""

// JK BMS (B1A8S10P). Read-only GATT connection.
#define JK_MAC       "00:00:00:00:00:00"
