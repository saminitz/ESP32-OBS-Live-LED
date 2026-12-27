# ESP32 OBS Live LED & Twitch Web Interface (German)(work in progress)
An Arduino script that uses the [obs-websocket](https://github.com/obsproject/obs-websocket) to connect to [OBS Studio](https://github.com/obsproject/obs-studio) and set the to the ESP32 connected LEDs to a specific color.
All settings are controlled via a web interface. The website has a Twitch theme.

### Setup
1. Copy `include/secrets.example.h` to `include/secrets.h` and enter your WiFi data and the IP address of the PC running OBS (`secrets.h` is ignored by git)
2. Build and upload the firmware and the filesystem image (`data` folder) with PlatformIO

### Implemented Features ✓
- Control connected LEDs according to the OBS status
- Supports obs-websocket 4.x and 5.x, the version is detected automatically (ports 4455, 4444 and 4446)
- Recognizes if OBS is already live when the ESP32 is switched on
- Reachable in the local network at http://twitch-led-schild.local (mDNS)
- Web Interface (German)
  - Save and load settings from ESP32 storage
  - Regulation of streaming and recording color
  - Regulation of the brightness
  - Time schedule after which the LEDs do not turn on even if OBS is still live
  - Manual control of the LEDs
  - Manual color
  - Access log via "/log"

### Coming Features 🕑
- Web Interface
  - Time schedule for manual control
