#ifndef DISPLAY_H
#define DISPLAY_H

extern bool displayAvailable;

void initDisplay();
void displayPollInit(unsigned long now);
// Call right after every RF transmission: the burst may have corrupted the
// SSD1306's registers, so the next flush re-initializes the controller.
void displayNotifyRfBurst();
void updateDisplay(const char* status, int speedTenths, int walkPhase, int intervalPair,
                   unsigned long now, unsigned long phaseStart, int totalSec, bool force = false);
void updateMenuDisplay(bool editMode, int selection, int stepVal, int baseVal, int stopVal, int coolVal, int phaseMin);

#endif
