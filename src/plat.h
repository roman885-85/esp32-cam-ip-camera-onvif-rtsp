// Шар платформи: те, що різне на ESP32 (plat_esp.c, cam_esp.c, audio_esp.c) і в імітаторі (host/plat_host.c).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#include "app.h"

// ---- час і потоки ----
int64_t plat_mono_us(void);  // монотонний час, мкс (той самий годинник, що й мітки кадрів/звуку)
void plat_sleep_ms(int ms);
// Окремий потік. core: -1 будь-яке ядро. Повертає 0 при успіху.
int plat_thread(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core);
// Те саме, але стек — у PSRAM (внутрішньої пам'яті мало: 19 КБ вільних під двома регістраторами). Лише для потоків, які НІКОЛИ не
// читають і не пишуть флеш напряму (налаштування, прошивка, дамп збою): на час роботи з флешем PSRAM недоступна.
int plat_thread_ps(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core);
void plat_random(void *buf, size_t n);
void *plat_psram_alloc(size_t n);  // велика пам'ять (PSRAM), або звичайна

// ---- система ----
void plat_reboot(int delay_ms);
void plat_mac(uint8_t mac[6]);
typedef struct {
    size_t heap_free, heap_min, psram_free, psram_total;
    uint32_t uptime_s;
    const char *reset_reason;
    int cpu_mhz;
    float temp_c;  // NAN, якщо невідомо
} plat_sys_t;
void plat_sys_info(plat_sys_t *s);

// ---- мережа ----
typedef struct {
    bool connected;  // клієнт Wi-Fi має адресу
    bool ap_active;  // власна точка доступу піднята
    char ip[16], mask[16], gw[16], dns[16];
    char ap_ip[16];
    char ssid[33];
    char ap_ssid[33];
    int rssi;
    int channel;
    char mac[18];
} plat_net_t;
void plat_net_info(plat_net_t *n);
// Стан TCP-з'єднань камери для діагностики Wi-Fi: JSON-масив [{ip,port,st,cwnd,wnd,rto,rtx,q}] (cwnd/wnd — у сегментах MSS;
// wnd — вікно, яке дозволив одержувач; rto — мс; rtx — повторні передачі поспіль; q — сегментів у черзі). Повертає довжину.
int plat_tcp_dump(char *buf, int cap);
// Межа паузи між повторами TCP (2 с) — запустити один раз після esp_netif_init. max — найбільше повторів поспіль, caps — скільки разів
// спрацювала межа. plat_net_drop: дослід — передача камери губиться sec секунд; cap — чи діє межа (sec 0 — лише перемкнути межу).
void plat_tcp_start(void);
void plat_tcp_rtx(uint32_t *max, uint32_t *caps);
int plat_net_drop(int sec, bool cap);
// Радіо Wi-Fi для діагностики: JSON {phy,bw,txp,ps,rssi,ch}; plat_wifi_stat() — дамп лічильників радіо в журнал.
int plat_wifi_diag(char *buf, int cap);
void plat_wifi_stat(void);
// Дослід: фіксована швидкість передачі Wi-Fi (код wifi_phy_rate_t: 0x0C = 54M, 0x14 = MCS4, 0x17 = MCS7); -1 — автоматично.
int plat_wifi_rate(int rate);
// Хвіст журналу в RTC-пам'яті: переживає падіння й перезапуск (не живлення). *fresh — true, якщо вміст дійсний від попереднього запуску.
char *plat_logtail_mem(size_t *cap, bool *prev_valid);
// Стан прошивок для діагностики відкату: текст у buf (запущений розділ, його стан, остання відхилена).
void plat_ota_state_text(char *buf, size_t cap);
int plat_wifi_scan(char *json, size_t cap);  // JSON-масив мереж
void plat_radio_apply(void);                 // потужність і ширина каналу Wi-Fi (наживо)
size_t plat_heap_free(void);   // вільна внутрішня пам'ять
size_t plat_heap_block(void);  // найбільший суцільний шматок внутрішньої пам'яті
// Поки камера перезапускає драйвер, нові потоки (HTTP, RTSP) не створюються: вони забирали пам'ять, яку драйвер щойно звільнив, і вільна
// внутрішня пам'ять падала до 1 КБ (17.12.2026, перехід MJPEG → H.264 за підключеного регістратора). Сама спливає за 10 с.
void plat_spawn_hold(int on);
bool plat_spawn_held(void);
int plat_stack_free(void);     // найменший запас стека поточного потоку за весь час, байт (-1 — невідомо)
int plat_mem_report(char *out, size_t cap);  // діагностика пам'яті: внутрішня / DMA / PSRAM і всі задачі із запасом стека (JSON)
void plat_net_apply(void);                   // застосувати нові налаштування Wi-Fi/IP
void plat_names_apply(const cfg_t *c);       // ім'я хоста, mDNS

// ---- сховище (NVS або файл) ----
char *plat_kv_get(const char *key);  // malloc; NULL — немає
int plat_kv_set(const char *key, const char *val);
int plat_kv_erase_all(void);

// ---- камера ----
typedef struct {
    const char *sensor;  // назва сенсора
    int pid;
    int8_t bri_min, bri_max, con_min, con_max, sat_min, sat_max, shp_min, shp_max, ael_min, ael_max;
    int8_t dn_max;
    uint16_t aec_max, gc_max;
    uint8_t agc_max;
} cam_caps_t;
const cam_caps_t *plat_cam_caps(void);
int plat_cam_apply(const cfg_t *c, unsigned groups);  // застосувати відео/зображення
void plat_led_hw(int duty);  // ліхтарик GPIO4: шпаруватість 0..255 (логіка — light.c)
void plat_led_release(void);  // звільнити GPIO4 (його бере мікрофон)
int plat_cam_light(void);     // освітленість 0..100 з експозиції сенсора (light_index), -1 — невідомо
int plat_cam_turbo(void);      // підвищена частота сенсора: з 1.2.0 завжди 0 (давала смуги в кадрі)
const char *plat_cam_h264_fail(void);  // "" або чому H.264 не запустився і камера сама повернулась на MJPEG
// На час запису прошивки: зупинити датчик (DMA I2S0 + переривання кадрів) і мікрофон (I2S1). Заміряно 15.12.2026 на
// 1.2.0: запис у флеш при живому датчику — «сторожовий таймер переривань» за ~2 с, плата перезапускається.
// false — запустити знову (якщо запис не вдався).
void plat_cam_hold(bool on);
void plat_cam_park(void);  // приспати датчик перед перезапуском плати
uint32_t plat_cam_copy_drops(void);  // кадрів пропущено, бо клієнти не встигали забирати копії
void plat_cam_deliv(uint32_t *sent, uint32_t *skip);  // за останню секунду: кадрів, які клієнти взяли / пропустили (мережа не встигла)
int plat_cam_q_floor(void);  // нижня межа числа якості JPEG (межа каналу «датчик → пам'ять» для поточної роздільності); 0 — немає
int plat_cam_q_extra(void);  // на скільки автоматика підвищила число стиснення JPEG (Wi-Fi не встигає); 0 — як у налаштуваннях
int plat_cam_reg(int reg);  // регістр датчика (діагностика: що справді записано), -1 — не вдалося
void plat_audio_hold(bool on);
bool plat_heap_ok(void);  // цілість усіх куп (дослід зупинок камери)
int plat_flash_stress(int n, bool hold);  // дослід: n стирань сектора у флеш при працюючій (або, з hold, зупиненій) камері

// Пам'ять, що переживає програмний перезапуск (оновлення, «Перезавантажити»), але не вимкнення живлення.
// restored = true, якщо вміст лишився з минулого запуску; інакше область обнулено.
void *plat_keep_mem(size_t n, bool *restored);

// Збої запуску підряд (безпечний режим). Рахуються перезапуски через збій програми, сторожові таймери, просідання
// живлення і через plat_fault_note() + plat_reboot(); звичайний перезапуск (оновлення, «Перезавантажити») лічильник скидає.
int plat_boot_streak(void);   // скільки запусків підряд закінчилось збоєм (0 — минулий запуск був нормальним); вираховується один раз
void plat_boot_stable(void);  // камера працює без збоїв достатньо довго — скинути лічильник
void plat_fault_note(void);   // викликати перед plat_reboot(), коли перезапуск — наслідок несправності

typedef struct {
    char chip[24];         // ESP32-D0WD-V3
    int rev;               // ревізія ×100: 301 — v3.1
    int cores, cpu_mhz;
    int flash_mb, flash_mhz, psram_mhz;
    unsigned heap_block;   // найбільший суцільний шматок внутрішньої пам'яті (драйверу камери потрібні DMA-буфери)
    unsigned psram_block;  // найбільший шматок PSRAM (кадр YUV 640×480 — 600 КБ)
    unsigned psram_min;    // найменше вільної PSRAM від запуску
    char idf[24];
} plat_board_t;
void plat_board(plat_board_t *b);
void plat_cam_night(bool on);  // нічний режим: сенсор дає чорно-біле (ефект «Чорно-біле» поверх вибраного)
// Режим H.264 (сенсор дає YUV): знімок JPEG стискається окремо з наступного кадру. Буфер — звільнити free();
// NULL — немає кадру за timeout_ms. У режимі MJPEG не викликається (знімок — сам кадр сенсора).
uint8_t *plat_cam_jpeg(size_t *len, int timeout_ms);
void plat_frame_free(void *priv);  // повернути буфер кадру драйверу

// ---- звук ----
void plat_audio_apply(const cfg_t *c);  // перезапустити захоплення з новими виводами/частотою
// AAC (на ESP — кодер Espressif; в імітаторі — заготовлені кадри)
void *plat_aac_open(int rate, int bitrate);
int plat_aac_encode(void *h, const int16_t *pcm1024, uint8_t *out, int cap);  // байти AU або <0
void plat_aac_close(void *h);

// ---- час доби ----
void plat_time_apply(const cfg_t *c);  // часовий пояс, NTP
bool plat_time_synced(void);
void plat_set_utc(time_t t);

// ---- оновлення прошивки ----
void *plat_ota_begin(char *err, size_t errcap);
int plat_ota_write(void *h, const void *data, size_t n);
int plat_ota_end(void *h, bool commit, char *err, size_t errcap);
const char *plat_running_partition(void);
bool plat_ota_pending(void);  // нова прошивка «на випробуванні»: підтвердження ще не зроблено (RTSP на цей час не приймаємо)

// HTTPS GET з перевіркою сертифіката сервера і переходами (GitHub віддає файли через перенаправлення). sink отримує тіло відповіді 200
// частинами (total — розмір або ≤ 0, якщо невідомий); не 0 — зупинитись. Повертає код HTTP; −1 — не вдалося (причина в err).
int plat_https_get(const char *url, int (*sink)(void *ctx, const void *d, size_t n, long total), void *ctx, char *err, size_t errcap);

// ---- дамп падіння ----
size_t plat_coredump_size(void);
int plat_coredump_read(size_t off, void *buf, size_t n);
