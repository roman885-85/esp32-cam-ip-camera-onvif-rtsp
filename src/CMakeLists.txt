idf_component_register(
    SRCS "main.c" "plat_esp.c" "net_esp.c" "cam_esp.c" "audio_esp.c"
         "util.c" "auth.c" "log.c" "cfg.c" "media.c" "audio.c" "rtp.c" "rtsp.c"
         "http.c" "onvif.c" "motion.c" "mqtt.c" "wsd.c" "web.c" "light.c" "venc.c" "micv.c" "h264enc.c" "update.c" "web_assets.c"
    INCLUDE_DIRS "."
    REQUIRES esp32-camera mdns esp_audio_codec json nvs_flash esp_wifi esp_netif esp_event app_update
             esp_driver_i2s esp_driver_ledc esp_driver_gpio espcoredump spi_flash lwip esp_timer pthread
             esp_app_format esp_partition esp_http_client mbedtls
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation -Wno-unused-function)
# кодер H.264: найгарячіший код прошивки — повна оптимізація швидкості
# Кодер H.264: -Os, а не -O3. З -O3 код кодера ≈ 65 КБ, а кеш команд з флеша на ESP32 — 32 КБ (спільний з даними PSRAM): код весь час вибивається з кешу.
set_source_files_properties(h264enc.c PROPERTIES COMPILE_OPTIONS "-Os")
