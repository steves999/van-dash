#include "jkbms.h"

#include <NimBLEDevice.h>

#include <algorithm>
#include <vector>

#include "secrets.h"
#include "state.h"

// ---------------------------------------------------------------------------
// Protocol notes (from syssi/esphome-jk-bms, Apache-2.0):
//  service 0xFFE0, characteristic 0xFFE1 (write + notify)
//  request frame (20 bytes): AA 55 90 EB <cmd> <len> <13 x value> <sum8>
//  response frames: 55 AA EB 90 <type> ..., 300 bytes, sum8 at [299]
//    type 0x01 settings, 0x02 cell info, 0x03 device info
//  Notifications also carry "AT\r\n" noise and 20-byte acks; we drop those.
// ---------------------------------------------------------------------------

static const NimBLEUUID SVC_UUID((uint16_t)0xFFE0);
static const NimBLEUUID CHR_UUID((uint16_t)0xFFE1);

static constexpr uint8_t CMD_CELL_INFO = 0x96;
static constexpr uint8_t CMD_DEVICE_INFO = 0x97;

static constexpr size_t FRAME_LEN = 300;
static constexpr uint32_t NO_DATA_TIMEOUT_MS = 30000;

static NimBLEClient *s_client = nullptr;
static NimBLERemoteCharacteristic *s_wr = nullptr;
static bool s_configured = false;
static bool s_debug = false;

static bool s_released = false;
static uint32_t s_releaseUntil = 0;  // 0 = indefinite

static uint32_t s_nextAttempt = 0;
static uint32_t s_backoff = 5000;
static uint32_t s_connectedAt = 0;
static uint32_t s_lastCellReq = 0;
static volatile uint32_t s_lastFrame = 0;
static volatile bool s_gotCellInfo = false;
// Default: 32-cell layout (B1A8S10P hw 11.x / 19.x). Corrected from device info.
static volatile bool s_proto32 = true;
static volatile bool s_haveDevInfo = false;

static std::vector<uint8_t> s_buf;

// Link diagnostics, shown on screen.
static uint8_t s_macVal[6];                     // JK MAC in NimBLE byte order
static volatile uint32_t s_lastSeen = 0;        // last advert heard from the JK
static volatile int s_rssi = 0;
static volatile uint8_t s_addrType = BLE_ADDR_PUBLIC;
static uint16_t s_fails = 0;
static int s_lastErr = 0;
static constexpr uint32_t SEEN_WINDOW_MS = 20000;  // only try to connect if heard this recently

void jkSetDebug(bool on) { s_debug = on; }

static uint8_t sum8(const uint8_t *d, size_t n) {
  uint8_t s = 0;
  for (size_t i = 0; i < n; i++) s += d[i];
  return s;
}

// The ONLY function that writes to the BMS. Hard whitelist of read requests.
static bool sendReadRequest(uint8_t cmd) {
  if (cmd != CMD_CELL_INFO && cmd != CMD_DEVICE_INFO) {
    Serial.printf("[jk] BLOCKED write of command 0x%02x (read-only firmware)\n", cmd);
    return false;
  }
  if (!s_wr || !s_client || !s_client->isConnected()) return false;
  uint8_t f[20] = {0xAA, 0x55, 0x90, 0xEB, cmd, 0x00};  // length 0, value all zero
  f[19] = sum8(f, 19);
  bool rsp = !s_wr->canWriteNoResponse();
  bool ok = s_wr->writeValue(f, sizeof(f), rsp);
  if (s_debug) Serial.printf("[jk] request 0x%02x -> %s\n", cmd, ok ? "ok" : "FAILED");
  return ok;
}

static inline uint16_t u16(const uint8_t *d, size_t i) { return d[i] | (d[i + 1] << 8); }
static inline uint32_t u32(const uint8_t *d, size_t i) { return u16(d, i) | ((uint32_t)u16(d, i + 2) << 16); }
static inline float temp(const uint8_t *d, size_t i) {
  int16_t r = (int16_t)u16(d, i);
  return r == -2000 ? NAN : r * 0.1f;  // -2000 = probe not connected
}

static void decodeDeviceInfo(const uint8_t *d) {
  char model[17] = {0}, sw[9] = {0}, hw[9] = {0};
  memcpy(model, d + 6, 16);
  memcpy(hw, d + 22, 8);
  memcpy(sw, d + 30, 8);
  unsigned major = strtoul(sw, nullptr, 10);
  if (major) s_proto32 = major >= 11;
  s_haveDevInfo = true;
  Serial.printf("[jk] device info: model '%s' hw '%s' sw '%s' -> %s layout\n", model, hw, sw,
                s_proto32 ? "32-cell" : "24-cell");
  portENTER_CRITICAL(&stateLock);
  memcpy(g_data.jk.model, model, sizeof(model));
  memcpy(g_data.jk.sw, sw, sizeof(sw));
  portEXIT_CRITICAL(&stateLock);
}

static void decodeCellInfo(const uint8_t *d) {
  const size_t o1 = s_proto32 ? 16 : 0;  // offset in cell section
  const size_t o2 = o1 * 2;              // offset after resistances
  const int maxCells = 24 + o1 / 2;

  JkData j;
  j.cellMin = 100;
  j.cellMax = -1;
  for (int i = 0; i < maxCells; i++) {
    float v = u16(d, 6 + i * 2) * 0.001f;
    if (v <= 0) continue;
    j.cells++;
    if (v < j.cellMin) { j.cellMin = v; j.cellMinIdx = i + 1; }
    if (v > j.cellMax) { j.cellMax = v; j.cellMaxIdx = i + 1; }
  }
  if (!j.cells) { j.cellMin = j.cellMax = NAN; }

  j.volts = u32(d, 118 + o2) * 0.001f;
  j.amps = (int32_t)u32(d, 126 + o2) * 0.001f;
  j.t1 = temp(d, 130 + o2);
  j.t2 = temp(d, 132 + o2);
  j.tMos = s_proto32 ? temp(d, 112 + o2) : temp(d, 134 + o2);
  j.soc = d[141 + o2];
  j.remainAh = u32(d, 142 + o2) * 0.001f;
  j.t = millis() | 1;

  portENTER_CRITICAL(&stateLock);
  memcpy(j.sw, g_data.jk.sw, sizeof(j.sw));
  memcpy(j.model, g_data.jk.model, sizeof(j.model));
  g_data.jk = j;
  portEXIT_CRITICAL(&stateLock);
}

static void decodeFrame() {
  const uint8_t *d = s_buf.data();
  if (sum8(d, FRAME_LEN - 1) != d[FRAME_LEN - 1]) {
    if (s_debug) Serial.println("[jk] frame checksum mismatch, dropped");
    return;
  }
  s_lastFrame = millis();
  switch (d[4]) {
    case 0x02: s_gotCellInfo = true; decodeCellInfo(d); break;
    case 0x03: decodeDeviceInfo(d); break;
    case 0x01: break;  // settings frame: ignored
    default: if (s_debug) Serial.printf("[jk] frame type 0x%02x ignored\n", d[4]);
  }
}

// Runs in the NimBLE host task.
static void onNotify(NimBLERemoteCharacteristic *, uint8_t *raw, size_t len, bool) {
  static const uint8_t PRE[4] = {0x55, 0xAA, 0xEB, 0x90};
  const uint8_t *data = raw;
  const uint8_t *end = data + len;
  const uint8_t *pre = std::search(data, end, PRE, PRE + 4);

  if (pre != data && !s_buf.empty()) {  // continuation of frame in progress
    s_buf.insert(s_buf.end(), data, pre);
    if (s_buf.size() >= FRAME_LEN) { decodeFrame(); s_buf.clear(); }
  }
  if (pre == end) return;
  s_buf.assign(pre, end);  // new frame starts here
  if (s_buf.size() >= FRAME_LEN) { decodeFrame(); s_buf.clear(); }
}

class ClientCB : public NimBLEClientCallbacks {
  void onDisconnect(NimBLEClient *, int reason) override {
    Serial.printf("[jk] disconnected (reason %d)\n", reason);
    s_wr = nullptr;
  }
};
static ClientCB s_clientCb;

void jkInit() {
  s_configured = strlen(JK_MAC) == 17 && strcmp(JK_MAC, "00:00:00:00:00:00") != 0;
  if (!s_configured) {
    Serial.println("[jk] JK_MAC not set; BMS disabled");
    return;
  }
  s_buf.reserve(FRAME_LEN + 256);
  NimBLEAddress a(std::string(JK_MAC), BLE_ADDR_PUBLIC);
  memcpy(s_macVal, a.getVal(), 6);
  Serial.printf("[jk] BMS: %s\n", JK_MAC);
}

void jkBleUp() {
  if (!s_configured) return;
  s_client = NimBLEDevice::createClient();
  s_client->setClientCallbacks(&s_clientCb, false);
  s_client->setConnectTimeout(8000);
}

void jkBleDown() {
  s_client = nullptr;  // deleted by NimBLEDevice::deinit(true)
  s_wr = nullptr;
}

static bool tryConnect(bool resumeScan) {
  NimBLEScan *scan = NimBLEDevice::getScan();
  g_scanHold = true;
  bool wasScanning = scan->isScanning();
  if (wasScanning) scan->stop();  // NimBLE cannot initiate a connection while scanning

  Serial.println("[jk] connecting...");
  // Use the address type the JK actually advertises with (public or random).
  bool ok = s_client->connect(NimBLEAddress(std::string(JK_MAC), s_addrType), true);
  if (!ok) s_lastErr = s_client->getLastError();
  if (ok) {
    s_wr = nullptr;
    NimBLERemoteCharacteristic *nf = nullptr;
    NimBLERemoteService *svc = s_client->getService(SVC_UUID);
    if (svc) {
      // Old modules expose two 0xFFE1 characteristics (one write, one notify).
      for (auto *c : svc->getCharacteristics(true)) {
        if (c->getUUID() != CHR_UUID) continue;
        if (!nf && (c->canNotify() || c->canIndicate())) nf = c;
        if (!s_wr && (c->canWrite() || c->canWriteNoResponse())) s_wr = c;
      }
    }
    if (!nf || !s_wr || !nf->subscribe(true, onNotify)) {
      Serial.println("[jk] service/characteristic not found or subscribe failed");
      s_lastErr = -1;
      s_client->disconnect();
      ok = false;
    }
  }

  if (resumeScan) {
    g_scanHold = false;
    scan->start(0, false, true);
  }
  if (!ok) {
    s_fails++;
    Serial.printf("[jk] connect failed (error %d, rssi %d, addr type %u)\n", s_lastErr, s_rssi, s_addrType);
    return false;
  }

  s_fails = 0;
  Serial.printf("[jk] connected, MTU %u\n", s_client->getMTU());
  s_buf.clear();
  s_gotCellInfo = false;
  s_connectedAt = millis();
  s_lastFrame = millis();
  s_lastCellReq = 0;
  if (!s_haveDevInfo) sendReadRequest(CMD_DEVICE_INFO);
  return true;
}

void jkLoop() {
  if (!s_configured || !s_client) return;
  uint32_t now = millis();

  if (s_released) {
    if (s_releaseUntil && (int32_t)(now - s_releaseUntil) >= 0) {
      Serial.println("[jk] release period over, reclaiming BMS");
      jkReclaim();
    } else {
      if (s_client->isConnected()) s_client->disconnect();
      return;
    }
  }

  if (!s_client->isConnected()) {
    // Don't tie up the radio connecting to a BMS we can't hear: it stops
    // advertising while the phone app is connected, or may be out of range.
    if (!s_lastSeen || now - s_lastSeen > SEEN_WINDOW_MS) return;
    if ((int32_t)(now - s_nextAttempt) < 0) return;
    if (tryConnect(true)) {
      s_backoff = 5000;
    } else {
      s_nextAttempt = millis() + s_backoff;
      Serial.printf("[jk] connect failed, retry in %lus\n", (unsigned long)(s_backoff / 1000));
      s_backoff = min<uint32_t>(s_backoff * 2, 30000);
    }
    return;
  }

  // Connected: ask for the cell-info stream until it flows.
  if (!s_gotCellInfo && now - s_connectedAt > 1500 && now - s_lastCellReq > 5000) {
    s_lastCellReq = now;
    sendReadRequest(CMD_CELL_INFO);
  }
  // Silent link: drop and reconnect.
  if (now - s_lastFrame > NO_DATA_TIMEOUT_MS) {
    Serial.println("[jk] no data for 30s, reconnecting");
    s_client->disconnect();
    s_nextAttempt = now + 2000;
  }
}

void jkRelease(uint32_t ms) {
  s_released = true;
  s_releaseUntil = ms ? (millis() + ms) | 1 : 0;
  if (s_client && s_client->isConnected()) s_client->disconnect();
  Serial.printf("[jk] RELEASED for phone app (%s)\n", ms ? "auto-reclaim later" : "until reclaimed");
}

void jkReclaim() {
  s_released = false;
  s_nextAttempt = millis();
  s_backoff = 5000;
}

bool jkIsReleased() { return s_released; }
uint32_t jkReleaseRemainingMs() {
  if (!s_released || !s_releaseUntil) return 0;
  int32_t r = (int32_t)(s_releaseUntil - millis());
  return r > 0 ? r : 0;
}
bool jkIsConnected() { return s_client && s_client->isConnected(); }

// Called from the scan callback for every advert (cheap: a 6-byte compare).
void jkOnAdvert(const uint8_t *addrVal, uint8_t addrType, int rssi) {
  if (!s_configured || memcmp(addrVal, s_macVal, 6) != 0) return;
  s_lastSeen = millis() | 1;
  s_rssi = rssi;
  s_addrType = addrType;
}

void jkStatusText(char *out, size_t n) {
  uint32_t now = millis();
  if (!s_configured) { snprintf(out, n, "not configured in secrets.h"); return; }
  if (s_client && s_client->isConnected()) {
    snprintf(out, n, s_gotCellInfo ? "connected" : "connected, waiting for data");
    return;
  }
  if (!s_lastSeen) {
    snprintf(out, n, "not heard by X3 - phone app connected, or out of range");
  } else if (now - s_lastSeen > SEEN_WINDOW_MS) {
    snprintf(out, n, "last heard %lus ago at %d dBm - phone app connected?",
             (unsigned long)((now - s_lastSeen) / 1000), s_rssi);
  } else if (s_fails) {
    snprintf(out, n, "heard %d dBm, connecting - %u failed (error %d)", s_rssi, s_fails, s_lastErr);
  } else {
    snprintf(out, n, "heard %d dBm, connecting...", s_rssi);
  }
}

// Battery mode: connect, read one cell-info frame, disconnect. Blocking.
// Skips the attempt if the JK hasn't been heard recently (phone app connected,
// or out of range), so a missing BMS doesn't cost radio time every cycle.
bool jkFetchOnce(uint32_t timeoutMs) {
  if (!s_configured || s_released || !s_client) return false;
  if (!s_lastSeen || millis() - s_lastSeen > 90000) return false;
  const uint32_t t0 = millis();
  if (!s_client->isConnected() && !tryConnect(false)) return false;
  s_gotCellInfo = false;
  uint32_t lastReq = 0;
  while (millis() - t0 < timeoutMs && !s_gotCellInfo && s_client->isConnected()) {
    if (millis() - s_connectedAt > 300 && millis() - lastReq > 2000) {
      lastReq = millis();
      sendReadRequest(CMD_CELL_INFO);
    }
    delay(20);
  }
  const bool ok = s_gotCellInfo;
  if (s_client->isConnected()) s_client->disconnect();
  for (int i = 0; i < 25 && s_client->isConnected(); i++) delay(20);
  if (s_debug) Serial.printf("[jk] fetch %s in %lums\n", ok ? "ok" : "FAILED", (unsigned long)(millis() - t0));
  return ok;
}

uint32_t jkLastSeen() { return s_lastSeen; }
