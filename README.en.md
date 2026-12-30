# ESP32-CAM IP camera: RTSP, ONVIF, audio, web UI

[☕ Buy the author a coffee](https://ko-fi.com/romanbarakov)

[![Release](https://img.shields.io/github/v/release/roman885-85/esp32-cam-ip-camera-onvif-rtsp)](https://github.com/roman885-85/esp32-cam-ip-camera-onvif-rtsp/releases/latest)
[![Build](https://github.com/roman885-85/esp32-cam-ip-camera-onvif-rtsp/actions/workflows/ci.yml/badge.svg)](https://github.com/roman885-85/esp32-cam-ip-camera-onvif-rtsp/actions/workflows/ci.yml)
[![License](https://img.shields.io/badge/license-Apache--2.0-blue)](LICENSE)

[Українська](README.md) · **English**

Firmware that turns an **AI-Thinker ESP32-CAM** with an I2S microphone into a regular network camera. Video recorders (ONVIF, RTSP) and Home Assistant
can use it, and everything is set up in a built-in web UI. There is no cloud and no account. The web UI and the manual are in Ukrainian.

It comes with a **bridge**, a service for Synology, Linux, macOS or Windows. The bridge turns the camera streams into H.264 with audio for recorders that
reject MJPEG or ignore its audio. The camera does not depend on it: if the bridge stops, the camera serves recorders directly again.

![Camera web UI showing the simulator's test picture](docs/img/menu.jpg)

## Quick start

1. **Download** `esp32cam-ipcam-…-full.bin` from the [latest release](https://github.com/roman885-85/esp32-cam-ip-camera-onvif-rtsp/releases/latest).
2. **Flash** it at address `0x0`, in Chrome with [esptool-js](https://espressif.github.io/esptool-js/) or from the command line:

   ```
   esptool.py --chip esp32 --baud 460800 write_flash 0x0 esp32cam-ipcam-*-full.bin
   ```

   Without an ESP32-CAM-MB base board, connect GPIO0 to GND and press RST before flashing. Afterwards disconnect GPIO0 and press RST again.
3. **Connect your phone** to the `IPCam-XXXX` Wi-Fi network (password `12345678`) and open `http://192.168.4.1`. Set the camera password and your Wi-Fi.
4. **Open** `http://ipcam-xxxx.local` (the exact name is shown on screen) and add the camera to your recorder: ONVIF, port 80, user `admin`.

Microphone wiring, night lighting, Synology, Hikvision, the bridge and troubleshooting are covered in the [manual](docs/ПОСІБНИК.md) (Ukrainian).

## Features

| Feature | Details |
|---|---|
| Video | MJPEG from the sensor's hardware encoder, 20 resolutions from 96×96 to 2048×1536; H.264 from the camera's own software encoder up to 800×600 |
| Audio | I2S microphone; G.711 µ-law and A-law 8 kHz, PCM 16 kHz; automatic gain, hum filter, live level meter |
| RTSP | TCP and UDP, two streams, up to 5 clients, Digest or Basic authentication |
| ONVIF | Device, Media, Imaging, Events; network discovery; video and image settings from the recorder, limited to an allow list if you want |
| HTTP | Snapshot `/snapshot.jpg`, video `/mjpeg`, audio `/audio.wav` |
| Web UI | Live view with sound, every setting with an explanation, log, resource graphs, phone layout |
| Night | Automatic black-and-white mode; controls the white LED or an IR illuminator on IO4 by measured light |
| Motion | On-camera motion detection, ONVIF events (PullPoint) and MQTT |
| Smart home | MQTT with Home Assistant discovery |
| Bridge | Up to 32 cameras: H.264 + G.711, RTSP and ONVIF for recorders, camera menus over VPN, setup wizard for Windows and macOS |
| Updates | From GitHub by button or at night, from a file, or by cable; SHA-256 check, and rollback if the new version does not start |

## Compatibility

✅ tested on real hardware · 🧪 tested only in the simulator or with a test program · ❔ should work, not tested · ❌ does not work

### Board and parts

| Part | Status | Notes |
|---|---|---|
| AI-Thinker ESP32-CAM with OV3660 | ✅ | ESP32-D0WD-V3, 4 MB flash, 4 MB PSRAM; all development was done on it |
| ESP32 chips older than revision 3.0 | ❌ | The release is built for revision 3.0 and newer (check with `esptool.py chip_id`). Older chips need your own build |
| OV2640 and OV5640 sensors | ❔ | Supported by the driver; the menu adapts its limits |
| Boards without PSRAM | ❌ | Frames are stored in PSRAM |
| ESP32-S3 and other camera boards | ❌ | Different pins and chip |
| MEMS microphones with 24-bit I2S output (INMP441, ICS-43434, MSM261) | ✅ | On IO13, IO14, IO15; [wiring](web/wiring.svg) |
| SPH0645 microphone | ❔ | Has its own option in the menu |
| Analog and PDM microphones | ❌ | Reasons are in manual section 3 |
| IR illuminator through a MOSFET | 🧪 | [Wiring](web/ir_wiring.svg); the logic was tested in the simulator |
| microSD card | ❌ | Its pins are used by the microphone; recording is done by the recorder |

### Recorders and software

| Product | Directly from the camera | Through the bridge |
|---|---|---|
| **Synology Surveillance Station** (DVA1622, DSM 7.4) | ✅ MJPEG up to Full HD, **no audio**: Surveillance Station ignores audio with MJPEG | ✅ H.264 Full HD **with audio** |
| **Hikvision DS-7116HQHI-K1** | ❌ does not show MJPEG | ✅ H.264 Full HD with audio: picture checked with the bridge on a Mac, stream stability with the bridge on Synology |
| Other ONVIF recorders | ❔ if they accept MJPEG | ❔ H.264 + G.711 is the most widely supported pair |
| ffmpeg and software based on it | ✅ | ✅ |
| VLC | ❔ | ❔ |
| Chrome | ✅ web UI with video and audio | ✅ camera web UI through the bridge port |
| Safari, Edge, Firefox | ❔ | ❔ |
| Home Assistant over MQTT | 🧪 tested with a test broker | — |
| Software that reads MJPEG over HTTP | ❔ use `/mjpeg` | — |

### Where the bridge runs

| System | Status |
|---|---|
| Synology Container Manager (DVA1622, DSM 7.4) | ✅ in constant use; the SSH setup wizard is not tested yet |
| Linux with systemd | ✅ installation over SSH tested on Ubuntu 22.04 |
| macOS | ✅ as a user program; not tested as a system service |
| Windows 10/11 | ❔ the wizard is written but has not been run on real Windows |

## Measured performance

Board with OV3660, 2.4 GHz Wi-Fi, one viewer, JPEG compression 10.

| Resolution | Frames per second | Format |
|---|---|---|
| 640×480, 800×600 | 28 | MJPEG |
| 1024×768 (default) | 27 | MJPEG |
| 1280×720 | 17 | MJPEG |
| **1920×1080 with audio** | **17**, about 8 Mbit/s | MJPEG + G.711 |
| 1600×1200 | 14 | MJPEG |
| 2048×1536 | 11 | MJPEG |
| 320×240 | 5 | H.264, camera encoder |
| 640×480 | 1 | H.264, camera encoder |

- The limit is either the sensor or Wi-Fi: the board delivers about 8–10 Mbit/s in total for all viewers.
- The ESP32 has no hardware H.264 encoder, so the camera's own H.264 only suits small frames. Full HD in H.264 needs the bridge.
- One Full HD camera at 17 fps uses about 1.5 cores of an Intel Celeron J4125 on the bridge (`veryfast` preset).

## Bridge: H.264 and audio for recorders

![Bridge page with three cameras](docs/img/bridge.jpg)

`ipcam-bridge-….zip` is in the [release](https://github.com/roman885-85/esp32-cam-ip-camera-onvif-rtsp/releases/latest) and also inside the camera («Мережа» → «Міст»).

| Run it on | Command | Can install to |
|---|---|---|
| Windows | `install-windows.cmd` | Synology or Linux over SSH, this computer |
| macOS | `sh install-mac.command` | Synology or Linux over SSH, this Mac |
| Linux, Synology | `sudo sh install.sh` | the same machine |

Then open `http://address:8090`, set a password and add the camera. Ports: 8090 for the page, 8554 for RTSP, 8101 and up for ONVIF and each camera's menu.

## Updates through GitHub

![Update section of the web UI](docs/img/update.jpg)

- **The camera** checks the releases page once a day, shows a "new version" badge and installs it from «Налаштування» → «Оновлення прошивки». You can let it
  install at night by itself, or turn the check off.
- **The bridge** does the same on its own page: «Налаштування» → «Оновити міст».
- Files are downloaded only over HTTPS. Size and SHA-256 are checked against the release description, and a version that fails to start is rolled back.
- GitHub sees what it sees when you open the page: your IP address and the version number. The camera sends nothing else anywhere.

## Security

- You set the camera password on first start; there is no default one. The setup access point uses the password `12345678`, which you can change in the menu.
- The web UI uses plain HTTP. **Do not expose camera ports to the internet.** Use a VPN for remote access.
- A crash dump contains the camera's memory, including passwords. Do not post it publicly.

## Building

```
tools/build.sh             # firmware; needs PlatformIO, which downloads ESP-IDF 5.5 itself
tools/flash.sh --full      # first flash by cable, with a start-up check
tools/ota.sh address       # update over the network
python3 tools/test.py      # all tests without a board: camera (112), bridge (50), updates (21)
```

The camera simulator is built from the same code as the firmware: `cd host && sh gen_media.sh && make && build/ipcam-sim`, then open <http://127.0.0.1:8080>.

If you publish your own version, change `UPDATE_REPO` in `src/update.h` and `REPO` in `bridge/bridge.py`. Otherwise your devices will get updates from here.

## License

[Apache-2.0](LICENSE). Third-party code and licenses are listed in [NOTICE.md](NOTICE.md), changes by version in [CHANGELOG.md](CHANGELOG.md).
The web UI layout follows the [ESP32CAM-ONVIF](https://github.com/John-Varghese-EH/ESP32CAM-ONVIF) project by John Varghese. Thank you.
