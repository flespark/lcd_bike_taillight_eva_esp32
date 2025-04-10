# MJPEG stream file decode demo

this demo load MJPEG stream file from SD card and play it in screen. NOTICE: SD card and sreen share same SPI bus

### Setup
- Install Arduino IDE
- Config appropriate network proxy in IDE preference, setup esp32 support, refer to https://docs.espressif.com/projects/arduino-esp32/en/latest/installing.html. And install required libraries which header include indicate in code(GFX Library for Arduino, lvgl)
- `Select other board and port` to choose a board with same USB to serial chip(CH34x). Then build(Verify) and upload