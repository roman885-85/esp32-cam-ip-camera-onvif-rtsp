// Детекція руху. Кожні ~0,5 с беремо найновіший кадр JPEG, розкодовуємо його в масштабі 1/8 (лише «зернятка»
// 8×8, тому швидко й без шуму), ділимо на сітку 16×12 і порівнюємо яскравість кожної комірки з попереднім кадром.
// Зміну яскравості всієї сцени (автоекспозиція, лампа) віднімаємо — інакше кожна хмара була б «рухом».
// Рух починається, коли порівняння спрацьовують двічі поспіль, і триває, поки з останнього спрацювання
// не мине «Утримання» секунд. Початок і кінець — події для регістратора (ONVIF PullPoint).
#include "motion.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "util.h"
#include "media.h"
#include "plat.h"

#ifdef ESP_PLATFORM
#include "img_converters.h"
#endif

#define TAG "motion"
#define GW 16
#define GH 12
#define EVQ 16

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static bool s_active;
static int s_level;
static uint32_t s_seq;
static motion_ev_t s_ev[EVQ];
static uint8_t s_prev[GW * GH];
static int s_gprev;
static bool s_have_prev;
static int s_hits;
static int64_t s_last_hit_us;

static void set_state(bool on, int level) {
    pthread_mutex_lock(&s_mx);
    bool ch = on != s_active;
    s_level = level;
    if (ch) {
        s_active = on;
        motion_ev_t *e = &s_ev[s_seq % EVQ];
        e->seq = ++s_seq;
        e->utc = time(NULL);
        e->active = on;
    }
    pthread_mutex_unlock(&s_mx);
    if (ch) LOGI(TAG, "рух %s (змінилось %d %% сітки)", on ? "почався" : "закінчився", level);
}

bool motion_active(void) { return s_active; }
int motion_level(void) { return s_level; }
uint32_t motion_event_seq(void) { return s_seq; }

int motion_events(uint32_t after, motion_ev_t *out, int max) {
    int n = 0;
    pthread_mutex_lock(&s_mx);
    uint32_t first = s_seq > EVQ ? s_seq - EVQ + 1 : 1;
    if (after + 1 > first) first = after + 1;
    for (uint32_t q = first; q <= s_seq && n < max; q++) out[n++] = s_ev[(q - 1) % EVQ];
    pthread_mutex_unlock(&s_mx);
    return n;
}

void motion_force(bool on) {
    set_state(on, on ? 100 : 0);
    s_hits = on ? 2 : 0;
    s_last_hit_us = plat_mono_us();
}

void motion_feed_luma(const uint8_t *luma, int w, int h, int64_t now_us) {
    if (!luma || w < GW || h < GH) return;
    cfg_lock();
    int sens = g_cfg.motion_sens, hold = g_cfg.motion_hold;
    cfg_unlock();
    if (sens < 1) sens = 1;
    if (sens > 10) sens = 10;
    uint8_t cur[GW * GH];
    int gsum = 0;
    for (int cy = 0; cy < GH; cy++) {
        int y0 = cy * h / GH, y1 = (cy + 1) * h / GH;
        for (int cx = 0; cx < GW; cx++) {
            int x0 = cx * w / GW, x1 = (cx + 1) * w / GW;
            int sum = 0, n = 0;
            for (int y = y0; y < y1; y++)
                for (int x = x0; x < x1; x++) sum += luma[y * w + x], n++;
            int v = n ? sum / n : 0;
            cur[cy * GW + cx] = (uint8_t)v;
            gsum += v;
        }
    }
    int g = gsum / (GW * GH);
    int changed = 0;
    if (s_have_prev) {
        int dg = g - s_gprev;
        int thr = 26 - 2 * sens;          // чутливість 1 → 24 рівні, 5 → 16, 10 → 6
        int need = 9 - sens < 2 ? 2 : 9 - sens;  // скільки комірок мають змінитись (з 192)
        for (int i = 0; i < GW * GH; i++) {
            int d = (int)cur[i] - (int)s_prev[i] - dg;
            if (d < 0) d = -d;
            if (d >= thr) changed++;
        }
        int level = changed * 100 / (GW * GH);
        if (changed >= need) {
            s_hits++;
            s_last_hit_us = now_us;
            if (s_hits >= 2 && !s_active) set_state(true, level);
        } else {
            s_hits = 0;
        }
        s_level = level;
        if (s_active && now_us - s_last_hit_us > (int64_t)hold * 1000000LL) set_state(false, level);
    }
    memcpy(s_prev, cur, sizeof cur);
    s_gprev = g;
    s_have_prev = true;
}

#ifdef ESP_PLATFORM
static void motion_task(void *arg) {
    (void)arg;
    uint8_t *rgb = NULL;
    size_t cap = 0;
    uint8_t *lum = NULL;
    uint32_t last = 0;
    int64_t t_sum = 0, t_n = 0, warm_until = 15000000LL;  // перші 15 с після запуску: автоекспозиція ще «плаває» — це не рух
    bool was_on = false;
    for (;;) {
        cfg_lock();
        bool on = g_cfg.motion_on && g_cfg.codec == VC_JPEG;
        cfg_unlock();
        if (!on) {
            if (s_active) set_state(false, 0);
            s_have_prev = false;
            s_hits = 0;
            was_on = false;
            plat_sleep_ms(1000);
            continue;
        }
        if (!was_on) {  // щойно ввімкнули: дати камері й автоекспозиції заспокоїтись, базового кадру ще немає
            was_on = true;
            s_have_prev = false;
            s_hits = 0;
            int64_t w = plat_mono_us() + 5000000LL;
            if (w > warm_until) warm_until = w;
        }
        vframe_t *f = media_video_get(last);
        if (!f) {
            plat_sleep_ms(200);
            continue;
        }
        last = f->seq;
        if (plat_mono_us() < warm_until) {
            media_video_release(f);
            plat_sleep_ms(500);
            continue;
        }
        if (f->codec == VC_JPEG && f->w >= 128 && f->h >= 96) {
            size_t need = (size_t)((f->w + 7) / 8) * ((f->h + 7) / 8) * 2;
            if (need > cap) {
                free(rgb);
                free(lum);
                rgb = plat_psram_alloc(need);
                lum = plat_psram_alloc(need / 2);
                cap = rgb && lum ? need : 0;
            }
            if (cap) {
                int64_t t0 = plat_mono_us();
                if (jpg2rgb565_bounded(f->data, f->len, rgb, cap, JPEG_IMAGE_SCALE_1_8)) {
                    int w = (f->w + 7) / 8, h = (f->h + 7) / 8;
                    for (int i = 0; i < w * h; i++) {
                        uint16_t p = (uint16_t)(rgb[2 * i] | rgb[2 * i + 1] << 8);  // RGB565, як у пам'яті ESP32 (молодший байт першим)
                        int r = (p >> 11) & 31, gg = (p >> 5) & 63, b = p & 31;
                        lum[i] = (uint8_t)((r * 8 * 77 + gg * 4 * 150 + b * 8 * 29) >> 8);
                    }
                    motion_feed_luma(lum, w, h, f->ts_us);
                    t_sum += plat_mono_us() - t0;
                    if (++t_n == 120) {
                        LOGI(TAG, "розбір кадру: у середньому %d мс (%dx%d → %dx%d)", (int)(t_sum / t_n / 1000), f->w, f->h, w, h);
                        t_sum = t_n = 0;
                    }
                }
            }
        }
        media_video_release(f);
        plat_sleep_ms(480);
    }
}
#endif

// Задача аналізу займає 6 КБ внутрішньої пам'яті (стек) — а детекція руху типово вимкнена, і ці 6 КБ потрібні сеансам регістратора й вебу
// (17.12.2026: вільної внутрішньої пам'яті лишалось 5–11 КБ, «503» на кожному запиті). Тож задачу створюємо лише тоді, коли рух увімкнено;
// після створення вона лишається (сама чекає, поки його вимкнено).
void motion_start(void) {
#ifdef ESP_PLATFORM
    static bool started;
    if (started) return;
    cfg_lock();
    bool on = g_cfg.motion_on;
    cfg_unlock();
    if (!on) return;
    started = true;
    if (plat_thread_ps("motion", motion_task, NULL, 6144, 2, -1)) started = false;
#endif
}
