#include <RCSwitch.h>
#include <cstdio>
#include "display.h"
#include "settings.h"
#include "buttons.h"

RCSwitch tx;

// Every RF burst goes through here so the display driver knows the I2C lines
// were just exposed to the 433 MHz transmitter and re-inits the OLED afterwards.
static void rfSend(unsigned long code, int pulseUs) {
  tx.setPulseLength(pulseUs);
  tx.send(code, 24);
  displayNotifyRfBurst();
}

const unsigned long RF_UP    = 16776972UL;
const unsigned long RF_DOWN  = 16776970UL;
const unsigned long RF_STOP  = 16776971UL;
const unsigned long RF_START = 16776974UL;

const int SIGNALS_PER_KMH       = 10;
const int START_SPEED_TENTHS    = 10;
const int INTERVAL_PAIRS        = 5;

int walkPhase = 0;
int intervalPair = 0;
unsigned long phaseTimer = 0;
int phaseTotalSec = 0;
bool walkActive = false;
bool stopRequested = false;
int speedTenths = 0;

char statusMsg[16] = "Ready";

static void setStatus(const char* msg) {
  snprintf(statusMsg, sizeof(statusMsg), "%s", msg);
}

// Non-blocking RF sender. Each call queues one command (one transmission per
// signal); rfProcess() emits them from loop() spaced by `interval` ms.
// rfLastTime is stamped AFTER tx.send() returns so the gap between consecutive
// bursts is exactly `interval` (matching backup/v1). Stamping it before the
// send shortened the gap and made the treadmill over-count speed steps.
static unsigned long rfCode;
static int rfCount;
static int rfInterval;
static unsigned long rfLastTime;
static bool rfBusy = false;
static int rfNextPhase;
static int rfDelta;   // speedTenths change applied per transmitted signal (+1 up, -1 down)
static int rfTotal;   // total signals queued for the active ramp

// Progress of the active RF ramp, expressed as signals sent (0..100), so the
// progress bar tracks the real ramp instead of an assumed wall-clock duration.
int rampProgress = 0;
int rampActive = 0;

static void rfStart(unsigned long code, int count, int interval, int nextPhase) {
  tx.setPulseLength(425);
  rfCode = code;
  rfCount = count;
  rfInterval = interval;
  rfLastTime = millis();
  rfBusy = true;
  rfNextPhase = nextPhase;
  rfDelta = (code == RF_UP) ? 1 : (code == RF_DOWN) ? -1 : 0;
  rfTotal = count;
  rampActive = 1;
  rampProgress = 0;
}

static void rfProcess(unsigned long now) {
  if (!rfBusy) return;
  if (stopRequested) {
    rfBusy = false;
    rampActive = 0;
    stopWalk();
    return;
  }
  if (now - rfLastTime >= (unsigned long)rfInterval) {
    rfSend(rfCode, 425);
    rfCount--;
    // Advance the displayed speed one step per actual transmitted signal so the
    // number stays in lockstep with the progress bar and the treadmill.
    speedTenths += rfDelta;
    if (speedTenths < 0) speedTenths = 0;
    rfLastTime = millis();
    rampProgress = (rfTotal - rfCount) * 100 / rfTotal;
    if (rfCount <= 0) {
      rfBusy = false;
      rampActive = 0;
      walkPhase = rfNextPhase;
      // Use the loop's `now` (already captured before rfProcess) so phaseTimer
      // is never newer than the `now` runWalkSequence compares against — an
      // unsigned underflow there would make every timed wait fire instantly.
      phaseTimer = now;
    }
  }
}

// Abort the walking sequence: stop the treadmill and reset all state.
static void stopWalk() {
  if (!walkActive && !stopRequested) return;
  // Cancel any queued ramp, otherwise rfProcess keeps transmitting the
  // remaining signals after the STOP and the treadmill speeds up again.
  rfBusy = false;
  rampActive = 0;
  rfSend(RF_STOP, 422);
  Serial.println("=== walking stopped by user ===");
  walkActive = false;
  walkPhase = 0;
  intervalPair = 0;
  speedTenths = 0;
  stopRequested = false;
  setStatus("Ready");
  phaseTimer = millis();
  phaseTotalSec = 0;
}

int getDisplaySpeedTenths() {
  return speedTenths;
}

void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  // ESP32-C3 native USB: never let Serial.print block the loop when no host
  // is reading (default is a 100 ms wait per write once the buffer is full).
  Serial.setTxTimeoutMs(0);
#endif
  Serial.println("boot");

  // Bring the display up before touching NVS so the first visible frame is
  // not delayed by settings storage (initDisplay no longer blocks on retries).
  initDisplay();
  settingsInit();
  initButtons();
  updateDisplay(statusMsg, getDisplaySpeedTenths(), walkPhase, intervalPair, millis(), phaseTimer, phaseTotalSec);

  tx.enableTransmit(1);
  tx.setProtocol(1);
  tx.setPulseLength(425);
  tx.setRepeatTransmit(3);

  Serial.println("ready");
}

void loop() {
  unsigned long now = millis();

  rfProcess(now);

  if (menuIsActive()) {
    menuProcess(now);
    delay(10);
    return;
  }

  ButtonEvent evUp    = readButtonRepeat(BTN_UP);
  ButtonEvent evDown  = readButtonRepeat(BTN_DOWN);
  ButtonEvent evStart = readButton(BTN_START);

  if (evStart == LONG_PRESS && !walkActive && menuCanOpen(now)) {
    menuOpen();
  } else if (evStart == SHORT_PRESS) {
    if (!walkActive) {
      walkActive = true;
      walkPhase = stopBeforeStart ? 1 : 2;
      phaseTimer = now;
      speedTenths = 0;
      setStatus("Init");
      Serial.println("=== internal walking started ===");
    } else {
      stopRequested = true;
    }
  }

  bool speedChanged = false;
  if (evUp == SHORT_PRESS || evUp == REPEAT) {
    speedTenths++;
    speedChanged = true;
    Serial.println("speed up");
  }
  if (evDown == SHORT_PRESS || evDown == REPEAT) {
    // Every DOWN pulse lowers the real speed, so mirror it in speedTenths too
    // (clamped at 0). Gating the decrement at 1.0 km/h made the display stop
    // tracking while only the RF signal kept going.
    if (speedTenths > 0) speedTenths--;
    speedChanged = true;
    Serial.println("speed down");
  }

  if (walkActive) runWalkSequence(now);

  // Draw before transmitting: tx.send() blocks for ~160 ms (3 repeats of a
  // 24-bit frame), so rendering afterwards made the new speed appear late.
  updateDisplay(statusMsg, getDisplaySpeedTenths(), walkPhase, intervalPair,
                now, phaseTimer, phaseTotalSec, speedChanged);

  if (evUp == SHORT_PRESS || evUp == REPEAT) {
    rfSend(RF_UP, 425);
  }
  if (evDown == SHORT_PRESS || evDown == REPEAT) {
    rfSend(RF_DOWN, 425);
  }

  delay(10);
}

void runWalkSequence(unsigned long now) {
  if (stopRequested) {
    stopWalk();
    return;
  }
  switch (walkPhase) {
    case 1:
      rfSend(RF_STOP, 422);
      Serial.println("stop sent");
      setStatus("Init");
      phaseTimer = now;
      walkPhase = 2;
      phaseTotalSec = 20;
      break;

    case 2:
      if (now - phaseTimer >= 20000) {
        rfSend(RF_START, 424);
        Serial.println("start sent");
        setStatus("Starting");
        speedTenths = START_SPEED_TENTHS;
        phaseTimer = now;
        walkPhase = 3;
        phaseTotalSec = 10;
      }
      break;

    case 3:
      if (now - phaseTimer >= 10000 && !rfBusy) {
        int rampSignals = baseTenths - START_SPEED_TENTHS;
        if (rampSignals > 0) {
          setStatus("Ramping");
          phaseTimer = now;
          phaseTotalSec = rampSignals * 200 / 1000;
          if (phaseTotalSec < 1) phaseTotalSec = 1;
          rfStart(RF_UP, rampSignals, 200, 4);
          intervalPair = 0;
        } else {
          intervalPair = 0;
          speedTenths = baseTenths;
          setStatus("Warm-up");
          phaseTimer = now;
          walkPhase = 4;
          phaseTotalSec = phaseDurationMinutes * 60;
        }
      }
      break;

    case 4:
      if (!rfBusy) {
        phaseTotalSec = phaseDurationMinutes * 60;
        setStatus("Warm-up");
        if (now - phaseTimer >= (phaseDurationMinutes * 60000UL)) {
          rfStart(RF_UP, stepSizeSignals, 200, 5);
          phaseTimer = now;
          phaseTotalSec = stepSizeSignals * 200 / 1000;
          if (phaseTotalSec < 1) phaseTotalSec = 1;
          Serial.println("warm-up done, entering fast interval");
          setStatus("Speeding");
        }
      }
      break;

    case 5:
      if (!rfBusy) {
        phaseTotalSec = phaseDurationMinutes * 60;
        setStatus("Fast");
        if (now - phaseTimer >= (phaseDurationMinutes * 60000UL)) {
          rfStart(RF_DOWN, stepSizeSignals, 200, 6);
          phaseTimer = now;
          phaseTotalSec = stepSizeSignals * 200 / 1000;
          if (phaseTotalSec < 1) phaseTotalSec = 1;
          Serial.println("fast interval done, entering slow interval");
          setStatus("Slowing");
        }
      }
      break;

    case 6:
      if (!rfBusy) {
        phaseTotalSec = phaseDurationMinutes * 60;
        setStatus("Slow");
      }
      if (!rfBusy && now - phaseTimer >= (phaseDurationMinutes * 60000UL)) {
        if (intervalPair < INTERVAL_PAIRS - 1) {
          rfStart(RF_UP, stepSizeSignals, 200, 5);
          phaseTimer = now;
          phaseTotalSec = stepSizeSignals * 200 / 1000;
          if (phaseTotalSec < 1) phaseTotalSec = 1;
          intervalPair++;
          Serial.print("slow interval done, cycle ");
          Serial.print(intervalPair);
          Serial.println("/5 entering fast interval");
          setStatus("Speeding");
        } else {
          if (cooldownEnabled) {
            // Ramp down from the actual current speed. A hardcoded 40 only
            // reaches zero when Base is left at the 4.0 km/h default.
            int cooldownSignals = speedTenths;
            if (cooldownSignals > 0) {
              rfStart(RF_DOWN, cooldownSignals, 200, 8);
              phaseTimer = now;
            }
          } else {
            // No gradual cooldown, but never leave the belt running: send a
            // STOP before completing the sequence.
            if (speedTenths > 0) rfSend(RF_STOP, 422);
            speedTenths = 0;
          }
          Serial.println("slow interval done, entering cooldown");
          setStatus("Cooling");
          walkPhase = 7;
          phaseTimer = now;
          phaseTotalSec = 0;
        }
      }
      break;

    case 7:
      phaseTotalSec = 0;
      // rfProcess emits the cooldown signals, then sets walkPhase = 8
      if (!rfBusy) {
        walkPhase = 8;
        phaseTimer = now;
        phaseTotalSec = 3;
      }
      break;

    case 8:
      phaseTotalSec = 3;
      if (now - phaseTimer >= 3000) {
        Serial.println("=== internal walking done ===");
        walkActive = false;
        walkPhase = 0;
        speedTenths = 0;
        setStatus("Ready");
      }
      break;
  }
}
