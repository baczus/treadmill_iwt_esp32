#include "Wire.h"

TwoWire Wire;

static int g_nack_remaining = 0;
static bool g_down = false;

int TwoWire::endTransmission() {
  if (g_down) return 1;  // panel absent / bus stuck: permanent NACK
  if (g_nack_remaining > 0) { --g_nack_remaining; return 1; }
  return 0;
}

void wire_fail_next(int n) { g_nack_remaining = n; }
void wire_set_down(bool down) { g_down = down; g_nack_remaining = 0; }
