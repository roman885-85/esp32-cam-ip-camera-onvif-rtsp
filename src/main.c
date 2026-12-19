// IP-камера на ESP32-CAM: запуск служб.
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "audio.h"
#include "auth.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "http.h"
#include "light.h"
#include "media.h"
#include "motion.h"
#include "mqtt.h"
#include "nvs_flash.h"
#include "plat.h"
#include "plat_esp.h"
#include "rtsp.h"
#include "update.h"
#include "web.h"
#include "wsd.h"

#define TAG "main"
#define RED_LED 33  // червоний світлодіод на звороті плати (світить при низькому рівні)

// Повідомлення ESP-IDF (Wi-Fi, драйвери) — і в UART, і в журнал веб-меню.
static int log_hook(const char *fmt, va_list ap) {
    char line[200];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(line, sizeof line, fmt, ap2);
    va_end(ap2);
    if (n > 0) log_raw(line, (size_t)n < sizeof line ? (size_t)n : sizeof line - 1);
    return vprintf(fmt, ap);
}

// Безпечний запуск: камера кілька разів підряд перезавантажилась через збій (програма, сторожовий таймер, живлення).
// Повертаємо перевірений режим (MJPEG, без команд регістратора) і зберігаємо його, щоб після кожного вмикання не
// потрапляти в те саме (17.12.2026: Synology записав у камеру H.264 320×320, і камера зникла з мережі).
static void safe_mode(int streak) {
    cfg_lock();
    int was = g_cfg.codec;
    g_cfg.codec = VC_JPEG;
    g_cfg.onvif_set = false;
    g_cfg.onvif_h264 = false;
    if (streak >= 5) {  // і так не допомагає — менше навантаження
        int vga = fsize_find(640, 480);
        if (vga >= 0) g_cfg.fsize = (uint8_t)vga;
        if (g_cfg.fps > 15) g_cfg.fps = 15;
    }
    cfg_unlock();
    int rc = cfg_save();
    LOGE(TAG, "БЕЗПЕЧНИЙ РЕЖИМ: %d запусків підряд закінчились збоєм — MJPEG%s, команди регістратора вимкнено%s%s", streak,
         streak >= 5 ? " 640×480, до 15 кадр/с" : "", was == VC_H264 ? " (був H.264)" : "", rc == 0 ? ", збережено" : " (не збережено!)");
}

void app_main(void) {
    log_init();
    esp_log_set_vprintf(log_hook);
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // розділ NVS пошкоджений або іншого формату — інакше налаштування не зберегти
        nvs_flash_erase();
        nvs_flash_init();
    }
    LOGI(TAG, "%s %s, запуск: %s, розділ %s", FW_NAME, FW_VERSION, plat_reset_reason(), plat_running_partition());
    {
        char os[160];
        plat_ota_state_text(os, sizeof os);
        LOGI(TAG, "прошивки: %s", os);
    }
    size_t cd = plat_coredump_size();
    if (cd) LOGW(TAG, "у пам'яті є дамп минулого збою (%u байт) — «Система → Дамп збою»", (unsigned)cd);

    cfg_load();
    {
        int streak = plat_boot_streak();
        if (streak >= 3) safe_mode(streak);
    }
    auth_init();
    media_init();
    net_init();
    if (camera_start() != 0) LOGE(TAG, "працюємо без камери — перевірте шлейф і живлення");
    audio_init();
    audio_esp_init();
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    light_start();
    motion_start();
    mqtt_start();
    plat_time_apply(&c);
    http_start(web_handle);
    rtsp_start();
    wsd_start();
    update_start();
    if (cfg_setup_needed()) LOGW(TAG, "перше налаштування: задайте пароль адміністратора у веб-меню");

    gpio_reset_pin(RED_LED);
    gpio_set_direction(RED_LED, GPIO_MODE_OUTPUT);
    bool confirmed = false;
    for (int tick = 0;; tick++) {
        // червоний: часто блимає — немає камери; повільно — немає мережі; згаслий — усе гаразд
        bool on;
        if (!camera_ok())
            on = tick % 2;
        else if (!net_sta_connected())
            on = (tick / 4) % 2;
        else
            on = false;
        gpio_set_level(RED_LED, on ? 0 : 1);
        if (tick == 1200) plat_boot_stable();  // 5 хв без збою — лічильник збоїв підряд скинуто
        if (!confirmed && tick >= 40) {  // 10 с після запуску служб (HTTP піднято — оновити можна знову): нова прошивка придатна
            plat_ota_confirm_if_pending();
            confirmed = true;
        }
        plat_sleep_ms(250);
    }
}
