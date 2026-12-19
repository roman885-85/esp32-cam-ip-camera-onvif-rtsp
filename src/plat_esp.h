// Внутрішні оголошення платформи ESP32 (між main.c, plat_esp.c, net_esp.c, cam_esp.c, audio_esp.c).
#pragma once
#include <stdbool.h>

const char *plat_reset_reason(void);
void plat_ota_confirm_if_pending(void);

void net_init(void);       // Wi-Fi, точка доступу, mDNS, DNS-перехоплення для першого налаштування
bool net_sta_connected(void);
bool net_ap_active(void);

int camera_start(void);        // 0 — камера працює
bool camera_ok(void);

void audio_esp_init(void); // потік захоплення I2S
