// Host-side logic tests for the treadmill sketch (no hardware needed).
#include "Arduino.h"
#include "RCSwitch.h"
#include <cstdio>
#include <string>

extern std::vector<RFEvent> rf_log;
#include "buttons.h"
#include "settings.h"
#include "display.h"
#include "Wire.h"
#include "U8g2lib.h"

void setup();
void loop();
int getDisplaySpeedTenths();
bool menuIsActive();
extern bool displayAvailable;

static int failures = 0;
static int checks = 0;
#define CHECK(cond) do { \
  ++checks; \
  if (!(cond)) { ++failures; printf("  FAIL line %d: %s\n", __LINE__, #cond); } \
} while (0)

static const unsigned long RF_UP    = 16776972UL;
static const unsigned long RF_DOWN  = 16776970UL;
static const unsigned long RF_STOP  = 16776971UL;
static const unsigned long RF_START = 16776974UL;

static int count_code(unsigned long code) {
  int n = 0;
  for (auto& e : rf_log) if (e.code == code) ++n;
  return n;
}

static int last_pulse(unsigned long code) {
  for (auto it = rf_log.rbegin(); it != rf_log.rend(); ++it) {
    if (it->code == code) return it->pulseLength;
  }
  return -1;
}

// Replay the RF log the way the treadmill would: UP speeds up, DOWN slows
// down (never below zero) and STOP stops. This tracks the *real* belt speed,
// which is not the same as the clamped value the UI displays.
static int treadmill_speed_after_log() {
  int s = 0;
  for (auto& e : rf_log) {
    if (e.code == RF_UP) s++;
    else if (e.code == RF_DOWN && s > 0) s--;
    else if (e.code == RF_STOP) s = 0;
  }
  return s;
}

// Simulate a quick tap on a button through loop()
static void tap(int idx) {
  set_button(idx, true);
  for (int i = 0; i < 5; i++) { advance_ms(10); loop(); }
  set_button(idx, false);
  for (int i = 0; i < 5; i++) { advance_ms(10); loop(); }
}

static void hold(int idx, unsigned long ms) {
  set_button(idx, true);
  unsigned long end = millis() + ms;
  while (millis() < end) { advance_ms(10); loop(); }
  set_button(idx, false);
  for (int i = 0; i < 5; i++) { advance_ms(10); loop(); }
}

extern bool walkActive;
extern bool stopRequested;
extern int speedTenths;
extern int walkPhase;
extern int intervalPair;
extern unsigned long phaseTimer;
extern int phaseTotalSec;
extern int rampProgress;
extern int rampActive;
extern char statusMsg[16];

// Full reset of both the hardware fakes and the sketch's global state, so
// tests do not leak a running walk / speed into the next one.
static void reset_state() {
  reset_fakes();
  walkActive = false;
  stopRequested = false;
  speedTenths = 0;
  walkPhase = 0;
  intervalPair = 0;
  phaseTimer = 0;
  phaseTotalSec = 0;
  rampProgress = 0;
  rampActive = 0;
  snprintf(statusMsg, sizeof(statusMsg), "Ready");
  setup();
}

// Advance simulating loop() every 10ms until predicate or timeout
template <typename P>
static bool run_until(P pred, unsigned long max_ms) {
  unsigned long end = millis() + max_ms;
  while (!pred()) {
    if (millis() > end) return false;
    advance_ms(10);
    loop();
  }
  return true;
}

// ---- manual controls ------------------------------------------------------

static void test_manual_buttons_send_rf() {
  reset_state();

  CHECK(rf_log.empty());
  tap(0); // UP
  CHECK(count_code(RF_UP) == 1);
  CHECK(last_pulse(RF_UP) == 425);
  CHECK(getDisplaySpeedTenths() == 1);

  // DOWN must track the decrease (each pulse lowers the real speed) and clamp
  // only at zero, not at 1.0 km/h, otherwise the display freezes while the
  // treadmill keeps slowing.
  int downsBefore = count_code(RF_DOWN);
  tap(1);
  CHECK(count_code(RF_DOWN) == downsBefore + 1);
  CHECK(last_pulse(RF_DOWN) == 425);
  CHECK(getDisplaySpeedTenths() == 0);
  tap(1);
  CHECK(count_code(RF_DOWN) == downsBefore + 2);
  CHECK(getDisplaySpeedTenths() == 0);

  // And a decrease from a higher speed is remembered.
  for (int i = 0; i < 20; i++) tap(0);            // 2.0 km/h
  CHECK(getDisplaySpeedTenths() == 20);
  tap(1);
  CHECK(getDisplaySpeedTenths() == 19);
}

static void test_button_debounce_and_long_press() {
  reset_fakes();
  initButtons();

  // Bounce within debounce window: only one press
  set_button(BTN_UP, true);
  advance_ms(5);  readButton(BTN_UP);
  set_button(BTN_UP, false);
  advance_ms(5);  readButton(BTN_UP);
  set_button(BTN_UP, true);
  advance_ms(40);
  CHECK(readButton(BTN_UP) == NONE);            // still held, no repeat from plain readButton
  set_button(BTN_UP, false);
  advance_ms(40);
  CHECK(readButton(BTN_UP) == SHORT_PRESS);     // released quickly -> short press
  CHECK(readButton(BTN_UP) == NONE);

  // Long press fires once while held (poll like the real loop does)
  set_button(BTN_START, true);
  ButtonEvent seen = NONE;
  for (int i = 0; i < 320 && seen == NONE; i++) {
    advance_ms(10);
    ButtonEvent ev = readButton(BTN_START);
    if (ev != NONE) seen = ev;
  }
  CHECK(seen == LONG_PRESS);
  CHECK(readButton(BTN_START) == NONE);
  set_button(BTN_START, false);
  advance_ms(40); readButton(BTN_START);
  CHECK(readButton(BTN_START) == NONE);         // no duplicate short-press after long
}

static void test_hold_repeat() {
  reset_fakes();
  initButtons();

  set_button(BTN_UP, true);
  int repeats = 0;
  for (int i = 0; i < 500; i++) {               // up to 5s held
    advance_ms(10);
    if (readButtonRepeat(BTN_UP) == REPEAT) ++repeats;
  }
  // first repeat ~400ms, then every 200ms -> about (5000-400)/200 + 1 = 24
  CHECK(repeats > 18 && repeats < 30);
  set_button(BTN_UP, false);
  advance_ms(40); readButtonRepeat(BTN_UP);
  CHECK(readButtonRepeat(BTN_UP) == NONE);      // no short-press after repeats
}

// ---- display driver -------------------------------------------------------

static void test_display_boot_initializes_and_sends() {
  reset_state();
  CHECK(displayAvailable);
  CHECK(u8g2_stub_init_count() >= 1);   // controller init sequence was sent
  CHECK(u8g2_stub_send_count() >= 1);   // first frame was pushed
}

static void test_display_survives_slow_boot() {
  reset_fakes();
  // OLED powers up slower than the ESP32: first 2 probes NACK, then ACK.
  // Old code gave up after the first NACK -> display stayed dead.
  wire_fail_next(2);
  unsigned long t0 = millis();
  setup();
  CHECK(millis() - t0 < 100);           // boot does not block on the panel
  bool ok = run_until([]{ return displayAvailable; }, 1000);
  CHECK(ok);                            // fast poll picks it up as soon as it ACKs
  wire_set_down(false);
}

static void test_display_late_init_after_boot_failure() {
  reset_fakes();
  // Panel completely absent at boot: the immediate probe fails, but setup
  // must not block waiting for it.
  wire_set_down(true);
  unsigned long tBoot = millis();
  setup();
  CHECK(millis() - tBoot < 100);
  CHECK(!displayAvailable);

  // Panel appears later (power glitch cleared). Before the first successful
  // init, retries happen quickly instead of waiting the 2 s recovery interval.
  wire_set_down(false);
  unsigned long t0 = millis();
  updateDisplay("Ready", 0, 0, 0, t0 + 50, t0, 0);
  CHECK(!displayAvailable);             // still inside the 100 ms retry window

  advance_ms(100);
  unsigned long t1 = millis();
  updateDisplay("Ready", 0, 0, 0, t1, t1, 0);
  CHECK(displayAvailable);
}

static void test_display_runtime_bus_loss() {
  reset_state();
  CHECK(displayAvailable);

  // Bus goes down mid-run. The blocking recovery must give up and mark the
  // display unavailable (so displayPollInit handles retries) instead of
  // re-running a full init on every frame and freezing the controller.
  wire_set_down(true);
  advance_ms(1000);
  unsigned long t0 = millis();
  updateDisplay("Ready", 0, 0, 0, t0, t0, 0);
  CHECK(!displayAvailable);

  // Panel comes back: the throttled poll brings it up again.
  wire_set_down(false);
  advance_ms(2100);
  unsigned long t1 = millis();
  updateDisplay("Ready", 0, 0, 0, t1, t1, 0);
  CHECK(displayAvailable);
  CHECK(wire_end_count() >= 1);         // runtime recovery clears the bus
  CHECK(wire_begin_count() >= 1);
}

static void test_display_stays_up_when_idle() {
  reset_state();
  CHECK(displayAvailable);

  // A minute of idle ticking: unchanged frames take the heartbeat path
  // (probe only) and the periodic full repaint; a healthy panel must never
  // be marked offline by them.
  for (int i = 0; i < 60; i++) {
    advance_ms(1000);
    unsigned long t = millis();
    updateDisplay("Ready", 0, 0, 0, t, t, 0);
  }
  CHECK(displayAvailable);
}

static void test_display_recovers_from_transient_nack() {
  reset_state();
  CHECK(displayAvailable);

  // Panel stops ACKing in the middle of a real (changed-content) flush:
  // one retry, then offline; poll-init brings it back after the throttle.
  wire_fail_next(3);
  advance_ms(1000);
  unsigned long t0 = millis();
  updateDisplay("Ramping", 12, 3, 0, t0, t0, 5);
  CHECK(!displayAvailable);

  wire_set_down(false);   // also clears the pending NACKs
  advance_ms(2100);
  unsigned long t1 = millis();
  updateDisplay("Ready", 0, 0, 0, t1, t1, 0);
  CHECK(displayAvailable);
}

static void test_display_dedupes_frames_and_honours_force() {
  reset_state();

  int sends = u8g2_stub_send_count();

  // Changed content after the 100ms frame window -> one frame.
  advance_ms(150);
  unsigned long t = millis();
  updateDisplay("Ramping", 12, 3, 0, t, t, 10);
  CHECK(u8g2_stub_send_count() == sends + 1);

  // Identical content inside the window -> no bus traffic.
  sends = u8g2_stub_send_count();
  advance_ms(10);
  t = millis();
  updateDisplay("Ramping", 12, 3, 0, t, t, 10);
  CHECK(u8g2_stub_send_count() == sends);

  // Identical content after the window -> still no send (heartbeat probe only).
  advance_ms(150);
  t = millis();
  updateDisplay("Ramping", 12, 3, 0, t, t, 10);
  CHECK(u8g2_stub_send_count() == sends);

  // force=true bypasses the frame throttle for a changed speed.
  advance_ms(10);
  t = millis();
  updateDisplay("Ramping", 13, 3, 0, t, t, 10, true);
  CHECK(u8g2_stub_send_count() == sends + 1);
}

static void test_speed_change_forces_immediate_frame() {
  reset_state();

  int sends = u8g2_stub_send_count();
  tap(0);                       // happens inside the 100ms frame window
  CHECK(getDisplaySpeedTenths() == 1);
  CHECK(u8g2_stub_send_count() == sends + 1);
}

static void test_display_revives_after_rf_burst() {
  reset_state();

  int inits = u8g2_stub_init_count();
  int sends = u8g2_stub_send_count();

  displayNotifyRfBurst();
  advance_ms(1100);
  unsigned long t = millis();
  updateDisplay("Ready", 0, 0, 0, t, t, 0);
  CHECK(u8g2_stub_init_count() == inits + 1);
  CHECK(u8g2_stub_send_count() == sends + 1);   // revive forces a repaint

  // A burst right after a revive must not re-init again (rate limit).
  inits = u8g2_stub_init_count();
  sends = u8g2_stub_send_count();
  displayNotifyRfBurst();
  advance_ms(100);
  t = millis();
  updateDisplay("Ramping", 12, 3, 0, t, t, 10);
  CHECK(u8g2_stub_init_count() == inits);
  CHECK(u8g2_stub_send_count() == sends + 1);   // content change still flushes

  // After the guard window the pending burst triggers a revive.
  advance_ms(1100);
  t = millis();
  updateDisplay("Ramping", 12, 3, 0, t, t, 10);
  CHECK(u8g2_stub_init_count() == inits + 1);
}

static void test_display_periodic_revive() {
  reset_state();

  int inits = u8g2_stub_init_count();
  for (int i = 0; i < 105; i++) {               // 10.5s idle
    advance_ms(100);
    unsigned long t = millis();
    updateDisplay("Ready", 0, 0, 0, t, t, 0);
  }
  CHECK(u8g2_stub_init_count() == inits + 1);
  CHECK(displayAvailable);
}

static void test_rf_send_notifies_display() {
  reset_state();

  int inits = u8g2_stub_init_count();
  tap(0);                                       // rfSend() -> displayNotifyRfBurst()
  CHECK(count_code(RF_UP) == 1);

  advance_ms(1100);
  unsigned long t = millis();
  updateDisplay("Ready", 0, 0, 0, t, t, 0);
  CHECK(u8g2_stub_init_count() == inits + 1);
}

// ---- settings menu --------------------------------------------------------

static void test_menu_opens_and_edits_settings() {
  reset_state();
  CHECK(!menuIsActive());

  hold(2, 3100);                                // long START -> open menu
  CHECK(menuIsActive());
  advance_ms(600);                              // menu ignores START for 500ms
  loop();

  // Browse to Base (item 1), enter edit mode, bump it by one.
  tap(0);
  tap(2);
  int before = baseTenths;
  tap(0);
  CHECK(baseTenths == before + 1);
  tap(2);                                       // leave edit mode (saves)
  CHECK(menuIsActive());

  hold(2, 3100);                                // save & exit
  CHECK(!menuIsActive());
}

// ---- walking sequence -----------------------------------------------------

static void test_full_walk_sequence() {
  reset_state();

  const int baseTenths_ = 40;   // defaults (NVS stubbed to defaults)
  const int step_ = 35;

  tap(2); // START -> begin walk

  // Phase 1: STOP sent immediately
  CHECK(count_code(RF_STOP) == 1);
  CHECK(last_pulse(RF_STOP) == 422);

  // Phase 2: START after 20s
  bool ok = run_until([]{ return count_code(RF_START) == 1; }, 25000);
  CHECK(ok);
  CHECK(last_pulse(RF_START) == 424);

  // Phase 3: ramp 1.0 -> base after 10s: base-10 UP signals at 200ms spacing
  ok = run_until([&]{ return count_code(RF_UP) >= baseTenths_ - 10; }, 20000);
  CHECK(ok);
  CHECK(getDisplaySpeedTenths() == baseTenths_);

  // Warm-up hold: 3 min without any RF, then first fast ramp (+35)
  run_until([&]{ return count_code(RF_UP) >= baseTenths_ - 10 + step_; },
            3 * 60000UL + 30000UL);
  CHECK(count_code(RF_UP) == baseTenths_ - 10 + step_);

  // Full interval cycles: 4 more fast->slow transitions after the first pair
  // Total expected: UP: (base-10) + step*5, DOWN: step*5 ... plus cooldown 40 DOWN
  ok = run_until([]{ return !walkActive; }, 40 * 60000UL);
  CHECK(ok);

  int up_total   = count_code(RF_UP);
  int down_total = count_code(RF_DOWN);
  printf("  up=%d down=%d\n", up_total, down_total);
  CHECK(up_total == (baseTenths_ - 10) + step_ * 5);
  CHECK(down_total == step_ * 5 + 40);
  CHECK(getDisplaySpeedTenths() == 0);
}

static void test_full_walk_without_cooldown() {
  reset_state();
  phaseDurationMinutes = 1;
  cooldownEnabled = 0;

  const int baseTenths_ = 40;
  const int step_ = 35;

  tap(2);
  bool ok = run_until([]{ return !walkActive; }, 20 * 60000UL);
  CHECK(ok);

  int up_total   = count_code(RF_UP);
  int down_total = count_code(RF_DOWN);
  printf("  no-cooldown up=%d down=%d\n", up_total, down_total);
  CHECK(up_total == (baseTenths_ - 10) + step_ * 5);
  CHECK(down_total == step_ * 5);               // no gradual cooldown
  CHECK(getDisplaySpeedTenths() == 0);
  CHECK(treadmill_speed_after_log() == 0);      // belt must actually be stopped
  CHECK(count_code(RF_STOP) >= 2);              // initial + final stop
}

static void test_full_walk_custom_base_ends_stopped() {
  reset_state();
  phaseDurationMinutes = 1;
  baseTenths = 60;                              // 6.0 km/h, not the 4.0 default

  const int step_ = 35;

  tap(2);
  bool ok = run_until([]{ return !walkActive; }, 20 * 60000UL);
  CHECK(ok);

  CHECK(count_code(RF_UP) == (60 - 10) + step_ * 5);
  // Cooldown must undo the actual current speed, not a hardcoded 40 signals.
  CHECK(count_code(RF_DOWN) == step_ * 5 + 60);
  CHECK(getDisplaySpeedTenths() == 0);
  CHECK(treadmill_speed_after_log() == 0);
}

static void test_no_stop_before_start_when_disabled() {
  reset_state();
  stopBeforeStart = 0;

  tap(2);                                       // begin walk
  CHECK(count_code(RF_STOP) == 0);              // phase 1 skipped
  bool ok = run_until([]{ return count_code(RF_START) == 1; }, 25000);
  CHECK(ok);

  tap(2);                                       // stop to clean up
  ok = run_until([]{ return !walkActive; }, 5000);
  CHECK(ok);
  CHECK(count_code(RF_STOP) == 1);
}

static void test_stop_mid_walk_sends_stop_and_resets() {
  reset_state();

  tap(2);                                        // start walk
  run_until([]{ return count_code(RF_START) == 1; }, 25000);
  advance_ms(12000);
  loop();                                        // into ramp/warmup area

  tap(2);                                        // second START press = stop request
  bool stopped = run_until([]{ return getDisplaySpeedTenths() == 0; }, 5000);
  CHECK(stopped);
  CHECK(count_code(RF_STOP) >= 2);               // initial + stop
  CHECK(last_pulse(RF_STOP) == 422);

  // Restarting works cleanly
  tap(2);
  CHECK(count_code(RF_STOP) >= 3);
}

int main() {
  // Menu test must run while idle; later tests leave walks running/stopped.
  test_menu_opens_and_edits_settings();
  test_manual_buttons_send_rf();
  test_button_debounce_and_long_press();
  test_hold_repeat();
  test_display_boot_initializes_and_sends();
  test_display_survives_slow_boot();
  test_display_late_init_after_boot_failure();
  test_display_runtime_bus_loss();
  test_display_stays_up_when_idle();
  test_display_recovers_from_transient_nack();
  test_display_dedupes_frames_and_honours_force();
  test_speed_change_forces_immediate_frame();
  test_display_revives_after_rf_burst();
  test_display_periodic_revive();
  test_rf_send_notifies_display();
  test_full_walk_sequence();
  test_full_walk_without_cooldown();
  test_full_walk_custom_base_ends_stopped();
  test_no_stop_before_start_when_disabled();
  test_stop_mid_walk_sends_stop_and_resets();

  printf("\n%d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
