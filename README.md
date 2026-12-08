# van-dash

Van power dashboard firmware for the Xteink X3 (ESP32-C3, 16 MB flash, 528x792 e-ink).

- Victron SmartShunt, SmartSolar MPPT, Orion-Tr Smart and Blue Smart charger via
  passive Instant Readout adverts (AES-CTR, per-device key). No connections to Victron devices.
- JK BMS (B1A8S10P) over BLE GATT, **read-only**: the firmware only ever sends the
  0x97 "device info" and 0x96 "cell info" request frames (`sendReadRequest()` in
  `src/jkbms.cpp` blocks anything else). It does not set the BMS clock or any setting.
- WiFi is never started.

## Setup

```powershell
Copy-Item include\secrets.example.h include\secrets.h   # then edit; git-ignored
pio run                     # build
pio run -t upload           # flash (only after the backup below)
pio device monitor          # serial at 115200
```

## Using it

Buttons:
- **OK**: release the JK BMS for the phone app (auto-reclaims after 15 min), press again to reconnect
- **Back**: full refresh now (clears ghosting)
- **Power, hold ~1 s**: switch off (deep sleep, battery switch off); press power to start

Screen: redraws every 30 s and on each minute change, sooner (5 s minimum) when a source
goes stale or comes back. Full refresh every 10 min. A source is STALE after 2 min.
The clock comes from the X3's DS3231, which holds UTC; `LOCAL_TZ` in `src/main.cpp` sets
the timezone (New Zealand by default).

Serial (115200): `r` release/reclaim JK, `d` debug (lists every Victron device heard with
RSSI, JK link attempts), `p` print values, `s` dump screen, `h` help.
`python tools\grab_screen.py COM12 out.png` saves what is on the screen.

With no MACs in `secrets.h` the screen shows DEMO data.

## Backup / restore of the original firmware

The unit came with CrossInk installed (not Xteink stock). The backup taken 2026-12-08 is
`backup\x3-crossink-full.bin`, SHA256
`10248AC37681D1E2132F72093154E83A0E86E93B4FDF8E1C23E209BC1494ABEC`.
CrossInk partition layout: nvs 0x9000, otadata 0xE000, app0 0x10000, app1 0x780000,
spiffs 0xEF0000, coredump 0xFF0000 (this firmware uses Arduino's default_16MB layout instead).

Replace `COM12` with the X3's port. Never run any `espefuse burn-*` command.

```powershell
# 1. Lock check (read-only)
python -m esptool --chip esp32c3 --port COM12 chip-id
python -m espefuse --chip esp32c3 --port COM12 summary
#    Look at: DIS_DOWNLOAD_MODE, ENABLE_SECURITY_DOWNLOAD, DIS_USB_SERIAL_JTAG,
#    SPI_BOOT_CRYPT_CNT (flash encryption), SECURE_BOOT_EN. All should be 0/False.

# 2. Full 16 MB backup, in 1 MB chunks with retries.
#    On this unit the esptool stub stalls reading 0x8B0000 ("Packet content transfer
#    stopped"), so use the ROM loader (-NoStub, ~1 min per MB).
powershell -ExecutionPolicy Bypass -File tools\backup.ps1 -Port COM12 -Out backup\x3-crossink-full.bin -NoStub

# 3. Verify the whole image in one pass. esptool resets the device after each chunk and
#    CrossInk then rewrites a settings sector (nvs @ 0xA000), so if this fails only in
#    the first MB, re-read that MB with --after no-reset and verify again with:
python -m esptool --chip esp32c3 --port COM12 --before no-reset --after no-reset verify-flash 0 backup\x3-crossink-full.bin
Get-FileHash backup\x3-crossink-full.bin -Algorithm SHA256

# Restore CrossInk exactly as it was (firmware + settings)
python -m esptool --chip esp32c3 --port COM12 --baud 921600 write-flash 0 backup\x3-crossink-full.bin
```

Keep a copy of `backup\x3-crossink-full.bin` outside this folder too (it is git-ignored).

## Known limitation

The Orion-Tr Smart's Instant Readout advert has state, input and output voltage but **no
current**, so DC-DC amps cannot be read directly over BLE.

