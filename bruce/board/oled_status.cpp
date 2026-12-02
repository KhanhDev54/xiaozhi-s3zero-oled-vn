#include "oled_status.h"
#include "oled_font.h"

#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <globals.h>

// Wired as in the Xiaozhi build: SDA 8, SCL 9, address 0x3C.
static constexpr uint8_t OLED_ADDR = 0x3C;
static constexpr int OLED_SDA = 8;
static constexpr int OLED_SCL = 9;
static constexpr int COLS = 21; // 128 / 6
static constexpr int ROWS = 8;  // 64 / 8

static bool oledFound = false;
static char shown[ROWS][COLS + 1];

static bool oledCmd(const uint8_t *cmds, size_t n) {
    Wire.beginTransmission(OLED_ADDR);
    Wire.write(0x00); // control byte: command stream
    Wire.write(cmds, n);
    return Wire.endTransmission() == 0;
}

static void oledRow(int row, const char *text) {
    const uint8_t pos[] = {
        0x21, 0, 127,                     // column range
        0x22, (uint8_t)row, (uint8_t)row, // page range
    };
    if (!oledCmd(pos, sizeof(pos))) return;

    uint8_t buf[128];
    memset(buf, 0, sizeof(buf));
    for (int c = 0; c < COLS && text[c]; c++) {
        char ch = text[c];
        if (ch < 32 || ch > 126) ch = '?';
        memcpy_P(&buf[c * 6], &oled_font5x7[(ch - 32) * 5], 5);
    }
    // Send in chunks: the ESP32 Wire buffer is 128 bytes including the control byte.
    for (int off = 0; off < 128; off += 32) {
        Wire.beginTransmission(OLED_ADDR);
        Wire.write(0x40); // control byte: data stream
        Wire.write(&buf[off], 32);
        Wire.endTransmission();
    }
}

static void setLine(char (&lines)[ROWS][COLS + 1], int row, const String &s) {
    snprintf(lines[row], COLS + 1, "%s", s.c_str());
}

static void buildLines(char (&lines)[ROWS][COLS + 1]) {
    memset(lines, 0, sizeof(char) * ROWS * (COLS + 1));
    setLine(lines, 0, "BRUCE  - WebUI");
    setLine(lines, 1, "---------------------");

    wifi_mode_t mode = WiFi.getMode();
    bool ap = mode == WIFI_AP || mode == WIFI_AP_STA;
    if (ap) {
        setLine(lines, 2, "WiFi: " + bruceConfig.wifiAp.ssid);
        setLine(lines, 3, "Pass: " + bruceConfig.wifiAp.pwd);
        setLine(lines, 4, "IP: " + WiFi.softAPIP().toString());
    } else if (WiFi.isConnected()) {
        setLine(lines, 2, "WiFi: " + WiFi.SSID());
        setLine(lines, 3, "Signal: " + String(WiFi.RSSI()) + " dBm");
        setLine(lines, 4, "IP: " + WiFi.localIP().toString());
    } else {
        setLine(lines, 2, "WiFi: dang ket noi...");
    }

    setLine(lines, 5, "User: " + bruceConfig.webUI.user);
    setLine(lines, 6, "Pass: " + bruceConfig.webUI.pwd);

    uint32_t s = millis() / 1000;
    char tail[COLS + 1];
    snprintf(
        tail,
        sizeof(tail),
        "%s %02lu:%02lu:%02lu",
        isWebUIActive ? "WebUI ON " : "WebUI OFF",
        (unsigned long)(s / 3600),
        (unsigned long)(s / 60 % 60),
        (unsigned long)(s % 60)
    );
    setLine(lines, 7, tail);
}

static void oledTask(void *) {
    for (;;) {
        char lines[ROWS][COLS + 1];
        buildLines(lines);
        for (int r = 0; r < ROWS; r++) {
            if (strcmp(lines[r], shown[r]) != 0) {
                oledRow(r, lines[r]);
                memcpy(shown[r], lines[r], COLS + 1);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void oledStatusBegin() {
    Wire.begin(OLED_SDA, OLED_SCL); // no-op if Bruce already started Wire on these pins
    Wire.beginTransmission(OLED_ADDR);
    oledFound = Wire.endTransmission() == 0;
    if (!oledFound) return;

    // Same orientation as the Xiaozhi build (mirror X + Y = A1 / C8).
    static const uint8_t init[] = {
        0xAE,       // display off
        0xD5, 0x80, // clock
        0xA8, 0x3F, // multiplex 64
        0xD3, 0x00, // offset 0
        0x40,       // start line 0
        0x8D, 0x14, // charge pump on
        0x20, 0x00, // horizontal addressing
        0xA1,       // segment remap
        0xC8,       // COM scan descending
        0xDA, 0x12, // COM pins
        0x81, 0x8F, // contrast
        0xD9, 0xF1, // pre-charge
        0xDB, 0x40, // VCOMH
        0xA4,       // follow RAM
        0xA6,       // normal (not inverted)
        0xAF,       // display on
    };
    oledCmd(init, sizeof(init));

    memset(shown, 0xFF, sizeof(shown)); // force a full first draw
    for (int r = 0; r < ROWS; r++) shown[r][COLS] = 0;
    for (int r = 0; r < ROWS; r++) {
        oledRow(r, "");
        shown[r][0] = 0;
    }
    xTaskCreate(oledTask, "oledStatus", 4096, nullptr, 1, nullptr);
}
