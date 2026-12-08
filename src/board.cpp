#include "board.h"

#include <BoardConfig.h>
#include <EInkDisplay.h>
#include <InputManager.h>
#include <SPI.h>
#include <Wire.h>
#include <PowerManager.h>
#include <XteinkDetect.h>
#include <driver/gpio.h>

namespace board {

// X3 pins (BoardConfig XTEINK_X3): SPI shared by panel and SD card.
static constexpr int EPD_SCLK = 8, EPD_MOSI = 10, EPD_CS = 21, EPD_DC = 4, EPD_RST = 5, EPD_BUSY = 6;
static constexpr int SPI_MISO = 7;
static constexpr int I2C_SDA = 20, I2C_SCL = 0;
static constexpr uint8_t RTC_ADDR = 0x68;    // DS3231
static constexpr uint8_t GAUGE_ADDR = 0x55;  // BQ27220

static EInkDisplay s_epd(EPD_SCLK, EPD_MOSI, EPD_CS, EPD_DC, EPD_RST, EPD_BUSY);
static InputManager s_input;
static bool s_first = true;

void begin() {
  // Same order crosspoint-reader uses: choose the board profile and probe which
  // X3 panel controller this unit has (UC8253 or the newer UC8279d) before SPI
  // takes the display pins.
  BoardConfig::selectDevice(BoardConfig::Board::XteinkX3);
  freeink::applyXteinkDisplayController();
  if (BoardConfig::ACTIVE.displayController == BoardConfig::DisplayController::UC8279)
    BoardConfig::selectDevice(BoardConfig::Board::XteinkX3Uc8279);

  SPI.begin(EPD_SCLK, SPI_MISO, EPD_MOSI, EPD_CS);
  s_epd.setDisplayX3();
  s_epd.begin();
  s_epd.requestResync();
  s_epd.clearScreen(0xFF);

  s_input.begin();
  Wire.begin(I2C_SDA, I2C_SCL, 400000);
  Serial.printf("[board] panel controller: %s\n", panelController());
}

void update() { s_input.update(); }
bool wasPressed(Button b) { return s_input.wasPressed((uint8_t)b); }
bool isPressed(Button b) { return s_input.isPressed((uint8_t)b); }

void powerOff() {
  // Same sequence crosspoint-reader uses on the Xteink C3 boards.
  s_epd.deepSleep();
  Serial.flush();
  Serial.end();
  // GPIO13 gates the battery MOSFET: LOW is the battery power-off. Release any
  // pad hold first (a held pad ignores the drive), then hold it LOW through sleep.
  gpio_hold_dis(GPIO_NUM_13);
  gpio_set_direction(GPIO_NUM_13, GPIO_MODE_OUTPUT);
  gpio_set_level(GPIO_NUM_13, 0);
  gpio_hold_en(GPIO_NUM_13);
  freeink::PowerManager::powerDownRailsForSleep();
  // Waits for the button to be released, arms wake-on-power-button, sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

uint8_t *frameBuffer() { return s_epd.getFrameBuffer(); }
const char *panelController() {
  const char *n = s_epd.getControllerName();
  return n ? n : "?";
}

void show(Refresh mode) {
  if (s_first) mode = Refresh::Full;
  s_first = false;
  if (mode == Refresh::Full) s_epd.requestResync(1);
  s_epd.displayBuffer(mode == Refresh::Full ? EInkDisplay::FULL_REFRESH : EInkDisplay::FAST_REFRESH, false);
}

static bool readRegs(uint8_t addr, uint8_t reg, uint8_t *out, size_t n) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, (uint8_t)n) != n) return false;
  for (size_t i = 0; i < n; i++) out[i] = Wire.read();
  return true;
}

static int bcd(uint8_t v) { return (v >> 4) * 10 + (v & 0x0F); }

// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

// The X3's DS3231 holds UTC (CrossInk sets it that way and applies the timezone itself).
bool rtcEpoch(time_t &out) {
  uint8_t r[7];
  if (!readRegs(RTC_ADDR, 0x00, r, 7)) return false;
  int sec = bcd(r[0] & 0x7F), min = bcd(r[1] & 0x7F), hour;
  if (r[2] & 0x40) hour = bcd(r[2] & 0x1F) % 12 + ((r[2] & 0x20) ? 12 : 0);  // 12-hour mode
  else hour = bcd(r[2] & 0x3F);
  int day = bcd(r[4] & 0x3F), month = bcd(r[5] & 0x1F), year = 2000 + bcd(r[6]);
  if (year < 2025 || month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 || min > 59 || sec > 59)
    return false;
  out = (time_t)(daysFromCivil(year, month, day) * 86400 + hour * 3600 + min * 60 + sec);
  return true;
}

int gaugePercent() {
  uint8_t r[2];
  if (!readRegs(GAUGE_ADDR, 0x2C, r, 2)) return -1;  // StateOfCharge()
  int p = r[0] | (r[1] << 8);
  return p <= 100 ? p : -1;
}

}  // namespace board
