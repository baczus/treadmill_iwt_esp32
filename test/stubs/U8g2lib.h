// Minimal U8g2 stand-in for host-side tests.
//
// display.cpp uses U8g2's full-buffer API. This stub models just enough of it
// for the firmware logic to run on a PC: a 128x64 framebuffer, deterministic
// drawing (so frame hashes change with content) and counters that let tests
// observe controller re-inits and actual buffer flushes.
#pragma once
#include "Arduino.h"
#include <cstdint>
#include <cstring>

#define U8G2_R0 0
#define U8G2_R1 1
#define U8G2_R2 2
#define U8G2_R3 3
#define U8X8_PIN_NONE 255

// Fonts are opaque blobs in the real library; tests only need their address.
inline const uint8_t u8g2_font_6x10_tf[1] = {0};
inline const uint8_t u8g2_font_9x15_tf[1] = {0};

// Call counters shared between display.cpp and the tests.
inline int& u8g2_stub_init_count() { static int n = 0; return n; }
inline int& u8g2_stub_send_count() { static int n = 0; return n; }
inline void u8g2_stub_reset_counters() {
  u8g2_stub_init_count() = 0;
  u8g2_stub_send_count() = 0;
}

struct U8g2Stub {
  uint8_t buf[1024];   // 128x64 pixels, packed in 8 pages

  U8g2Stub(int, int, int, int) { memset(buf, 0, sizeof(buf)); }

  void setBusClock(uint32_t) {}
  void setI2CAddress(uint8_t) {}
  bool begin() { return true; }
  void initDisplay() { ++u8g2_stub_init_count(); }
  void setPowerSave(uint8_t) {}

  uint8_t* getBufferPtr() { return buf; }
  int getBufferTileWidth() const { return 16; }
  int getBufferTileHeight() const { return 8; }
  void clearBuffer() { memset(buf, 0, sizeof(buf)); }
  void sendBuffer() { ++u8g2_stub_send_count(); }

  void setFontPosTop() {}
  void setFontMode(uint8_t) {}
  void setDrawColor(uint8_t) {}
  void setFont(const uint8_t*) {}

  int getStrWidth(const char* s) const {
    return s ? static_cast<int>(strlen(s)) * 6 : 0;
  }

  void drawStr(int x, int y, const char* s) {
    uint32_t h = 2166136261u;                  // FNV-1a over the text
    for (const char* p = s; p && *p; ++p) {
      h ^= static_cast<uint8_t>(*p);
      h *= 16777619u;
    }
    h ^= static_cast<uint32_t>(x * 31 + y * 17);
    mark(x, y, getStrWidth(s), 10, h);
  }

  void drawFrame(int x, int y, int w, int h) {
    mark(x, y, w, h, 0x9E3779B9u);
  }

  void drawBox(int x, int y, int w, int h) {
    mark(x, y, w, h, 0x85EBCA6Bu);
  }

private:
  // Touch pixels deterministically from `seed`, clipping to the panel. The
  // first pixel is always set so even an all-zero seed leaves a mark.
  void mark(int x, int y, int w, int h, uint32_t seed) {
    if (w <= 0 || h <= 0) return;
    for (int yy = 0; yy < h; ++yy) {
      int py = y + yy;
      if (py < 0 || py >= 64) continue;
      for (int xx = 0; xx < w; ++xx) {
        int px = x + xx;
        if (px < 0 || px >= 128) continue;
        bool on = ((seed >> ((xx + yy) % 32)) & 1u) || (xx == 0 && yy == 0);
        if (on) buf[(py / 8) * 128 + px] ^= static_cast<uint8_t>(1u << (py % 8));
      }
    }
  }
};

using U8G2_SSD1306_128X64_NONAME_F_HW_I2C = U8g2Stub;
using U8G2_SH1106_128X64_NONAME_F_HW_I2C = U8g2Stub;
