#include "Arduino.h"
#include "RCSwitch.h"
#include "Wire.h"
#include "U8g2lib.h"
#include <vector>

SerialStub Serial;
std::vector<RFEvent> rf_log;

static unsigned long fake_ms = 0;
static int pin_state[3] = {HIGH, HIGH, HIGH};   // matches PINS[] order {7,5,6} = UP,DOWN,START

unsigned long millis() { return fake_ms; }
void delay(unsigned long ms) { fake_ms += ms; }
void delayMicroseconds(unsigned long) {}
void pinMode(int, int) {}
void digitalWrite(int, int) {}
int digitalRead(int pin) {
  // pins 7,5,6 -> index 0,1,2; anything else idles high
  int idx = (pin == 7) ? 0 : (pin == 5) ? 1 : (pin == 6) ? 2 : -1;
  return idx >= 0 ? pin_state[idx] : HIGH;
}

void advance_ms(unsigned long ms) { fake_ms += ms; }
void set_button(int idx, bool pressed) { pin_state[idx] = pressed ? LOW : HIGH; }

void reset_fakes() {
  fake_ms = 0;
  for (auto& p : pin_state) p = HIGH;
  rf_log.clear();
  wire_set_down(false);
  wire_reset_counters();
  u8g2_stub_reset_counters();
}
