# Сторонній код і ліцензії · Third-party code and licenses

IP-камера на ESP32-CAM · Copyright 2026 [roman885-85](https://github.com/roman885-85). [Apache-2.0](LICENSE).

| Компонент · Component | Де · Where | Ліцензія · License |
|---|---|---|
| [esp32-camera](https://github.com/espressif/esp32-camera) 2.2.0, Espressif | `components/esp32-camera/` — **змінена копія · modified copy**: `driver/cam_hal.c`, `driver/sccb-ng.c`, `target/esp32/ll_cam.c`, `sensors/ov3660.c`, `CMakeLists.txt`; `driver/sccb-bb.c` — наш · ours | Apache-2.0; файли OpenMV · OpenMV files — MIT |
| [ESP-IDF](https://github.com/espressif/esp-idf) 5.5, Espressif (FreeRTOS, lwIP, Mbed TLS, cJSON, …) | завантажується під час збірки, входить у прошивку · downloaded at build time, part of the binary | Apache-2.0 та інші · and others |
| [esp_jpeg](https://components.espressif.com/components/espressif/esp_jpeg) 1.3.2, Espressif (TJpgDec, ChaN) | так само · same | Apache-2.0, TJpgDec |
| [mdns](https://components.espressif.com/components/espressif/mdns) 1.15.1, Espressif | так само · same | Apache-2.0 |
| [esp_audio_codec](https://components.espressif.com/components/espressif/esp_audio_codec) 2.7.0, Espressif | так само · same | Espressif Modified MIT: **лише для виробів Espressif · only for use with Espressif products** |
| FFmpeg, libx264 | не входять; їх установлює мастер моста · not included, installed by the bridge wizard | LGPL / GPL |

Розкладка веб-меню і частина ідей перегляду (профілі, фільтри, галерея, гарячі клавіші) — за зразком
[ESP32CAM-ONVIF](https://github.com/John-Varghese-EH/ESP32CAM-ONVIF) (John Varghese, Apache-2.0).
The web UI layout and some viewer ideas follow ESP32CAM-ONVIF by John Varghese (Apache-2.0).

Synology, Hikvision, Home Assistant та інші назви належать їхнім власникам; проєкт із ними не пов'язаний.
Synology, Hikvision, Home Assistant and other names belong to their owners; this project is not affiliated with them.
