# Install firmware v9.5

1. Download the repository ZIP and extract it.
2. Install [Arduino IDE](https://www.arduino.cc/en/software).
3. Add `https://espressif.github.io/arduino-esp32/package_esp32_index.json` to Additional Boards Manager URLs in Preferences.
4. Install `esp32` by Espressif Systems in Boards Manager and `LovyanGFX` in Library Manager. Other included libraries are provided by the ESP32 core.
5. Open `firmware/Commander_Counter_v9_5/Commander_Counter_v9_5.ino`.
6. Disconnect the battery; connect the CYD with a USB data cable and select its serial port.
7. Select the board, flash size, partition scheme and core version matching the hardware. Exact known-working settings for this release are pending confirmation.
8. Click Verify, then Upload. Test display, touch, life, commander damage, poison, tax, wireless sync and game resume.
9. Set a nickname and color. Use v9.5 on every device.

Hardware target from source: JC2432W328C, ST7789 240×320; SPI SCLK 14, MOSI 13, DC 2, CS 15; backlight 27; touch SDA 33, SCL 32, reset 25, address 0x15. No precompiled firmware is supplied. The privacy-cleaned source has not been compiled or physically tested for this release.
