# Install firmware v9.5

1. [Download the repository ZIP](https://github.com/yudothat22/CYD-Commander-Life-Tracker/archive/refs/heads/main.zip) and extract it.
2. Install [Arduino IDE](https://www.arduino.cc/en/software).
3. Add `https://espressif.github.io/arduino-esp32/package_esp32_index.json` to Additional Boards Manager URLs in Preferences.
4. Install `esp32` by Espressif Systems in Boards Manager and `LovyanGFX` in Library Manager. Other included libraries are provided by the ESP32 core.
5. Open `firmware/Commander_Counter_v9_5/Commander_Counter_v9_5.ino`.
6. Disconnect the battery; connect the CYD with a USB data cable and select its serial port.
7. Select the board, flash size, partition scheme and core version matching the hardware. Board and partition settings depend on the display revision and installed ESP32 core. Verify the sketch compiles for your selected configuration before uploading.
8. Click Verify, then Upload. Test display, touch, life, commander damage, poison, tax, wireless sync and game resume.
9. Set a nickname and color. Use v9.5 on every device.

