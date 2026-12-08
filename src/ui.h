#pragma once
#include "state.h"

struct UiStatus {
  bool demo = false;
  bool jkReleased = false;
  uint32_t jkReleaseLeftMs = 0;
  bool jkConnected = false;
  char jkDetail[80] = "";
  int clockH = -1, clockM = -1;  // -1 = no clock
  int x3Battery = -1;
};

void uiBegin();
// Draws the dashboard into the framebuffer. Returns a short signature of what is
// shown, so the caller can skip refreshes when nothing visible changed.
uint32_t uiRender(const AllData &d, const UiStatus &st, uint32_t staleMs);
// Dump the framebuffer over serial (tools/grab_screen.py turns it into a PNG).
void uiDumpFrame();
// Screen left showing while the X3 is off.
void uiRenderOff(const AllData &d, uint32_t staleMs);
