#include "ui.h"

#include <Adafruit_GFX.h>
#include <U8g2_for_Adafruit_GFX.h>

#include "board.h"
#include "victron.h"

// ---------------------------------------------------------------- canvas
// Draws straight into the panel framebuffer. Colour 1 = black ink, 0 = white.
class FbCanvas : public Adafruit_GFX {
 public:
  FbCanvas() : Adafruit_GFX(board::W, board::H) {}
  void drawPixel(int16_t x, int16_t y, uint16_t c) override {
    if (x < 0 || y < 0 || x >= board::W || y >= board::H) return;
    uint8_t *fb = board::frameBuffer();
    uint8_t &b = fb[y * board::STRIDE + (x >> 3)];
    uint8_t m = 0x80 >> (x & 7);
    if (c) b &= ~m; else b |= m;
  }
  void fillScreen(uint16_t c) override { memset(board::frameBuffer(), c ? 0x00 : 0xFF, board::STRIDE * board::H); }
};

static FbCanvas g;
static U8G2_FOR_ADAFRUIT_GFX u8;

static constexpr uint16_t INK = 1, PAPER = 0;

// Fonts
#define F_SOC      u8g2_font_logisoso92_tn
#define F_PCT      u8g2_font_logisoso42_tr
#define F_NET      u8g2_font_logisoso62_tn
#define F_NETUNIT  u8g2_font_logisoso42_tr
#define F_NETA     u8g2_font_logisoso38_tr
#define F_VAL      u8g2_font_logisoso26_tr
#define F_NAME     u8g2_font_logisoso26_tr
#define F_FLOWW    u8g2_font_logisoso34_tr
#define F_FLOWA    u8g2_font_logisoso24_tr
#define F_BMS      u8g2_font_logisoso30_tf
#define F_LABEL    u8g2_font_helvR14_tf
#define F_LABELB   u8g2_font_helvB14_tf
#define F_SMALL    u8g2_font_helvR12_tf
#define F_TINYB    u8g2_font_helvB10_tf
#define F_BAR      u8g2_font_helvB18_tf

enum Align { L, R };

static int textW(const uint8_t *font, const char *s) {
  u8.setFont(font);
  return u8.getUTF8Width(s);
}

// y is the baseline.
static int text(int x, int y, const char *s, const uint8_t *font, Align a = L, uint16_t color = INK) {
  u8.setFont(font);
  u8.setForegroundColor(color);
  u8.setBackgroundColor(color == INK ? PAPER : INK);  // in case glyph boxes are painted
  int w = u8.getUTF8Width(s);
  if (a == R) x -= w;
  u8.drawUTF8(x, y, s);
  return w;
}

static void staleBox(int x, int y, const char *s) {  // y = top
  int w = textW(F_LABELB, s) + 16;
  g.fillRect(x, y, w, 28, INK);
  text(x + 8, y + 21, s, F_LABELB, L, PAPER);
}

static void fmtAge(char *out, size_t n, uint32_t t) {
  if (!t) { snprintf(out, n, "NO DATA"); return; }
  uint32_t s = (millis() - t) / 1000;
  if (s < 120) snprintf(out, n, "STALE %lus", (unsigned long)s);
  else if (s < 7200) snprintf(out, n, "STALE %lum", (unsigned long)(s / 60));
  else snprintf(out, n, "STALE %luh", (unsigned long)(s / 3600));
}

void uiBegin() {
  u8.begin(g);
  u8.setFontMode(1);  // transparent background
  u8.setFontDirection(0);
}

// ---------------------------------------------------------------- render
static uint32_t sig;
static void mix(const char *s) {
  while (*s) sig = sig * 31 + (uint8_t)*s++;
}

uint32_t uiRender(const AllData &d, const UiStatus &st, uint32_t staleMs) {
  const uint32_t now = millis();
  auto fresh = [&](uint32_t t) { return t && now - t <= staleMs; };
  char b[64], b2[32];
  sig = 17;

  const bool shuntOk = fresh(d.shunt.t);
  // On battery the JK is read every 5 min, so allow it longer before 'stale'.
  const bool jkOk = d.jk.t && now - d.jk.t <= (staleMs > JK_STALE_MS ? staleMs : JK_STALE_MS);
  const bool solarOk = fresh(d.solar.t);
  const bool dcdcOk = fresh(d.dcdc.t);
  const bool chgOk = fresh(d.charger.t);

  // Battery voltage for W = A x V: shunt, else BMS, else MPPT.
  float vb = shuntOk && !isnan(d.shunt.volts) ? d.shunt.volts
           : jkOk && !isnan(d.jk.volts)       ? d.jk.volts
           : solarOk && !isnan(d.solar.volts) ? d.solar.volts
                                               : NAN;

  g.fillScreen(PAPER);

  // ---------------------------------------------------------- top bar
  g.fillRect(0, 0, board::W, 34, INK);
  text(12, 25, st.demo ? "VAN POWER  -  DEMO DATA" : st.live ? "VAN POWER  -  LIVE" : "VAN POWER", F_BAR, L, PAPER);
  {
    char right[48] = "";
    size_t n = 0;
    if (st.x3Battery >= 0) n += snprintf(right + n, sizeof right - n, "X3 %d%%", st.x3Battery);
    if (st.x3LifeMin >= 0) {
      int h = st.x3LifeMin / 60;
      if (h >= 48) n += snprintf(right + n, sizeof right - n, "  ~%.1f days", h / 24.0f);
      else n += snprintf(right + n, sizeof right - n, "  ~%dh", h > 0 ? h : 1);
    }
    if (st.clockH >= 0) n += snprintf(right + n, sizeof right - n, "%s%02d:%02d", n ? "     " : "", st.clockH, st.clockM);
    text(board::W - 12, 25, right, F_BAR, R, PAPER);
    mix(right);
  }

  // ---------------------------------------------------------- left: SoC
  const int LX = 16, LW = 300;
  float soc = NAN;
  const char *socSrc = "";
  if (shuntOk && !isnan(d.shunt.soc)) soc = d.shunt.soc;
  else if (jkOk && !isnan(d.jk.soc)) { soc = d.jk.soc; socSrc = "BMS"; }

  if (isnan(soc)) {
    text(LX, 150, "--", F_SOC);
    text(LX + textW(F_SOC, "--") + 6, 100, "%", F_PCT);
    fmtAge(b, sizeof b, d.shunt.t);
    staleBox(LX + 190, 160, b);
    mix(b);
  } else {
    snprintf(b, sizeof b, "%.0f", soc);
    int w = text(LX - 4, 150, b, F_SOC);
    text(LX + w + 4, 100, "%", F_PCT);
    if (*socSrc) text(LX + w + 6, 148, socSrc, F_LABELB);
    mix(b);
  }
  // battery bar
  const int by = 182;
  g.fillRect(LX, by, LW - 14, 40, INK);
  g.fillRect(LX + 4, by + 4, LW - 22, 32, PAPER);
  g.fillRect(LX + LW - 14, by + 12, 10, 16, INK);
  if (!isnan(soc)) g.fillRect(LX + 8, by + 8, (int)((LW - 30) * constrain(soc, 0.f, 100.f) / 100.f), 24, INK);

  // left rows
  {
    int y = 256;
    auto row = [&](const char *label, const char *val) {
      text(LX, y, label, F_LABEL);
      text(LX + LW - 4, y + 2, val, F_VAL, R);
      mix(label);
      mix(val);
      y += 41;
    };
    if (shuntOk && !isnan(d.shunt.volts)) snprintf(b, sizeof b, "%.2f V", d.shunt.volts);
    else if (!isnan(vb)) snprintf(b, sizeof b, "%.2f V", vb);
    else snprintf(b, sizeof b, "--");
    row("Battery", b);

    // Into (+) or out of (-) the battery: shunt, else BMS.
    const float batA = shuntOk ? d.shunt.amps : (jkOk ? d.jk.amps : NAN);
    const char *lbl = isnan(batA) ? "Battery flow" : batA > 0.3f ? "Charging" : batA < -0.3f ? "Discharging" : "Idle";
    if (isnan(batA)) snprintf(b, sizeof b, "--");
    else if (isnan(vb)) snprintf(b, sizeof b, "%.1f A", fabsf(batA));
    else snprintf(b, sizeof b, "%.0f W  %.1f A", fabsf(batA * vb), fabsf(batA));
    row(lbl, b);

    if (shuntOk && d.shunt.ttgMin >= 0)
      snprintf(b, sizeof b, "%dh %02dm", d.shunt.ttgMin / 60, d.shunt.ttgMin % 60);
    else if (shuntOk && !isnan(d.shunt.amps) && d.shunt.amps > 0) snprintf(b, sizeof b, "charging");
    else snprintf(b, sizeof b, "--");
    row("Time left", b);

    if (shuntOk && !isnan(d.shunt.consumedAh))
      snprintf(b, sizeof b, "%.1f Ah", fabsf(d.shunt.consumedAh) < 0.05f ? 0.0f : d.shunt.consumedAh);
    else if (jkOk && !isnan(d.jk.remainAh)) snprintf(b, sizeof b, "%.0f Ah left", d.jk.remainAh);
    else snprintf(b, sizeof b, "--");
    row("Used", b);
  }
  g.fillRect(LX + LW + 14, 48, 2, 362, INK);

  const int RX = LX + LW + 32, RE = board::W - 16, RW = RE - RX;
  // ---------------------------------------------------------- flows
  // Charge sources in W: solar uses the MPPT's PV power (as VictronConnect and
  // VoltDash do), mains uses its output current x battery voltage. The Orion
  // reports no current, so a running DC-DC makes the totals approximate.
  float solarA = solarOk ? d.solar.amps : NAN;
  float solarW = NAN;
  if (solarOk) solarW = d.solar.pvWatts >= 0 ? (float)d.solar.pvWatts : (isnan(vb) ? NAN : solarA * vb);
  float chgA = NAN;
  if (chgOk) {
    chgA = 0;
    for (int i = 0; i < 3; i++)
      if (!isnan(d.charger.amps[i])) chgA += d.charger.amps[i];
  }
  const float chgW = chgOk && !isnan(vb) ? chgA * vb : NAN;
  const bool dcdcRunning = dcdcOk && d.dcdc.state != 0 && d.dcdc.state != 0xFF;
  // A silent Blue Smart is unplugged from mains (it powers its Bluetooth from
  // mains), so it counts as 0 W rather than making the totals approximate.
  const bool approx = dcdcRunning || !solarOk || !dcdcOk;
  const float inW = (isnan(solarW) ? 0 : solarW) + (isnan(chgW) ? 0 : chgW);
  const float batW = shuntOk && !isnan(d.shunt.amps) && !isnan(d.shunt.volts) ? d.shunt.amps * d.shunt.volts : NAN;
  const float outW = isnan(batW) ? NAN : max(0.f, inW - batW);  // loads = in - into battery

  // ---------------------------------------------------------- right: totals
  {
    const int cx[2] = {RX, RX + RW / 2 + 10};
    const char *lbl[2] = {"TOTAL IN", "TOTAL OUT"};
    const float val[2] = {(solarOk || chgOk) ? inW : NAN, outW};
    for (int i = 0; i < 2; i++) {
      int lw = text(cx[i], 66, lbl[i], F_LABELB);
      if (approx && !isnan(val[i])) text(cx[i] + lw + 8, 66, dcdcRunning ? "+ DC-DC" : "approx", F_LABEL);
      if (isnan(val[i])) {
        text(cx[i], 140, "--", F_NET);
      } else {
        snprintf(b, sizeof b, "%.0f", val[i]);
        int w = text(cx[i], 140, b, F_NET);
        text(cx[i] + w + 8, 140, "W", F_NETUNIT);
        mix(b);
      }
    }
    g.fillRect(RX + RW / 2 - 2, 50, 2, 100, INK);
  }
  g.drawFastHLine(RX, 166, RW, INK);
  g.drawFastHLine(RX, 167, RW, INK);

  int y = 176;
  auto flow = [&](const char *kind, const char *name, const char *watts, const char *amps, const char *note,
                  const char *stale) {
    text(RX, y + 18, kind, F_TINYB);
    text(RX + 40, y + 26, name, F_NAME);
    if (note && *note) text(RX + 40, y + 46, note, F_SMALL);
    if (stale) {
      staleBox(RX + 200, y + 6, stale);
      mix(stale);
    } else {
      if (watts) text(RX + 318, y + 34, watts, F_FLOWW, R);
      if (amps) text(RE, y + 30, amps, F_FLOWA, R);
      mix(watts ? watts : "");
      mix(amps ? amps : "");
    }
    mix(note ? note : "");
    y += 59;
    g.drawFastHLine(RX, y - 9, RW, INK);
  };
  auto wattsStr = [&](char *o, size_t n, float a) {
    if (isnan(a) || isnan(vb)) snprintf(o, n, "--");
    else snprintf(o, n, "%.0f W", a * vb);
  };

  char w[16], a[16], note[48], st_[24];
  // Solar
  if (!solarOk) {
    fmtAge(st_, sizeof st_, d.solar.t);
    flow("IN", "Solar", nullptr, nullptr, "", st_);
  } else {
    if (isnan(solarW)) snprintf(w, sizeof w, "--");
    else snprintf(w, sizeof w, "%.0f W", solarW);
    // Panel power at battery voltage: the MPPT's own battery current excludes
    // whatever its load output supplies, so it can read ~0 or negative.
    if (isnan(solarW) || isnan(vb)) snprintf(a, sizeof a, "--");
    else snprintf(a, sizeof a, "%.1f A", solarW / vb);
    if (!isnan(d.solar.yieldKwh))
      snprintf(note, sizeof note, "%s  %.2f kWh", victronStateName(d.solar.state), d.solar.yieldKwh);
    else snprintf(note, sizeof note, "%s", victronStateName(d.solar.state));
    flow("IN", "Solar", w, a, note, nullptr);
  }
  // DC-DC (Orion-Tr: no current in its advert)
  if (!dcdcOk) {
    fmtAge(st_, sizeof st_, d.dcdc.t);
    flow("IN", "DC-DC", nullptr, nullptr, "", st_);
  } else {
    if (isnan(d.dcdc.vout))
      snprintf(note, sizeof note, "%s  in %.1f V", victronStateName(d.dcdc.state), d.dcdc.vin);
    else
      snprintf(note, sizeof note, "%s  %.1f > %.1f V", victronStateName(d.dcdc.state), d.dcdc.vin, d.dcdc.vout);
    flow("IN", "DC-DC", dcdcRunning ? "ON" : "OFF", nullptr, note, nullptr);
  }
  // Mains charger (Blue Smart only powers its Bluetooth when plugged into mains)
  if (!chgOk) {
    fmtAge(st_, sizeof st_, d.charger.t);
    flow("IN", "Mains", nullptr, nullptr, d.charger.t ? "" : "not heard (unplugged?)", st_);
  } else {
    wattsStr(w, sizeof w, chgA);
    snprintf(a, sizeof a, "%.1f A", chgA);
    flow("IN", "Mains", w, a, victronStateName(d.charger.state), nullptr);
  }
  // Loads = everything in - what goes into the battery
  if (isnan(outW)) {
    flow("OUT", "Loads", nullptr, nullptr, "needs shunt", "STALE");
  } else {
    snprintf(w, sizeof w, "%s%.0f W", approx ? "~" : "", outW);
    if (isnan(vb)) snprintf(a, sizeof a, "--");
    else snprintf(a, sizeof a, "%.1f A", outW / vb);
    const char *why = dcdcRunning ? "~ excludes DC-DC input" : approx ? "~ a source is stale" : "";
    flow("OUT", "Loads", w, a, why, nullptr);
  }

  // ---------------------------------------------------------- BMS strip
  g.fillRect(0, 420, board::W, board::H - 420, INK);
  text(14, 442, "JK BMS", F_LABELB, L, PAPER);
  if (st.jkReleased) {
    if (st.jkReleaseLeftMs)
      snprintf(b, sizeof b, "RELEASED for phone app - %lu min", (unsigned long)((st.jkReleaseLeftMs + 59999) / 60000));
    else snprintf(b, sizeof b, "RELEASED for phone app");
    text(14, 486, b, F_VAL, L, PAPER);
    text(14, 514, "press OK to reconnect", F_LABEL, L, PAPER);
    mix(b);
  } else if (!jkOk) {
    fmtAge(b, sizeof b, d.jk.t);
    text(14, 486, b, F_VAL, L, PAPER);
    text(14, 514, st.jkDetail, F_LABEL, L, PAPER);
    mix(b); mix(st.jkDetail);
  } else {
    text(board::W - 14, 442, "OK = release for phone app", F_SMALL, R, PAPER);
    int x = 14;
    auto cell = [&](const char *label, const char *val) {
      text(x, 466, label, F_SMALL, L, PAPER);
      int vw = text(x, 506, val, F_BMS, L, PAPER);
      mix(val);
      x += max(120, vw + 30);
    };
    snprintf(b, sizeof b, "%.3f", d.jk.cellMin); cell("Cell min", b);
    snprintf(b, sizeof b, "%.3f", d.jk.cellMax); cell("Cell max", b);
    snprintf(b, sizeof b, "%.0f mV", (d.jk.cellMax - d.jk.cellMin) * 1000); cell("Delta", b);
    float t = !isnan(d.jk.t1) && !isnan(d.jk.t2) ? max(d.jk.t1, d.jk.t2) : !isnan(d.jk.t1) ? d.jk.t1 : d.jk.t2;
    if (isnan(t)) snprintf(b, sizeof b, "--"); else snprintf(b, sizeof b, "%.0f\xC2\xB0" "C", t);
    cell("Battery temp", b);
    if (isnan(d.jk.tMos)) snprintf(b, sizeof b, "--"); else snprintf(b, sizeof b, "%.0f\xC2\xB0" "C", d.jk.tMos);
    cell("MOS", b);
  }
  return sig;
}

void uiRenderOff(const AllData &d, uint32_t staleMs) {
  g.fillScreen(PAPER);
  g.fillRect(0, 0, board::W, 34, INK);
  text(12, 25, "VAN POWER", F_BAR, L, PAPER);
  const char *off = "X3 is OFF";
  text((board::W - textW(F_NETA, off)) / 2, 230, off, F_NETA);
  const char *hint = "Press the power button to start";
  text((board::W - textW(F_LABEL, hint)) / 2, 280, hint, F_LABEL);
  // Last known battery state, clearly marked as old.
  bool ok = d.shunt.t && millis() - d.shunt.t <= staleMs && !isnan(d.shunt.soc);
  if (ok) {
    char b[64];
    snprintf(b, sizeof b, "When switched off: %.0f%%  %.2f V", d.shunt.soc, d.shunt.volts);
    text((board::W - textW(F_LABEL, b)) / 2, 330, b, F_LABEL);
  }
}

void uiDumpFrame() {
  const uint8_t *fb = board::frameBuffer();
  Serial.printf("\nFB-BEGIN %d %d\n", board::W, board::H);
  static const char hex[] = "0123456789abcdef";
  char line[board::STRIDE * 2 + 1];
  for (int y = 0; y < board::H; y++) {
    for (int i = 0; i < board::STRIDE; i++) {
      uint8_t v = fb[y * board::STRIDE + i];
      line[i * 2] = hex[v >> 4];
      line[i * 2 + 1] = hex[v & 15];
    }
    line[board::STRIDE * 2] = 0;
    Serial.printf("R%03d:%s\n", y, line);  // numbered: other tasks' log lines may interleave
  }
  Serial.println("FB-END");
}
