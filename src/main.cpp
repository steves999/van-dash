// Van power dashboard for the Xteink X3.
//
// Buttons:  OK (confirm) = release / reclaim the JK BMS for the phone app
//           Back         = full refresh now (clears ghosting)
// Serial (115200):  r = release/reclaim JK, d = debug, p = print values,
//                   s = dump screen (tools/grab_screen.py), h = help

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <sys/time.h>
#include <time.h>

#include "board.h"
#include "jkbms.h"
#include "secrets.h"
#include "state.h"
#include "ui.h"
#include "victron.h"

AllData g_data;
portMUX_TYPE stateLock = portMUX_INITIALIZER_UNLOCKED;
volatile bool g_scanHold = false;

// Local timezone as a POSIX TZ rule (handles daylight saving). The X3's RTC
// keeps UTC. New Zealand: NZST = UTC+12, NZDT = UTC+13 from the last Sunday in
// September to the first Sunday in April.
#define LOCAL_TZ "NZST-12NZDT,M9.5.0,M4.1.0/3"

static constexpr uint32_t STALE_MS = 120000;           // source "stale" after 2 min
static constexpr uint32_t REDRAW_MS = 30000;           // screen update period
static constexpr uint32_t FULL_REFRESH_MS = 10UL * 60 * 1000;
static constexpr uint32_t JK_RELEASE_MS = 15UL * 60 * 1000;
static constexpr uint32_t MIN_REDRAW_GAP_MS = 5000;    // don't redraw faster than this on changes

static bool s_debug = false;
static bool s_demo = false;

// ------------------------------------------------------------------ BLE scan
class ScanCB : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice *dev) override {
    const NimBLEAddress &addr = dev->getAddress();
    jkOnAdvert(addr.getVal(), addr.getType(), dev->getRSSI());
    if (!dev->haveManufacturerData()) return;
    std::string mfg = dev->getManufacturerData();
    if (mfg.size() < 2 || (uint8_t)mfg[0] != 0xE1 || (uint8_t)mfg[1] != 0x02) return;  // Victron only
    std::string mac = dev->getAddress().toString();  // lowercase
    bool mine = victronOnAdvert(mac, mfg);
    if (s_debug) logVictronSeen(mac, dev->getRSSI(), mine, mfg.size() > 6 ? (uint8_t)mfg[6] : 0);
  }
  // Debug: list every Victron device heard (once per 15 s each) with signal strength.
  static void logVictronSeen(const std::string &mac, int rssi, bool mine, uint8_t rec) {
    static struct { char mac[18]; uint32_t t; } seen[12];
    uint32_t now = millis();
    int slot = -1;
    for (int i = 0; i < 12; i++) {
      if (strcmp(seen[i].mac, mac.c_str()) == 0) { slot = i; break; }
      if (slot < 0 && !seen[i].mac[0]) slot = i;
    }
    if (slot < 0) return;
    if (seen[slot].mac[0] && now - seen[slot].t < 15000) return;
    snprintf(seen[slot].mac, sizeof seen[slot].mac, "%s", mac.c_str());
    seen[slot].t = now;
    Serial.printf("[scan] Victron %s rssi %d dBm record %02x %s\n", mac.c_str(), rssi, rec,
                  mine ? "(configured)" : "(NOT in secrets.h)");
  }
  void onScanEnd(const NimBLEScanResults &, int) override {
    if (!g_scanHold) NimBLEDevice::getScan()->start(0, false, true);
  }
};
static ScanCB s_scanCb;

static void startScan() {
  NimBLEScan *scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&s_scanCb, true);  // every advert carries new data
  scan->setDuplicateFilter(false);
  scan->setActiveScan(false);
  scan->setInterval(100);
  scan->setWindow(60);
  scan->setMaxResults(0);
  scan->start(0, false, true);
}

// ------------------------------------------------------------------ demo data
static bool isPlaceholder(const char *mac) { return !*mac || strcmp(mac, "00:00:00:00:00:00") == 0; }

static void fillDemo() {
  uint32_t t = millis() | 1;
  float wob = sinf(millis() / 60000.f);
  portENTER_CRITICAL(&stateLock);
  auto &s = g_data.shunt;
  s.t = t; s.volts = 13.28f; s.amps = 14.0f + wob; s.soc = 87.0f; s.consumedAh = -12.4f; s.ttgMin = -1;
  auto &p = g_data.solar;
  p.t = t; p.state = 3; p.volts = 13.3f; p.amps = 19.7f + wob; p.pvWatts = 268; p.yieldKwh = 1.42f;
  auto &c = g_data.dcdc;
  c.t = t; c.state = 3; c.vin = 13.9f; c.vout = 14.2f;
  auto &m = g_data.charger;
  m.t = t; m.state = 0; m.amps[0] = 0; m.volts[0] = 13.3f;
  auto &j = g_data.jk;
  j.t = t; j.volts = 13.27f; j.amps = 13.9f; j.soc = 86; j.cells = 4; j.cellMin = 3.312f; j.cellMinIdx = 2;
  j.cellMax = 3.320f; j.cellMaxIdx = 4; j.t1 = 18.2f; j.t2 = 17.9f; j.tMos = 21.0f;
  portEXIT_CRITICAL(&stateLock);
}

// ------------------------------------------------------------------ serial print
static void printAll() {
  AllData d = snapshot();
  uint32_t up = millis() / 1000;
  auto age = [](uint32_t t) -> long { return t ? (long)((millis() - t) / 1000) : -1; };
  Serial.printf("[%5lus] SHUNT %.2fV %+.3fA SoC %.1f%% used %.1fAh ttg %d (age %lds)\n", (unsigned long)up,
                d.shunt.volts, d.shunt.amps, d.shunt.soc, d.shunt.consumedAh, d.shunt.ttgMin, age(d.shunt.t));
  Serial.printf("[%5lus] JK    %.2fV %+.3fA SoC %.0f%% %u cells %.3f(#%u)..%.3f(#%u) T %.1f/%.1f MOS %.1f [%s] (age %lds)\n",
                (unsigned long)up, d.jk.volts, d.jk.amps, d.jk.soc, d.jk.cells, d.jk.cellMin, d.jk.cellMinIdx,
                d.jk.cellMax, d.jk.cellMaxIdx, d.jk.t1, d.jk.t2, d.jk.tMos,
                jkIsReleased() ? "released" : jkIsConnected() ? "connected" : "disconnected", age(d.jk.t));
  Serial.printf("[%5lus] SOLAR %.2fV %+.1fA PV %dW %s (age %lds) | DCDC %.2f>%.2fV %s (age %lds) | "
                "MAINS %.1fA %s (age %lds)\n",
                (unsigned long)up, d.solar.volts, d.solar.amps, d.solar.pvWatts, victronStateName(d.solar.state),
                age(d.solar.t), d.dcdc.vin, d.dcdc.vout, victronStateName(d.dcdc.state), age(d.dcdc.t),
                d.charger.amps[0], victronStateName(d.charger.state), age(d.charger.t));
}

static void toggleJk() {
  if (jkIsReleased()) { jkReclaim(); Serial.println("[jk] reclaiming BMS"); }
  else jkRelease(JK_RELEASE_MS);
}

static bool s_forceRedraw = true, s_forceFull = false;

static void handleSerial() {
  while (Serial.available()) {
    switch (Serial.read()) {
      case 'r': toggleJk(); s_forceRedraw = true; break;
      case 'd':
        s_debug = !s_debug;
        victronSetDebug(s_debug);
        jkSetDebug(s_debug);
        Serial.printf("debug %s\n", s_debug ? "on" : "off");
        break;
      case 'p': printAll(); break;
      case 's': uiDumpFrame(); break;
      case 'h': case '?':
        Serial.println("r = release/reclaim JK, d = debug, p = print values, s = dump screen, h = help");
        break;
    }
  }
}

// ------------------------------------------------------------------ screen
static void redraw(bool full) {
  UiStatus st;
  st.demo = s_demo;
  st.jkReleased = jkIsReleased();
  st.jkReleaseLeftMs = jkReleaseRemainingMs();
  st.jkConnected = jkIsConnected();
  jkStatusText(st.jkDetail, sizeof st.jkDetail);
  time_t now = time(nullptr);
  if (now > 1735689600) {  // after 2025-01-01: clock was set from the RTC
    struct tm lt;
    localtime_r(&now, &lt);
    st.clockH = lt.tm_hour;
    st.clockM = lt.tm_min;
  }
  st.x3Battery = board::gaugePercent();

  uint32_t t0 = millis();
  uiRender(snapshot(), st, STALE_MS);
  board::show(full ? board::Refresh::Full : board::Refresh::Fast);
  if (s_debug) Serial.printf("[ui] %s refresh in %lums\n", full ? "full" : "fast", (unsigned long)(millis() - t0));
}

// Hold power ~1 s to switch off. Only armed once the button has been seen
// released since boot, so the press that woke the X3 can't switch it off again.
static void checkPowerButton() {
  static bool armed = false;
  static uint32_t downAt = 0;
  bool down = board::isPressed(board::POWER);
  if (!down) { armed = true; downAt = 0; return; }
  if (!armed) return;
  if (!downAt) downAt = millis() | 1;
  if (millis() - downAt < 1000) return;

  Serial.println("Power off");
  NimBLEDevice::getScan()->stop();
  if (jkIsConnected()) jkRelease(0);  // disconnect the BMS cleanly
  delay(200);
  uiRenderOff(snapshot(), STALE_MS);
  board::show(board::Refresh::Full);
  board::powerOff();
}

void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 2000) delay(10);
  Serial.println("\n=== van-dash ===  WiFi: off");

  board::begin();
  uiBegin();

  setenv("TZ", LOCAL_TZ, 1);
  tzset();
  time_t utc;
  if (board::rtcEpoch(utc)) {
    timeval tv{utc, 0};
    settimeofday(&tv, nullptr);
    struct tm lt;
    localtime_r(&utc, &lt);
    Serial.printf("[clock] RTC %04d-%02d-%02d %02d:%02d local\n", lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday,
                  lt.tm_hour, lt.tm_min);
  } else {
    Serial.println("[clock] RTC not set; clock hidden");
  }

  s_demo = isPlaceholder(SHUNT_MAC) && isPlaceholder(JK_MAC);
  if (s_demo) Serial.println("No devices configured in secrets.h: showing DEMO data");

  NimBLEDevice::init("");
  NimBLEDevice::setMTU(247);
  victronInit();
  jkInit();
  startScan();
  Serial.println("h = help");
}

void loop() {
  static uint32_t lastDraw = 0, lastFull = 0, lastSig = 0, lastSigCheck = 0;
  const uint32_t now = millis();

  board::update();
  checkPowerButton();
  if (board::wasPressed(board::CONFIRM)) { toggleJk(); s_forceRedraw = true; }
  if (board::wasPressed(board::BACK)) { s_forceRedraw = true; s_forceFull = true; }
  handleSerial();
  jkLoop();
  if (s_demo) fillDemo();

  // Redraw: on schedule, on request, or early when what's shown changes
  // (e.g. a source goes stale or comes back), but not more often than every 5 s.
  static int lastMinute = -1;
  time_t wall = time(nullptr);
  int minuteNow = (int)((wall / 60) % 60);
  bool due = s_forceRedraw || now - lastDraw >= REDRAW_MS || (wall > 1735689600 && minuteNow != lastMinute);
  if (!due && now - lastDraw >= MIN_REDRAW_GAP_MS && now - lastSigCheck >= 1000) {
    lastSigCheck = now;
    // Cheap check: staleness flips are what matter between scheduled redraws.
    AllData d = snapshot();
    auto f = [&](uint32_t t) { return (uint32_t)(t && now - t <= STALE_MS); };
    uint32_t sigNow = f(d.shunt.t) | f(d.jk.t) << 1 | f(d.solar.t) << 2 | f(d.dcdc.t) << 3 | f(d.charger.t) << 4 |
                      (uint32_t)jkIsReleased() << 5 | (uint32_t)jkIsConnected() << 6;
    if (sigNow != lastSig) { lastSig = sigNow; due = true; }
  }
  if (due) {
    bool full = s_forceFull || now - lastFull >= FULL_REFRESH_MS || lastFull == 0;
    redraw(full);
    lastDraw = millis();
    lastMinute = minuteNow;
    if (full) lastFull = lastDraw;
    s_forceRedraw = s_forceFull = false;
  }

  static uint32_t lastPrint = 0;
  if (s_debug && now - lastPrint >= 5000) { lastPrint = now; printAll(); }
  delay(15);
}
