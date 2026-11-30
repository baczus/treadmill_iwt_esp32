#pragma once
#include "Arduino.h"

// Call counters let tests verify that the I2C bus-clear path actually ran.
inline int& wire_begin_count() { static int n = 0; return n; }
inline int& wire_end_count() { static int n = 0; return n; }
inline void wire_reset_counters() { wire_begin_count() = 0; wire_end_count() = 0; }

struct TwoWire {
  void begin(int, int, uint32_t = 0) { ++wire_begin_count(); }
  void end() { ++wire_end_count(); }
  void setTimeOut(int) {}
  void beginTransmission(int) {}
  size_t write(int) { return 1; }
  int endTransmission();
};
extern TwoWire Wire;

// Fault injection for display tests: next N transmissions NACK.
void wire_fail_next(int n);
void wire_set_down(bool down);
