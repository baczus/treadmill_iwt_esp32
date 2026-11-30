// SSD1306 128x64 OLED driver on top of U8g2 (full-buffer mode, hardware I2C).
//
// Robustness against RF/EMI (the treadmill's 433 MHz transmitter sits right
// next to the I2C lines):
//   1. Re-init the controller (all registers) after RF bursts and periodically,
//      so a glitch that changed addressing mode / display-on / start line is
//      always repaired - repainting pixels alone can't fix that.
//   2. Frames are sent only when the content changed (less bus traffic).
//   3. A cheap address probe verifies the panel ACKs; on failure the I2C bus is
//      recovered (SCL clocking + STOP) and the panel re-initialized, rate-limited.
#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <stdio.h>
#include <string.h>
#include "display.h"
#include "settings.h"

extern int rampProgress;
extern int rampActive;

static const uint8_t  PIN_SDA       = 8;
static const uint8_t  PIN_SCL       = 9;
static const uint8_t  OLED_ADDRESS  = 0x3C;
static const uint32_t I2C_CLOCK_HZ  = 400000;   // drop to 100000 if still noisy
static const int      SCREEN_WIDTH  = 128;

// Rotation R2 = panel mounted upside down (same as setRotation(2) before).
// Set to 1 if your module is a 1.3" SH1106 (very common; looks identical to SSD1306).
#define OLED_IS_SH1106 0
#if OLED_IS_SH1106
static U8G2_SH1106_128X64_NONAME_F_HW_I2C u8g2(U8G2_R2, U8X8_PIN_NONE, PIN_SCL, PIN_SDA);
#else
static U8G2_SSD1306_128X64_NONAME_F_HW_I2C u8g2(U8G2_R2, U8X8_PIN_NONE, PIN_SCL, PIN_SDA);
#endif

#define FONT_SMALL u8g2_font_6x10_tf
#define FONT_BIG   u8g2_font_9x15_tf

bool displayAvailable = false;

static const unsigned long FRAME_INTERVAL_MS     = 100;   // max 10 fps
static const unsigned long HEARTBEAT_MS          = 500;   // idle ACK probe
static const unsigned long PERIODIC_REVIVE_MS    = 10000; // cheap protection against noise; 0 = off
static const unsigned long POST_RF_REVIVE_MIN_MS = 1000;  // limit re-inits while a button is held
static const unsigned long FIRST_INIT_RETRY_MS = 100;     // fast retries until the panel first ACKs
static const unsigned long FIRST_INIT_FAST_WINDOW_MS = 2000; // then fall back to the slow cadence
static const unsigned long INIT_RETRY_INTERVAL_MS = 2000; // recovery after a working panel was lost

static unsigned long lastFrameMs = 0;
static unsigned long lastProbeMs = 0;
static unsigned long lastReviveMs = 0;
static unsigned long lastInitAttemptMs = 0;
static unsigned long firstInitStartMs = 0;
static uint32_t lastHash = 0;
static bool haveHash = false;
static bool everReady = false;
static volatile bool rfSuspect = false;

void displayNotifyRfBurst() { rfSuspect = true; }

#define OLED_DEBUG 0   // 1 = log slow/failed I2C operations to Serial

static uint8_t lastProbeErr = 0;
static bool probe() {
  Wire.beginTransmission(OLED_ADDRESS);
  lastProbeErr = Wire.endTransmission();   // 0 ok, 2/3 NACK, 4 other, 5 timeout
  return lastProbeErr == 0;
}

// Standard I2C bus-clear: if a slave holds SDA low (glitch mid-byte), clock SCL
// up to 9 times until it releases, then issue a STOP and restart the peripheral.
static void recoverBus() {
  Wire.end();
  pinMode(PIN_SDA, INPUT_PULLUP);
  pinMode(PIN_SCL, OUTPUT);
  digitalWrite(PIN_SCL, HIGH);
  delayMicroseconds(10);
  for (int i = 0; i < 9 && digitalRead(PIN_SDA) == LOW; i++) {
    digitalWrite(PIN_SCL, LOW);  delayMicroseconds(10);
    digitalWrite(PIN_SCL, HIGH); delayMicroseconds(10);
  }
  pinMode(PIN_SDA, OUTPUT);               // STOP: SDA low -> high while SCL high
  digitalWrite(PIN_SDA, LOW);  delayMicroseconds(10);
  digitalWrite(PIN_SDA, HIGH); delayMicroseconds(10);
  Wire.begin(PIN_SDA, PIN_SCL, I2C_CLOCK_HZ);
  Wire.setTimeOut(50);
}

static void applyDrawDefaults() {
  u8g2.setFontPosTop();        // y = top of text, like Adafruit_GFX
  u8g2.setFontMode(1);
  u8g2.setDrawColor(1);
}

// Re-send the complete controller init sequence and switch the panel on.
static void revive() {
#if OLED_DEBUG
  unsigned long t0 = micros();
#endif
  u8g2.initDisplay();
  u8g2.setPowerSave(0);
#if OLED_DEBUG
  { unsigned long dt = micros() - t0;
    if (dt > 40000) Serial.printf("OLED dbg: revive took %lu us\n", dt); }
#endif
  haveHash = false;            // force the next frame out
  lastReviveMs = millis();
}

static uint32_t frameHash() {
  const uint8_t* p = u8g2.getBufferPtr();
  size_t n = (size_t)u8g2.getBufferTileWidth() * u8g2.getBufferTileHeight() * 8;
  uint32_t h = 2166136261u;                  // FNV-1a
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
  return h;
}

static bool tryInit() {
  if (!probe()) return false;
  revive();
  u8g2.clearBuffer();
  applyDrawDefaults();
  displayAvailable = true;
  everReady = true;
  unsigned long now = millis();
  lastFrameMs = now - FRAME_INTERVAL_MS;
  lastProbeMs = now;
  lastInitAttemptMs = now;
  return true;
}

void initDisplay() {
  everReady = false;                         // fresh boot: use fast retries
  firstInitStartMs = millis();
  u8g2.setBusClock(I2C_CLOCK_HZ);
  u8g2.setI2CAddress(OLED_ADDRESS << 1);     // U8g2 wants the 8-bit address
  u8g2.begin();                              // brings up Wire on SDA/SCL (harmless if panel absent)
  Wire.setTimeOut(50);

  // Try immediately, then let displayPollInit() retry from loop(). The panel
  // often powers up slower than the MCU, but blocking setup for 5 x 200 ms
  // delayed the first visible frame (and could add a 2 s poll wait on top).
  if (tryInit()) return;
  Serial.println("OLED not found (will retry)");
  displayAvailable = false;
  lastInitAttemptMs = millis();
}

void displayPollInit(unsigned long now) {
  if (displayAvailable) return;
  // Until the panel has ACKed once, retry quickly so it appears as soon as it
  // is ready. After a short window (or after a working panel was lost), use
  // the slower recovery cadence so an absent panel isn't probed forever at
  // 10 Hz.
  unsigned long retryMs = INIT_RETRY_INTERVAL_MS;
  if (!everReady && now - firstInitStartMs < FIRST_INIT_FAST_WINDOW_MS) {
    retryMs = FIRST_INIT_RETRY_MS;
  }
  if (now - lastInitAttemptMs < retryMs) return;
  lastInitAttemptMs = now;
  if (everReady) recoverBus();
  if (tryInit()) Serial.println("OLED: late init ok");
}

// Push the buffer at most every FRAME_INTERVAL_MS (or immediately with force).
static void flushFrame(bool force) {
  unsigned long now = millis();
  if (!force && now - lastFrameMs < FRAME_INTERVAL_MS) return;
  lastFrameMs = now;
  if (!displayAvailable) return;

  if (rfSuspect && now - lastReviveMs >= POST_RF_REVIVE_MIN_MS) {
    rfSuspect = false;
    revive();
  } else if (PERIODIC_REVIVE_MS && now - lastReviveMs >= PERIODIC_REVIVE_MS) {
    revive();
  }

  uint32_t h = frameHash();
  bool sent = false;
  if (!haveHash || h != lastHash) {
#if OLED_DEBUG
    unsigned long t0 = micros();
#endif
    u8g2.sendBuffer();
#if OLED_DEBUG
    unsigned long dt = micros() - t0;
    if (dt > 40000) Serial.printf("OLED dbg: sendBuffer took %lu us\n", dt);
#endif
    lastHash = h;
    haveHash = true;
    sent = true;
  }

  if (sent || now - lastProbeMs >= HEARTBEAT_MS) {
    if (probe()) {
      lastProbeMs = now;
    } else {
      Serial.printf("OLED: panel offline (I2C err %u)\n", lastProbeErr);
      displayAvailable = false;
      lastInitAttemptMs = 0;     // allow an immediate recovery attempt
    }
  }
}

void updateDisplay(const char* status, int speedTenths, int walkPhase, int intervalPair,
                   unsigned long now, unsigned long phaseStart, int phaseSec, bool force) {
  if (!displayAvailable) {
    displayPollInit(now);
    if (!displayAvailable) return;
  }

  char buf[24];
  u8g2.clearBuffer();

  u8g2.setFont(FONT_SMALL);
  const char* title = "~~~ IWT ~~~";
  u8g2.drawStr((SCREEN_WIDTH - u8g2.getStrWidth(title)) / 2, 0, title);

  int totalSec = phaseSec;
  if (totalSec == 0) {
    switch (walkPhase) {
      case 2: totalSec = 20; break;
      case 8: totalSec = 3; break;
    }
  }
  if (totalSec > 0) {
    int filled;
    if (rampActive) {
      filled = (SCREEN_WIDTH - 2) * rampProgress / 100;
    } else {
      int elapsed = (now - phaseStart) / 1000;
      if (elapsed > totalSec) elapsed = totalSec;
      filled = (SCREEN_WIDTH - 2) * elapsed / totalSec;
    }
    u8g2.drawFrame(0, 11, SCREEN_WIDTH, 5);
    if (filled > 0) u8g2.drawBox(1, 12, filled, 3);
  }

  u8g2.setFont(FONT_BIG);
  u8g2.drawStr(0, 18, status);
  snprintf(buf, sizeof(buf), "%d.%d km/h", speedTenths / 10, speedTenths % 10);
  u8g2.drawStr(0, 35, buf);

  u8g2.setFont(FONT_SMALL);
  if (walkPhase >= 5 && walkPhase <= 6) {
    snprintf(buf, sizeof(buf), "Cycle: %d/%d", intervalPair + 1, 5);
    u8g2.drawStr(0, 54, buf);
  } else if (walkPhase == 7) {
    u8g2.drawStr(0, 54, "Cooldown...");
  } else if (walkPhase == 8) {
    u8g2.drawStr(0, 54, "Complete!");
  }

  flushFrame(force);
}

void updateMenuDisplay(bool editMode, int selection, int stepVal, int baseVal, int stopVal, int coolVal, int phaseMin) {
  if (!displayAvailable) {
    displayPollInit(millis());
    if (!displayAvailable) return;
  }

  u8g2.clearBuffer();
  u8g2.setFont(FONT_SMALL);
  const char* title = "~~ Settings ~~";
  u8g2.drawStr((SCREEN_WIDTH - u8g2.getStrWidth(title)) / 2, 0, title);

  struct Item { const char* name; int val; int fmt; };
  Item items[5] = {{"Step", stepVal, 0}, {"Base", baseVal, 0}, {"Stop", stopVal, 1},
                   {"Cool", coolVal, 1}, {"Time", phaseMin, 2}};

  int startIdx = (selection / 2) * 2;
  u8g2.setFont(FONT_BIG);
  for (int i = 0; i < 2 && startIdx + i < 5; i++) {
    int idx = startIdx + i;
    char val[16];
    if (items[idx].fmt == 0)      snprintf(val, sizeof(val), "%d.%d", items[idx].val / 10, items[idx].val % 10);
    else if (items[idx].fmt == 1) snprintf(val, sizeof(val), "%s", items[idx].val ? "On" : "Off");
    else                          snprintf(val, sizeof(val), "%dm", items[idx].val);

    char pre = (idx == selection) ? (editMode ? '*' : '>') : ' ';
    char suf = (idx == selection && editMode) ? '*' : '\0';
    char line[24];
    snprintf(line, sizeof(line), "%c%s %s%c", pre, items[idx].name, val, suf);
    u8g2.drawStr(0, 13 + i * 18, line);
  }

  u8g2.setFont(FONT_SMALL);
  u8g2.drawStr(0, 52, editMode ? "[OK=save]" : "[OK] [Hold=Exit]");

  flushFrame(false);
}
