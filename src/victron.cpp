#include "victron.h"

#include <mbedtls/aes.h>

#include "secrets.h"
#include "state.h"

static VicDevice s_dev[4];
static bool s_debug = false;

static constexpr uint16_t VICTRON_COMPANY_ID = 0x02E1;
static constexpr uint8_t PRODUCT_ADVERTISEMENT = 0x10;

// Record types in the decrypted payload
static constexpr uint8_t REC_SOLAR_CHARGER = 0x01;
static constexpr uint8_t REC_BATTERY_MONITOR = 0x02;
static constexpr uint8_t REC_DCDC_CONVERTER = 0x04;
static constexpr uint8_t REC_AC_CHARGER = 0x08;

void victronSetDebug(bool on) { s_debug = on; }

bool victronEnabled(VicKind k) {
  for (auto &d : s_dev)
    if (d.kind == k) return d.enabled;
  return false;
}

static std::string lower(const char *s) {
  std::string r(s);
  for (auto &c : r) c = tolower((unsigned char)c);
  return r;
}

static bool parseKey(const char *hex, uint8_t out[16]) {
  if (strlen(hex) != 32) return false;
  for (int i = 0; i < 16; i++) {
    char b[3] = {hex[i * 2], hex[i * 2 + 1], 0};
    char *end;
    out[i] = (uint8_t)strtoul(b, &end, 16);
    if (*end) return false;
  }
  return true;
}

static void setup1(int i, VicKind k, const char *name, const char *mac, const char *key) {
  VicDevice &d = s_dev[i];
  d.kind = k;
  d.name = name;
  d.mac = lower(mac);
  d.haveCounter = false;
  d.lastKeyWarn = 0;
  d.enabled = false;
  if (!*mac) return;
  if (!parseKey(key, d.key)) {
    Serial.printf("[victron] %s: key must be 32 hex chars; device disabled\n", name);
    return;
  }
  d.enabled = true;
  Serial.printf("[victron] %s: %s\n", name, d.mac.c_str());
}

void victronInit() {
  setup1(0, VicKind::Shunt, "SmartShunt", SHUNT_MAC, SHUNT_KEY);
  setup1(1, VicKind::Solar, "SmartSolar", SOLAR_MAC, SOLAR_KEY);
  setup1(2, VicKind::Dcdc, "Orion-Tr", DCDC_MAC, DCDC_KEY);
  setup1(3, VicKind::Charger, "BlueSmart", CHARGER_MAC, CHARGER_KEY);
}

// ---- little-endian bit reader (matches GCC packed bitfields on LE) ----
struct Bits {
  const uint8_t *d;
  int pos = 0;
  uint32_t get(int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++, pos++)
      if (d[pos >> 3] & (1u << (pos & 7))) v |= (1u << i);
    return v;
  }
};
static int32_t sext(uint32_t v, int n) { return (int32_t)(v << (32 - n)) >> (32 - n); }
static uint32_t allOnes(int n) { return n >= 32 ? 0xFFFFFFFFu : ((1u << n) - 1); }

// Unsigned field with scale; all-ones = not available.
static float uScaled(uint32_t raw, int n, float scale) { return raw == allOnes(n) ? NAN : raw * scale; }
// Signed field with scale; max positive (0x7F..F) = not available.
static float sScaled(uint32_t raw, int n, float scale) {
  return raw == allOnes(n - 1) ? NAN : sext(raw, n) * scale;
}

static void decodeShunt(const uint8_t *p) {
  Bits b{p};
  ShuntData s;
  uint32_t ttg = b.get(16);
  s.ttgMin = ttg == 0xFFFF ? -1 : (int)ttg;
  s.volts = sScaled(b.get(16), 16, 0.01f);
  s.alarm = b.get(16);
  uint32_t aux = b.get(16);
  s.auxType = b.get(2);
  s.amps = sScaled(b.get(22), 22, 0.001f);
  uint32_t cons = b.get(20);
  s.consumedAh = cons == allOnes(20) ? NAN : -(float)cons * 0.1f;
  s.soc = uScaled(b.get(10), 10, 0.1f);
  switch (s.auxType) {
    case 0: s.aux = sScaled(aux, 16, 0.01f); break;          // starter battery V
    case 1: s.aux = uScaled(aux, 16, 0.01f); break;          // midpoint V
    case 2: s.aux = aux == 0xFFFF ? NAN : aux * 0.01f - 273.15f; break;  // Kelvin*100
    default: s.aux = NAN;
  }
  s.t = millis() | 1;
  portENTER_CRITICAL(&stateLock);
  g_data.shunt = s;
  portEXIT_CRITICAL(&stateLock);
}

static void decodeSolar(const uint8_t *p) {
  Bits b{p};
  SolarData s;
  s.state = b.get(8);
  s.error = b.get(8);
  s.volts = sScaled(b.get(16), 16, 0.01f);
  s.amps = sScaled(b.get(16), 16, 0.1f);
  s.yieldKwh = uScaled(b.get(16), 16, 0.01f);
  uint32_t pv = b.get(16);
  s.pvWatts = pv == 0xFFFF ? -1 : (int)pv;
  s.loadAmps = uScaled(b.get(9), 9, 0.1f);
  s.t = millis() | 1;
  portENTER_CRITICAL(&stateLock);
  g_data.solar = s;
  portEXIT_CRITICAL(&stateLock);
}

static void decodeDcdc(const uint8_t *p) {
  Bits b{p};
  DcdcData s;
  s.state = b.get(8);
  s.error = b.get(8);
  s.vin = uScaled(b.get(16), 16, 0.01f);
  s.vout = sScaled(b.get(16), 16, 0.01f);
  s.offReason = b.get(32);
  s.t = millis() | 1;
  portENTER_CRITICAL(&stateLock);
  g_data.dcdc = s;
  portEXIT_CRITICAL(&stateLock);
}

static void decodeCharger(const uint8_t *p) {
  Bits b{p};
  ChargerData s;
  s.state = b.get(8);
  s.error = b.get(8);
  for (int i = 0; i < 3; i++) {
    s.volts[i] = uScaled(b.get(13), 13, 0.01f);
    s.amps[i] = uScaled(b.get(11), 11, 0.1f);
  }
  uint32_t t = b.get(7);
  s.tempC = t == 0x7F ? -1000 : (int)t - 40;
  s.t = millis() | 1;
  portENTER_CRITICAL(&stateLock);
  g_data.charger = s;
  portEXIT_CRITICAL(&stateLock);
}

bool victronOnAdvert(const std::string &mac, const std::string &mfg) {
  VicDevice *d = nullptr;
  for (auto &x : s_dev)
    if (x.enabled && x.mac == mac) d = &x;
  if (!d) return false;

  // Layout (NimBLE includes the company ID):
  // [0..1] company 0x02E1 LE, [2] 0x10, [3] len, [4..5] product id,
  // [6] record type, [7..8] IV counter LE, [9] key[0], [10..] AES-CTR payload
  const uint8_t *m = (const uint8_t *)mfg.data();
  if (mfg.size() < 11 || (m[0] | (m[1] << 8)) != VICTRON_COMPANY_ID || m[2] != PRODUCT_ADVERTISEMENT)
    return true;

  uint8_t rec = m[6];
  uint16_t counter = m[7] | (m[8] << 8);
  if (m[9] != d->key[0]) {
    if (millis() - d->lastKeyWarn > 30000 || d->lastKeyWarn == 0) {
      d->lastKeyWarn = millis() | 1;
      Serial.printf("[victron] %s: wrong key (device expects key starting %02x)\n", d->name, m[9]);
    }
    return true;
  }
  if (d->haveCounter && counter == d->lastCounter) return true;  // repeat of same packet

  size_t n = mfg.size() - 10;
  if (n > 16) n = 16;
  uint8_t plain[20] = {0};  // zero padded: short records read zeros, not garbage

  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  mbedtls_aes_setkey_enc(&ctx, d->key, 128);
  uint8_t nonce[16] = {m[7], m[8]};
  uint8_t stream[16] = {0};
  size_t off = 0;
  int rc = mbedtls_aes_crypt_ctr(&ctx, n, &off, nonce, stream, m + 10, plain);
  mbedtls_aes_free(&ctx);
  if (rc != 0) return true;

  d->lastCounter = counter;
  d->haveCounter = true;

  if (s_debug) {
    Serial.printf("[victron] %s rec=%02x ctr=%04x len=%u plain=", d->name, rec, counter, (unsigned)n);
    for (size_t i = 0; i < n; i++) Serial.printf("%02x", plain[i]);
    Serial.println();
  }

  switch (rec) {
    case REC_BATTERY_MONITOR: if (d->kind == VicKind::Shunt && n >= 15) decodeShunt(plain); break;
    case REC_SOLAR_CHARGER:   if (d->kind == VicKind::Solar && n >= 12) decodeSolar(plain); break;
    case REC_DCDC_CONVERTER:  if (d->kind == VicKind::Dcdc && n >= 10) decodeDcdc(plain); break;
    case REC_AC_CHARGER:      if (d->kind == VicKind::Charger && n >= 12) decodeCharger(plain); break;
    default:
      if (s_debug) Serial.printf("[victron] %s: unexpected record type %02x\n", d->name, rec);
  }
  return true;
}

const char *victronStateName(uint8_t s) {
  switch (s) {
    case 0: return "off";
    case 1: return "low power";
    case 2: return "fault";
    case 3: return "bulk";
    case 4: return "absorption";
    case 5: return "float";
    case 6: return "storage";
    case 7: return "equalize";
    case 8: return "passthru";
    case 9: return "inverting";
    case 10: return "assisting";
    case 11: return "power supply";
    case 244: return "sustain";
    case 245: return "starting";
    case 246: return "rep. absorption";
    case 247: return "recondition";
    case 248: return "battery safe";
    case 249: return "load detect";
    case 250: return "blocked";
    case 251: return "test";
    case 252: return "ext. control";
    case 0xFF: return "n/a";
    default: return "?";
  }
}
