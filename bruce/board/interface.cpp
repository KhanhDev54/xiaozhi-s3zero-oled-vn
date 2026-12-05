#include "core/bus_HAL.h"
#include "core/powerSave.h"
#include "oled_status.h"
#include <interface.h>

// Waveshare ESP32-S3 Zero + OLED 0.96" (Xiaozhi chatbot wiring), headless.
//
// Bruce's UI is not drawn on the OLED (no SSD1306 backend, and 128x64 is too
// small). Instead oled_status.cpp shows a small status screen: Wi-Fi name,
// password and IP of the WebUI, its login, and uptime. The OLED's I2C pair
// (SDA 8 / SCL 9) is also the sys/Grove I2C bus, on the one Wire controller,
// so an external I2C module can share it with the OLED (address 0x3C).
//
// Free header pins carry the external modules:
//   IR TX 13, IR RX 14, one-pin RF TX 13 / RX 14
//   SPI: SCK 15, MISO 16, MOSI 17, CS 18 (CC1101 / NRF24 / PN532 share it;
//        SD is left off by default -- see _setup_gpio)
//   UART: RX 44, TX 43
// Everything is remappable at runtime from Config > Set Device pins.

void _setup_gpio() {
    // Make USB-CDC Serial non-blocking. Bruce's BruceConfig::saveFile() dumps the
    // whole config to Serial on every save, and saveFile() runs at login time
    // (addWebUISession). When the board is plugged into a computer the CDC is
    // enumerated but usually nobody is reading it, so those writes block the
    // async web-server task and the WebUI freezes right after login (the OLED
    // task runs on its own, so its uptime keeps ticking). A 0 ms TX timeout makes
    // Serial drop bytes instead of blocking when the host isn't draining them.
    Serial.setTxTimeoutMs(0);

    bruceConfigPins.sys_i2c = {(gpio_num_t)8, (gpio_num_t)9}; // sda, scl
    bruceConfigPins.i2c_bus = {(gpio_num_t)8, (gpio_num_t)9}; // sda, scl
    setSysI2CBus(&Wire); // same pins as i2c_bus: never put Wire1 on them too
    bruceConfigPins.uart_bus = {(gpio_num_t)44, (gpio_num_t)43};   // rx, tx
    bruceConfigPins.gps_bus = {(gpio_num_t)44, (gpio_num_t)43};    // rx, tx
    bruceConfigPins.badusb_bus = {(gpio_num_t)44, (gpio_num_t)43}; // rx, tx (CH9329)

    bruceConfigPins.irTx = 13;
    bruceConfigPins.irRx = 14;
    bruceConfigPins.rfTx = 13;
    bruceConfigPins.rfRx = 14;

    // sck, miso, mosi, cs[, gdo0/ce, gdo2]
    bruceConfigPins.outer_bus = {(gpio_num_t)15, (gpio_num_t)16, (gpio_num_t)17, (gpio_num_t)18};
    // SD card left unconfigured on purpose: there is no card slot on this
    // board. serveWebUIFile() and /systeminfo call setupSdCard() on every
    // request, and with SD pins set but no card present each call re-runs a
    // slow, failing SPI SD.begin() (the mount is never cached), which stalls
    // the WebUI's async server right after login. A user who wires an SD
    // module can set these pins at runtime in Config > Set Device pins.
    bruceConfigPins.PN532_bus = {(gpio_num_t)15, (gpio_num_t)16, (gpio_num_t)17, (gpio_num_t)18};
    bruceConfigPins.CC1101_bus = {
        (gpio_num_t)15, (gpio_num_t)16, (gpio_num_t)17, (gpio_num_t)18, (gpio_num_t)14, GPIO_NUM_NC
    };
    bruceConfigPins.NRF24_bus = {
        (gpio_num_t)15, (gpio_num_t)16, (gpio_num_t)17, (gpio_num_t)18, (gpio_num_t)14, GPIO_NUM_NC
    };

    // External LED (GPIO12) off.
    pinMode(12, OUTPUT);
    digitalWrite(12, LOW);

    // No usable screen: the WebUI is the interface.
    bruceConfig.startupApp = "WebUI";
}

void _post_setup_gpio() { oledStatusBegin(); }

void _setBrightness(uint8_t brightval) {}

// Buttons are not wired into the (invisible) menus on purpose: a stray press
// could leave the WebUI's "Run in background / Exit" prompt.
void InputHandler(void) {}

void powerOff() {}
