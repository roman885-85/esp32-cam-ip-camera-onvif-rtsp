// Ліхтарик (білий світлодіод на GPIO4) і автоматика «вмикати в темряві».
//
// Як камера «бачить» темряву: окремого датчика світла на платі немає, тому освітленість рахуємо з того, як сенсор
// сам підлаштовує експозицію: що темніше, то довше відкритий затвор і більше підсилення. Камера оновлює число раз на
// секунду (cam_esp.c), шкала 0..100 — light_index().
//
// Автоматика (режим «Авто»):
//   • темно (освітленість ≤ порогу) безперервно «затримку» секунд → ліхтарик плавно вмикається;
//   • увімкнений ліхтарик сам освітлює сцену, і камера бачить світліше. Тому через 5 с після ввімкнення запам'ятовуємо
//     його внесок (наскільки зросла освітленість) і далі порівнюємо з порогом освітленість БЕЗ ліхтарика;
//   • світло з'явилось (без ліхтарика > поріг + 8) безперервно 10 с і ліхтарик світив щонайменше 30 с → вимикається;
//   • якщо після вимкнення за 2 хв знову темно — внесок ліхтарика було недооцінено: запас вимкнення +5 (до +30),
//     щоб не блимати туди-сюди;
//   • якщо автоекспозиція вимкнена вручну, освітленість не вимірюється — ліхтарик лишається як є, меню це пише.
//
// Нічний режим (чорно-біле, plat_cam_night):
//   • «Завжди» — завжди чорно-біле; «Вимкнено» — завжди кольорове;
//   • «Авто» з підсвіткою в «Авто» — те саме рішення, що й для підсвітки: вмикається разом із нею, вимикається разом
//     із нею (з урахуванням її внеску — інакше ІЧ-світло «освітило» б сцену і камера одразу перейшла б у день);
//   • «Авто» з ІЧ-підсвіткою, увімкненою вручну, — чорно-біле (в ІЧ-світлі кольори неправильні);
//   • «Авто» в решті випадків — за освітленістю, згладженою за ~3 с: ≤ порогу «затримку» секунд — ніч;
//     > поріг + 3 протягом 5 с — день (HYST_N, N_BRIGHT_US).
#include "light.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "app.h"
#include "plat.h"

#define TAG "led"
#define HYST 8                // запас між «темно» і «світло», одиниць освітленості
// Кольоровість «Авто» без підсвітки: свій, менший запас. Шкала в кімнаті вузька — заміряно 15.12.2026 на OV3660:
// темно 12 (експозиція на весь кадр, підсилення ×15,5 — межа сенсора), освітлена кімната 17–27. Із запасом 8
// (кольорове лише > поріг + 8 = 23) камера при світлі лишалася чорно-білою. Рішення — за середнім за кілька секунд.
#define HYST_N 3
#define N_BRIGHT_US 5000000   // світло має триматися 5 с, щоб повернути колір
#define SETTLE_US 5000000     // після ввімкнення: поки експозиція встановиться
#define OFF_DELAY_US 10000000  // світло має триматися 10 с
#define MIN_ON_US 30000000     // увімкнений автоматикою світить щонайменше 30 с
#define BOUNCE_US 120000000    // повторне ввімкнення раніше за 2 хв — «блимання»
#define FADE_STEP 26           // 0..255 за ~1 с (крок 100 мс)

int light_index(double ef, double gx) {
    if (ef <= 0 || gx <= 0) return -1;
    // log2(частка кадру × підсилення): від −10,6 (1 рядок із ~1600, ×1) до +6 (увесь кадр, ×64)
    double x = log2(ef * gx);
    int v = (int)lround(100.0 * (6.0 - x) / 16.6);
    return v < 0 ? 0 : v > 100 ? 100 : v;
}

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int duty;          // зараз на виводі, 0..255
    bool want;         // має світити
    bool auto_on;      // увімкнено автоматикою
    int64_t dark_since, bright_since, on_since, off_at, settle_until;
    int before;        // освітленість перед увімкненням
    int delta;         // внесок ліхтарика (-1 — ще не виміряно)
    int extra;         // доданий запас після «блимання»
    int level;         // остання освітленість
    bool avail;
    char why[320];
    bool reset;
    bool night;        // нічний режим діє (чорно-біле)
    bool night_sent;   // стан передано сенсору
    int64_t n_dark_since, n_bright_since;
    double nlev;       // освітленість, згладжена за ~3 с (для кольоровості), <0 — ще немає
    char nwhy[160];
} S = {.delta = -1, .level = -1, .reset = true, .nlev = -1};

void light_apply(void) {
    pthread_mutex_lock(&s_mx);
    S.reset = true;
    pthread_mutex_unlock(&s_mx);
}

static bool pin_busy(const cfg_t *c) { return c->pin_sck == 4 || c->pin_ws == 4 || c->pin_sd == 4; }

static void step(int64_t now) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    int L = plat_cam_light();
    pthread_mutex_lock(&s_mx);
    if (S.reset) {
        S.reset = false;
        S.dark_since = S.bright_since = 0;
        S.n_dark_since = S.n_bright_since = 0;
        S.night_sent = false;  // перезаписати в сенсор (могли змінити ефект або режим)
        S.extra = 0;
        if (c.led_mode != LED_AUTO) {
            S.auto_on = false;
        } else if (!S.auto_on && S.duty > 0) {
            // перехід в «Авто», коли ліхтарик уже світить вручну: не гасимо (інакше блимне, якщо темно).
            // Внесок ліхтарика невідомий — вважаємо, що без нього рівно поріг: вимкнеться, коли стане світліше на запас.
            S.auto_on = true;
            S.on_since = now - MIN_ON_US;
            S.settle_until = now;
            S.before = c.led_thr;
            S.delta = L > c.led_thr + 3 ? L - c.led_thr : 3;
        }
    }
    S.level = L;
    S.avail = !pin_busy(&c);
    int delay_us = (c.led_delay ? c.led_delay : 1) * 1000000;
    if (!S.avail) {
        S.want = false;
        S.auto_on = false;
        snprintf(S.why, sizeof S.why, "GPIO4 зайнятий мікрофоном — підсвітка недоступна");
    } else if (c.led_mode == LED_OFF) {
        S.want = false;
        snprintf(S.why, sizeof S.why, "вимкнено");
    } else if (c.led_mode == LED_ON) {
        S.want = true;
        snprintf(S.why, sizeof S.why, "увімкнено вручну");
    } else if (L < 0 || !c.aec || !c.agc) {
        // нема чим міряти — лишаємо як є
        S.want = S.auto_on;
        snprintf(S.why, sizeof S.why, "%s", L < 0 ? "освітленість невідома (камера не працює) — підсвітка лишається як є"
                                                   : "автоекспозиція або автопідсилення вимкнені — освітленість не "
                                                     "вимірюється, підсвітка лишається як є");
    } else if (!S.auto_on) {
        if (L <= c.led_thr) {
            if (!S.dark_since) S.dark_since = now;
            int64_t left = S.dark_since + delay_us - now;
            if (left <= 0) {
                S.auto_on = true;
                S.on_since = now;
                S.before = L;
                S.delta = -1;
                S.bright_since = 0;
                S.settle_until = now + SETTLE_US;
                if (S.off_at && now - S.off_at < BOUNCE_US && S.extra < 30) {
                    S.extra += 5;
                    LOGW(TAG, "знову темно через %d с після вимкнення — запас вимкнення +%d",
                         (int)((now - S.off_at) / 1000000), S.extra);
                }
                LOGI(TAG, "темно (освітленість %d ≤ %d) — підсвітку ввімкнено, %d%%", L, c.led_thr, c.led_level);
                snprintf(S.why, sizeof S.why, "увімкнено автоматично: темно (%d ≤ %d)", L, c.led_thr);
            } else {
                snprintf(S.why, sizeof S.why, "темно (%d ≤ %d) — увімкнеться за %d с", L, c.led_thr,
                         (int)((left + 999999) / 1000000));
            }
        } else {
            S.dark_since = 0;
            snprintf(S.why, sizeof S.why, "вимкнено автоматикою: світла достатньо (%d > %d)", L, c.led_thr);
        }
        S.want = S.auto_on;
    } else {
        if (now < S.settle_until) {
            snprintf(S.why, sizeof S.why, "увімкнено автоматично: темно — камера підлаштовує експозицію");
        } else {
            if (S.delta < 0) {
                S.delta = L - S.before;
                if (S.delta < 3) S.delta = 3;
                LOGI(TAG, "внесок підсвітки в освітленість ≈ %d (було %d, стало %d)", S.delta, S.before, L);
            }
            int ambient = L - S.delta;
            int off_thr = c.led_thr + HYST + S.extra;
            if (ambient > off_thr) {
                if (!S.bright_since) S.bright_since = now;
                if (now - S.bright_since >= OFF_DELAY_US && now - S.on_since >= MIN_ON_US) {
                    S.auto_on = false;
                    S.off_at = now;
                    S.dark_since = 0;
                    LOGI(TAG, "світло з'явилося (без підсвітки ≈ %d > %d) — підсвітку вимкнено", ambient, off_thr);
                    snprintf(S.why, sizeof S.why, "вимкнено автоматикою: світло з'явилося (%d > %d)", ambient, off_thr);
                } else {
                    snprintf(S.why, sizeof S.why, "увімкнено автоматично; світлішає (без підсвітки ≈ %d > %d) — "
                             "вимкнеться, якщо так триматиметься", ambient, off_thr);
                }
            } else {
                S.bright_since = 0;
                snprintf(S.why, sizeof S.why, "увімкнено автоматично: темно (без підсвітки ≈ %d, вимкнеться при > %d)",
                         ambient < 0 ? 0 : ambient, off_thr);
            }
        }
        S.want = S.auto_on;
    }
    // ---- нічний режим ----
    // згладжена освітленість (крок — 100 мс, стала ~3 с): підсилення сенсора стрибає, і одиничне значення 17 серед 21
    // не має скидати відлік «світло тримається»
    if (L >= 0 && c.aec && c.agc) S.nlev = S.nlev < 0 ? L : S.nlev + (L - S.nlev) * 0.03;
    else S.nlev = -1;
    bool n = S.night;
    if (c.night == NIGHT_OFF) {
        n = false;
        snprintf(S.nwhy, sizeof S.nwhy, "вибрано «Кольорове — завжди»");
    } else if (c.night == NIGHT_ON) {
        n = true;
        snprintf(S.nwhy, sizeof S.nwhy, "вибрано «Чорно-біле — завжди»");
    } else if (c.led_type == LED_IR && c.led_mode == LED_ON && S.avail) {
        n = true;
        snprintf(S.nwhy, sizeof S.nwhy, "ІЧ-підсвітка ввімкнена вручну — чорно-біле");
    } else if (c.led_mode == LED_AUTO && S.avail) {
        n = S.auto_on;
        snprintf(S.nwhy, sizeof S.nwhy, "%s", n ? "темно — чорно-біле разом із підсвіткою" : "світло — кольорове");
    } else if (L < 0 || !c.aec || !c.agc) {
        snprintf(S.nwhy, sizeof S.nwhy, "освітленість не вимірюється — лишається як є");
    } else if (!n) {
        L = (int)lround(S.nlev);
        S.n_bright_since = 0;
        if (L <= c.led_thr) {
            if (!S.n_dark_since) S.n_dark_since = now;
            int64_t left = S.n_dark_since + delay_us - now;
            if (left <= 0) n = true;
            else snprintf(S.nwhy, sizeof S.nwhy, "темно (%d ≤ %d) — чорно-біле за %d с", L, c.led_thr,
                          (int)((left + 999999) / 1000000));
        } else {
            S.n_dark_since = 0;
            snprintf(S.nwhy, sizeof S.nwhy, "світло (%d > %d) — кольорове", L, c.led_thr);
        }
        if (n) snprintf(S.nwhy, sizeof S.nwhy, "темно (%d ≤ %d) — чорно-біле", L, c.led_thr);
    } else {
        L = (int)lround(S.nlev);
        S.n_dark_since = 0;
        if (L > c.led_thr + HYST_N) {
            if (!S.n_bright_since) S.n_bright_since = now;
            if (now - S.n_bright_since >= N_BRIGHT_US) n = false;
            snprintf(S.nwhy, sizeof S.nwhy, n ? "світлішає (%d > %d) — кольорове, якщо так триматиметься"
                                              : "світло (%d > %d) — кольорове", L, c.led_thr + HYST_N);
        } else {
            S.n_bright_since = 0;
            snprintf(S.nwhy, sizeof S.nwhy, "темно (%d) — чорно-біле, кольорове при освітленості > %d", L,
                     c.led_thr + HYST_N);
        }
    }
    bool night_changed = n != S.night || !S.night_sent;
    if (n != S.night) LOGI(TAG, "нічний режим: %s (%s)", n ? "чорно-біле" : "кольорове", S.nwhy);
    S.night = n;
    S.night_sent = true;

    int target = S.want ? c.led_level * 255 / 100 : 0;
    int d = S.duty;
    if (d < target) d = d + FADE_STEP > target ? target : d + FADE_STEP;
    else if (d > target) d = d - FADE_STEP < target ? target : d - FADE_STEP;
    bool changed = d != S.duty;
    S.duty = d;
    bool avail = S.avail;
    pthread_mutex_unlock(&s_mx);
    if (changed && avail) plat_led_hw(d);
    if (night_changed) plat_cam_night(n);
}

static void task(void *arg) {
    (void)arg;
    for (;;) {
        step(plat_mono_us());
        plat_sleep_ms(100);
    }
}

void light_start(void) {
    cfg_lock();
    bool busy = pin_busy(&g_cfg);
    cfg_unlock();
    if (!busy) plat_led_hw(0);
    plat_thread_ps("light", task, NULL, 3072, 3, -1);
}

void light_status_json(sbuf_t *b) {
    cfg_lock();
    int mode = g_cfg.led_mode, thr = g_cfg.led_thr;
    bool aec = g_cfg.aec && g_cfg.agc;
    cfg_unlock();
    pthread_mutex_lock(&s_mx);
    sb_printf(b, "\"light\":{\"level\":%d,\"thr\":%d,\"mode\":%d,\"on\":%s,\"duty\":%d,\"auto_on\":%s,\"avail\":%s,"
                 "\"aec\":%s,\"delta\":%d,\"why\":",
              S.level, thr, mode, S.want ? "true" : "false", (S.duty * 100 + 127) / 255, S.auto_on ? "true" : "false",
              S.avail ? "true" : "false", aec ? "true" : "false", S.auto_on ? S.delta : -1);
    sb_json_str(b, S.why);
    sb_printf(b, ",\"night\":%s,\"night_why\":", S.night ? "true" : "false");
    sb_json_str(b, S.nwhy);
    sb_add(b, "}");
    pthread_mutex_unlock(&s_mx);
}
