// Sled Trail Dash v24 Octal  -  ESP32-S3 + ATGM336H GPS + 4" ST7796S TFT + ESP-NOW buddy link
// Every board runs the SAME firmware. To pair two: tap Pair on the phone page of both,
// or hold View for 2 seconds on both. The pairing and your name are remembered.
// Versions 3 and up can talk to each other, but not to version 1 or 2.
//
// Power: hold BOOT 3 seconds = off, hold BOOT 1 second = on. Off is the ESP32's deep sleep.
// The board's 3.3 V pin stays live in deep sleep, so GPS_POWER_PIN can switch the GPS through a P-channel MOSFET.
//
// Arduino IDE: "esp32 by Espressif" boards package 3.x, libraries TinyGPSPlus, LovyanGFX and U8g2.
//   Tools > Partition Scheme: "Minimal SPIFFS", which has the two app slots Wi-Fi updates need
//   Tools > PSRAM: turn it on (the map needs it; everything else works without)
//
// Phone view: join the Wi-Fi network "TrailDash-XXXX" (XXXX = the board's ID), then open http://192.168.4.1
// Map: run make_map.py on a computer and copy its "map" folder to a FAT32 TF card.
// The buddy link is a convenience, not a rescue device: hills and trees block it.

#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_mac.h>
#include <Preferences.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <driver/gpio.h>
#include <time.h>
#include <WebServer.h>
#include <Update.h>
#include <SPI.h>
#include <SD.h>
#include <TinyGPSPlus.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <Wire.h>
#include <U8g2lib.h>
#include "page.h"
#include "oled_roads.h"

// ---------- SETTINGS ----------
#define VERSION "v26"
const bool TFT_INVERT = false;           // set true if the colours look like a photo negative
const bool TFT_RED_BLUE_SWAP = false;    // set true if red and blue are swapped
const uint8_t RADIO_CHANNEL = 1;         // must match on both boards
const int8_t TX_POWER = 80;              // quarter-dBm steps: 80 = 20 dBm = 100 mW, the chip's maximum
const bool PHONE_VIEW = true;            // false saves some battery once you're done debugging
const char PHONE_PASSWORD[] = "sledtrail"; // at least 8 characters; change it

const int GPS_RX_PIN = 38;               // module TX goes here
const int GPS_TX_PIN = 39;               // module RX goes here
// Optional P-channel MOSFET for the GPS: source to 3.3 V, drain to GPS VCC, gate here, 100k from gate to source.
// Low = GPS on, high = GPS off. Without the MOSFET, wire GPS VCC to 3.3 V and leave this pin empty.
const int GPS_POWER_PIN = 1;
const int BATTERY_PIN = 7;               // middle of two equal resistors (100k) from battery + to GND
const float BATTERY_LOW_V = 3.5, BATTERY_EMPTY_V = 3.3;
const int OLED_SDA = 42, OLED_SCL = 41;  // optional 0.96" SSD1306 OLED, powered from 3.3 V
const int RGB_LED_PIN = 48;              // the board's addressable LED, kept off (some boards use 38, the GPS pin)
const int TFT_SCK = 12, TFT_MOSI = 11, TFT_CS = 10, TFT_DC = 9, TFT_RST = 8, TFT_BL = 17;
const int SD_SCK_PIN = 13, SD_MOSI_PIN = 14, SD_MISO_PIN = 15, SD_CS_PIN = 16;   // TF card slot
const int BTN_VIEW = 6;                  // button to GND: tap = zoom in/out, hold 2 s = pair
const int BTN_BOOT = 0;                  // the BOOT button already on the board: hold = power on/off, tap = next OLED page, 3 quick taps = hidden stats
const int BTN_STOP = 4;                  // button to GND: tap = "I stopped" on/off
const int BTN_HELP = 5;                  // button to GND: hold 1 s = HELP on/off

const uint32_t OFF_HOLD_MS = 3000, ON_HOLD_MS = 1000;
const time_t KEEP_RIDE_S = 6 * 3600;     // back on within 6 hours = same ride (trip, top speed, start point)
const uint32_t AUTO_OFF_MS = 30 * 60000UL;   // turns itself off after this long with no riding, buttons or phone page
const uint32_t AUTO_OFF_WARN_MS = 60000;     // warns this long before
const float OLED_OFF_KMH = 10, OLED_ON_KMH = 5;   // the OLED goes dark while you ride
const uint32_t OLED_REDRAW_MS = 100;     // 10 times a second
const uint32_t OLED_PEEK_MS = 10000;     // a BOOT tap lights it this long while riding
const uint32_t PAIR_MS = 120000;         // how long pairing stays open

const float STOP_KMH = 3, MOVING_KMH = 8;
const uint32_t AUTO_STOP_MS = 60000;     // still this long = stopped
const int ZOOM_CLOSE = 15, ZOOM_WIDE = 13;   // must match the zooms made by make_map.py
const uint32_t BUDDY_LOST_MS = 10000;    // no packet this long = signal lost

// ---------- TYPES ----------
enum RideState : uint8_t { RIDING, STOPPED, HELP };

const uint32_t MAGIC = 0x33445453;       // marks our packets ("STD3")

struct __attribute__((packed)) Packet {
  uint32_t magic;
  uint8_t state, hasFix;
  char name[12];
  int32_t latE7, lonE7;
  uint16_t kmh10;
};

// Sent while pairing. "heard" says whose pairing packet the sender has picked up, so
// each side only finishes once it knows the other one heard it too.
struct __attribute__((packed)) PairPacket {
  uint32_t magic;
  uint8_t heard[6];
  char name[12];
};

struct Buddy { Packet p; uint32_t age; bool any, lost, hasPos; double lat, lon; };

struct Banner { char text[48]; uint16_t bg, fg; const char *webBg, *webFg; };

struct Tile { int z, x, y; bool found; };   // which map tile a cache slot holds

// One satellite from the GPS module's own list. Signal 0 = expected overhead but not heard.
struct Sat { char sys; uint8_t id, signal, elevation; uint16_t azimuth; uint32_t seenAt, usedAt; };

struct Button { int pin; bool down; bool fired; uint32_t since; };

struct Ride { bool valid, homeSet; double homeLat, homeLon, tripM; float topKmh; time_t offAt; };

enum Press : uint8_t { NONE, TAP, HOLD };

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7796 panel;
  lgfx::Bus_SPI bus;
  lgfx::Light_PWM light;
public:
  LGFX() {
    { auto c = bus.config();
      c.spi_host = SPI2_HOST; c.spi_mode = 0; c.freq_write = 40000000;
      c.pin_sclk = TFT_SCK; c.pin_mosi = TFT_MOSI; c.pin_miso = -1; c.pin_dc = TFT_DC;
      bus.config(c); panel.setBus(&bus); }
    { auto c = panel.config();
      c.pin_cs = TFT_CS; c.pin_rst = TFT_RST; c.pin_busy = -1;
      c.panel_width = 320; c.panel_height = 480; c.readable = false; c.bus_shared = false;
      c.invert = TFT_INVERT; c.rgb_order = TFT_RED_BLUE_SWAP;
      panel.config(c); }
    { auto c = light.config();
      c.pin_bl = TFT_BL; c.freq = 5000; c.pwm_channel = 7;
      light.config(c); panel.setLight(&light); }
    setPanel(&panel);
  }
};

// ---------- STATE ----------
LGFX tft;
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE, OLED_SCL, OLED_SDA);
bool oledOk = false;
int oledPage = 0;                     // 0 status, 1 everything, 2 speed, 3 heading, 4 satellites
bool statsOpen = false;               // the hidden menu
int statsPage = 0;
uint32_t statsUsedAt = 0;
int buddyRssi = 0;                    // signal strength of the last packet, guarded by mux
uint32_t packetsSent = 0, loopsPerSecond = 0;
bool oledDark = false, oledRiding = false;
uint32_t oledPeekUntil = 0, welcomeUntil = 0;
uint32_t nextOled = 0;
LGFX_Sprite compass(&tft), mapView(&tft);
LGFX_Sprite tileImg[9];          // 3x3 tile cache in PSRAM
Tile tileInfo[9];
WebServer server(80);
SPIClass sdSpi(HSPI);
TinyGPSPlus gps;
const uint8_t BROADCAST[6] = {255, 255, 255, 255, 255, 255};

portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
Packet rxPacket;                 // written by the radio task, guarded by mux
uint32_t rxAt = 0;
bool rxAny = false;

Button stopBtn = {BTN_STOP, false, false, 0}, helpBtn = {BTN_HELP, false, false, 0}, viewBtn = {BTN_VIEW, false, false, 0};
bool zoomedOut = false;
float shownHeading = 0;               // glides towards "heading" so the compass moves smoothly
bool sdOk = false, mapMem = false;
uint32_t rxCount = 0;
const int MAX_SATS = 48;
Sat satList[MAX_SATS];
int satCount = 0;
Preferences prefs;
bool batteryFitted = false;           // are the two battery resistors there?
float batteryV = 0;
int batteryShown = -1;                // the percentage on screen, only moves on a real change
uint32_t batteryNext = 0, batteryEmptySince = 0;
RTC_DATA_ATTR Ride savedRide;             // survives while "off", lost if the battery is unplugged
char myName[12] = "";
char boardId[5] = "";
uint8_t myMac[6] = {}, buddyMac[6] = {};
bool paired = false;                  // buddyMac and paired are guarded by mux
bool pairing = false, pairHeard = false;
uint8_t pairMac[6] = {};              // who we are pairing with
PairPacket rxPair; uint8_t rxPairMac[6]; bool rxPairNew = false;   // from the radio task, guarded by mux
uint32_t pairUntil = 0, pairSend = 0, pairTail = 0, pairedAt = 0;
Button bootBtn = {BTN_BOOT, false, false, 0};
bool manualStop = false, autoStop = false, helpOn = false, radioOk = false;
bool homeSet = false, tripAnchor = false, headingKnown = false;
double homeLat, homeLon, lastLat, lastLon;
float heading = 0, topKmh = 0;
double tripM = 0;
uint32_t lastUsed = 0;                // last sign that someone is using the dash
uint32_t stillSince = 0, nextSend = 0, nextDraw = 0, nextCompass = 0;

// ---------- BATTERY ----------
// With nothing wired, the pin floats and reads nonsense, which must never switch the dash off. So push the
// pin low, then high: with the resistors fitted it springs back to the same voltage both times.
void findBattery() {
  int seen[2];
  for (int level = 0; level < 2; level++) {
    pinMode(BATTERY_PIN, OUTPUT);
    digitalWrite(BATTERY_PIN, level);
    delay(2);
    pinMode(BATTERY_PIN, INPUT);
    delay(5);
    seen[level] = analogReadMilliVolts(BATTERY_PIN);
  }
  batteryFitted = abs(seen[0] - seen[1]) < 150 && seen[0] > 1250 && seen[0] < 2250;
}

bool batteryKnown() { return batteryFitted && batteryV > 2.5; }
bool batteryLow() { return batteryKnown() && batteryV <= BATTERY_LOW_V; }

int batteryFromVoltage() {
  static const float V[] = {3.3, 3.5, 3.65, 3.75, 3.85, 4.0, 4.18}, P[] = {0, 7, 20, 40, 60, 80, 100};
  if (batteryV <= V[0]) return 0;
  for (int i = 1; i < 7; i++)
    if (batteryV < V[i]) return (int)lroundf(P[i - 1] + (batteryV - V[i - 1]) / (V[i] - V[i - 1]) * (P[i] - P[i - 1]));
  return 100;
}
int batteryPercent() { return batteryShown; }

// Runtime estimates use the existing voltage-derived battery percentage.
// 120 mA is a conservative planning estimate for ESP32 + enabled Wi-Fi/ESP-NOW,
// OLED and power LED, with the addressable RGB LED off. This is not a current
// measurement; calibrate these constants against a meter on the finished board.
// ATGM336H continuous operation is specified below 25 mA at 3.3 V.
const float BATTERY_CAPACITY_MAH = 3890.0f;
const float DASH_ACTIVE_MA = 120.0f;
const float GPS_ONLY_MA = 25.0f;

uint32_t batteryMinutesRemaining(float currentMa) {
  if (!batteryKnown() || currentMa <= 0) return 0;
  float remainingMah = BATTERY_CAPACITY_MAH * batteryPercent() / 100.0f;
  return (uint32_t)lroundf(remainingMah / currentMa * 60.0f);
}

void formatHoursMinutes(char *out, size_t n, uint32_t minutes) {
  snprintf(out, n, "%luh %02lum", (unsigned long)(minutes / 60),
           (unsigned long)(minutes % 60));
}

// Convert GPS UTC calendar fields to Unix time, then let the ESP32 timezone
// database apply Eastern Standard/Daylight time (Ontario).
int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? (unsigned)-3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

bool localGpsTime(char *out, size_t n) {
  if (!gps.date.isValid() || !gps.time.isValid() ||
      gps.date.age() > 10000 || gps.time.age() > 10000) {
    snprintf(out, n, "--:--");
    return false;
  }
  static bool timezoneSet = false;
  if (!timezoneSet) {
    setenv("TZ", "EST5EDT,M3.2.0/2,M11.1.0/2", 1);
    tzset();
    timezoneSet = true;
  }
  int y = gps.date.year();
  int64_t epoch = daysFromCivil(y, gps.date.month(), gps.date.day()) * 86400LL +
                  gps.time.hour() * 3600LL + gps.time.minute() * 60LL +
                  gps.time.second();
  time_t utc = (time_t)epoch;
  struct tm local;
  if (!localtime_r(&utc, &local)) { snprintf(out, n, "--:--"); return false; }
  snprintf(out, n, "%02d:%02d", local.tm_hour, local.tm_min);
  return true;
}

void drawLocalClockRight(int baseline) {
  char clockText[8];
  localGpsTime(clockText, sizeof(clockText));
  oled.setFont(u8g2_font_5x7_tr);
  oled.drawStr(128 - oled.getStrWidth(clockText), baseline, clockText);
  oled.setFont(u8g2_font_helvR08_tr);
}

void readBattery() {
  if (!batteryFitted || (int32_t)(millis() - batteryNext) < 0) return;
  batteryNext = millis() + 1000;
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATTERY_PIN);
  float v = sum / 16.0f * 2 / 1000;                // the resistors halve it
  batteryV = batteryV == 0 ? v : batteryV + (v - batteryV) * 0.1f;
  int p = batteryFromVoltage();
  if (batteryShown < 0 || p == 0 || p < batteryShown || p >= batteryShown + 4) batteryShown = p;   // up only if it is charging
}

// True for 3 seconds out of every 10, so the warning takes turns with the normal screen.
bool showBatteryWarning() { return batteryLow() && millis() / 1000 % 10 < 3; }

// Empty for 10 seconds in a row, so a short dip doesn't count.
bool batteryEmpty() {
  if (!batteryKnown() || batteryV > BATTERY_EMPTY_V) { batteryEmptySince = 0; return false; }
  if (!batteryEmptySince) batteryEmptySince = millis();
  return millis() - batteryEmptySince >= 10000;
}

// ---------- SATELLITE LIST ----------
// TinyGPSPlus only gives the number in use, so this reads the GSV (in view) and GSA (in use) lines itself.
Sat *findSat(char sys, int id, bool add) {
  for (int i = 0; i < satCount; i++)
    if (satList[i].sys == sys && satList[i].id == id) return &satList[i];
  if (!add || satCount >= MAX_SATS) return nullptr;
  satList[satCount] = {};
  satList[satCount].sys = sys; satList[satCount].id = id;
  return &satList[satCount++];
}

char satSystem(const char *talker) {
  if (!strncmp(talker, "GP", 2)) return 'G';                                    // GPS
  if (!strncmp(talker, "BD", 2) || !strncmp(talker, "GB", 2)) return 'B';       // BeiDou
  if (!strncmp(talker, "GL", 2)) return 'R';                                    // GLONASS
  if (!strncmp(talker, "GA", 2)) return 'E';                                    // Galileo
  return '?';
}

void parseSatLine(char *line) {
  static int gsaInRow = 0;                         // which "GN" GSA line this is, if it doesn't say its system
  char *star = strchr(line, '*');
  if (line[0] != '$' || !star || strlen(line) < 7) return;
  uint8_t sum = 0;
  for (char *c = line + 1; c < star; c++) sum ^= *c;
  if (sum != (uint8_t)strtoul(star + 1, nullptr, 16)) return;
  *star = 0;
  char *f[24]; int n = 0;                          // split at commas, keeping empty fields
  for (char *c = line; c && n < 24; ) {
    f[n++] = c;
    c = strchr(c, ',');
    if (c) *c++ = 0;
  }
  bool gsa = !strcmp(line + 3, "GSA");
  if (!gsa) gsaInRow = 0;
  if (!strcmp(line + 3, "GSV")) {
    char sys = satSystem(line + 1);
    for (int i = 4; i + 3 < n; i += 4) {
      int id = atoi(f[i]);
      if (id <= 0 || id > 255) continue;
      Sat *sat = findSat(sys, id, true);
      if (!sat) continue;
      sat->elevation = atoi(f[i + 1]); sat->azimuth = atoi(f[i + 2]); sat->signal = atoi(f[i + 3]);
      sat->seenAt = millis();
    }
  } else if (gsa && n >= 18) {
    char sys = satSystem(line + 1);
    if (sys == '?') {
      int id = n > 18 ? atoi(f[18]) : 0;
      if (id == 0) id = gsaInRow == 0 ? 1 : 4;     // these modules list GPS first, then BeiDou
      sys = id == 1 ? 'G' : id == 2 ? 'R' : id == 3 ? 'E' : id == 4 ? 'B' : '?';
    }
    gsaInRow++;
    for (int i = 3; i < 15; i++) {
      Sat *sat = atoi(f[i]) > 0 ? findSat(sys, atoi(f[i]), false) : nullptr;
      if (sat) sat->usedAt = millis();
    }
  }
}

void readSatChar(char c) {
  static char line[100];
  static size_t len = 0;
  if (c == '$') len = 0;
  if (c == '\r' || c == '\n') {
    line[len] = 0;
    if (len) parseSatLine(line);
    len = 0;
  } else if (len < sizeof(line) - 1) line[len++] = c;
}

bool satUsed(const Sat &a) { return a.usedAt && millis() - a.usedAt < 3000; }

// Drops satellites that left the list, then sorts strongest first.
void tidySats() {
  int keep = 0;
  for (int i = 0; i < satCount; i++)
    if (millis() - satList[i].seenAt < 5000) satList[keep++] = satList[i];
  satCount = keep;
  for (int i = 1; i < satCount; i++)
    for (int j = i; j > 0 && satList[j].signal > satList[j - 1].signal; j--) {
      Sat t = satList[j]; satList[j] = satList[j - 1]; satList[j - 1] = t;
    }
}

int satsHeard() {
  int n = 0;
  for (int i = 0; i < satCount; i++) n += satList[i].signal > 0;
  return n;
}

int satsUsed() {
  int n = 0;
  for (int i = 0; i < satCount; i++) n += satUsed(satList[i]);
  return n;
}

// ---------- GPS SETUP ----------
// The module starts at 9600 baud and one update a second. This moves it to 115200 baud and five.
// It forgets that when it loses power but not when only the ESP32 restarts, so look for it at both speeds.
uint32_t gpsBaud = 0, gpsReadings = 0;
float gpsRate = 0;
int gpsRetries = 0;

void gpsCommand(const char *body) {
  uint8_t sum = 0;
  for (const char *c = body; *c; c++) sum ^= *c;
  char line[72];
  snprintf(line, sizeof(line), "$%s*%02X\r\n", body, sum);
  Serial1.print(line);
  Serial1.flush();
  delay(60);
}

// Listens for one sentence with a correct checksum.
bool gpsHeardAt(uint32_t baud) {
  Serial1.updateBaudRate(baud);
  while (Serial1.available()) Serial1.read();
  uint32_t start = millis();
  uint8_t sum = 0, given = 0;
  int stage = 0;                                     // 0 waiting for $, 1 in the text, 2 and 3 checksum digits
  while (millis() - start < 1300) {
    if (!Serial1.available()) { delay(1); continue; }
    char c = Serial1.read();
    if (c == '$') { stage = 1; sum = 0; given = 0; }
    else if (stage == 1 && c == '*') stage = 2;
    else if (stage == 1) { if (c < 32 || c > 126) stage = 0; else sum ^= c; }
    else if (stage >= 2) {
      int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
      if (digit < 0) { stage = 0; continue; }
      given = given * 16 + digit;
      if (++stage == 4) { if (given == sum) return true; stage = 0; }
    }
  }
  return false;
}

void setupGps(int rounds) {
  gpsBaud = 0;
  for (int i = 0; i < rounds && !gpsBaud; i++)
    for (uint32_t baud : {9600, 115200})
      if (!gpsBaud && gpsHeardAt(baud)) gpsBaud = baud;
  if (!gpsBaud) { Serial1.updateBaudRate(9600); return; }
  if (gpsBaud == 9600) {
    gpsCommand("PCAS01,5");                          // 115200 baud
    if (gpsHeardAt(115200)) gpsBaud = 115200;
    else Serial1.updateBaudRate(9600);               // it didn't listen, carry on as before
  }
  gpsCommand("PCAS03,1,0,5,5,1,0,0,0,0,0,,,0,0");    // position and speed every time, satellite lists every 5th
  gpsCommand(gpsBaud == 115200 ? "PCAS02,200" : "PCAS02,500");   // 5 a second, or 2 if the baud rate is stuck
}

// Measures the real update rate, and looks for the GPS again if it goes quiet.
void watchGps() {
  static uint32_t lastGood = 0, goodAt = 0, rateAt = 0, rateCount = 0;
  uint32_t now = millis();
  if (now - rateAt >= 5000) {
    gpsRate = (gpsReadings - rateCount) * 1000.0f / (now - rateAt);
    rateAt = now; rateCount = gpsReadings;
  }
  if (gps.passedChecksum() != lastGood) { lastGood = gps.passedChecksum(); goodAt = now; gpsRetries = 0; }
  if (now - goodAt >= 15000 && gpsRetries < 5) { gpsRetries++; goodAt = now; setupGps(1); }
}

// ---------- LOGIC ----------
bool haveFix() { return gps.location.isValid() && gps.location.age() < 3000; }

// Indoors or under cover the GPS guesses from faint, bounced signals, and can claim 20 km/h on a couch.
bool gpsWeak() {
  int strong = 0;
  for (int i = 0; i < satCount; i++) strong += satUsed(satList[i]) && satList[i].signal >= 28;
  return gps.hdop.hdop() > 2.5 || gps.satellites.value() < 6 || strong < 4;
}

// Standing still, a GPS still reports a few km/h of jitter, about the same as walking. What tells them
// apart is the position: jitter wobbles on the spot, walking covers ground. So this also looks at how
// far you really got over the last 3 to 4 seconds. Works at any GPS update rate.
bool reallyMoving = false;
float shownKmh = 0;
void updateSpeed(float kmh, double lat, double lon, float hdop, bool weak) {
  static double pastLat[4], pastLon[4], pastPath[4], path = 0;              // one position per second
  static int count = 0, fast = 0;
  static uint32_t lastAt = 0, savedAt = 0, fastSince = 0, slowAt = 0, stillFrom = 0;
  uint32_t now = millis();
  float dt = (now - lastAt) / 1000.0f;
  if (dt > 3) { count = 0; fast = 0; path = 0; dt = 0; stillFrom = slowAt = now; }   // the signal was gone, start over
  lastAt = now;
  path += kmh / 3.6 * dt;                            // how far the speed readings say you went
  bool full = count >= 4;
  double claimed = full ? path - pastPath[count % 4] : 0;
  double covered = full ? TinyGPSPlus::distanceBetween(pastLat[count % 4], pastLon[count % 4], lat, lon) : 0;
  if (count == 0 || now - savedAt >= 950) {
    pastLat[count % 4] = lat; pastLon[count % 4] = lon; pastPath[count % 4] = path;
    count = count >= 100 ? 41 : count + 1;           // keeps counting without ever overflowing
    savedAt = now;
  }
  if (kmh < 5) fast = 0;
  else if (fast++ == 0) fastSince = now;
  if (kmh < 2.5) slowAt = now;
  // Speed and position have to tell the same story
  bool agree = full && covered >= 3 && covered >= claimed * 0.5 && covered <= claimed * 1.8 + 2;
  bool starting = weak ? agree && now - slowAt >= 5000
                       : (fast >= 2 && now - fastSince >= 800) || (agree && kmh >= 2 && hdop <= 3);
  if (!(kmh < 1 || (kmh < 3 && (weak || covered < 2.5)))) stillFrom = now;

  if (!reallyMoving && starting) { reallyMoving = true; shownKmh = kmh; stillFrom = now; }
  else if (reallyMoving && now - stillFrom >= 2000) reallyMoving = false;
  // At low speed the readings jump around, so average about a second. Riding speed is shown as it comes.
  shownKmh = kmh >= 15 || kmh < 1 ? kmh : shownKmh + (kmh - shownKmh) * (1 - expf(-dt / 1.2f));
}
float speedKmh() {
  return reallyMoving && haveFix() && gps.speed.isValid() && gps.speed.age() < 3000 ? shownKmh : 0;
}
RideState myState() { return helpOn ? HELP : (manualStop || autoStop) ? STOPPED : RIDING; }

// Fires once per press, after the button has been held for holdMs.
bool pressed(Button &b, uint32_t holdMs) {
  bool now = digitalRead(b.pin) == LOW;
  if (!now) { b.down = b.fired = false; return false; }
  if (!b.down) { b.down = true; b.since = millis(); }
  if (b.fired || millis() - b.since < holdMs) return false;
  return b.fired = true;
}

// Tells a quick tap from a hold. Taps count when you let go.
Press tapOrHold(Button &b, uint32_t holdMs) {
  bool now = digitalRead(b.pin) == LOW;
  if (now && !b.down) { b.down = true; b.fired = false; b.since = millis(); }
  else if (now && !b.fired && millis() - b.since >= holdMs) { b.fired = true; return HOLD; }
  else if (!now && b.down) {
    b.down = false;
    if (!b.fired && millis() - b.since >= 40) return TAP;
  }
  return NONE;
}

// Keeps names short and safe to show on the screen and the phone page.
void cleanName(char *n) {
  for (char *c = n; *c; c++)
    if (*c < 32 || *c > 126 || *c == '"' || *c == '\\') *c = '?';
}

void updateHeading() {
  if (speedKmh() > 2.5 && gps.course.isValid()) { heading = gps.course.deg(); headingKnown = true; }
}

void onNewFix() {
  if (!haveFix() || !gps.hdop.isValid() || gps.hdop.hdop() > 5) return;
  double lat = gps.location.lat(), lon = gps.location.lng();
  float v = speedKmh();
  if (!homeSet && gps.hdop.hdop() < 3) { homeLat = lat; homeLon = lon; homeSet = true; }
  if (v > topKmh && !gpsWeak()) topKmh = v;
  if (!tripAnchor) { lastLat = lat; lastLon = lon; tripAnchor = true; }
  double step = TinyGPSPlus::distanceBetween(lastLat, lastLon, lat, lon);
  if (v > 0 && step >= 8) { tripM += step; lastLat = lat; lastLon = lon; }
}

void updateStopped() {
  float v = speedKmh();
  if (!haveFix() || v >= STOP_KMH) stillSince = millis();
  if (v > MOVING_KMH) { manualStop = false; autoStop = false; }   // HELP never clears by itself
  else if (millis() - stillSince >= AUTO_STOP_MS) autoStop = true;
}

Buddy getBuddy() {
  Buddy b;
  portENTER_CRITICAL(&mux);
  b.p = rxPacket; b.any = rxAny; b.age = millis() - rxAt;
  portEXIT_CRITICAL(&mux);
  b.lost = b.any && b.age > BUDDY_LOST_MS;
  b.hasPos = b.any && b.p.hasFix;
  b.lat = b.p.latE7 / 1e7; b.lon = b.p.lonE7 / 1e7;
  return b;
}

// Buddy's trouble wins, then your own state.
uint32_t offHeld();

Banner getBanner(const Buddy &b) {
  Banner n = {"", TFT_RED, TFT_WHITE, "#d00", "#fff"};
  size_t z = sizeof(n.text);
  if (b.any && b.p.state == HELP) snprintf(n.text, z, "%s NEEDS HELP%s", b.p.name, b.lost ? " (signal lost)" : "");
  else if (offHeld()) snprintf(n.text, z, "Keep holding to turn off");
  else if (helpOn) snprintf(n.text, z, "SENDING HELP");
  else if (!radioOk) snprintf(n.text, z, "Radio failed");
  else if (showBatteryWarning()) {
    snprintf(n.text, z, "Battery low: %d%%", batteryPercent());
    n.bg = TFT_ORANGE; n.fg = TFT_BLACK; n.webBg = "#fa0"; n.webFg = "#000";
  } else if (millis() - lastUsed >= AUTO_OFF_MS - AUTO_OFF_WARN_MS) {
    snprintf(n.text, z, "Turning off soon: tap a button");
    n.bg = TFT_ORANGE; n.fg = TFT_BLACK; n.webBg = "#fa0"; n.webFg = "#000";
  } else if (pairing && !pairTail) {
    snprintf(n.text, z, "Pairing: do the same on the other");
    n.bg = TFT_BLUE; n.webBg = "#06c";
  } else if (pairedAt && millis() - pairedAt < 5000) {
    snprintf(n.text, z, "Paired!");
    n.bg = TFT_DARKGREEN; n.webBg = "#060";
  } else if (!paired) {
    snprintf(n.text, z, "Not paired: use the phone page");
    n.bg = TFT_DARKGREY; n.webBg = "#555";
  }
  else if (!b.any) {
    snprintf(n.text, z, "Waiting for Rider 2");
    n.bg = TFT_DARKGREY; n.webBg = "#555";
  } else if (b.lost) {
    if (b.age < 60000) snprintf(n.text, z, "%s: signal lost", b.p.name);
    else snprintf(n.text, z, "%s: lost %lu min ago", b.p.name, (unsigned long)(b.age / 60000));
    n.bg = TFT_ORANGE; n.fg = TFT_BLACK; n.webBg = "#fa0"; n.webFg = "#000";
  } else if (b.p.state == STOPPED) {
    snprintf(n.text, z, "%s stopped", b.p.name);
    n.bg = TFT_YELLOW; n.fg = TFT_BLACK; n.webBg = "#ff0"; n.webFg = "#000";
  } else {
    snprintf(n.text, z, "%s: %d km/h", b.p.name, b.p.kmh10 / 10);
    n.bg = TFT_DARKGREEN; n.webBg = "#060";
  }
  return n;
}

// ---------- RADIO ----------
void onReceive(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len == (int)sizeof(PairPacket)) {
    PairPacket q;
    memcpy(&q, data, sizeof(q));
    if (q.magic != MAGIC) return;
    portENTER_CRITICAL(&mux);
    if (!rxPairNew) { rxPair = q; memcpy(rxPairMac, info->src_addr, 6); rxPairNew = true; }
    portEXIT_CRITICAL(&mux);
    return;
  }
  Packet p;
  if (len != (int)sizeof(p)) return;
  memcpy(&p, data, sizeof(p));
  if (p.magic != MAGIC || p.state > HELP) return;
  p.name[sizeof(p.name) - 1] = 0;
  cleanName(p.name);
  if (!p.name[0]) strcpy(p.name, "Rider 2");       // they haven't set a name
  portENTER_CRITICAL(&mux);
  if (paired && !memcmp(info->src_addr, buddyMac, 6)) {   // only our own buddy
    rxPacket = p; rxAt = millis(); rxAny = true; rxCount++;
    if (info->rx_ctrl) buddyRssi = info->rx_ctrl->rssi;
  }
  portEXIT_CRITICAL(&mux);
}

void sendPacket() {
  if (!radioOk) return;
  Packet p = {};
  p.magic = MAGIC; p.state = myState(); p.hasFix = haveFix();
  strncpy(p.name, myName, sizeof(p.name) - 1);
  if (p.hasFix) {
    p.latE7 = (int32_t)lround(gps.location.lat() * 1e7);
    p.lonE7 = (int32_t)lround(gps.location.lng() * 1e7);
  }
  p.kmh10 = (uint16_t)(speedKmh() * 10);
  if (esp_now_send(BROADCAST, (const uint8_t *)&p, sizeof(p)) == ESP_OK) packetsSent++;
}

// ---------- PAIRING ----------
void startPairing() {
  portENTER_CRITICAL(&mux);
  rxPairNew = false;
  portEXIT_CRITICAL(&mux);
  pairing = true; pairHeard = false; pairTail = 0;
  pairUntil = millis() + PAIR_MS; pairSend = millis();
}

void sendPair() {
  PairPacket q = {};
  q.magic = MAGIC;
  if (pairHeard) memcpy(q.heard, pairMac, 6);
  strncpy(q.name, myName, sizeof(q.name) - 1);
  esp_now_send(BROADCAST, (const uint8_t *)&q, sizeof(q));
}

void finishPairing() {
  portENTER_CRITICAL(&mux);
  memcpy(buddyMac, pairMac, 6);
  paired = true; rxAny = false; rxCount = 0;
  portEXIT_CRITICAL(&mux);
  prefs.putBytes("buddy", pairMac, 6);
  pairedAt = millis();
  pairTail = millis() + 5000;             // keep answering a little so the other side finishes too
}

void updatePairing() {
  if (!pairing) return;
  uint32_t now = millis();
  PairPacket q; uint8_t from[6]; bool got;
  portENTER_CRITICAL(&mux);
  got = rxPairNew; rxPairNew = false;
  q = rxPair; memcpy(from, rxPairMac, 6);
  portEXIT_CRITICAL(&mux);
  static const uint8_t nobody[6] = {};
  if (got) {
    bool aimedAtMe = !memcmp(q.heard, myMac, 6), aimedAtNobody = !memcmp(q.heard, nobody, 6);
    if (!pairHeard && (aimedAtMe || aimedAtNobody)) { pairHeard = true; memcpy(pairMac, from, 6); }
    if (pairHeard && !pairTail && !memcmp(from, pairMac, 6)) {
      if (aimedAtMe) finishPairing();
      else if (!aimedAtNobody) pairHeard = false;       // they picked someone else, keep looking
    }
  }
  if ((int32_t)(now - pairSend) >= 0) { sendPair(); pairSend = now + 200 + random(150); }
  if ((int32_t)(now - (pairTail ? pairTail : pairUntil)) >= 0) pairing = false;
}

bool startRadio() {
  if (PHONE_VIEW) {
    char ssid[32];
    snprintf(ssid, sizeof(ssid), "TrailDash-%s", boardId);
    WiFi.mode(WIFI_AP_STA);
    if (!WiFi.softAP(ssid, PHONE_PASSWORD, RADIO_CHANNEL)) Serial.println("Phone Wi-Fi failed to start");
  } else WiFi.mode(WIFI_STA);
  esp_wifi_set_ps(WIFI_PS_NONE);
  esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G | WIFI_PROTOCOL_11N | WIFI_PROTOCOL_LR);
  esp_wifi_set_channel(RADIO_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_wifi_set_max_tx_power(TX_POWER) != ESP_OK) Serial.println("Could not set radio power");
  if (esp_now_init() != ESP_OK) return false;
  esp_now_register_recv_cb(onReceive);
  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, BROADCAST, 6);
  peer.channel = RADIO_CHANNEL;
  peer.ifidx = WIFI_IF_STA;
  if (esp_now_add_peer(&peer) != ESP_OK) return false;
  esp_now_rate_config_t rate = {};
  rate.phymode = WIFI_PHY_MODE_LR;                 // long range mode
  rate.rate = WIFI_PHY_RATE_LORA_250K;
  if (esp_now_set_peer_rate_config(BROADCAST, &rate) != ESP_OK)
    Serial.println("Long range mode refused, using normal range");
  return true;
}

// ---------- SCREEN ----------
void formatDistance(char *out, size_t n, double m) {
  if (m < 1000) snprintf(out, n, "%d m", (int)m);
  else snprintf(out, n, "%.1f km", m / 1000);
}

// Screen layout, 480 x 320: compass on top, speed on the left, GPS view on the right, status line below.
const int COMPASS_H = 84, STATUS_Y = 290;
const int VIEW_W = 240, VIEW_H = STATUS_Y - COMPASS_H;

// A curved strip that turns with you. The ESP32 has no compass chip, so this is your direction of travel.
void drawCompass() {
  const float CX = 240, CY = 820, R = 800, SQUEEZE = 0.3f;   // a big circle whose top edge crosses the screen
  uint16_t line = headingKnown ? TFT_WHITE : TFT_DARKGREY;
  static const char *NAMES[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  compass.fillScreen(TFT_BLACK);
  compass.setTextDatum(textdatum_t::middle_center);
  for (int d = 0; d < 360; d += 15) {
    float off = d - shownHeading;
    while (off > 180) off -= 360;
    while (off < -180) off += 360;
    if (fabsf(off) > 66) continue;
    float a = off * SQUEEZE * DEG_TO_RAD, sx = sinf(a), cy = cosf(a);
    bool named = d % 45 == 0;
    float in = R - (named ? 16 : 9);
    compass.drawWideLine(CX + R * sx, CY - R * cy, CX + in * sx, CY - in * cy, named ? 1.5f : 0.7f, line);
    if (!named) continue;
    compass.setTextColor(d == 0 && headingKnown ? (uint16_t)TFT_RED : line);
    compass.drawString(NAMES[d / 45], (int)(CX + (R - 30) * sx), (int)(CY - (R - 30) * cy), &fonts::Font4);
  }
  compass.fillTriangle(232, 2, 248, 2, 240, 16, headingKnown ? TFT_ORANGE : TFT_DARKGREY);
  compass.pushSprite(0, 0);
}

// Moves the strip a step towards the real heading, the short way round.
void glideCompass() {
  float gap = heading - shownHeading;
  while (gap > 180) gap -= 360;
  while (gap < -180) gap += 360;
  shownHeading += gap * 0.25f;
  if (shownHeading < 0) shownHeading += 360;
  if (shownHeading >= 360) shownHeading -= 360;
}

void drawBanner(const Banner &n) {
  static Banner old = {"", 1, 1, "", ""};
  if (!strcmp(old.text, n.text) && old.bg == n.bg) return;
  old = n;
  tft.fillRect(0, STATUS_Y, 480, 320 - STATUS_Y, n.bg);
  tft.setTextColor(n.fg, n.bg);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextPadding(0);
  tft.drawString(n.text, 240, STATUS_Y + 16, &fonts::Font4);
}

void drawSpeed() {
  char t[8];
  if (haveFix()) snprintf(t, sizeof(t), "%d", (int)lroundf(speedKmh())); else strcpy(t, "--");
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextPadding(230);
  tft.setTextSize(2);
  tft.drawString(t, 118, 176, &fonts::Font7);
  tft.setTextSize(1);
  tft.drawString("km/h", 118, 254, &fonts::Font4);
  if (batteryKnown()) {
    snprintf(t, sizeof(t), "%d%%", batteryPercent());
    tft.setTextColor(batteryLow() ? TFT_ORANGE : TFT_WHITE, TFT_BLACK);
    tft.setTextDatum(textdatum_t::middle_left);
    tft.setTextPadding(60);
    tft.drawString(t, 8, 274, &fonts::Font4);
  }
}

// ---------- SMALL OLED ----------
void startOled() {
  Wire.begin(OLED_SDA, OLED_SCL);
  for (uint8_t address : {0x3C, 0x3D}) {          // the two addresses these screens use
    Wire.beginTransmission(address);
    if (Wire.endTransmission() != 0) continue;
    oled.setI2CAddress(address * 2);
    oled.setBusClock(400000);
    oledOk = oled.begin();
    return;
  }
}

void oledCentre(const char *text, int y, const uint8_t *font) {
  oled.setFont(font);
  oled.drawStr((128 - oled.getStrWidth(text)) / 2, y, text);
}

// Five blocks, "done" of them filled in.
void oledBar(int done) {
  for (int i = 0; i < 5; i++) {
    if (i < done) oled.drawBox(4 + i * 25, 36, 20, 10);
    else oled.drawFrame(4 + i * 25, 36, 20, 10);
  }
}

void oledStartStep(int step, const char *what) {
  if (!oledOk) return;
  oled.clearBuffer();
  oledCentre(step < 5 ? "Powering on" : "Welcome", 24, u8g2_font_helvB14_tr);
  oledBar(step);
  oledCentre(what, 61, u8g2_font_helvR08_tr);
  oled.sendBuffer();
  delay(150);                                      // long enough to see
}

// How long BOOT has been held towards switching off, 0 if it's just a tap so far.
uint32_t offHeld() {
  if (!bootBtn.down || bootBtn.fired) return 0;
  uint32_t held = millis() - bootBtn.since;
  return held >= 500 ? held : 0;
}

void oledStatus(const Buddy &b, bool fix, int sats) {
  char t[48];
  bool phone = PHONE_VIEW && WiFi.softAPgetStationNum() > 0;
  oled.setFont(u8g2_font_helvR08_tr);
  if (PHONE_VIEW) {
    snprintf(t, sizeof(t), "Wi-Fi: TrailDash-%s", boardId);
    oled.drawStr(0, 10, t);
    if (phone) strcpy(t, "Open 192.168.4.1"); else snprintf(t, sizeof(t), "Password: %s", PHONE_PASSWORD);
    oled.drawStr(0, 23, t);
    oled.drawStr(0, 36, phone ? "Phone: yes" : "Phone: no");
  } else oled.drawStr(0, 23, "Phone view is off");
  if (batteryKnown()) {
    snprintf(t, sizeof(t), "Batt %d%%", batteryPercent());
    oled.drawStr(127 - oled.getStrWidth(t), 36, t);
  }
  if (fix) snprintf(t, sizeof(t), "GPS: locked, %d sats", sats);
  else if (gps.charsProcessed() < 10) strcpy(t, "GPS: no data");
  else snprintf(t, sizeof(t), "GPS: searching, sees %d", satsHeard());
  oled.drawStr(0, 49, t);
  snprintf(t, sizeof(t), "%s: %s", b.any ? b.p.name : "Rider 2",
           !paired ? "not paired" : !b.any ? "waiting" : b.lost ? "signal lost" : "connected");
  oled.drawStr(0, 62, t);
}

// Dark while riding, unless you ask for it or Rider 2 needs help.
bool oledShouldBeDark(const Buddy &b) {
  float v = speedKmh();
  if (v >= OLED_OFF_KMH) oledRiding = true;
  else if (v < OLED_ON_KMH) oledRiding = false;
  bool peek = (int32_t)(oledPeekUntil - millis()) > 0;
  return oledRiding && oledPage != 5 && oledPage != 6 && !peek && !statsOpen && !offHeld() && !(b.any && b.p.state == HELP);
}

// ---------- HIDDEN STATS ----------
const int STATS_PAGES = 9;
int statsRow = 0;

void statsLine(const char *label, const char *format, ...) {
  char value[28];
  va_list args;
  va_start(args, format);
  vsnprintf(value, sizeof(value), format, args);
  va_end(args);
  int y = 19 + 11 * statsRow++;
  oled.drawStr(0, y, label);
  oled.drawStr(128 - oled.getStrWidth(value), y, value);
}

// Storage in the unit that reads best.
void formatBytes(char *out, size_t n, uint64_t bytes) {
  if (bytes >= 1000000000ULL) snprintf(out, n, "%.1f GB", bytes / 1e9);
  else if (bytes >= 1000000ULL) snprintf(out, n, "%.1f MB", bytes / 1e6);
  else snprintf(out, n, "%d kB", (int)(bytes / 1000));
}

const char *resetReason() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "froze";
    case ESP_RST_BROWNOUT: return "low voltage";
    case ESP_RST_DEEPSLEEP: return "BOOT button";
    default: return "other";
  }
}

void drawStats(const Buddy &b) {
  static const char *TITLES[STATS_PAGES] = {"Battery", "GPS", "GPS data", "Position", "Radio", "Rider 2", "TF card", "Chip", "System"};
  char a[20];
  statsRow = 0;
  oled.setFont(u8g2_font_helvR08_tr);
  snprintf(a, sizeof(a), "%d/%d", statsPage + 1, STATS_PAGES);
  oled.drawStr(0, 8, TITLES[statsPage]);
  oled.drawStr(128 - oled.getStrWidth(a), 8, a);
  oled.drawHLine(0, 10, 128);
  if (statsPage == 0) {
    if (batteryKnown()) {
      statsLine("Voltage", "%.3f V", batteryV);
      statsLine("Charge", "%d%%", batteryPercent());
    } else { statsLine("Voltage", "not wired"); statsLine("Charge", "--"); }
    statsLine("Pin reads", "%d mV", (int)analogReadMilliVolts(BATTERY_PIN));
    statsLine("Warns / off", "%.1f / %.1f V", BATTERY_LOW_V, BATTERY_EMPTY_V);
    statsLine("Chip temp", "%.0f C", temperatureRead());
  } else if (statsPage == 1) {
    statsLine("Lock", "%s, %s", haveFix() ? "yes" : "no", gpsWeak() ? "weak" : "good");
    statsLine("Using / hears", "%d / %d", satsUsed(), satsHeard());
    statsLine("Best signal", "%d dB", satCount ? satList[0].signal : 0);
    statsLine("HDOP", "%.1f", gps.hdop.hdop());
    statsLine("Updates", "%.1f /s", gpsRate);
  } else if (statsPage == 2) {
    statsLine("Baud", "%lu", (unsigned long)gpsBaud);
    statsLine("Raw speed", "%.1f km/h", gps.speed.isValid() ? gps.speed.kmph() : 0.0);
    statsLine("Heading", headingKnown ? "%d deg" : "--", (int)heading);
    statsLine("Characters", "%lu", (unsigned long)gps.charsProcessed());
    statsLine("Bad lines", "%lu", (unsigned long)gps.failedChecksum());
  } else if (statsPage == 3) {
    bool ok = gps.location.isValid();
    statsLine("Lat", ok ? "%.6f" : "--", gps.location.lat());
    statsLine("Lon", ok ? "%.6f" : "--", gps.location.lng());
    statsLine("Altitude", gps.altitude.isValid() ? "%d m" : "--", (int)gps.altitude.meters());
    statsLine("UTC time", gps.time.isValid() ? "%02d:%02d:%02d" : "--", gps.time.hour(), gps.time.minute(), gps.time.second());
    statsLine("Trip / top", "%.1f km / %d", tripM / 1000, (int)lroundf(topKmh));
  } else if (statsPage == 4) {
    int8_t power = 0;
    esp_wifi_get_max_tx_power(&power);
    wifi_sta_list_t phones = {};
    if (PHONE_VIEW) esp_wifi_ap_get_sta_list(&phones);
    statsLine("Power", "%.0f dBm, %d mW", power / 4.0, (int)lround(pow(10, power / 40.0)));
    statsLine("Channel", "%d", RADIO_CHANNEL);
    statsLine("Phones", "%d", phones.num);
    statsLine("Phone signal", phones.num ? "%d dBm" : "--", phones.num ? phones.sta[0].rssi : 0);
    statsLine("ID", "%02X%02X%02X%02X%02X%02X", myMac[0], myMac[1], myMac[2], myMac[3], myMac[4], myMac[5]);
  } else if (statsPage == 5) {
    portENTER_CRITICAL(&mux);
    int rssi = buddyRssi;
    portEXIT_CRITICAL(&mux);
    statsLine("Link", "%s", !paired ? "not paired" : !b.any ? "waiting" : b.lost ? "lost" : "connected");
    statsLine("Signal", b.any ? "%d dBm" : "--", rssi);
    statsLine("Got / sent", "%lu / %lu", (unsigned long)rxCount, (unsigned long)packetsSent);
    statsLine("Last packet", b.any ? "%.1f s ago" : "--", b.age / 1000.0);
    if (b.hasPos && haveFix()) formatDistance(a, sizeof(a), TinyGPSPlus::distanceBetween(gps.location.lat(), gps.location.lng(), b.lat, b.lon));
    else strcpy(a, "--");
    statsLine("Distance", "%s", a);
  } else if (statsPage == 6) {
    static bool counted = false;
    static uint64_t total = 0, used = 0;
    if (!sdOk) { statsLine("Card", "not found"); statsLine("Map memory", mapMem ? "OK" : "PSRAM off"); return; }
    if (!counted) {                                  // slow on big cards, so only once
      oledCentre("Counting...", 40, u8g2_font_helvR08_tr);
      oled.sendBuffer();
      total = SD.totalBytes(); used = SD.usedBytes();
      counted = true;
      return;
    }
    uint8_t type = SD.cardType();
    int tiles = 0;
    for (int i = 0; i < 9; i++) tiles += tileInfo[i].found;
    statsLine("Card", "%s", type == CARD_SDHC ? "SDHC" : type == CARD_SD ? "SD" : type == CARD_MMC ? "MMC" : "unknown");
    formatBytes(a, sizeof(a), total); statsLine("Size", "%s", a);
    formatBytes(a, sizeof(a), used); statsLine("Used", "%s", a);
    formatBytes(a, sizeof(a), total - used); statsLine("Free", "%s", a);
    statsLine("Map tiles", "%d of 9 loaded", tiles);
  } else if (statsPage == 7) {
    static uint32_t sketch = ESP.getSketchSize();     // reads the whole app, so only once
    statsLine("Clock", "%d MHz", (int)ESP.getCpuFreqMHz());
    statsLine("RAM free", "%d of %d kB", (int)(ESP.getFreeHeap() / 1024), (int)(ESP.getHeapSize() / 1024));
    if (ESP.getPsramSize()) statsLine("PSRAM free", "%.1f of %d MB", ESP.getFreePsram() / 1048576.0, (int)lround(ESP.getPsramSize() / 1048576.0));
    else statsLine("PSRAM", "off");
    statsLine("App size", "%.2f MB", sketch / 1048576.0);
    statsLine("Loops", "%lu /s", (unsigned long)loopsPerSecond);
  } else {
    uint32_t up = millis() / 1000, idle = millis() - lastUsed;
    uint32_t left = idle < AUTO_OFF_MS ? (AUTO_OFF_MS - idle) / 1000 : 0;
    statsLine("Version", "%s", VERSION);
    statsLine("Running for", "%lu:%02lu:%02lu", (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60), (unsigned long)(up % 60));
    statsLine("Started by", "%s", resetReason());
    statsLine("Auto-off in", "%lu:%02lu", (unsigned long)(left / 60), (unsigned long)(left % 60));
    statsLine("Built", "%s", __DATE__);
  }
}


// ---------- GPS-CENTRED, HEADING-UP OLED ROAD MAP ----------
// The build generates oled_roads.h from OpenStreetMap road geometry.
// Coordinates cover the Gilmour / Hastings area and the Belleville-Hamilton corridor.
void drawOledRoadMap(bool fix, const char *speed) {
  char label[32];
  oled.setFont(u8g2_font_helvR08_tr);
  snprintf(label, sizeof(label), "ROAD MAP  %s", fix ? speed : "--");
  oled.drawStr(0, 8, label);
  if (!fix) {
    oledCentre("Waiting for GPS", 35, u8g2_font_helvB10_tr);
    oledCentre("Map needs a fix", 52, u8g2_font_helvR08_tr);
    return;
  }

  const double lat0 = gps.location.lat();
  const double lon0 = gps.location.lng();
  const double cosLat = cos(lat0 * DEG_TO_RAD);
  // Broad local window: about 98 km wide by 41 km high.
  const double pixelsPerMetre = 1.25 / 1000.0;
  const double h = headingKnown ? heading * DEG_TO_RAD : 0.0;
  const double sh = sin(h), ch = cos(h);

  // Draw minor roads first so primary roads remain visible over them.
  for (int roadClass = 5; roadClass >= 0; --roadClass) {
    for (uint32_t r = 0; r < OLED_ROAD_SEGMENT_COUNT; ++r) {
      const OledRoadSegment &road = OLED_ROAD_SEGMENTS[r];
      if (road.roadClass != roadClass || road.count < 2) continue;
      int lastX = 0, lastY = 0;
      bool haveLast = false;
      for (uint32_t i = 0; i < road.count; ++i) {
        const OledRoadPoint &p = OLED_ROAD_POINTS[road.first + i];
        const double lat = p.latE7 / 10000000.0;
        const double lon = p.lonE7 / 10000000.0;
        const double east = (lon - lon0) * 111320.0 * cosLat;
        const double north = (lat - lat0) * 111320.0;
        // Rotate the world by negative GPS course: direction of travel stays up.
        const int x = 64 + (int)lround((east * ch - north * sh) * pixelsPerMetre);
        const int y = 38 - (int)lround((east * sh + north * ch) * pixelsPerMetre);
        if (haveLast) {
          // Cheap reject for segments completely outside the display.
          if (!((lastX < 0 && x < 0) || (lastX > 127 && x > 127) ||
                (lastY < 11 && y < 11) || (lastY > 63 && y > 63))) {
            oled.drawLine(lastX, lastY, x, y);
            if (roadClass <= 1) oled.drawLine(lastX, lastY + 1, x, y + 1);
          }
        }
        lastX = x; lastY = y; haveLast = true;
      }
    }
  }

  // Fixed centre marker; GPS course is used only when the heading is trustworthy.
  const int cx = 64, cy = 38;
  if (headingKnown) {
    oled.drawLine(cx, cy - 11, cx - 5, cy + 5);
    oled.drawLine(cx, cy - 11, cx + 5, cy + 5);
    oled.drawLine(cx - 5, cy + 5, cx + 5, cy + 5);
    oled.drawDisc(cx, cy, 2);
  } else {
    oled.drawCircle(cx, cy, 4);
    oled.drawDisc(cx, cy, 1);
  }
  // Compass rose: cardinal reference labels rotate with the heading-up map.
  // The rider marker remains fixed at centre and points toward the top of the display.
  const char *cardinals[4] = {"N", "E", "S", "W"};
  const double bearings[4] = {0.0, 90.0, 180.0, 270.0};
  oled.setFont(u8g2_font_5x7_tr);
  for (int i = 0; i < 4; ++i) {
    const double a = (bearings[i] - (headingKnown ? heading : 0.0)) * DEG_TO_RAD;
    const int lx = 64 + (int)lround(24.0 * sin(a));
    const int ly = 38 - (int)lround(24.0 * cos(a));
    oled.drawStr(lx - 2, ly + 2, cardinals[i]);
  }
  oled.drawFrame(0, 11, 128, 53);
}

void drawOled() {
  if (!oledOk || (int32_t)(welcomeUntil - millis()) > 0) return;
  static const char *NAMES[8] = {"N", "NE", "E", "SE", "S", "SW", "W", "NW"};
  const char *dir = headingKnown ? NAMES[(int)lroundf(heading / 45) % 8] : "--";
  bool fix = haveFix();
  int sats = (int)gps.satellites.value();
  char speed[8], t[24];
  if (fix) snprintf(speed, sizeof(speed), "%d", (int)lroundf(speedKmh())); else strcpy(speed, "--");
  tidySats();
  Buddy b = getBuddy();
  bool dark = oledShouldBeDark(b);
  if (dark != oledDark) { oledDark = dark; oled.setPowerSave(dark); }
  if (dark) return;
  oled.clearBuffer();
  if (offHeld()) {
    oledCentre("Powering off", 24, u8g2_font_helvB14_tr);
    oledBar(1 + (offHeld() - 500) * 5 / (OFF_HOLD_MS - 500));
    oledCentre("Let go to cancel", 61, u8g2_font_helvR08_tr);
  } else if (b.any && b.p.state == HELP) {         // more important than any page
    oledCentre(b.p.name, 26, u8g2_font_helvB14_tr);
    oledCentre("NEEDS HELP", 50, u8g2_font_helvB14_tr);
  } else if (statsOpen) {
    drawStats(b);
  } else if (showBatteryWarning()) {
    oledCentre("Battery low", 28, u8g2_font_helvB14_tr);
    snprintf(t, sizeof(t), "%d%% left", batteryPercent());
    oledCentre(t, 52, u8g2_font_helvR10_tr);
  } else if (millis() - lastUsed >= AUTO_OFF_MS - AUTO_OFF_WARN_MS) {
    oledCentre("Turning off", 28, u8g2_font_helvB14_tr);
    oledCentre("Tap BOOT to stay on", 50, u8g2_font_helvR08_tr);
  } else if (oledPage == 0) {
    oledStatus(b, fix, sats);
  } else if (oledPage == 6) {
    oled.setFont(u8g2_font_helvB10_tr);
    oled.drawStr(0, 11, "BATTERY REMAINING");
    drawLocalClockRight(11);
    if (batteryKnown()) {
      char value[20];
      snprintf(t, sizeof(t), "%d%%  %.2fV", batteryPercent(), batteryV);
      oled.setFont(u8g2_font_helvR08_tr);
      oled.drawStr(0, 25, t);
      formatHoursMinutes(value, sizeof(value), batteryMinutesRemaining(DASH_ACTIVE_MA));
      oled.setFont(u8g2_font_helvB12_tr);
      oled.drawStr(0, 43, value);
      oled.setFont(u8g2_font_5x7_tr);
      oled.drawStr(0, 51, "ESP + radio + OLED");
      formatHoursMinutes(value, sizeof(value), batteryMinutesRemaining(GPS_ONLY_MA));
      oled.setFont(u8g2_font_helvR08_tr);
      snprintf(t, sizeof(t), "GPS only: %s", value);
      oled.drawStr(0, 63, t);
    } else {
      oledCentre("Battery not wired", 38, u8g2_font_helvR10_tr);
    }
  } else if (oledPage == 2) {
    oledCentre(speed, 50, u8g2_font_logisoso50_tn);
    oledCentre("km/h", 63, u8g2_font_helvR08_tr);
  } else if (oledPage == 3) {
    oledCentre("Heading", 9, u8g2_font_helvR08_tr);
    oledCentre(dir, 41, u8g2_font_helvB24_tr);
    if (headingKnown) snprintf(t, sizeof(t), "%d degrees", (int)lroundf(heading) % 360);
    else strcpy(t, fix ? "Start moving" : "Waiting for GPS");
    oledCentre(t, 60, u8g2_font_helvR10_tr);
  } else if (oledPage == 5) {
    drawOledRoadMap(fix, speed);
  } else if (oledPage == 4) {
    // A bar per satellite, strongest first: solid = in use, outline = heard but not locked
    int heard = satsHeard();
    snprintf(t, sizeof(t), "Sees %d, using %d", heard, satsUsed());
    oled.setFont(u8g2_font_helvR08_tr);
    oled.drawStr(0, 9, t);
    if (heard == 0) oledCentre("No signals yet", 38, u8g2_font_helvR10_tr);
    oled.setFont(u8g2_font_4x6_tr);
    for (int i = 0; i < heard && i < 14; i++) {
      int h = constrain((int)satList[i].signal, 4, 50) * 42 / 50;
      if (satUsed(satList[i])) oled.drawBox(i * 9, 55 - h, 7, h);
      else oled.drawFrame(i * 9, 55 - h, 7, h);
      snprintf(t, sizeof(t), "%02d", satList[i].id % 100);
      oled.drawStr(i * 9, 63, t);
    }
  } else {
    oled.setFont(u8g2_font_logisoso32_tn);
    oled.drawStr(0, 40, speed);
    oled.setFont(u8g2_font_helvR10_tr);
    oled.drawStr(0, 60, "km/h");
    if (batteryKnown()) {
      snprintf(t, sizeof(t), "%d%%", batteryPercent());
      oled.setFont(u8g2_font_helvR08_tr);
      oled.drawStr(40, 60, t);
      oled.setFont(u8g2_font_helvR10_tr);
    }
    snprintf(t, sizeof(t), "%d sats", sats);
    oled.drawStr(76, 40, t);
    oled.drawStr(76, 60, fix ? "GPS OK" : "No fix");
    oled.setFont(u8g2_font_helvB14_tr);
    oled.drawStr(76, 20, dir);
  }
  oled.sendBuffer();
}

// ---------- MAP ----------
// Standard web map maths: position to pixels in a world 256 * 2^zoom pixels wide.
double mapX(double lon, int z) { return (lon + 180) / 360 * 256.0 * (1 << z); }
double mapY(double lat, int z) {
  double r = lat * DEG_TO_RAD;
  return (1 - log(tan(r) + 1 / cos(r)) / M_PI) / 2 * 256.0 * (1 << z);
}
int slotFor(int x, int y) { return (y % 3) * 3 + x % 3; }

void startMap() {
  sdSpi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
  sdOk = SD.begin(SD_CS_PIN, sdSpi, 20000000);
  mapMem = psramFound();
  if (!mapMem) return;
  for (int i = 0; i < 9; i++) {
    tileInfo[i] = {-1, 0, 0, false};
    tileImg[i].setColorDepth(16); tileImg[i].setPsram(true);
    mapMem = mapMem && tileImg[i].createSprite(256, 256) != nullptr;
  }
}

bool loadTile(int slot, int z, int x, int y) {
  char path[48];
  snprintf(path, sizeof(path), "/map/%d/%d/%d.jpg", z, x, y);
  tileInfo[slot] = {z, x, y, false};
  File f = SD.open(path);
  if (!f) return false;
  size_t n = f.size();
  uint8_t *buf = n > 0 && n < 300000 ? (uint8_t *)ps_malloc(n) : nullptr;
  if (buf) {
    if (f.read(buf, n) == n) tileInfo[slot].found = tileImg[slot].drawJpg(buf, n, 0, 0);
    free(buf);
  }
  f.close();
  return tileInfo[slot].found;
}

// Loads at most one tile per call, so buttons, GPS and radio never wait long.
void loadNextTile() {
  if (!sdOk || !mapMem || !haveFix()) return;
  int z = zoomedOut ? ZOOM_WIDE : ZOOM_CLOSE;
  int cx = (int)(mapX(gps.location.lng(), z) / 256), cy = (int)(mapY(gps.location.lat(), z) / 256);
  const int order[9] = {4, 3, 5, 1, 7, 0, 2, 6, 8};       // middle first
  for (int o : order) {
    int x = cx + o % 3 - 1, y = cy + o / 3 - 1, s = slotFor(x, y);
    if (tileInfo[s].z == z && tileInfo[s].x == x && tileInfo[s].y == y) continue;
    loadTile(s, z, x, y);
    return;
  }
}

// A dot at a position, held at the edge of the view if it is further away.
void mapDot(double dx, double dy, uint16_t color, const char *label) {
  const double MX = VIEW_W / 2 - 14, MY = VIEW_H / 2 - 14;
  double k = 1;
  if (fabs(dx) > MX) k = MX / fabs(dx);
  if (fabs(dy) * k > MY) k = MY / fabs(dy);
  int x = VIEW_W / 2 + (int)lround(dx * k), y = VIEW_H / 2 + (int)lround(dy * k);
  mapView.fillCircle(x, y, 9, TFT_BLACK);
  mapView.fillCircle(x, y, 7, color);
  if (!label[0]) return;
  bool right = x < VIEW_W / 2;
  mapView.setTextColor(TFT_WHITE, TFT_BLACK);
  mapView.setTextDatum(right ? textdatum_t::middle_left : textdatum_t::middle_right);
  mapView.drawString(label, right ? x + 13 : x - 13, y, &fonts::Font2);
}

// You in the middle, north up, with your buddy and start point around you.
// Shows the map underneath if there is one on the TF card, otherwise a plain dark view.
void drawGps(const Buddy &b) {
  const int CX = VIEW_W / 2, CY = VIEW_H / 2;
  char t[48], d[16];
  mapView.fillScreen(TFT_BLACK);
  if (!haveFix()) {
    mapView.setTextColor(TFT_WHITE);
    mapView.setTextDatum(textdatum_t::middle_center);
    bool silent = gps.charsProcessed() < 10 && millis() > 5000;
    mapView.drawString(silent ? "No GPS data" : "Finding GPS", CX, CY - 12, &fonts::Font4);
    if (silent) strcpy(t, "Check the wiring");
    else snprintf(t, sizeof(t), "%d satellites", (int)gps.satellites.value());
    mapView.drawString(t, CX, CY + 16, &fonts::Font2);
    mapView.pushSprite(VIEW_W, COMPASS_H);
    return;
  }
  int z = zoomedOut ? ZOOM_WIDE : ZOOM_CLOSE;
  double lat = gps.location.lat(), lon = gps.location.lng();
  double px = mapX(lon, z), py = mapY(lat, z);
  int left = (int)px - CX, top = (int)py - CY;
  bool tiles = false;
  if (mapMem && sdOk)
    for (int y = top / 256; y <= (top + VIEW_H - 1) / 256; y++)
      for (int x = left / 256; x <= (left + VIEW_W - 1) / 256; x++) {
        int s = slotFor(x, y);
        Tile &tile = tileInfo[s];
        if (tile.z != z || tile.x != x || tile.y != y || !tile.found) continue;
        tileImg[s].pushSprite(&mapView, x * 256 - left, y * 256 - top);
        tiles = true;
      }
  if (!tiles) {
    mapView.drawCircle(CX, CY, 45, TFT_DARKGREY);
    mapView.drawCircle(CX, CY, 90, TFT_DARKGREY);
  }
  if (homeSet) mapDot(mapX(homeLon, z) - px, mapY(homeLat, z) - py, TFT_CYAN, "Start");
  if (b.hasPos) {
    formatDistance(d, sizeof(d), TinyGPSPlus::distanceBetween(lat, lon, b.lat, b.lon));
    snprintf(t, sizeof(t), "%s %s", b.p.name, d);
    mapDot(mapX(b.lon, z) - px, mapY(b.lat, z) - py,
           b.p.state == HELP ? TFT_RED : b.lost ? TFT_ORANGE : TFT_GREEN, t);
  }
  if (headingKnown) {
    float a = heading * DEG_TO_RAD, s = sinf(a), c = cosf(a);
    mapView.fillTriangle(CX + 16 * s, CY - 16 * c, CX - 10 * s - 10 * c, CY + 10 * c - 10 * s,
                         CX - 10 * s + 10 * c, CY + 10 * c + 10 * s, tiles ? TFT_BLUE : TFT_WHITE);
  } else mapView.fillCircle(CX, CY, 8, tiles ? TFT_BLUE : TFT_WHITE);
  if (tiles) {
    mapView.setTextColor(TFT_BLACK, TFT_WHITE);
    mapView.setTextDatum(textdatum_t::middle_left);
    mapView.drawString("(c) OpenStreetMap", 3, VIEW_H - 7, &fonts::Font0);
  }
  mapView.pushSprite(VIEW_W, COMPASS_H);
}

void drawScreen() {
  Buddy b = getBuddy();
  drawBanner(getBanner(b));
  drawSpeed();
  drawGps(b);
}

// ---------- PHONE VIEW ----------
void sendData() {
  lastUsed = millis();                    // an open phone page keeps the dash on
  Buddy b = getBuddy();
  Banner n = getBanner(b);
  bool fix = haveFix();
  double lat = gps.location.lat(), lon = gps.location.lng();
  long bm = -1, sm = -1; int bd = 0, sd = 0;
  if (fix && b.hasPos) {
    bm = (long)TinyGPSPlus::distanceBetween(lat, lon, b.lat, b.lon);
    bd = (int)(TinyGPSPlus::courseTo(lat, lon, b.lat, b.lon) - heading);
  }
  if (fix && homeSet) {
    sm = (long)TinyGPSPlus::distanceBetween(lat, lon, homeLat, homeLon);
    sd = (int)(TinyGPSPlus::courseTo(lat, lon, homeLat, homeLon) - heading);
  }
  int8_t power = 0;
  esp_wifi_get_max_tx_power(&power);
  static char j[1100];
  snprintf(j, sizeof(j),
    "{\"name\":\"%s\",\"id\":\"%s\",\"buddy\":\"%s\",\"banner\":\"%s\",\"bg\":\"%s\",\"fg\":\"%s\",\"fix\":%d,\"kmh\":%d,\"top\":%d,\"trip\":%.1f,\"alt\":%d,"
    "\"hdgOk\":%d,\"hdg\":%d,\"buddyM\":%ld,\"buddyDeg\":%d,\"startM\":%ld,\"startDeg\":%d,\"batt\":%d,\"battLow\":%d,\"debug\":{\"Battery\":\"%.2f V\",\"Version\":\"" VERSION "\","
    "\"Satellites\":%d,\"HDOP\":%.1f,\"GPS updates per second\":%.1f,\"GPS signal\":\"%s\",\"GPS baud\":%lu,\"GPS characters\":%lu,\"My position\":\"%.6f, %.6f\",\"Heading\":%d,"
    "\"Rider 2 position\":\"%.6f, %.6f\",\"Rider 2 packets\":%lu,\"Last packet (ms ago)\":%ld,"
    "\"Radio limit (dBm)\":%.1f,\"OLED\":\"%s\",\"TF card\":\"%s\",\"Map memory\":\"%s\",\"Free memory\":%lu,\"Uptime (s)\":%lu}}",
    myName, boardId, b.any ? b.p.name : "", n.text, n.webBg, n.webFg, fix, (int)lroundf(speedKmh()), (int)lroundf(topKmh), tripM / 1000, (int)gps.altitude.meters(),
    headingKnown, (int)heading, bm, bd, sm, sd,
    batteryKnown() ? batteryPercent() : -1, batteryLow(), batteryV,
    (int)gps.satellites.value(), (double)gps.hdop.hdop(), gpsRate, gpsWeak() ? "weak" : "good", (unsigned long)gpsBaud, (unsigned long)gps.charsProcessed(), lat, lon, (int)heading,
    b.any ? b.lat : 0.0, b.any ? b.lon : 0.0, (unsigned long)rxCount, b.any ? (long)b.age : -1L,
    power / 4.0, oledOk ? "OK" : "not found", sdOk ? "OK" : "not found", mapMem ? "OK" : "PSRAM off", (unsigned long)ESP.getFreeHeap(), (unsigned long)(millis() / 1000));
  server.send(200, "application/json", j);
}

// [system, id, signal, elevation, azimuth, in use] for each satellite
void sendSats() {
  tidySats();
  static char j[MAX_SATS * 32 + 4];
  size_t n = snprintf(j, sizeof(j), "[");
  for (int i = 0; i < satCount && n < sizeof(j) - 34; i++) {
    const Sat &a = satList[i];
    n += snprintf(j + n, sizeof(j) - n, "%s[\"%c\",%d,%d,%d,%d,%d]", i ? "," : "", a.sys, a.id, a.signal, a.elevation, a.azimuth, satUsed(a));
  }
  snprintf(j + n, sizeof(j) - n, "]");
  server.send(200, "application/json", j);
}

// ---------- UPDATE OVER WI-FI ----------
// The new firmware goes in the spare slot. The dash only switches to it once the whole file
// has arrived and checked out, so a dropped connection leaves the current version running.
String updateError;

void updateChunk() {
  HTTPUpload &u = server.upload();
  lastUsed = millis();
  if (u.status == UPLOAD_FILE_START) {
    updateError = "";
    if (speedKmh() >= 5) updateError = "Stop riding first";
    else if (!Update.begin(UPDATE_SIZE_UNKNOWN)) updateError = Update.errorString();
  } else if (u.status == UPLOAD_FILE_WRITE) {
    if (updateError.length() == 0 && Update.write(u.buf, u.currentSize) != u.currentSize) {
      updateError = Update.errorString();
      Update.abort();
    }
  } else if (u.status == UPLOAD_FILE_END) {
    if (updateError.length() == 0 && !Update.end(true)) updateError = Update.errorString();
  } else if (u.status == UPLOAD_FILE_ABORTED) {
    updateError = "Upload was cut off";
    Update.abort();
  }
}

void updateDone() {
  if (updateError.length()) {
    server.send(500, "text/plain", String("Update failed: ") + updateError);
    return;
  }
  server.send(200, "text/plain", "Updated. Restarting now");
  delay(1000);
  ESP.restart();
}

void saveName() {
  String s = server.arg("plain");
  s.trim();
  snprintf(myName, sizeof(myName), "%s", s.c_str());
  cleanName(myName);
  prefs.putString("name", myName);
  server.send(200, "text/plain", "Saved");
}

// ---------- POWER ----------
void rgbOff() { rgbLedWrite(RGB_LED_PIN, 0, 0, 0); }

// Nothing below runs again until BOOT is pressed, which restarts the sketch from setup().
void sleepNow() {
  while (digitalRead(BTN_BOOT) == LOW) delay(10);   // or the same press would wake it again
  delay(50);
  for (int pin : {GPS_POWER_PIN, TFT_BL}) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, pin == GPS_POWER_PIN ? HIGH : LOW);   // both off
    gpio_hold_en((gpio_num_t)pin);                  // stay that way during sleep
  }
  rtc_gpio_pullup_en((gpio_num_t)BTN_BOOT);
  rtc_gpio_pulldown_dis((gpio_num_t)BTN_BOOT);
  esp_sleep_enable_ext0_wakeup((gpio_num_t)BTN_BOOT, 0);
  esp_deep_sleep_start();
}

void turnOff(const char *message, const char *oledMessage = "Off") {
  savedRide = {true, homeSet, homeLat, homeLon, tripM, topKmh, time(nullptr)};
  tft.fillScreen(TFT_BLACK);
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  tft.setTextDatum(textdatum_t::middle_center);
  tft.setTextPadding(0);
  tft.drawString(message, 240, 160, &fonts::Font4);
  if (oledOk) { oled.setPowerSave(0); oled.clearBuffer(); oledCentre(oledMessage, 38, u8g2_font_helvB14_tr); oled.sendBuffer(); }
  if (batteryLow()) delay(2500);                    // time to read why it went off
  while (digitalRead(BTN_BOOT) == LOW) delay(10);
  tft.setBrightness(0);
  tft.sleep();
  if (oledOk) oled.setPowerSave(1);                 // the OLED stays off while the ESP32 sleeps
  rgbOff();
  Serial1.end();
  pinMode(GPS_RX_PIN, INPUT);                       // don't feed the GPS through its data pins
  pinMode(GPS_TX_PIN, INPUT);
  if (sdOk) SD.end();
  esp_now_deinit();
  WiFi.mode(WIFI_OFF);
  sleepNow();
}

void startPower() {
  pinMode(BTN_BOOT, INPUT_PULLUP);
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    rtc_gpio_deinit((gpio_num_t)BTN_BOOT);
    pinMode(BTN_BOOT, INPUT_PULLUP);
    while (millis() < ON_HOLD_MS) {                 // a quick bump of the button doesn't turn it on
      if (digitalRead(BTN_BOOT) != LOW) { sleepNow(); return; }
      delay(10);
    }
    bootBtn.down = bootBtn.fired = true;            // this press is used up, it must not turn it off again
    time_t off = time(nullptr) - savedRide.offAt;
    if (savedRide.valid && off >= 0 && off < KEEP_RIDE_S) {
      homeSet = savedRide.homeSet; homeLat = savedRide.homeLat; homeLon = savedRide.homeLon;
      tripM = savedRide.tripM; topKmh = savedRide.topKmh;
    }
  }
  savedRide.valid = false;
  gpio_hold_dis((gpio_num_t)TFT_BL);
  gpio_hold_dis((gpio_num_t)GPS_POWER_PIN);
  pinMode(GPS_POWER_PIN, OUTPUT);
  digitalWrite(GPS_POWER_PIN, LOW);                 // MOSFET on
  rgbOff();
}

// ---------- MAIN ----------
void setup() {
  Serial.begin(115200);
  startPower();
  esp_read_mac(myMac, ESP_MAC_WIFI_STA);
  snprintf(boardId, sizeof(boardId), "%02X%02X", myMac[4], myMac[5]);
  prefs.begin("traildash", false);
  snprintf(myName, sizeof(myName), "%s", prefs.getString("name", "").c_str());
  cleanName(myName);
  paired = prefs.getBytes("buddy", buddyMac, 6) == 6;
  pinMode(BTN_STOP, INPUT_PULLUP);
  pinMode(BTN_HELP, INPUT_PULLUP);
  pinMode(BTN_VIEW, INPUT_PULLUP);
  Serial1.setRxBufferSize(2048);           // GPS data waits here while the screen draws
  Serial1.begin(9600, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  findBattery();
  startOled();
  oledStartStep(1, "GPS");
  setupGps(2);
  oledStartStep(2, "Screen");
  tft.init();
  tft.setRotation(1);
  tft.setBrightness(255);
  tft.fillScreen(TFT_BLACK);
  bool psram = psramFound();
  compass.setColorDepth(psram ? 16 : 8); compass.setPsram(psram); compass.createSprite(480, COMPASS_H);
  mapView.setColorDepth(psram ? 16 : 8); mapView.setPsram(psram); mapView.createSprite(VIEW_W, VIEW_H);
  oledStartStep(3, "Map card");
  startMap();
  oledStartStep(4, "Radio");
  radioOk = startRadio();
  if (PHONE_VIEW) {
    server.on("/", []() { server.send(200, "text/html", PAGE); });
    server.on("/data", sendData);
    server.on("/sats", sendSats);
    server.on("/name", HTTP_POST, saveName);
    server.on("/update", HTTP_POST, updateDone, updateChunk);
    server.on("/pair", HTTP_POST, []() { startPairing(); server.send(200, "text/plain", "Pairing"); });
    server.begin();
  }
  oledStartStep(5, myName);
  welcomeUntil = millis() + 1500;
}

void loop() {
  while (Serial1.available()) {
    char c = Serial1.read();
    readSatChar(c);
    if (gps.encode(c)) {
      bool newSpeed = gps.speed.isUpdated(), newPlace = gps.location.isUpdated();   // reading them clears these
      if (newSpeed && gps.location.isValid()) {
        updateSpeed(gps.speed.kmph(), gps.location.lat(), gps.location.lng(), gps.hdop.hdop(), gpsWeak());
        updateHeading();
        gpsReadings++;
      }
      if (newPlace) onNewFix();
    }
  }

  watchGps();
  static uint32_t loops = 0, loopsAt = 0;
  loops++;
  if (millis() - loopsAt >= 1000) { loopsPerSecond = loops; loops = 0; loopsAt = millis(); }

  RideState before = myState();
  updateStopped();
  if (pressed(stopBtn, 40)) {
    if (manualStop || autoStop) { manualStop = autoStop = false; stillSince = millis(); }
    else manualStop = true;
  }
  if (pressed(helpBtn, 1000)) helpOn = !helpOn;
  Press view = tapOrHold(viewBtn, 2000);
  if (view == TAP) { zoomedOut = !zoomedOut; nextDraw = millis(); }
  if (view == HOLD) startPairing();
  Press boot = tapOrHold(bootBtn, OFF_HOLD_MS);
  if (boot == HOLD) { turnOff("Off. Let go of the button."); return; }
  if (boot == TAP && millis() - bootBtn.since < 500) {   // letting go of a longer press just cancels it
    static uint32_t lastTap = 0;
    static int taps = 0, pageBefore = 0;
    if (millis() - lastTap > 700) { taps = 0; pageBefore = oledPage; }
    lastTap = statsUsedAt = millis();
    if (++taps == 3) {                                   // three quick taps open or close the hidden stats
      taps = 0;
      statsOpen = !statsOpen;
      statsPage = 0;
      oledPage = pageBefore;
    } else if (statsOpen) statsPage = (statsPage + 1) % STATS_PAGES;
    else if (oledDark) oledPeekUntil = millis() + OLED_PEEK_MS;       // first tap only wakes the screen
    else {
      oledPage = (oledPage + 1) % 7;
      if (oledRiding) oledPeekUntil = millis() + OLED_PEEK_MS;
    }
    nextOled = millis();
  }

  bool button = false;
  for (int pin : {BTN_BOOT, BTN_VIEW, BTN_STOP, BTN_HELP}) button = button || digitalRead(pin) == LOW;
  if (button || helpOn || pairing || speedKmh() >= 5) lastUsed = millis();   // never turns off during a HELP call
  readBattery();
  if (batteryEmpty() && !helpOn) { turnOff("Battery empty. Charge it.", "Charge me"); return; }
  if (millis() - lastUsed >= AUTO_OFF_MS) { turnOff("Off. Hold BOOT to turn on."); return; }
  updatePairing();
  if (PHONE_VIEW) server.handleClient();
  loadNextTile();

  uint32_t now = millis();
  if (myState() != before || (int32_t)(now - nextSend) >= 0) {
    sendPacket();
    nextSend = now + 900 + random(200);   // jitter so the two boards don't collide
  }
  if ((int32_t)(now - nextOled) >= 0) { drawOled(); nextOled = now + (statsOpen ? 250 : OLED_REDRAW_MS); }
  if (statsOpen && now - statsUsedAt >= 120000) statsOpen = false;   // closes itself after 2 minutes
  if ((int32_t)(now - nextCompass) >= 0) { glideCompass(); drawCompass(); nextCompass = now + 100; }
  if ((int32_t)(now - nextDraw) >= 0) { drawScreen(); nextDraw = now + 250; }
}
