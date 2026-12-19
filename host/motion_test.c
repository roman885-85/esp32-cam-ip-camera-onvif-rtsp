// Перевірка логіки детекції руху без камери: make motion-test
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#include "app.h"
#include "motion.h"
#include "plat.h"

cfg_t g_cfg;
void cfg_lock(void) {}
void cfg_unlock(void) {}
void log_write(char lvl, const char *tag, const char *fmt, ...) { (void)lvl; (void)tag; (void)fmt; }
int64_t plat_mono_us(void) { return 0; }
void plat_sleep_ms(int ms) { (void)ms; }
int plat_thread(const char *n, void (*f)(void *), void *a, int s, int p, int c) { (void)n; (void)f; (void)a; (void)s; (void)p; (void)c; return 0; }
int plat_thread_ps(const char *n, void (*f)(void *), void *a, int s, int p, int c) { (void)n; (void)f; (void)a; (void)s; (void)p; (void)c; return 0; }
void *plat_psram_alloc(size_t n) { return malloc(n); }

#define W 160
#define H 90
static int fails;
static void check(const char *name, int cond) { printf("  %s %s\n", cond ? "✔" : "✘", name); if (!cond) fails++; }
static uint8_t fr[W * H];
static void scene(int base, int noise, unsigned *rng) {
    for (int i = 0; i < W * H; i++) {
        *rng = *rng * 1103515245u + 12345u;
        int n = noise ? (int)((*rng >> 16) % (2 * noise + 1)) - noise : 0;
        int v = base + (i % W) / 4 + n;  // лёгкий градієнт + шум
        fr[i] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
    }
}
static void block(int x0, int y0, int w, int h, int delta) {
    for (int y = y0; y < y0 + h && y < H; y++)
        for (int x = x0; x < x0 + w && x < W; x++) {
            int v = fr[y * W + x] + delta;
            fr[y * W + x] = (uint8_t)(v < 0 ? 0 : v > 255 ? 255 : v);
        }
}
int main(void) {
    int64_t t = 0;
    unsigned rng = 7;
    g_cfg.motion_sens = 5;
    g_cfg.motion_hold = 10;
    printf("Детекція руху:\n");
    for (int i = 0; i < 40; i++) { scene(100, 3, &rng); motion_feed_luma(fr, W, H, t += 500000); }
    check("нерухома сцена із шумом ±3: руху немає", !motion_active() && motion_event_seq() == 0);
    for (int i = 0; i < 20; i++) { scene(100 + i * 2, 3, &rng); motion_feed_luma(fr, W, H, t += 500000); }
    check("плавна зміна яскравості всієї сцени (автоекспозиція): руху немає", !motion_active() && motion_event_seq() == 0);
    // рух: яскравий блок біжить по кадру
    for (int i = 0; i < 6; i++) { scene(140, 3, &rng); block(10 + i * 20, 20, 30, 40, 70); motion_feed_luma(fr, W, H, t += 500000); }
    check("блок, що біжить кадром: рух почався", motion_active());
    check("  одна подія «початок»", motion_event_seq() == 1);
    for (int i = 0; i < 12; i++) { scene(140, 3, &rng); motion_feed_luma(fr, W, H, t += 500000); }
    check("  через 6 с тиші (утримання 10 с): рух ще триває", motion_active());
    for (int i = 0; i < 12; i++) { scene(140, 3, &rng); motion_feed_luma(fr, W, H, t += 500000); }
    check("  після 12 с тиші: рух закінчився, 2 події", !motion_active() && motion_event_seq() == 2);
    motion_ev_t ev[8];
    int n = motion_events(0, ev, 8);
    check("  черга подій: true, потім false", n == 2 && ev[0].active && !ev[1].active && ev[0].seq == 1 && ev[1].seq == 2);
    check("  motion_events(after=1) віддає лише другу", motion_events(1, ev, 8) == 1 && !ev[0].active);
    // чутливість: слабка зміна (+14 у кількох комірках)
    uint32_t base = motion_event_seq();
    g_cfg.motion_sens = 1;
    for (int i = 0; i < 6; i++) { scene(140, 0, &rng); block(10 + (i % 2) * 40, 20, 40, 30, 18); motion_feed_luma(fr, W, H, t += 500000); }
    check("чутливість 1: слабка зміна (+18) не вважається рухом", motion_event_seq() == base);
    g_cfg.motion_sens = 10;
    for (int i = 0; i < 6; i++) { scene(140, 0, &rng); block(10 + (i % 2) * 40, 20, 40, 30, 18); motion_feed_luma(fr, W, H, t += 500000); }
    check("чутливість 10: та сама зміна — рух", motion_event_seq() > base && motion_active());
    motion_force(false);
    check("motion_force(false) закінчує рух", !motion_active());
    printf("%s\n", fails ? "ПОМИЛКИ" : "Усе гаразд");
    return fails ? 1 : 0;
}
