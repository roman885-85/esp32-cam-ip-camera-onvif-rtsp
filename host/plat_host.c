// Платформа імітатора на Mac: ті самі служби камери, але кадри — з файлів JPEG, звук — синтезований тон,
// налаштування — у файлі. Для перевірки RTSP/ONVIF/веб-меню на 127.0.0.1 без плати.
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "audio.h"
#include "media.h"
#include "plat.h"
#include "venc.h"
#include "util.h"

const char *g_data_dir = "build/data";
const char *g_media_dir = "media";

int64_t plat_mono_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}
void plat_sleep_ms(int ms) { usleep((useconds_t)(ms > 0 ? ms : 1) * 1000); }

typedef struct {
    void (*fn)(void *);
    void *arg;
} tramp_t;
static void *tramp(void *p) {
    tramp_t t = *(tramp_t *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}
int plat_thread(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core) {
    (void)name, (void)prio, (void)core;
    tramp_t *t = malloc(sizeof *t);
    t->fn = fn, t->arg = arg;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    // стек як на ESP32 ×4 (на Mac printf і санітайзери їдять більше) — переповнення все одно помітимо
    pthread_attr_setstacksize(&a, (size_t)stack * 4 < 65536 ? 65536 : (size_t)stack * 4);
    pthread_t th;
    int r = pthread_create(&th, &a, tramp, t);
    pthread_attr_destroy(&a);
    if (r) free(t);
    return r ? -1 : 0;
}
int plat_thread_ps(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core) {
    return plat_thread(name, fn, arg, stack, prio, core);
}
void plat_random(void *buf, size_t n) { arc4random_buf(buf, n); }
void *plat_psram_alloc(size_t n) { return malloc(n); }

void plat_reboot(int delay_ms) { LOGW("sys", "імітатор: перезапуск через %d мс (пропущено)", delay_ms); }
int plat_boot_streak(void) { return 0; }
void plat_boot_stable(void) {}
void plat_fault_note(void) {}
void plat_mac(uint8_t mac[6]) {
    static const uint8_t m[6] = {0x24, 0x0A, 0xC4, 0x12, 0x34, 0x56};
    memcpy(mac, m, 6);
}
void plat_sys_info(plat_sys_t *s) {
    static int64_t t0;
    if (!t0) t0 = plat_mono_us();
    memset(s, 0, sizeof *s);
    s->heap_free = 150000, s->heap_min = 120000, s->psram_free = 1500000, s->psram_total = 4194304;
    s->uptime_s = (uint32_t)((plat_mono_us() - t0) / 1000000);
    // IPCAM_SIM_RESET="просідання живлення" — перевірити попередження в меню
    s->reset_reason = getenv("IPCAM_SIM_RESET") ? getenv("IPCAM_SIM_RESET") : "імітатор";
    s->cpu_mhz = 240;
    s->temp_c = NAN;
}

// ---- мережа ----
void plat_net_info(plat_net_t *n) {
    memset(n, 0, sizeof *n);
    n->connected = true;
    strcpy(n->ip, "127.0.0.1");
    strcpy(n->mask, "255.0.0.0");
    strcpy(n->gw, "127.0.0.1");
    strcpy(n->dns, "127.0.0.1");
    strcpy(n->ssid, "Імітатор");
    n->rssi = -52;
    n->channel = 6;
    strcpy(n->mac, "24:0A:C4:12:34:56");
}
int plat_wifi_scan(char *json, size_t cap) {
    plat_sleep_ms(300);
    return snprintf(json, cap, "[{\"ssid\":\"Дім\",\"rssi\":-48,\"ch\":6,\"open\":false},"
                               "{\"ssid\":\"Гості\",\"rssi\":-67,\"ch\":11,\"open\":true}]");
}
int plat_tcp_dump(char *buf, int cap) { return snprintf(buf, (size_t)cap, "[]"); }
void plat_tcp_rtx(uint32_t *max, uint32_t *caps) { *max = *caps = 0; }
int plat_net_drop(int sec, bool cap) { return 0; }
int plat_wifi_diag(char *buf, int cap) { return snprintf(buf, (size_t)cap, "{\"phy\":\"sim\"}"); }
void plat_wifi_stat(void) {}
int plat_wifi_rate(int rate) { return 0; }
static struct { uint32_t magic, head; char data[2560]; } s_tail_host;
char *plat_logtail_mem(size_t *cap, bool *prev_valid) { *prev_valid = false; *cap = sizeof s_tail_host.data; return (char *)&s_tail_host; }
void plat_ota_state_text(char *buf, size_t cap) { snprintf(buf, cap, "імітатор"); }
uint32_t plat_cam_copy_drops(void) { return 0; }
size_t plat_heap_free(void) { return 1 << 20; }
size_t plat_heap_block(void) { return 1 << 20; }
void plat_spawn_hold(int on) { (void)on; }
bool plat_spawn_held(void) { return false; }
int plat_stack_free(void) { return -1; }
int plat_mem_report(char *o, size_t cap) { return snprintf(o, cap, "{\"sim\":true,\"tasks\":[]}"); }
void plat_radio_apply(void) { LOGI("net", "імітатор: радіо Wi-Fi застосовано"); }
void plat_net_apply(void) { LOGI("net", "імітатор: мережу застосовано (%s)", g_cfg.wifi_ssid); }
void plat_names_apply(const cfg_t *c) { LOGI("net", "імітатор: ім'я %s / %s", c->hostname, c->devname); }

// ---- сховище ----
static void kv_path(const char *key, char *out, size_t cap) { snprintf(out, cap, "%s/%s.json", g_data_dir, key); }
char *plat_kv_get(const char *key) {
    char p[512];
    kv_path(key, p, sizeof p);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *s = malloc((size_t)n + 1);
    size_t got = fread(s, 1, (size_t)n, f);
    s[got] = 0;
    fclose(f);
    return s;
}
int plat_kv_set(const char *key, const char *val) {
    mkdir(g_data_dir, 0755);
    char p[512];
    kv_path(key, p, sizeof p);
    FILE *f = fopen(p, "wb");
    if (!f) return -1;
    fputs(val, f);
    fclose(f);
    return 0;
}
int plat_kv_erase_all(void) {
    char p[512];
    kv_path("cfg", p, sizeof p);
    unlink(p);
    return 0;
}

// ---- камера: кадри з файлів media/<W>x<H>_NN.jpg ----
typedef struct {
    uint8_t *d;
    size_t n;
} blob_t;
static blob_t s_frames[64];
static int s_nframes, s_loaded_fs = -1;
static cam_caps_t s_caps = {"OV3660 (імітатор)", 0x3660, -3, 3, -3, 3, -4, 4, -3, 3, -5, 5, 8, 1200, 1023, 64};
const cam_caps_t *plat_cam_caps(void) { return &s_caps; }

static void load_frames(int fs) {
    for (int i = 0; i < s_nframes; i++) free(s_frames[i].d);
    s_nframes = 0;
    for (int i = 0; i < 64; i++) {
        char p[512];
        snprintf(p, sizeof p, "%s/%ux%u_%02d.jpg", g_media_dir, FSIZES[fs].w, FSIZES[fs].h, i + 1);
        FILE *f = fopen(p, "rb");
        if (!f) break;
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        s_frames[i].d = malloc((size_t)n);
        s_frames[i].n = fread(s_frames[i].d, 1, (size_t)n, f);
        fclose(f);
        s_nframes++;
    }
    s_loaded_fs = fs;
    LOGI("cam", "імітатор: %d кадрів %ux%u", s_nframes, FSIZES[fs].w, FSIZES[fs].h);
}
int plat_cam_apply(const cfg_t *c, unsigned groups) {
    (void)groups;
    LOGI("cam", "імітатор: роздільність %s, якість %d, яскравість %d, контраст %d", FSIZES[c->fsize].name, c->quality,
         c->brightness, c->contrast);
    return 0;
}
// Ліхтарик і освітленість. Світло в «кімнаті» задає файл <дані>/light (число 0..100, типово 60) — так перевіряється
// автоматика: echo 5 > build/data/light — стемніло. Увімкнений ліхтарик додає до 40 одиниць (при 100 %), а
// «експозиція» підлаштовується за ~2 с, як у сенсора.
static volatile int s_led_duty;
void plat_led_hw(int duty) {
    if ((duty > 0) != (s_led_duty > 0)) LOGI("led", "імітатор: ліхтарик %s", duty > 0 ? "світить" : "погас");
    s_led_duty = duty;
}
void plat_led_release(void) { s_led_duty = 0; }
static bool s_night;
void plat_cam_night(bool on) { s_night = on; }

const char *plat_cam_h264_fail(void) { return ""; }
void plat_cam_hold(bool on) { (void)on; }
int plat_cam_reg(int reg) { return reg & 0xFF; }
int plat_cam_q_extra(void) { return 0; }
int plat_cam_q_floor(void) { return 0; }
void plat_cam_deliv(uint32_t *sent, uint32_t *skip) { *sent = *skip = 0; }
void plat_audio_hold(bool on) { (void)on; }
bool plat_heap_ok(void) { return true; }
int plat_flash_stress(int n, bool hold) { (void)hold; return n; }
void *plat_keep_mem(size_t n, bool *restored) {
    *restored = false;
    return calloc(1, n);
}
void plat_board(plat_board_t *b) {
    memset(b, 0, sizeof *b);
    snprintf(b->chip, sizeof b->chip, "імітатор");
    snprintf(b->idf, sizeof b->idf, "—");
}
int plat_cam_turbo(void) { return 0; }  // як на платі з 1.2.1: підвищеної частоти немає

int plat_cam_light(void) {
    static double shown = -1;
    static int64_t at;
    int64_t now = plat_mono_us();
    if (shown >= 0 && now - at < 1000000) return (int)lround(shown);
    at = now;
    char p[300];
    snprintf(p, sizeof p, "%s/light", g_data_dir);
    int amb = 60;
    FILE *f = fopen(p, "r");
    if (f) {
        if (fscanf(f, "%d", &amb) != 1) amb = 60;
        fclose(f);
    }
    double target = amb + s_led_duty * 40.0 / 255.0;
    if (target > 100) target = 100;
    shown = shown < 0 ? target : shown + (target - shown) * 0.6;
    return (int)lround(shown);
}

// Буфери кадрів: файли спільні, тож «звільнення» лише рахує (імітує обмеження драйвера: 4 буфери).
static int s_held;
static pthread_mutex_t s_hmx = PTHREAD_MUTEX_INITIALIZER;
void plat_frame_free(void *priv) {
    (void)priv;
    pthread_mutex_lock(&s_hmx);
    s_held--;
    pthread_mutex_unlock(&s_hmx);
}
// H.264: кадри YUYV (як дає сенсор у режимі YUV) — ffmpeg один раз робить їх із тих самих JPEG
static uint8_t *s_yuv;
static int s_yuv_n, s_yuv_fs = -1;
static volatile int s_idx;
static pthread_mutex_t s_jmx = PTHREAD_MUTEX_INITIALIZER;

static void load_yuv(int fs) {
    free(s_yuv);
    s_yuv = NULL;
    s_yuv_n = 0;
    s_yuv_fs = fs;
    unsigned w = FSIZES[fs].w, h = FSIZES[fs].h;
    char out[512], cmd[1400];
    snprintf(out, sizeof out, "%s/yuyv_%ux%u.raw", g_data_dir, w, h);
    struct stat st;
    if (stat(out, &st) != 0) {
        snprintf(cmd, sizeof cmd, "ffmpeg -v error -y -i '%s/%ux%u_%%02d.jpg' -pix_fmt yuyv422 -f rawvideo '%s'",
                 g_media_dir, w, h, out);
        if (system(cmd) != 0 || stat(out, &st) != 0) {
            LOGE("cam", "імітатор: немає ffmpeg — кадрів YUV для H.264 не буде");
            return;
        }
    }
    FILE *f = fopen(out, "rb");
    if (!f) return;
    s_yuv = malloc((size_t)st.st_size);
    size_t n = s_yuv ? fread(s_yuv, 1, (size_t)st.st_size, f) : 0;
    fclose(f);
    s_yuv_n = (int)(n / ((size_t)w * h * 2));
    LOGI("cam", "імітатор: %d кадрів YUYV %ux%u для H.264", s_yuv_n, w, h);
}

uint8_t *plat_cam_jpeg(size_t *len, int timeout_ms) {
    (void)timeout_ms;
    pthread_mutex_lock(&s_jmx);
    uint8_t *b = NULL;
    if (s_nframes) {
        int i = (s_idx + s_nframes - 1) % s_nframes;
        b = malloc(s_frames[i].n);
        if (b) memcpy(b, s_frames[i].d, s_frames[i].n), *len = s_frames[i].n;
    }
    pthread_mutex_unlock(&s_jmx);
    return b;
}

static void cam_task(void *arg) {
    (void)arg;
    int idx = 0;
    int64_t next = plat_mono_us();
    for (;;) {
        cfg_lock();
        cfg_t c = g_cfg;
        cfg_unlock();
        int fs = video_fsize(&c), fps = c.fps;
        bool h264 = c.codec == VC_H264;
        if (fs != s_loaded_fs) {
            media_video_flush();
            while (media_video_held() > 0) plat_sleep_ms(5);
            pthread_mutex_lock(&s_jmx);
            load_frames(fs);
            pthread_mutex_unlock(&s_jmx);
            idx = 0;
        }
        if (h264 && fs != s_yuv_fs) load_yuv(fs);
        if (!h264 && s_yuv) {  // повернулися до MJPEG
            free(s_yuv), s_yuv = NULL, s_yuv_fs = -1;
            venc_stop();
        }
        if (media_consumers() == 0 && fps > 2) fps = 2;
        int64_t now = plat_mono_us();
        if (now < next) {
            plat_sleep_ms((int)((next - now) / 1000) + 1);
            continue;
        }
        next += 1000000 / (fps ? fps : 1);
        if (next < now) next = now;
        if (!s_nframes) {
            media_video_error();
            continue;
        }
        if (h264) {
            if (!s_yuv_n) {
                media_video_error();
                continue;
            }
            unsigned w = FSIZES[fs].w, h = FSIZES[fs].h;
            int i = idx % s_yuv_n;
            h264e_pic_t pic = {H264E_YUYV, NULL, NULL, NULL, 0, 0, s_yuv + (size_t)i * w * h * 2, (int)w * 2};
            venc_frame(&pic, (int)w, (int)h, now);
            idx = (idx + 1) % s_nframes;
            s_idx = idx;
            continue;
        }
        pthread_mutex_lock(&s_hmx);
        bool full = s_held >= 3;
        if (!full) s_held++;
        pthread_mutex_unlock(&s_hmx);
        if (full) continue;
        vframe_t *f = media_vframe_alloc();
        if (!f) {
            plat_frame_free(NULL);
            continue;
        }
        f->data = s_frames[idx].d;
        f->len = s_frames[idx].n;
        f->w = FSIZES[fs].w, f->h = FSIZES[fs].h;
        f->ts_us = now;
        f->priv = (void *)1;
        idx = (idx + 1) % s_nframes;
        s_idx = idx;
        media_video_publish(f);
    }
}

// ---- звук: тон 440 Гц з повільною зміною гучності, 32-біт стерео як з INMP441 ----
static volatile bool s_audio_restart;
void plat_audio_apply(const cfg_t *c) {
    (void)c;
    s_audio_restart = true;
}
static void audio_task(void *arg) {
    (void)arg;
    int32_t buf[640 * 2];
    double ph = 0;
    uint64_t n = 0;
    int64_t next = plat_mono_us();
    for (;;) {
        int rate = audio_capture_rate();
        int frames = rate / 50;
        int64_t now = plat_mono_us();
        if (now < next) {
            plat_sleep_ms((int)((next - now) / 1000) + 1);
            continue;
        }
        if (s_audio_restart) s_audio_restart = false, next = now;
        if (!g_cfg.audio_on) {
            plat_sleep_ms(100);
            next = plat_mono_us();
            continue;
        }
        for (int i = 0; i < frames; i++, n++) {
            double env = 0.3 + 0.25 * sin(2 * M_PI * 0.25 * (double)n / rate);
            int32_t s = (int32_t)(env * 0.05 * sin(ph) * 8388607.0);  // ≈ −26 дБFS, 24 біти
            ph += 2 * M_PI * 440.0 / rate;
            if (ph > 2 * M_PI) ph -= 2 * M_PI;
            buf[2 * i] = s * 256;  // лівий канал (24 біти в старших розрядах)
            buf[2 * i + 1] = 0;
        }
        audio_feed(buf, frames, next);
        next += (int64_t)frames * 1000000 / rate;
    }
}

// ---- AAC: готові кадри з файлу ADTS (кодер ffmpeg), вхідний PCM ігнорується ----
typedef struct {
    uint8_t *d;
    size_t n, pos;
} aac_t;
void *plat_aac_open(int rate, int bitrate) {
    (void)bitrate;
    char p[512];
    snprintf(p, sizeof p, "%s/aac%d.adts", g_media_dir, rate / 1000);
    FILE *f = fopen(p, "rb");
    if (!f) return NULL;
    aac_t *a = calloc(1, sizeof *a);
    fseek(f, 0, SEEK_END);
    a->n = (size_t)ftell(f);
    fseek(f, 0, SEEK_SET);
    a->d = malloc(a->n);
    a->n = fread(a->d, 1, a->n, f);
    fclose(f);
    return a;
}
int plat_aac_encode(void *h, const int16_t *pcm, uint8_t *out, int cap) {
    (void)pcm;
    aac_t *a = h;
    for (int tries = 0; tries < 2; tries++) {
        if (a->pos + 7 > a->n) a->pos = 0;
        const uint8_t *p = a->d + a->pos;
        if (p[0] != 0xFF || (p[1] & 0xF0) != 0xF0) return -1;
        size_t fl = ((size_t)(p[3] & 3) << 11) | ((size_t)p[4] << 3) | (p[5] >> 5);
        size_t hl = (p[1] & 1) ? 7 : 9;
        if (fl < hl || a->pos + fl > a->n) {
            a->pos = 0;
            continue;
        }
        size_t al = fl - hl;
        if ((int)al > cap) return -1;
        memcpy(out, p + hl, al);
        a->pos += fl;
        return (int)al;
    }
    return -1;
}
void plat_aac_close(void *h) {
    aac_t *a = h;
    if (a) free(a->d), free(a);
}

// ---- час ----
void plat_time_apply(const cfg_t *c) {
    setenv("TZ", c->tz[0] ? c->tz : "UTC0", 1);
    tzset();
}
bool plat_time_synced(void) { return true; }
void plat_set_utc(time_t t) { LOGI("time", "імітатор: запит встановити час %ld (не змінюю годинник Mac)", (long)t); }

// ---- оновлення ----
typedef struct {
    FILE *f;
    size_t n;
} ota_t;
void *plat_ota_begin(char *err, size_t errcap) {
    char p[512];
    snprintf(p, sizeof p, "%s/ota.bin", g_data_dir);
    mkdir(g_data_dir, 0755);
    ota_t *o = calloc(1, sizeof *o);
    o->f = fopen(p, "wb");
    if (!o->f) {
        snprintf(err, errcap, "не вдалося відкрити %s", p);
        free(o);
        return NULL;
    }
    return o;
}
int plat_ota_write(void *h, const void *d, size_t n) {
    ota_t *o = h;
    o->n += n;
    return fwrite(d, 1, n, o->f) == n ? 0 : -1;
}
int plat_ota_end(void *h, bool commit, char *err, size_t errcap) {
    ota_t *o = h;
    fclose(o->f);
    int rc = commit ? 0 : -1;
    if (commit) LOGI("ota", "імітатор: отримано %zu байт", o->n);
    (void)err, (void)errcap;
    free(o);
    return rc;
}
const char *plat_running_partition(void) { return "ota_0"; }
// HTTPS — через curl; IPCAM_UPD_BASE замінює https://github.com на сервер перевірки (tools/update_check.py)
int plat_https_get(const char *url, int (*sink)(void *, const void *, size_t, long), void *ctx, char *err, size_t errcap) {
    const char *base = getenv("IPCAM_UPD_BASE"), *gh = "https://github.com";
    char u[512], cmd[700], body[512];
    snprintf(u, sizeof u, "%s%s", base ? base : gh, url + strlen(gh));
    if (strpbrk(u, "'\\ ")) return str_copy(err, errcap, "некоректна адреса"), -1;
    snprintf(body, sizeof body, "%s/https.tmp", g_data_dir);
    mkdir(g_data_dir, 0755);
    snprintf(cmd, sizeof cmd, "curl -sL -m 120 -o '%s' -w '%%{http_code}' '%s'", body, u);
    FILE *p = popen(cmd, "r");
    int code = 0;
    if (!p || fscanf(p, "%d", &code) != 1) code = 0;
    if (p) pclose(p);
    if (!code) return str_copy(err, errcap, "немає зв'язку з GitHub"), -1;
    if (code != 200) return code;
    FILE *f = fopen(body, "rb");
    if (!f) return str_copy(err, errcap, "порожня відповідь"), -1;
    struct stat sb;
    fstat(fileno(f), &sb);
    char b[4096];
    size_t n;
    int rc = 200;
    while ((n = fread(b, 1, sizeof b, f)) > 0)
        if (sink(ctx, b, n, (long)sb.st_size)) {
            str_copy(err, errcap, "зупинено");
            rc = -1;
            break;
        }
    fclose(f);
    return rc;
}
bool plat_ota_pending(void) { return false; }
size_t plat_coredump_size(void) { return 0; }
int plat_coredump_read(size_t off, void *buf, size_t n) {
    (void)off, (void)buf, (void)n;
    return -1;
}

void host_start_media(void) {
    plat_thread("cam", cam_task, NULL, 8192, 5, -1);
    plat_thread("mic", audio_task, NULL, 8192, 5, -1);
}
