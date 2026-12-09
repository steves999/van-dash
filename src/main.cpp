// Van power dashboard for the Xteink X3.
//
// Buttons:  OK (confirm) = release / reclaim the JK BMS for the phone app
//           Back         = full refresh now (clears ghosting)
//           Power        = wake and update now; hold ~1 s to switch off
// On battery it wakes once a minute, reads everything, redraws, and sleeps.
// Serial (115200):  r = release/reclaim JK, d = debug, p = print values,
//                   s = dump screen (tools/grab_screen.py), h = help

#include <Arduino.h>
#include <NimBLEDevice.h>
#include <sys/time.h>
#include <time.h>
#include <esp_system.h>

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
static uint32_t s_cycles = 0;  // battery-mode wake cycles since boot

// ------------------------------------------------------------------ X3 battery life
// Measured from how fast the gauge's remaining mAh falls while unplugged
// (the gauge's own current reading is taken while awake, so it overstates).
// Restarts whenever the X3 is charging or on a PC. Needs 20 min and a 3 mAh
// drop before showing anything.
static uint32_t s_lifeT0 = 0;
static int s_lifeMah0 = -1;
static float s_mAavg = NAN;

static int x3LifeMinutes() {
  const int mah = board::gaugeRemainingMah();
  if (mah < 0) return -1;
  const bool external = board::usbHost() || board::gaugeAvgCurrent() > 0;
  if (external || s_lifeMah0 < 0 || mah > s_lifeMah0) {
    s_lifeT0 = millis();
    s_lifeMah0 = mah;
    if (external) s_mAavg = NAN;
  }
  const uint32_t el = millis() - s_lifeT0;
  const int drop = s_lifeMah0 - mah;
  if (el >= 20 * 60000UL && drop >= 3) s_mAavg = drop / (el / 3600000.0f);
  if (isnan(s_mAavg) || s_mAavg <= 0) return -1;
  return (int)(mah / s_mAavg * 60.0f);
}

static const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on (battery was disconnected or first boot)";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
    case ESP_RST_DEEPSLEEP: return "wake from deep sleep";
    case ESP_RST_BROWNOUT: return "brownout (low voltage)";
    case ESP_RST_USB: return "USB reset";
    default: return "other";
  }
}

static void printAll() {
  Serial.printf("uptime %lus, last reset: %s, cycles %lu\n", (unsigned long)(millis() / 1000), resetReason(),
                (unsigned long)s_cycles);
  Serial.printf("X3 battery %d%%, %d of %d mAh, average %.1f mA since unplugged (%lu min)\n", board::gaugePercent(),
                board::gaugeRemainingMah(), board::gaugeFullMah(), s_mAavg,
                (unsigned long)((millis() - s_lifeT0) / 60000));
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
static bool s_forceBattery = false;  // test: run battery cycles even on USB
static uint32_t s_liveUntil = 0;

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
      case 's':
        Serial.setTxTimeoutMs(200);  // the dump is long: wait for the PC rather than drop bytes
        uiDumpFrame();
        Serial.flush();
        Serial.setTxTimeoutMs(0);
        break;
      case 'b':
        s_forceBattery = !s_forceBattery;
        s_liveUntil = 0;
        Serial.printf("battery mode test %s\n", s_forceBattery ? "on" : "off");
        break;
      case 'h': case '?':
        Serial.println("r = release/reclaim JK, d = debug, p = print values, s = dump screen, b = battery-mode test, h = help");
        break;
    }
  }
}

// ------------------------------------------------------------------ radio
static bool s_bleOn = false;

static void bleUp() {
  if (s_bleOn) return;
  NimBLEDevice::init("");
  NimBLEDevice::setMTU(247);
  jkBleUp();
  g_scanHold = false;
  startScan();
  s_bleOn = true;
}

static void bleDown() {
  if (!s_bleOn) return;
  g_scanHold = true;
  NimBLEDevice::getScan()->stop();
  NimBLEDevice::deinit(true);  // disconnects the JK and turns the radio off
  jkBleDown();
  s_bleOn = false;
}

// ------------------------------------------------------------------ screen
static uint32_t s_lastFull = 0;

static void redraw(bool full, bool panelOff) {
  UiStatus st;
  st.demo = s_demo;
  st.live = board::usbHost() || (int32_t)(s_liveUntil - millis()) > 0;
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
  st.x3LifeMin = x3LifeMinutes();

  if (s_lastFull == 0 || millis() - s_lastFull >= FULL_REFRESH_MS) full = true;
  uint32_t t0 = millis();
  uiRender(snapshot(), st, STALE_MS);
  board::show(full ? board::Refresh::Full : board::Refresh::Fast, panelOff);
  if (full) s_lastFull = millis();
  if (s_debug) Serial.printf("[ui] %s refresh in %lums\n", full ? "full" : "fast", (unsigned long)(millis() - t0));
}

static constexpr uint32_t INTERACTIVE_MS = 30000;

// Power button: short press = update now (and stay awake 30 s for OK / Back);
// hold ~1 s = switch off. Once a press is seen, the pin itself is watched until
// release, so time spent redrawing between polls can't turn a tap into a hold.
// Needs a release first after boot, so the press that powered it on is ignored.
static void checkPowerButton() {
  static bool armed = false;
  if (!board::powerHeld()) { armed = true; return; }
  if (!armed) return;
  armed = false;
  const uint32_t t = millis();
  while (board::powerHeld()) {
    if (millis() - t >= 1000) break;
    delay(10);
  }
  if (millis() - t < 1000) {  // short press
    s_forceRedraw = true;
    s_liveUntil = millis() + INTERACTIVE_MS;
    return;
  }

  Serial.println("Power off");
  bleDown();
  uiRenderOff(snapshot(), STALE_MS);
  board::show(board::Refresh::Full, true);
  board::powerOff();
}

// ------------------------------------------------------------------ modes
// Live: radio on, JK held connected, redraw every 30 s. Used while a PC is
// attached over USB, for 30 s after boot, and for 30 s after a power-button wake
// (so OK / Back can be used).
// Battery: once a minute wake, collect data for a few seconds, redraw, then
// light-sleep with the radio off until the next minute.
static constexpr uint32_t COLLECT_MAX_MS = 6000;
static constexpr uint32_t JK_FETCH_MS = 7000;
static constexpr uint32_t JK_EVERY_MS = 5 * 60000;  // battery mode: read the BMS every 5 min
static void handleButtons() {
  board::update();
  checkPowerButton();
  if (board::wasPressed(board::CONFIRM)) {
    toggleJk();
    s_forceRedraw = true;
    s_liveUntil = millis() + INTERACTIVE_MS;
  }
  if (board::wasPressed(board::BACK)) {
    s_forceRedraw = s_forceFull = true;
    s_liveUntil = millis() + INTERACTIVE_MS;
  }
}

static void liveStep() {
  static uint32_t lastDraw = 0, lastSig = 0, lastSigCheck = 0;
  static int lastMinute = -1;
  const uint32_t now = millis();

  bleUp();
  handleButtons();
  handleSerial();
  jkLoop();
  if (s_demo) fillDemo();

  // Redraw on schedule, on request, at each minute change, or early (>= 5 s
  // apart) when a source goes stale or comes back.
  time_t wall = time(nullptr);
  int minuteNow = (int)((wall / 60) % 60);
  bool due = s_forceRedraw || now - lastDraw >= REDRAW_MS || (wall > 1735689600 && minuteNow != lastMinute);
  if (!due && now - lastDraw >= MIN_REDRAW_GAP_MS && now - lastSigCheck >= 1000) {
    lastSigCheck = now;
    AllData d = snapshot();
    auto f = [&](uint32_t t) { return (uint32_t)(t && now - t <= STALE_MS); };
    uint32_t sigNow = f(d.shunt.t) | (uint32_t)(d.jk.t && now - d.jk.t <= JK_STALE_MS) << 1 | f(d.solar.t) << 2 | f(d.dcdc.t) << 3 | f(d.charger.t) << 4 |
                      (uint32_t)jkIsReleased() << 5 | (uint32_t)jkIsConnected() << 6;
    if (sigNow != lastSig) { lastSig = sigNow; due = true; }
  }
  if (due) {
    redraw(s_forceFull, !board::usbHost());
    lastDraw = millis();
    lastMinute = minuteNow;
    s_forceRedraw = s_forceFull = false;
  }

  static uint32_t lastPrint = 0;
  if (s_debug && now - lastPrint >= 5000) { lastPrint = now; printAll(); }
  delay(15);
}

// Wait for a Victron source only if it's configured and has been heard in the
// last 10 minutes (or during the first few cycles after boot), so a device
// that's switched off (e.g. charger unplugged) doesn't keep the radio on.
static bool waitingFor(VicKind k, uint32_t t, uint32_t since) {
  if (!victronEnabled(k)) return false;
  if (t && (int32_t)(t - since) >= 0) return false;  // already updated this cycle
  if (t == 0) return s_cycles < 3;
  return millis() - t < 600000;
}

static void batteryCycle() {
  const uint32_t t0 = millis();
  s_cycles++;
  // JK this cycle? Every 5 min, or sooner if it has never been read.
  static uint32_t lastJkTry = 0;
  const bool jkTurn = !jkIsReleased() && (lastJkTry == 0 || t0 - lastJkTry >= JK_EVERY_MS);
  bleUp();

  // 1. Listen for Victron adverts (and the JK's advert) for up to 6 s.
  while (millis() - t0 < COLLECT_MAX_MS) {
    handleButtons();
    if (s_demo) fillDemo();
    AllData d = snapshot();
    bool more = waitingFor(VicKind::Shunt, d.shunt.t, t0) || waitingFor(VicKind::Solar, d.solar.t, t0) ||
                waitingFor(VicKind::Dcdc, d.dcdc.t, t0) || waitingFor(VicKind::Charger, d.charger.t, t0);
    bool jkWanted = jkTurn && jkLastSeen() && millis() - jkLastSeen() < 600000;
    bool jkHeard = jkLastSeen() && (int32_t)(jkLastSeen() - t0) >= 0;
    if (!more && (!jkWanted || jkHeard) && millis() - t0 > 800) break;
    delay(20);
  }

  // 2. One JK cell frame, then disconnect.
  if (jkTurn) {
    // On success wait 5 min. On failure (not heard yet, or a weak link timing
    // out) retry next minute, up to 3 times, then back off to 5 min.
    static uint8_t jkFails = 0;
    if (jkFetchOnce(JK_FETCH_MS) || ++jkFails >= 3) {
      jkFails = 0;
      lastJkTry = t0 | 1;
    }
  }

  // 3. Radio off, redraw, panel off.
  bleDown();
  redraw(s_forceFull, true);
  s_forceRedraw = s_forceFull = false;
  if (s_debug) Serial.printf("[cycle] awake %lums\n", (unsigned long)(millis() - t0));

  // A PC may have been plugged in while we slept: USB needs a few seconds after
  // waking to re-attach, so check now (not at wake) and stay awake if it's there.
  if (board::usbHost() && !s_forceBattery) return;

  // 4. Sleep until the start of the next minute (clock stays exact).
  uint32_t sleepMs;
  timeval tv;
  gettimeofday(&tv, nullptr);
  if (tv.tv_sec > 1735689600) {
    uint32_t into = (uint32_t)(tv.tv_sec % 60) * 1000 + tv.tv_usec / 1000;
    sleepMs = 60000 - into;
    if (sleepMs < 10000) sleepMs += 60000;
  } else {
    uint32_t awake = millis() - t0;
    sleepMs = awake < 50000 ? 60000 - awake : 10000;
  }
  Serial.flush();
  if (s_forceBattery && board::usbHost()) {
    // 'b' test on USB: wait instead of light sleep so the serial log survives.
    if (s_debug) Serial.printf("[cycle] (test) would sleep %lums\n", (unsigned long)sleepMs);
    for (uint32_t w = millis(); millis() - w < sleepMs;) {
      board::update();
      if (board::powerHeld()) { s_liveUntil = millis() + INTERACTIVE_MS; s_forceRedraw = true; break; }
      handleSerial();
      if (!s_forceBattery) break;
      delay(20);
    }
  } else if (board::lightSleep(sleepMs)) {
    // Power button: show fresh data now and stay awake briefly for buttons.
    s_liveUntil = millis() + INTERACTIVE_MS;
    s_forceRedraw = true;
  }
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // never block on serial when no PC is attached
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) delay(10);
  Serial.printf("\n=== van-dash ===  WiFi: off  reset reason: %s\n", resetReason());
  setCpuFrequencyMhz(80);  // enough for BLE and the panel; saves power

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

  victronInit();
  jkInit();
  s_liveUntil = millis() + INTERACTIVE_MS;
  Serial.println("h = help");
}

void loop() {
  bool live = (board::usbHost() && !s_forceBattery) || (int32_t)(s_liveUntil - millis()) > 0;
  if (live) liveStep();
  else batteryCycle();
}
