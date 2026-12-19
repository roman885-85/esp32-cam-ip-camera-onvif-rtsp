// Налаштування: типові значення, JSON (веб-меню і збереження), застосування змін.
// У пам'ять пристрою пишемо лише за явною командою «Зберегти» (або ONVIF Set… від регістратора).
#include <arpa/inet.h>
#include <sys/socket.h>
#include <ctype.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mqtt.h"
#include "app.h"
#include "audio.h"
#include "light.h"
#include "motion.h"
#include "auth.h"
#include "cJSON.h"
#include "plat.h"
#include "rtsp.h"
#include "util.h"
#include "wsd.h"

cfg_t g_cfg;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
void cfg_lock(void) { pthread_mutex_lock(&s_mx); }
void cfg_unlock(void) { pthread_mutex_unlock(&s_mx); }

const fsize_t FSIZES[] = {
    {"QVGA", 320, 240},   {"VGA", 640, 480},    {"SVGA", 800, 600},   {"XGA", 1024, 768},  {"HD", 1280, 720},
    {"SXGA", 1280, 1024}, {"UXGA", 1600, 1200}, {"FHD", 1920, 1080},  {"QXGA", 2048, 1536},
    // Решта режимів сенсора (17.12.2026, «верни весь спектр»). Індекс зберігається в налаштуваннях, профілях і
    // резервних файлах, тож вже наявні не міняємо, нові дописуємо лише в кінець; у меню й ONVIF вони йдуть за площею кадру.
    {"96×96", 96, 96},    {"QQVGA", 160, 120},  {"128×128", 128, 128}, {"QCIF", 176, 144}, {"HQVGA", 240, 176},
    {"240×240", 240, 240}, {"320×320", 320, 320}, {"CIF", 400, 296},    {"HVGA", 480, 320},
    {"HD портрет", 720, 1280}, {"3MP портрет", 864, 1536},
};
const int FSIZE_COUNT = sizeof FSIZES / sizeof FSIZES[0];

// OV3660, MJPEG: скільки кадр/с камера справді дає (×10). Заміряно на платі 17.12.2026 (прошивка 1.2.2 c43): стиснення 10,
// запитано 30 кадр/с, Wi-Fi −39 дБм, один перегляд; кожен режим — 4 заміри поспіль (показання «Відео → кадр/с»).
// Таблицю 15.12 (UXGA 9,4, FHD 4,2, QXGA 5,3 кадр/с) замінено: після прибирання «турбо»-частоти й підбору стиснення
// ці режими віддають 13,9 / 17,4 / 11,1 — як і дає частота сенсора (QXGA: 40 МГц / (2300×1564) = 11,1).
// Менше число «Стиснення» — більший кадр і менше кадр/с (на 1280×720 стиснення 4 — ~14 кадр/с і 21 Мбіт/с).
int fsize_fps_max(int pid, int fsize) {
    if (pid != 0x3660 || fsize < 0 || fsize >= FSIZE_COUNT) return 0;
    //                              QVGA VGA SVGA XGA  HD  SXGA UXGA FHD QXGA | 96² QQVGA 128² QCIF HQVGA 240² 320² CIF HVGA | HD↕ 3MP↕
    static const uint16_t M[] = {278, 278, 278, 273, 174, 147, 139, 174, 111, 305, 278, 302, 294, 278, 303, 302, 278, 303, 156, 156};
    return fsize < (int)(sizeof M / sizeof M[0]) ? M[fsize] : 0;
}

static unsigned fs_area(int i) { return (unsigned)FSIZES[i].w * FSIZES[i].h; }

// Які режими дає сенсор: OV3660/OV5640 — усі, що знає драйвер, до QXGA (більші — лише OV5640 і не вмістяться в пам'ять);
// OV2640 — до UXGA без портретних; невідомий — до HD.
bool fsize_allowed(int pid, int i) {
    if (i < 0 || i >= FSIZE_COUNT) return false;
    if (pid == 0x3660 || pid == 0x5640) return true;
    if (FSIZES[i].h > FSIZES[i].w) return false;
    return fs_area(i) <= (pid == 0x2642 ? 1600u * 1200u : 1280u * 720u);
}

// H.264 (власний кодер на ESP32): які режими потягне плата. ЗАМІРЯНО на платі 17.12.2026 (c44, якість 18, один перегляд):
// усе від 96×96 до 800×600 піднімається й іде; XGA (1024×768) і більше не вміщається в PSRAM (кадр YUV 2 байти/піксель +
// опорний кадр кодера + кадр усереднення ≈ 5,5 байт/піксель при 4 МБ; на 800×600 лишається ≈ 0,85 МБ) — камера сама
// повертається на MJPEG. Кадр/с обмежує кодер (≈ 2,2 МБ/мс на процесорі) і частота кадрів сенсора в режимі YUV (≈ 9–10 кадр/с).
#define H264_AREA_MAX (800u * 600u)
bool fsize_h264_ok(int i) { return i >= 0 && i < FSIZE_COUNT && fs_area(i) <= H264_AREA_MAX; }

// H.264, кадр/с ×10 — заміряно на платі 17.12.2026: якість 18, запитано 30, один перегляд, усереднення кадрів увімкнено;
// 0 — режим не для H.264. Це стеля: на слабкому Wi-Fi або з двома переглядами вийде менше.
// Перезаміряно в c45 (кодер -Os + два буфери кадру): QVGA 5,1; QQVGA 17,3; 128² 19,5; QCIF 17,4; HQVGA 11,4. Решта (96², 240², 320², CIF,
// HVGA, VGA, SVGA) — значення c44: з c45 вони можуть бути вищими, але не перевірені (перший же перебір на 240×240 завис HTTP плати).
//                              QVGA VGA SVGA XGA HD SXGA UXGA FHD QXGA | 96² QQVGA 128² QCIF HQVGA 240² 320² CIF HVGA | HD↕ 3MP↕
int fsize_h264_fps(int i) {
    static const uint16_t M[] = {51, 11, 7, 0, 0, 0, 0, 0, 0, 100, 173, 195, 174, 114, 95, 25, 20, 22, 0, 0};
    return fsize_h264_ok(i) && i < (int)(sizeof M / sizeof M[0]) ? M[i] : 0;
}

// Режими, які ONVIF пропонує регістратору для H.264: від 2,5 кадр/с. Більші (CIF і вище) технічно можливі — їх обирають у веб-меню камери, —
// але регістратор вибрав 640×480 (≈1 кадр/с) сам, коли йому показали весь список (17.12.2026).
bool fsize_h264_good(int i) { return fsize_h264_fps(i) >= 50; }  // 17.12: від 5 кадр/с (Synology бере найбільший із запропонованих — ним стає 320×240, а не 2,5 кадр/с на 320×320)

// для регістратора: режим H.264 з тих, що дають ≥5 кадр/с (fsize_h264_good), найближчий до побажаного — сам або найбільший менший (інакше найменший)
int fsize_h264_good_for(int i) {
    if (i >= 0 && i < FSIZE_COUNT && fsize_h264_good(i)) return i;
    int best = -1, small = -1;
    for (int j = 0; j < FSIZE_COUNT; j++) {
        if (!fsize_h264_good(j)) continue;
        if (i >= 0 && i < FSIZE_COUNT && fs_area(j) <= fs_area(i) && (best < 0 || fs_area(j) > fs_area(best))) best = j;
        if (small < 0 || fs_area(j) < fs_area(small)) small = j;
    }
    return best >= 0 ? best : small >= 0 ? small : 0;
}

// режим для H.264, найближчий до побажаного: сам, якщо потягне кодер, інакше найбільший із меншою площею (або найменший)
int fsize_h264_for(int i) {
    if (i < 0) i = 0;
    if (i >= FSIZE_COUNT) i = FSIZE_COUNT - 1;
    if (fsize_h264_ok(i)) return i;
    int best = -1, small = -1;
    for (int j = 0; j < FSIZE_COUNT; j++) {
        if (!fsize_h264_ok(j)) continue;
        if (fs_area(j) <= fs_area(i) && (best < 0 || fs_area(j) > fs_area(best))) best = j;
        if (small < 0 || fs_area(j) < fs_area(small)) small = j;
    }
    return best >= 0 ? best : small >= 0 ? small : 0;
}

// найбільший за площею режим, який потягне кодер H.264
int fsize_h264_largest(void) {
    int best = 0;
    for (int j = 0; j < FSIZE_COUNT; j++)
        if (fsize_h264_ok(j) && fs_area(j) > fs_area(best)) best = j;
    return best;
}

int fsize_sorted(uint8_t *out) {
    int n = FSIZE_COUNT < FSIZE_MAX_COUNT ? FSIZE_COUNT : FSIZE_MAX_COUNT;
    for (int i = 0; i < n; i++) {
        int j = i;
        while (j > 0 && fs_area(out[j - 1]) > fs_area(i)) out[j] = out[j - 1], j--;
        out[j] = (uint8_t)i;
    }
    return n;
}

// найближчий дозволений режим: сам, якщо дозволений, інакше найбільший з меншою площею (або найменший дозволений)
int fsize_clamp(int pid, int i) {
    if (i < 0) i = 0;
    if (i >= FSIZE_COUNT) i = FSIZE_COUNT - 1;
    if (fsize_allowed(pid, i)) return i;
    int best = -1, small = -1;
    for (int j = 0; j < FSIZE_COUNT; j++) {
        if (!fsize_allowed(pid, j)) continue;
        if (fs_area(j) <= fs_area(i) && (best < 0 || fs_area(j) > fs_area(best))) best = j;
        if (small < 0 || fs_area(j) < fs_area(small)) small = j;
    }
    return best >= 0 ? best : small >= 0 ? small : 0;
}

// найбільший за площею режим, який дає сенсор
int fsize_largest(int pid) {
    int best = 0;
    for (int j = 0; j < FSIZE_COUNT; j++)
        if (fsize_allowed(pid, j) && fs_area(j) > fs_area(best)) best = j;
    return best;
}

int video_fsize(const cfg_t *c) {
    if (c->codec == 1 && !fsize_h264_ok(c->fsize)) return fsize_h264_for(c->fsize);
    return c->fsize;
}

int fsize_find(int w, int h) {
    for (int i = 0; i < FSIZE_COUNT; i++)
        if (FSIZES[i].w == w && FSIZES[i].h == h) return i;
    return -1;
}

// Кодер AAC (esp_audio_codec) падає на платі у стеку завдання мікрофона («stack overflow in task mic»): 17.12.2026 Synology обрала
// AAC і зберегла його в камері — камера пішла в цикл перезапусків на кожному запуску. Потрібен стек у десятки КБ, а внутрішньої
// пам'яті у плати майже немає, тож на платі AAC не пропонується й не приймається (є лише в імітаторі).
bool acodec_ok(int ac) {
#ifdef ESP_PLATFORM
    return ac >= 0 && ac <= AC_L16;
#else
    return ac >= 0 && ac < AC_COUNT;
#endif
}

const char *const ACODEC_NAMES[] = {"G.711 µ-law 8 кГц", "G.711 A-law 8 кГц", "PCM L16 16 кГц", "AAC-LC 16 кГц",
                                    "AAC-LC 32 кГц"};

int acodec_rate(int ac) {
    switch (ac) {
        case AC_L16:
        case AC_AAC16: return 16000;
        case AC_AAC32: return 32000;
        default: return 8000;
    }
}

int acodec_capture_rate(int ac) { return ac == AC_AAC32 ? 32000 : 16000; }

void dev_serial(char out[20]) {
    uint8_t m[6];
    plat_mac(m);
    snprintf(out, 20, "%02X%02X%02X%02X%02X%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

void dev_uuid(char out[40]) {
    uint8_t m[6];
    plat_mac(m);
    snprintf(out, 40, "urn:uuid:5a1b6e3c-7d2f-4c8a-9e10-%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
}

void cfg_defaults(cfg_t *c) {
    memset(c, 0, sizeof *c);
    uint8_t m[6];
    plat_mac(m);
    str_copy(c->devname, sizeof c->devname, "IP-камера");
    snprintf(c->hostname, sizeof c->hostname, "ipcam-%02x%02x", m[4], m[5]);
    str_copy(c->admin_user, sizeof c->admin_user, "admin");
    str_copy(c->tz, sizeof c->tz, "EET-2EEST,M3.5.0/3,M10.5.0/4");
    str_copy(c->ntp, sizeof c->ntp, "pool.ntp.org");
    c->ntp_on = true;
    c->dhcp = true;
    c->http_port = 80;
    c->rtsp_port = 554;
    c->rtsp_auth = true;
    c->onvif_on = true;
    c->wsd_on = true;
    c->ap_fallback = true;
    str_copy(c->ap_pass, sizeof c->ap_pass, "12345678");
    c->fsize = 4;  // HD 1280×720
    c->quality = 10;
    c->fps = 20;  // HD: камера дає ~17 кадр/с, потік ~12 Мбіт/с
    c->sub_fps = 5;
    c->xclk = 20;
    c->cam_drive = 0;
    c->turbo = false;  // не діє (див. app.h)
    c->codec = 0;  // MJPEG; H.264 — перемикач у «Відео» (на платі ще не виміряно)
    c->h264_q = 26;
    c->h264_kbps = 2000;
    c->gop = 2;
    c->tnr = true;
    c->yuv2buf = true;
    c->wifi_txp = 20;
    c->wifi_ht40 = false;
    c->wifi_ampdu = true;
    c->rtsp_tr = 0;
    c->onvif_set = true;   // якість і решту можна міняти з регістратора; обмежити — onvif_ctl
    c->onvif_h264 = false;  // 17.12: Synology, якщо камера пропонує H.264, ховає MJPEG і назад у MJPEG не повертається; вмикається вручну («Регістратор»)
    c->relay_on = false;
    c->relay_host[0] = 0;
    c->relay_clients[0] = 0;
    c->onvif_ctl[0] = 0;
    c->h264_alias[0] = 0;
    c->mic_stream = true;
    c->auto_q = true;
    c->mqtt_on = false;
    c->upd_mode = 1;  // раз на добу дізнатись про нову версію; ставить лише користувач кнопкою
    c->mqtt_ha = true;
    c->mqtt_port = 1883;
    c->motion_on = false;  // вмикається в меню: потрібен розбір кадру (≈30–60 мс двічі на секунду)
    c->motion_sens = 5;
    c->motion_hold = 10;
    // OV3660 на ESP32-CAM стоїть догори дриґом і перенасичує кольори (так само в прикладі Espressif)
    c->brightness = 1;
    c->saturation = -2;
    c->vflip = true;
    c->awb = c->awb_gain = c->aec = c->agc = true;
    c->lenc = c->wpc = c->raw_gma = c->dcw = c->bpc = true;  // bpc: прибирає окремі «гарячі» точки (безпечно)
    c->aec_value = 300;
    c->gainceiling = 248;
    c->led_mode = 2;  // авто: вмикається в темряві
    c->led_level = 30;
    c->led_thr = 15;
    c->led_delay = 5;
    c->led_type = 0;
    c->night = 1;  // у темряві — чорно-біле
    c->audio_on = true;
    c->acodec = AC_PCMU;
    c->again = 24;
    c->hpf = true;
    c->mic_shift = 8;
    c->pin_sck = 14;
    c->pin_ws = 15;
    c->pin_sd = 13;
}

typedef enum { F_STR, F_BOOL, F_I8, F_U8, F_U16 } ftype_t;
typedef struct {
    const char *key;
    ftype_t t;
    uint16_t off, size;
    int32_t min, max;
    uint16_t grp;
    uint8_t secret;
} cfield_t;

#define FS(k, g) {#k, F_STR, offsetof(cfg_t, k), sizeof(((cfg_t *)0)->k), 0, 0, g, 0}
#define FP(k, g) {#k, F_STR, offsetof(cfg_t, k), sizeof(((cfg_t *)0)->k), 0, 0, g, 1}
#define FB(k, g) {#k, F_BOOL, offsetof(cfg_t, k), 1, 0, 1, g, 0}
#define FI(k, lo, hi, g) {#k, F_I8, offsetof(cfg_t, k), 1, lo, hi, g, 0}
#define FU(k, lo, hi, g) {#k, F_U8, offsetof(cfg_t, k), 1, lo, hi, g, 0}
#define FW(k, lo, hi, g) {#k, F_U16, offsetof(cfg_t, k), 2, lo, hi, g, 0}

static const cfield_t FIELDS[] = {
    FS(devname, G_SYS),
    FS(location, G_SYS),
    FS(hostname, G_SYS),
    FS(admin_user, G_SYS),
    FP(admin_pass, G_SYS),
    FS(tz, G_TIME),
    FS(ntp, G_TIME),
    FB(ntp_on, G_TIME),
    FS(wifi_ssid, G_NET),
    FP(wifi_pass, G_NET),
    FB(dhcp, G_NET),
    FS(ip, G_NET),
    FS(mask, G_NET),
    FS(gw, G_NET),
    FS(dns, G_NET),
    FW(http_port, 1, 65535, G_NET),
    FW(rtsp_port, 1, 65535, G_STREAMS),
    FB(rtsp_auth, G_STREAMS),
    FB(onvif_on, G_SYS),
    FB(wsd_on, G_SYS),
    FB(ap_fallback, G_NET),
    FP(ap_pass, G_NET),
    FU(fsize, 0, 19, G_VIDEO),
    FU(quality, 4, 63, G_VIDEO),
    FU(fps, 1, 30, G_VIDEO),
    FU(sub_fps, 1, 30, 0),
    FU(cam_drive, 0, 3, G_VIDEO),
    FU(xclk, 8, 24, G_VIDEO),
    FB(turbo, G_VIDEO),
    FU(codec, 0, 1, G_VIDEO | G_STREAMS),
    FU(h264_q, 18, 40, 0),
    FW(h264_kbps, 0, 8000, 0),
    FU(gop, 1, 10, 0),
    FB(tnr, 0),
    FB(yuv2buf, G_VIDEO),
    FU(wifi_txp, 2, 20, G_RADIO),
    FB(wifi_ht40, G_RADIO),
    FB(wifi_ampdu, 0),
    FU(rtsp_tr, 0, 2, G_STREAMS),
    FB(onvif_set, G_STREAMS),
    FB(onvif_h264, G_STREAMS),
    FB(relay_on, G_STREAMS),
    FS(relay_host, G_STREAMS),
    FS(relay_clients, G_STREAMS),
    FS(onvif_ctl, G_STREAMS),
    FS(h264_alias, G_STREAMS),
    FB(mic_stream, 0),
    FB(auto_q, 0),
    FB(mqtt_on, 0),
    FB(mqtt_ha, 0),
    FW(mqtt_port, 1, 65535, 0),
    FS(mqtt_host, 0),
    FS(mqtt_user, 0),
    FP(mqtt_pass, 0),
    FS(mqtt_topic, 0),
    FB(motion_on, 0),
    FU(motion_sens, 1, 10, 0),
    FU(motion_hold, 3, 120, 0),
    FI(brightness, -3, 3, G_IMAGE),
    FI(contrast, -3, 3, G_IMAGE),
    FI(saturation, -4, 4, G_IMAGE),
    FI(sharpness, -3, 3, G_IMAGE),
    FI(ae_level, -5, 5, G_IMAGE),
    FI(denoise, 0, 8, G_IMAGE),
    FB(awb, G_IMAGE),
    FB(awb_gain, G_IMAGE),
    FB(aec, G_IMAGE),
    FB(aec2, G_IMAGE),
    FB(agc, G_IMAGE),
    FB(hmirror, G_IMAGE),
    FB(vflip, G_IMAGE),
    FB(lenc, G_IMAGE),
    FB(bpc, G_IMAGE),
    FB(wpc, G_IMAGE),
    FB(raw_gma, G_IMAGE),
    FB(dcw, G_IMAGE),
    FU(wb_mode, 0, 4, G_IMAGE),
    FU(special, 0, 6, G_IMAGE),
    FW(aec_value, 0, 65535, G_IMAGE),
    FU(agc_gain, 0, 64, G_IMAGE),
    FW(gainceiling, 0, 1023, G_IMAGE),
    FU(led_mode, 0, 2, G_LED),
    FU(led_level, 0, 100, G_LED),
    FU(led_thr, 0, 100, G_LED),
    FU(led_delay, 1, 120, G_LED),
    FU(led_type, 0, 1, G_LED),
    FU(night, 0, 2, G_LED),
    FB(audio_on, G_AUDIO | G_STREAMS),
    FU(acodec, 0, AC_COUNT - 1, G_AUDIO | G_STREAMS),
    FI(again, 0, 48, G_AUDIO),
    FB(hpf, G_AUDIO),
    FB(agc_audio, G_AUDIO),
    FU(mic_ch, 0, 1, G_AUDIO),
    FU(mic_shift, 0, 16, G_AUDIO),
    FI(pin_sck, -1, 39, G_AUDIO),
    FI(pin_ws, -1, 39, G_AUDIO),
    FI(pin_sd, -1, 39, G_AUDIO),
    FU(upd_mode, 0, 2, 0),
    FS(upd_tried, 0),
};
#define NFIELDS (sizeof FIELDS / sizeof FIELDS[0])

static bool valid_ip(const char *s) {
    struct in_addr a;
    return !*s || inet_pton(AF_INET, s, &a) == 1;
}

static bool valid_host(const char *s) {
    if (!*s || strlen(s) > 31) return false;
    for (; *s; s++)
        if (!(isalnum((unsigned char)*s) || *s == '-')) return false;
    return true;
}

static bool pin_ok(int p) { return p == 2 || p == 4 || p == 12 || p == 13 || p == 14 || p == 15; }

unsigned cfg_from_json(cfg_t *c, const char *json, char *err, size_t errcap) {
    if (err && errcap) err[0] = 0;
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsObject(root)) {
        if (err) str_copy(err, errcap, "некоректний JSON");
        cJSON_Delete(root);
        return 0;
    }
    cfg_t n = *c;
    unsigned groups = 0;
    cJSON *ssid_item = cJSON_GetObjectItemCaseSensitive(root, "wifi_ssid");
    bool ssid_changed = cJSON_IsString(ssid_item) && strcmp(ssid_item->valuestring, c->wifi_ssid) != 0;
    for (size_t i = 0; i < NFIELDS; i++) {
        const cfield_t *f = &FIELDS[i];
        cJSON *it = cJSON_GetObjectItemCaseSensitive(root, f->key);
        if (!it) continue;
        uint8_t *dst = (uint8_t *)&n + f->off;
        if (f->t == F_STR) {
            if (!cJSON_IsString(it)) continue;
            const char *v = it->valuestring;
            if (strlen(v) >= f->size) {
                if (err) snprintf(err, errcap, "%s: задовге значення", f->key);
                continue;
            }
            // порожній пароль не стирає збережений (окрім Wi-Fi разом зі зміною мережі)
            if (f->secret && !*v && !(!strcmp(f->key, "wifi_pass") && ssid_changed)) continue;
            str_copy((char *)dst, f->size, v);
        } else {
            double v;
            if (cJSON_IsBool(it)) v = cJSON_IsTrue(it) ? 1 : 0;
            else if (cJSON_IsNumber(it)) v = it->valuedouble;
            else if (cJSON_IsString(it)) v = atof(it->valuestring);
            else continue;
            long iv = (long)(v < 0 ? v - 0.5 : v + 0.5);
            if (iv < f->min) iv = f->min;
            if (iv > f->max) iv = f->max;
            switch (f->t) {
                case F_BOOL: *(bool *)dst = iv != 0; break;
                case F_I8: *(int8_t *)dst = (int8_t)iv; break;
                case F_U8: *dst = (uint8_t)iv; break;
                case F_U16: *(uint16_t *)dst = (uint16_t)iv; break;
                default: break;
            }
        }
    }
    cJSON_Delete(root);
    if (!acodec_ok(n.acodec)) n.acodec = AC_PCMU;  // напр. збережений раніше AAC
    for (char *p = n.relay_host; *p; p++)  // адреса ретранслятора потрапляє в ONVIF-відповідь: лише букви, цифри, . : - _
        if (!isalnum((unsigned char)*p) && !strchr(".:-_", *p)) {
            n.relay_host[0] = 0;
            break;
        }
    char *lists[] = {n.relay_clients, n.onvif_ctl, n.h264_alias};  // списки IP: цифри, крапки, коми, пробіли
    for (int k = 0; k < 3; k++)
        for (char *p = lists[k]; *p; p++)
            if (!isdigit((unsigned char)*p) && !strchr(".,; ", *p)) {
                lists[k][0] = 0;
                break;
            }
    // перевірки сумісності
    const char *bad = NULL;
    if (!valid_ip(n.ip) || !valid_ip(n.mask) || !valid_ip(n.gw) || !valid_ip(n.dns)) bad = "некоректна IP-адреса";
    else if (!n.dhcp && (!n.ip[0] || !n.mask[0])) bad = "для статичної адреси потрібні IP і маска";
    else if (!valid_host(n.hostname)) bad = "ім'я хоста: лише латиниця, цифри й дефіс, до 31 знака";
    else if (!n.admin_user[0]) bad = "порожнє ім'я користувача";
    else if (n.admin_pass[0] && strlen(n.admin_pass) < 6) bad = "пароль адміністратора — щонайменше 6 знаків";
    else if (n.ap_pass[0] && strlen(n.ap_pass) < 8) bad = "пароль точки доступу — щонайменше 8 знаків";
    else if (n.http_port == n.rtsp_port) bad = "порти HTTP і RTSP мають відрізнятися";
    else if (n.audio_on && (!pin_ok(n.pin_sck) || !pin_ok(n.pin_ws) || !pin_ok(n.pin_sd)))
        bad = "виводи мікрофона: дозволені GPIO 2, 4, 12, 13, 14, 15";
    else if (n.audio_on && (n.pin_sck == n.pin_ws || n.pin_sck == n.pin_sd || n.pin_ws == n.pin_sd))
        bad = "виводи мікрофона не можуть збігатися";
    if (bad) {
        if (err) str_copy(err, errcap, bad);
        return 0;
    }
    for (size_t i = 0; i < NFIELDS; i++) {
        const cfield_t *f = &FIELDS[i];
        if (memcmp((uint8_t *)&n + f->off, (uint8_t *)c + f->off, f->size)) groups |= f->grp ? f->grp : 0x100;
    }
    *c = n;
    return groups;
}

char *cfg_to_json(const cfg_t *c, bool with_secrets) {
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < NFIELDS; i++) {
        const cfield_t *f = &FIELDS[i];
        const uint8_t *src = (const uint8_t *)c + f->off;
        switch (f->t) {
            case F_STR:
                if (f->secret && !with_secrets) {
                    char k[40];
                    snprintf(k, sizeof k, "%s_set", f->key);
                    cJSON_AddBoolToObject(o, k, ((const char *)src)[0] != 0);
                } else {
                    cJSON_AddStringToObject(o, f->key, (const char *)src);
                }
                break;
            case F_BOOL: cJSON_AddBoolToObject(o, f->key, *(const bool *)src); break;
            case F_I8: cJSON_AddNumberToObject(o, f->key, *(const int8_t *)src); break;
            case F_U8: cJSON_AddNumberToObject(o, f->key, *src); break;
            case F_U16: cJSON_AddNumberToObject(o, f->key, *(const uint16_t *)src); break;
        }
    }
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

void cfg_load(void) {
    cfg_t c;
    cfg_defaults(&c);
    char *s = plat_kv_get("cfg");
    if (s) {
        char err[96];
        cfg_t t = c;
        cfg_from_json(&t, s, err, sizeof err);
        if (err[0]) LOGW("cfg", "збережені налаштування частково відкинуто: %s", err);
        else c = t;
        free(s);
        LOGI("cfg", "налаштування завантажено");
    } else {
        LOGI("cfg", "збережених налаштувань немає — типові");
    }
    cfg_lock();
    g_cfg = c;
    cfg_unlock();
}

int cfg_save(void) {
    cfg_lock();
    char *s = cfg_to_json(&g_cfg, true);
    cfg_unlock();
    if (!s) return -1;
    int r = plat_kv_set("cfg", s);
    free(s);
    LOGI("cfg", "налаштування збережено%s", r ? " — ПОМИЛКА запису" : "");
    return r;
}

bool cfg_setup_needed(void) {
    cfg_lock();
    bool n = g_cfg.admin_pass[0] == 0;
    cfg_unlock();
    return n;
}

void cfg_apply(unsigned g) {
    cfg_t c;
    cfg_lock();
    c = g_cfg;
    cfg_unlock();
    if (g & (G_VIDEO | G_IMAGE)) plat_cam_apply(&c, g);
    if (g & G_LED) light_apply();
    if (g & G_AUDIO) audio_reconfig();
    if (g & G_TIME) plat_time_apply(&c);
    if (g & G_SYS) {
        plat_names_apply(&c);
        wsd_announce();
    }
    if (g & G_NET) plat_net_apply();
    if (g & G_RADIO) plat_radio_apply();
    if (g & G_STREAMS) rtsp_kick_all();
    mqtt_poke();  // MQTT має власні поля (без групи): завести або зупинити задачу, перепідключитись
    motion_start();  // детекція руху — без групи: задачу створюємо, коли її вперше ввімкнули
}
