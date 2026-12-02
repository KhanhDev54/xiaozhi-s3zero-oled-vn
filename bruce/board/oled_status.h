#pragma once
// Small status screen for the board's SSD1306 128x64 OLED.
// Bruce itself runs headless (USE_DUMMY_TFT); this only shows how to reach the
// WebUI plus a few status lines, refreshed once a second from its own task.

void oledStatusBegin();
