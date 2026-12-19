#include "web.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "audio.h"
#include "auth.h"
#include "cJSON.h"
#include "light.h"
#include "media.h"
#include "motion.h"
#include "mqtt.h"
#include "onvif.h"
#include "plat.h"
#include "rtsp.h"
#include "update.h"
#include "util.h"
#include "venc.h"

#define TAG "web"
#define JSON_CT "application/json; charset=utf-8"
#define NOSTORE "Cache-Control: no-store\r\n"

static volatile int s_mjpeg;
static volatile int s_live;  // перегляди H.264 у браузері
static volatile bool s_dirty;
static volatile bool s_ota;
bool web_ota_active(void) { return s_ota; }

int web_mjpeg_clients(void) { return s_mjpeg; }

// Довгі потоки відео (MJPEG, H.264 для браузера): не більше MAX_STREAMS. Новий перегляд витісняє найстаріший — браузер, що перепідключається,
// зазвичай лишає по собі мертвий; слоти HTTP (їх 7) завжди лишаються й для керування (оновлення, перезапуск).
#define MAX_STREAMS 4
static http_req_t *s_str[MAX_STREAMS + 4];
static int64_t s_str_t[MAX_STREAMS + 4];
static pthread_mutex_t s_strmx = PTHREAD_MUTEX_INITIALIZER;

static void stream_enter(http_req_t *r) {
    pthread_mutex_lock(&s_strmx);
    for (;;) {
        int act = 0, oi = -1;
        for (int i = 0; i < MAX_STREAMS + 4; i++)
            if (s_str[i] && !s_str[i]->kick) {
                act++;
                if (oi < 0 || s_str_t[i] < s_str_t[oi]) oi = i;
            }
        if (act < MAX_STREAMS || oi < 0) break;
        s_str[oi]->kick = true;
        LOGW(TAG, "%s: забагато відкритих переглядів — найстарший (%s) закрито", r->peer, s_str[oi]->peer);
    }
    for (int i = 0; i < MAX_STREAMS + 4; i++)
        if (!s_str[i]) {
            s_str[i] = r;
            s_str_t[i] = plat_mono_us();
            break;
        }
    pthread_mutex_unlock(&s_strmx);
}

static void stream_leave(http_req_t *r) {
    pthread_mutex_lock(&s_strmx);
    for (int i = 0; i < MAX_STREAMS + 4; i++)
        if (s_str[i] == r) s_str[i] = NULL;
    pthread_mutex_unlock(&s_strmx);
}

// true — потік пора закінчувати: його витіснили або клієнт пішов (перевіряємо, коли кадрів немає)
static bool stream_stop(http_req_t *r) { return r->kick || http_peer_gone(r); }
void web_mark_dirty(bool d) { s_dirty = d; }

static void send_json(http_req_t *r, sbuf_t *b) {
    if (b->oom) http_json_err(r, 500, "бракує пам'яті");
    else http_send(r, 200, JSON_CT, b->p, b->len, NOSTORE);
}

static void send_ok(http_req_t *r, const char *extra_json) {
    char b[256];
    snprintf(b, sizeof b, "{\"ok\":true%s%s}", extra_json ? "," : "", extra_json ? extra_json : "");
    http_send(r, 200, JSON_CT, b, strlen(b), NOSTORE);
}

// ---------------------------------------------------------------- доступ
static bool authed(http_req_t *r) {
    if (cfg_setup_needed()) return false;
    if (auth_session_check(r->cookie)) return true;
    bool stale;
    if (r->authz[0]) {
        if (auth_check_header(r->authz, r->method, &stale)) return true;
        if (!stale) auth_fail_delay();
    }
    return false;
}

static void deny(http_req_t *r) {
    if (cfg_setup_needed()) {
        http_json_err(r, 401, "setup");
        return;
    }
    if (!strcmp(r->xrw, "ipcam")) {  // наш веб-клієнт — без системного діалогу браузера
        http_json_err(r, 401, "login");
        return;
    }
    char ch[400];
    auth_challenge(ch, sizeof ch, false);
    const char *msg = "401 Unauthorized";
    http_send(r, 401, NULL, msg, strlen(msg), ch);
}

// ---------------------------------------------------------------- статус
static void status_json(http_req_t *r, bool full) {
    sbuf_t b;
    sb_init(&b, 2048);
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    sb_printf(&b, "{\"fw\":\"" FW_VERSION "\",\"setup\":%s,\"authed\":%s,\"name\":", cfg_setup_needed() ? "true" : "false",
              full ? "true" : "false");
    sb_json_str(&b, c.devname);
    if (!full) {
        plat_net_t n;
        plat_net_info(&n);
        sb_printf(&b, ",\"hostname\":\"%s\",\"net\":{\"sta\":%s,\"ip\":\"%s\",\"ap\":%s}}", c.hostname,
                  n.connected ? "true" : "false", n.ip, n.ap_active ? "true" : "false");
        send_json(r, &b);
        sb_free(&b);
        return;
    }
    plat_sys_t s;
    plat_sys_info(&s);
    plat_net_t n;
    plat_net_info(&n);
    const cam_caps_t *k = plat_cam_caps();
    float fps;
    uint32_t kbps, flen;
    uint16_t w, h;
    media_video_stats(&fps, &kbps, &w, &h, &flen);
    float pk, rms, gdb;
    media_audio_level(&pk, &rms, &gdb);
    if (!c.audio_on) pk = rms = -120;  // звук вимкнено — шкала порожня (раніше лишався останній виміряний рівень)
    char serial[20];
    dev_serial(serial);
    sb_printf(&b,
              ",\"model\":\"" MODEL_NAME "\",\"serial\":\"%s\",\"sensor\":\"%s\",\"uptime\":%u,\"heap\":%u,"
              "\"heap_min\":%u,\"psram\":%u,\"psram_total\":%u,\"reset\":\"%s\",\"cpu\":%d,\"part\":\"%s\","
              "\"upd\":\"%s\",\"time\":%ld,\"synced\":%s,\"dirty\":%s,\"crash\":%u,\"stack_free\":{\"http\":%d,\"rtsp\":%d},\"relay\":%d,\"relay_code\":%d",
              serial, k->sensor, (unsigned)s.uptime_s, (unsigned)s.heap_free, (unsigned)s.heap_min,
              (unsigned)s.psram_free, (unsigned)s.psram_total, s.reset_reason, s.cpu_mhz, plat_running_partition(), update_available(),
              (long)time(NULL), plat_time_synced() ? "true" : "false", s_dirty ? "true" : "false",
              (unsigned)plat_coredump_size(), http_stack_free_min(), rtsp_stack_free_min(), rtsp_relay_state(), rtsp_relay_code());
    sb_printf(&b,
              ",\"net\":{\"sta\":%s,\"ap\":%s,\"ip\":\"%s\",\"mask\":\"%s\",\"gw\":\"%s\",\"dns\":\"%s\","
              "\"ssid\":",
              n.connected ? "true" : "false", n.ap_active ? "true" : "false", n.ip, n.mask, n.gw, n.dns);
    sb_json_str(&b, n.ssid);
    sb_printf(&b, ",\"rssi\":%d,\"ch\":%d,\"mac\":\"%s\",\"ap_ip\":\"%s\",\"ap_ssid\":", n.rssi, n.channel, n.mac,
              n.ap_ip);
    sb_json_str(&b, n.ap_ssid);
    uint32_t dsent = 0, dskip = 0;
    plat_cam_deliv(&dsent, &dskip);
    sb_printf(&b,
              "},\"video\":{\"codec\":%d,\"fps\":%.1f,\"kbps\":%u,\"w\":%u,\"h\":%u,\"frame\":%u,\"errors\":%u,"
              "\"held\":%d,\"q_extra\":%d,\"q_floor\":%d,\"copy_drops\":%u,\"dsent\":%u,\"dskip\":%u}",
              c.codec, fps, (unsigned)kbps, w, h, (unsigned)flen, (unsigned)media_video_errors(), media_video_held(),
              plat_cam_q_extra(), plat_cam_q_floor(), (unsigned)plat_cam_copy_drops(), (unsigned)dsent, (unsigned)dskip);
    sb_printf(&b, ",\"motion\":{\"on\":%s,\"active\":%s,\"level\":%d,\"events\":%u}", c.motion_on ? "true" : "false",
              motion_active() ? "true" : "false", motion_level(), (unsigned)motion_event_seq());
    sb_printf(&b, ",\"mqtt\":{\"on\":%s,\"state\":%d,\"sent\":%u,\"err\":", c.mqtt_on ? "true" : "false", mqtt_state(), mqtt_sent());
    sb_json_str(&b, mqtt_last_error());
    sb_add(&b, "}");
    {
        char *tb = malloc(900);  // не на стеку: потік HTTP має лише 7 КБ, запас і так скромний
        if (tb) {
            plat_tcp_dump(tb, 900);
            uint32_t rmax, rcaps;
            plat_tcp_rtx(&rmax, &rcaps);
            sb_printf(&b, ",\"tcp\":%s,\"rtx_max\":%u,\"rto_caps\":%u", tb, (unsigned)rmax, (unsigned)rcaps);
            plat_wifi_diag(tb, 900);
            sb_printf(&b, ",\"wifi\":%s", tb);
            free(tb);
        }
    }
    venc_stat_t vs;
    venc_stats(&vs);
    sb_printf(&b,
              ",\"h264\":{\"on\":%s,\"ms\":%.1f,\"qp\":%d,\"idr\":%u,\"p\":%u,\"skip\":%.0f,\"err\":%u,"
              "\"max\":%d}",
              vs.on ? "true" : "false", vs.enc_ms, vs.qp, (unsigned)vs.idr_bytes, (unsigned)vs.p_bytes, vs.skip_pct,
              (unsigned)vs.errors, fsize_h264_largest());
    sb_add(&b, ",\"h264fail\":");
    sb_json_str(&b, plat_cam_h264_fail());
    plat_board_t bd;
    plat_board(&bd);
    sb_add(&b, ",\"board\":{\"chip\":");
    sb_json_str(&b, bd.chip);
    sb_printf(&b, ",\"rev\":%d,\"cores\":%d,\"cpu\":%d,\"flash_mb\":%d,\"flash_mhz\":%d,\"psram_mhz\":%d,"
                  "\"heap_block\":%u,\"psram_block\":%u,\"psram_min\":%u,\"idf\":",
              bd.rev, bd.cores, bd.cpu_mhz, bd.flash_mb, bd.flash_mhz, bd.psram_mhz, bd.heap_block, bd.psram_block,
              bd.psram_min);
    sb_json_str(&b, bd.idf);
    sb_add(&b, "}");
    sb_printf(&b, ",\"audio\":{\"on\":%s,\"codec\":%d,\"rate\":%d,\"peak\":%.1f,\"rms\":%.1f,\"gain\":%.1f}",
              c.audio_on ? "true" : "false", c.acodec, audio_capture_rate(), pk, rms, gdb);
    sb_add(&b, ",\"rtsp\":");
    rtsp_clients_json(&b);
    sb_printf(&b, ",\"mjpeg\":%d,\"live\":%d,", s_mjpeg, s_live);
    light_status_json(&b);
    sb_printf(&b,
              ",\"caps\":{\"bri\":[%d,%d],\"con\":[%d,%d],\"sat\":[%d,%d],\"shp\":[%d,%d],"
              "\"ael\":[%d,%d],\"dn\":%d,\"aec\":%u,\"agc\":%u,\"gc\":%u}",
              k->bri_min, k->bri_max, k->con_min, k->con_max, k->sat_min, k->sat_max, k->shp_min,
              k->shp_max, k->ael_min, k->ael_max, k->dn_max, k->aec_max, k->agc_max, k->gc_max);
    // [назва, ширина, висота, кадр/с ×10 (заміряні на платі, MJPEG, стиснення 10; 0 — невідомо),
    //  1 — цей режим дає сенсор, 1 — може й H.264, кадр/с ×10 у H.264 (заміряно; 0 — не для H.264)]
    sb_printf(&b, ",\"turbo\":%d,\"fsizes\":[", plat_cam_turbo());
    for (int i = 0; i < FSIZE_COUNT; i++)
        sb_printf(&b, "%s[\"%s\",%u,%u,%d,%d,%d,%d]", i ? "," : "", FSIZES[i].name, FSIZES[i].w, FSIZES[i].h,
                  fsize_fps_max(k->pid, i), fsize_allowed(k->pid, i), fsize_h264_ok(i), fsize_h264_fps(i));
    sb_add(&b, "],\"acodecs\":[");
    for (int i = 0; i < AC_COUNT && acodec_ok(i); i++) {
        if (i) sb_add(&b, ",");
        sb_json_str(&b, ACODEC_NAMES[i]);
    }
    sb_add(&b, "]}");
    send_json(r, &b);
    sb_free(&b);
}

// ---------------------------------------------------------------- налаштування
static void config_get(http_req_t *r) {
    cfg_lock();
    char *s = cfg_to_json(&g_cfg, false);
    cfg_unlock();
    if (!s) {
        http_json_err(r, 500, "бракує пам'яті");
        return;
    }
    http_send(r, 200, JSON_CT, s, strlen(s), NOSTORE);
    free(s);
}

// Застосувати JSON; save — одразу записати. Повертає маску груп або -1.
static long config_apply_json(http_req_t *r, const char *json, bool save) {
    char err[120];
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    unsigned g = cfg_from_json(&c, json, err, sizeof err);
    if (err[0]) {
        http_json_err(r, 400, err);
        return -1;
    }
    cfg_lock();
    g_cfg = c;
    cfg_unlock();
    if (save) {
        if (cfg_save()) {
            http_json_err(r, 500, "не вдалося записати в пам'ять пристрою");
            return -1;
        }
        s_dirty = false;
    } else if (g) {
        s_dirty = true;
    }
    return (long)g;
}

static void config_post(http_req_t *r) {
    if (http_read_body(r, 8192)) {
        http_json_err(r, 413, "завеликий запит");
        return;
    }
    cJSON *root = cJSON_Parse(r->body);
    bool save = root && cJSON_IsTrue(cJSON_GetObjectItem(root, "save"));
    cJSON_Delete(root);
    long g = config_apply_json(r, r->body, save);
    if (g < 0) return;
    char extra[96];
    // мережеві зміни застосовуємо після відповіді (з'єднання може обірватися)
    unsigned later = (unsigned)g & G_NET;
    snprintf(extra, sizeof extra, "\"groups\":%ld,\"saved\":%s,\"net\":%s", g, save ? "true" : "false",
             later ? "true" : "false");
    send_ok(r, extra);
    cfg_apply((unsigned)g & ~later);
    if (later) {
        plat_sleep_ms(300);
        cfg_apply(later);
    }
}

// ---------------------------------------------------------------- перший запуск
static void setup_post(http_req_t *r) {
    if (!cfg_setup_needed()) {
        http_json_err(r, 403, "пристрій уже налаштовано");
        return;
    }
    if (http_read_body(r, 4096)) {
        http_json_err(r, 413, "завеликий запит");
        return;
    }
    cJSON *o = cJSON_Parse(r->body);
    const char *pw = cJSON_GetStringValue(cJSON_GetObjectItem(o, "admin_pass"));
    if (!pw || strlen(pw) < 6) {
        cJSON_Delete(o);
        http_json_err(r, 400, "пароль — щонайменше 6 знаків");
        return;
    }
    cJSON_Delete(o);
    long g = config_apply_json(r, r->body, true);
    if (g < 0) return;
    char sid[33];
    auth_session_new(sid);
    char hdr[120];
    snprintf(hdr, sizeof hdr, "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Strict\r\n" NOSTORE, sid);
    cfg_lock();
    char host[40];
    str_copy(host, sizeof host, g_cfg.hostname);
    cfg_unlock();
    uint8_t m[6];
    plat_mac(m);
    char body[160];
    snprintf(body, sizeof body, "{\"ok\":true,\"hostname\":\"%s\",\"ap\":\"IPCam-%02X%02X\"}", host, m[4], m[5]);
    http_send(r, 200, JSON_CT, body, strlen(body), hdr);
    LOGI(TAG, "перший запуск: пароль задано, підключаюся до мережі");
    plat_sleep_ms(300);
    cfg_apply((unsigned)g | G_SYS);
}

static void login_post(http_req_t *r) {
    if (http_read_body(r, 1024)) {
        http_json_err(r, 413, "завеликий запит");
        return;
    }
    if (cfg_setup_needed()) {
        http_json_err(r, 401, "setup");
        return;
    }
    cJSON *o = cJSON_Parse(r->body);
    const char *u = cJSON_GetStringValue(cJSON_GetObjectItem(o, "user"));
    const char *p = cJSON_GetStringValue(cJSON_GetObjectItem(o, "pass"));
    cfg_lock();
    bool ok = u && p && g_cfg.admin_pass[0] && ((int)ct_equal(u, g_cfg.admin_user) & (int)ct_equal(p, g_cfg.admin_pass));
    cfg_unlock();
    cJSON_Delete(o);
    if (!ok) {
        LOGW(TAG, "%s: невдалий вхід у веб-меню", r->peer);
        auth_fail_delay();
        http_json_err(r, 401, "невірне ім'я або пароль");
        return;
    }
    char sid[33], hdr[120];
    auth_session_new(sid);
    snprintf(hdr, sizeof hdr, "Set-Cookie: sid=%s; Path=/; HttpOnly; SameSite=Strict\r\n" NOSTORE, sid);
    const char *b = "{\"ok\":true}";
    http_send(r, 200, JSON_CT, b, strlen(b), hdr);
    LOGI(TAG, "%s: вхід у веб-меню", r->peer);
}

// ---------------------------------------------------------------- медіа
// H.264: сенсор дає YUV, знімок JPEG стискається окремо
static void snapshot_h264(http_req_t *r) {
    size_t n = 0;
    media_consumer(1);
    uint8_t *j = plat_cam_jpeg(&n, 3000);
    media_consumer(-1);
    if (!j) {
        http_send_str(r, 503, NULL, "камера не дає кадрів");
        return;
    }
    http_send(r, 200, "image/jpeg", j, n,
              NOSTORE "Content-Disposition: inline; filename=\"snapshot.jpg\"\r\nAccess-Control-Allow-Origin: *\r\n");
    free(j);
}

static void snapshot(http_req_t *r) {
    if (g_cfg.codec == VC_H264) return snapshot_h264(r);
    media_consumer(1);
    vframe_t *f = media_video_wait(media_video_seq(), 3000);
    media_consumer(-1);
    if (f && f->codec != VC_JPEG) {
        media_video_release(f);
        return snapshot_h264(r);
    }
    if (!f) {
        http_send_str(r, 503, NULL, "камера не дає кадрів");
        return;
    }
    char extra[160];
    snprintf(extra, sizeof extra,
             NOSTORE "Content-Disposition: inline; filename=\"snapshot.jpg\"\r\nAccess-Control-Allow-Origin: *\r\n");
    http_send(r, 200, "image/jpeg", f->data, f->len, extra);
    media_video_release(f);
}

static void mjpeg(http_req_t *r) {
    char v[8];
    int fps = http_query(r->query, "fps", v, sizeof v) ? atoi(v) : 0;
    r->keepalive = false;
    r->responded = true;
    const char *h = "HTTP/1.1 200 OK\r\nServer: " FW_NAME "/" FW_VERSION
                    "\r\nContent-Type: multipart/x-mixed-replace; boundary=ipcamframe\r\n" NOSTORE
                    "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n";
    if (http_write(r, h, strlen(h))) return;
    s_mjpeg++;
    stream_enter(r);
    media_consumer(1);
    LOGI(TAG, "%s: MJPEG почато", r->peer);
    uint32_t last = media_video_seq();
    int64_t next = 0;
    // H.264: окремі знімки JPEG, не частіше 2 на секунду (стиснення JPEG на платі забирає час у відео)
    while (!s_ota && g_cfg.codec == VC_H264) {
        int64_t now = plat_mono_us();
        int per = fps > 0 && fps < 2 ? 1000 / fps : 500;
        if (now < next) {
            plat_sleep_ms((int)((next - now) / 1000) + 1);
            continue;
        }
        next = now + per * 1000LL;
        size_t n = 0;
        uint8_t *j = plat_cam_jpeg(&n, 2000);
        if (!j) {
            if (stream_stop(r)) break;
            continue;
        }
        char ph[128];
        int k = snprintf(ph, sizeof ph, "--ipcamframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n",
                         (unsigned)n);
        int e = http_write(r, ph, (size_t)k) || http_write(r, j, n) || http_write(r, "\r\n", 2);
        free(j);
        if (e || r->kick) break;
    }
    while (!s_ota && g_cfg.codec != VC_H264) {
        vframe_t *f = media_video_wait(last, 2000);
        if (!f) {
            if (stream_stop(r)) break;
            continue;
        }
        // кадри, які камера віддала, поки ми писали попередній: мережа не встигає (для автопідбору стиснення)
        uint32_t missed = f->seq - last - 1;
        last = f->seq;
        if (f->codec != VC_JPEG) {  // щойно перемкнули на H.264
            media_video_release(f);
            continue;
        }
        if (fps <= 0) media_net_report(1, missed > 30 ? 30 : missed);
        if (fps > 0) {
            if (f->ts_us < next) {
                media_video_release(f);
                continue;
            }
            next = f->ts_us + 1000000 / fps - 3000;
        }
        char ph[128];
        int n = snprintf(ph, sizeof ph,
                         "--ipcamframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\nX-Timestamp: %lld\r\n\r\n",
                         (unsigned)f->len, (long long)(f->ts_us / 1000));
        int e = http_write(r, ph, (size_t)n) || http_write(r, f->data, f->len) || http_write(r, "\r\n", 2);
        media_video_release(f);
        if (e || r->kick) break;
    }
    media_consumer(-1);
    stream_leave(r);
    s_mjpeg--;
    LOGI(TAG, "%s: MJPEG завершено", r->peer);
}

// H.264 для перегляду в браузері (Media Source): кадри по порядку, кожен із заголовком 16 байт —
// довжина (4 байти, старший перший), ширина (2), висота (2), час у мс (4), 1 — повний кадр (1), 3 нулі; далі Annex B.
// Сторінка сама загортає кадри у фрагменти MP4: камера нічого не перекодовує.
static void h264_live(http_req_t *r) {
    if (g_cfg.codec != VC_H264) {
        http_json_err(r, 409, "відео не в H.264");
        return;
    }
    r->keepalive = false;
    r->responded = true;
    const char *h = "HTTP/1.1 200 OK\r\nServer: " FW_NAME "/" FW_VERSION "\r\nContent-Type: application/octet-stream\r\n" NOSTORE
                    "Connection: close\r\n\r\n";
    if (http_write(r, h, strlen(h))) return;
    s_live++;
    stream_enter(r);
    media_consumer(1);
    LOGI(TAG, "%s: перегляд H.264 почато", r->peer);
    uint32_t seq = media_video_seq();
    bool need_key = true;
    media_key_request();  // не чекати до 10 с на плановий повний кадр
    while (!s_ota && g_cfg.codec == VC_H264) {
        bool gap = false;
        vframe_t *f = media_video_wait_next(seq, 2000, &gap);
        if (gap) {  // мережа не встигла — далі з нового повного кадру
            seq = media_video_seq();
            need_key = true;
            media_key_request();
        }
        if (!f) {
            if (stream_stop(r)) break;
            continue;
        }
        seq = f->seq;
        if (f->codec != VC_H264 || (need_key && !f->key)) {
            media_video_release(f);
            continue;
        }
        need_key = false;
        uint32_t ms = (uint32_t)(f->ts_us / 1000);
        uint8_t hd[16] = {(uint8_t)(f->len >> 24), (uint8_t)(f->len >> 16), (uint8_t)(f->len >> 8), (uint8_t)f->len,
                          (uint8_t)(f->w >> 8),    (uint8_t)f->w,           (uint8_t)(f->h >> 8),   (uint8_t)f->h,
                          (uint8_t)(ms >> 24),     (uint8_t)(ms >> 16),     (uint8_t)(ms >> 8),     (uint8_t)ms,
                          f->key ? 1 : 0,          0,                       0,                      0};
        int e = http_write(r, hd, sizeof hd) || http_write(r, f->data, f->len);
        media_video_release(f);
        if (e || r->kick) break;
    }
    media_consumer(-1);
    stream_leave(r);
    s_live--;
    LOGI(TAG, "%s: перегляд H.264 завершено", r->peer);
}

static void audio_stream(http_req_t *r, bool wav) {
    if (!g_cfg.audio_on) {
        http_send_str(r, 404, NULL, "звук вимкнено");
        return;
    }
    r->keepalive = false;
    r->responded = true;
    int rate = audio_capture_rate();
    char h[320];
    snprintf(h, sizeof h,
             "HTTP/1.1 200 OK\r\nServer: " FW_NAME "\r\nContent-Type: %s\r\nX-Sample-Rate: %d\r\n" NOSTORE
             "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
             wav ? "audio/wav" : "application/octet-stream", rate);
    if (http_write(r, h, strlen(h))) return;
    if (wav) {
        uint8_t w[44];
        memcpy(w, "RIFF\xff\xff\xff\xffWAVEfmt ", 16);
        uint32_t v32[] = {16, 0, (uint32_t)rate, (uint32_t)rate * 2, 0};
        memcpy(w + 16, &v32[0], 4);
        uint16_t fmt = 1, ch = 1, ba = 2, bps = 16;
        memcpy(w + 20, &fmt, 2);
        memcpy(w + 22, &ch, 2);
        memcpy(w + 24, &v32[2], 4);
        memcpy(w + 28, &v32[3], 4);
        memcpy(w + 32, &ba, 2);
        memcpy(w + 34, &bps, 2);
        memcpy(w + 36, "data\xff\xff\xff\xff", 8);
        if (http_write(r, w, 44)) return;
    }
    int16_t *buf = malloc(PCM_BLOCK_MAX * 2);
    uint32_t last = media_pcm_seq();
    int64_t idle_since = plat_mono_us();
    while (buf && !s_ota) {
        int rr;
        int n = media_pcm_get(&last, buf, PCM_BLOCK_MAX, &rr);
        if (!n) {
            if (plat_mono_us() - idle_since > 5000000) break;  // звук зупинився
            media_wait(40);
            continue;
        }
        idle_since = plat_mono_us();
        if (rr != rate) break;  // змінилася частота — клієнт перепід'єднається
        if (http_write(r, buf, (size_t)n * 2)) break;
    }
    free(buf);
}

// ---------------------------------------------------------------- система
bool web_ota_prepare(void) {
    static pthread_mutex_t mx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mx);
    bool busy = s_ota;
    s_ota = true;
    pthread_mutex_unlock(&mx);
    if (busy) return false;
    rtsp_kick_all();
    // 18.12.2026: обидва сеанси RTSP упали (LoadStoreError у розборі JPEG), поки запис прошивки вже стирав флеш, —
    // тепер спершу чекаємо (до 4 с), доки всі сеанси RTSP і перегляди HTTP справді вийдуть, і лише тоді чіпаємо камеру й флеш
    for (int i = 0; i < 80; i++) {
        int str = 0;
        pthread_mutex_lock(&s_strmx);
        for (int k = 0; k < MAX_STREAMS + 4; k++) {
            if (s_str[k]) str++, s_str[k]->kick = true;
        }
        pthread_mutex_unlock(&s_strmx);
        int rs = rtsp_sessions();
        if (!str && !rs) break;
        if (i == 79) LOGW(TAG, "оновлення: ще не завершились сеанси RTSP %d, перегляди %d — продовжую", rs, str);
        if (i % 10 == 9) rtsp_kick_all();
        plat_sleep_ms(50);
    }
    // запис у флеш вимикає кеш; живий датчик і мікрофон (DMA і переривання) у цей час клали плату — зупиняємо їх
    plat_cam_hold(true);
    plat_audio_hold(true);
    return true;
}

void web_ota_release(void) {
    s_ota = false;
    plat_audio_hold(false);
    plat_cam_hold(false);
}

static void ota_post(http_req_t *r) {
    if (r->clen < 100000) {
        http_json_err(r, 400, "файл прошивки не схожий на справжній");
        return;
    }
    char err[96] = "";
    if (!web_ota_prepare()) {
        http_json_err(r, 409, "оновлення вже триває");
        return;
    }
    void *h = plat_ota_begin(err, sizeof err);
    if (!h) {
        web_ota_release();
        http_json_err(r, 500, err[0] ? err : "оновлення не почалося");
        return;
    }
    LOGI(TAG, "%s: оновлення прошивки, %ld байт", r->peer, r->clen);
    uint8_t *buf = malloc(4096);
    long total = 0;
    bool ok = buf != NULL;
    bool first = true;
    while (ok) {
        int n = http_read_some(r, buf, 4096);
        if (n == 0) break;
        if (n < 0) {
            ok = false;
            str_copy(err, sizeof err, "з'єднання обірвалося");
            break;
        }
        if (first && buf[0] != 0xE9) {
            ok = false;
            str_copy(err, sizeof err, "це не файл прошивки ESP32 (немає підпису 0xE9)");
            break;
        }
        first = false;
        if (plat_ota_write(h, buf, (size_t)n)) {
            ok = false;
            str_copy(err, sizeof err, "помилка запису у флеш");
            break;
        }
        total += n;
    }
    free(buf);
    int e = plat_ota_end(h, ok && total == r->clen, err, sizeof err);
    if (!ok || e) {
        web_ota_release();  // після вдалого запису не знімаємо: до перезапуску (1,5 с) нових сеансів не приймаємо
        LOGE(TAG, "оновлення не вдалося: %s", err);
        http_json_err(r, 500, err[0] ? err : "оновлення не вдалося");
        return;
    }
    LOGI(TAG, "прошивку записано (%ld байт) — перезавантаження", total);
    send_ok(r, "\"reboot\":true");
    plat_reboot(1500);
}

// Діагностика: регістри датчика (OV3660) — що справді записано, а не що ввімкнено у меню. Регістри — з драйвера
// esp32-camera (sensors/ov3660.c): 3500-3503 витримка/підсилення/режим автоматики, 3A18-19 межа підсилення,
// 5000 (корекція об'єктива 80, гамма 20, биті пікселі 04/02), 5001 (баланс білого 01), 5183 (DCW 80),
// 5580-5588 (ефекти, контраст, яскравість), 5381-538B (насиченість), 5300-530C (різкість, шумозаглушення),
// 3400-3406 (баланс білого вручну), 3820/3821 (дзеркало), 380E (висота кадру), 4300 (формат), 3A00 (нічний режим AEC).
static void sensor_get(http_req_t *r) {
    static const uint16_t REGS[] = {
        0x3500, 0x3501, 0x3502, 0x3503, 0x350A, 0x350B, 0x3A00, 0x3A18, 0x3A19, 0x3400, 0x3401, 0x3402, 0x3403,
        0x3404, 0x3405, 0x3406, 0x3820, 0x3821, 0x380E, 0x4300, 0x5000, 0x5001, 0x5183, 0x5300, 0x5301, 0x5302,
        0x5303, 0x5306, 0x5308, 0x5309, 0x530A, 0x530B, 0x530C, 0x5381, 0x5382, 0x5383, 0x5384, 0x5385, 0x5386,
        0x5387, 0x5388, 0x5389, 0x538A, 0x538B, 0x5580, 0x5583, 0x5584, 0x5585, 0x5586, 0x5587, 0x5588, 0x501D, 0x5044,
    };
    sbuf_t b;
    sb_init(&b, 1024);
    sb_add(&b, "{\"regs\":{");
    for (size_t i = 0; i < sizeof REGS / sizeof REGS[0]; i++)
        sb_printf(&b, "%s\"%04X\":%d", i ? "," : "", REGS[i], plat_cam_reg(REGS[i]));
    sb_add(&b, "}}");
    http_send(r, 200, JSON_CT, b.p, b.len, NOSTORE);
    sb_free(&b);
}

// Перевірка швидкості Wi-Fi до цього пристрою: віддає kb кілобайт (16..8192), клієнт міряє час. Лише після входу.
// Показує, скільки реально «тягне» канал між камерою й браузером, — від цього залежить, скільки кадр/с дійде.
static void speedtest_get(http_req_t *r) {
    static const char blk[2048] = {1, 2, 3};
    char v[12];
    int kb = http_query(r->query, "kb", v, sizeof v) ? atoi(v) : 1024;
    if (kb < 16) kb = 16;
    if (kb > 8192) kb = 8192;
    kb &= ~1;  // блоки по 2 КБ
    r->keepalive = false;
    r->responded = true;
    char h[200];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %d\r\n" NOSTORE
                     "Connection: close\r\n\r\n",
                     kb * 1024);
    if (http_write(r, h, (size_t)n)) return;
    for (int i = 0; i < kb / 2; i++)
        if (http_write(r, blk, sizeof blk)) break;
}

static void crash_get(http_req_t *r) {
    size_t sz = plat_coredump_size();
    if (!sz) {
        http_send_str(r, 404, NULL, "дампа падіння немає");
        return;
    }
    char h[256];
    snprintf(h, sizeof h,
             "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: %u\r\n"
             "Content-Disposition: attachment; filename=\"coredump.elf\"\r\nConnection: close\r\n\r\n",
             (unsigned)sz);
    r->keepalive = false;
    r->responded = true;
    if (http_write(r, h, strlen(h))) return;
    uint8_t *b = malloc(2048);
    for (size_t off = 0; b && off < sz;) {
        size_t n = sz - off > 2048 ? 2048 : sz - off;
        if (plat_coredump_read(off, b, n) || http_write(r, b, n)) break;
        off += n;
    }
    free(b);
}

static void export_get(http_req_t *r) {
    cfg_lock();
    char *s = cfg_to_json(&g_cfg, true);
    char host[40];
    str_copy(host, sizeof host, g_cfg.hostname);
    cfg_unlock();
    char extra[200];
    snprintf(extra, sizeof extra, NOSTORE "Content-Disposition: attachment; filename=\"%s-config.json\"\r\n", host);
    http_send(r, 200, JSON_CT, s, s ? strlen(s) : 0, extra);
    free(s);
}

static void time_post(http_req_t *r) {
    if (http_read_body(r, 256)) {
        http_json_err(r, 413, "завеликий запит");
        return;
    }
    cJSON *o = cJSON_Parse(r->body);
    cJSON *u = cJSON_GetObjectItem(o, "utc");
    if (cJSON_IsNumber(u) && u->valuedouble > 1700000000) {
        plat_set_utc((time_t)u->valuedouble);
        LOGI(TAG, "час узято з браузера");
        send_ok(r, NULL);
    } else {
        http_json_err(r, 400, "некоректний час");
    }
    cJSON_Delete(o);
}

// Дослід: камера (і мікрофон) вимкнені на N секунд — чи залежить швидкість Wi-Fi від роботи камери (завади, шина PSRAM).
static void diag_camoff_thread(void *arg) {
    int sec = (int)(intptr_t)arg;
    plat_cam_hold(true);
    plat_audio_hold(true);
    LOGI("diag", "камеру й мікрофон вимкнено на %d с (дослід швидкості Wi-Fi)", sec);
    plat_sleep_ms(sec * 1000);
    plat_audio_hold(false);
    plat_cam_hold(false);
    LOGI("diag", "камеру й мікрофон увімкнено");
}

// Дослід (POST /api/diag/camcycle/<n>): n зупинок і запусків камери та мікрофона поспіль, як під час запису прошивки, з перевіркою
// цілості пам'яті після кожної. До 1.3.9 саме зупинка драйвера псувала пам'ять (гонка в cam_deinit) і зривала оновлення.
static void diag_camcycle_thread(void *arg) {
    int n = (int)(intptr_t)arg, bad = 0;
    for (int i = 1; i <= n; i++) {
        plat_cam_hold(true);
        plat_audio_hold(true);
        bool a = plat_heap_ok();
        plat_sleep_ms(200);
        bool b = plat_heap_ok();
        plat_audio_hold(false);
        plat_cam_hold(false);
        bool c = plat_heap_ok();
        if (!a || !b || !c) bad++;
        LOGI("diag", "зупинка камери %d з %d: пам'ять %s", i, n, a && b && c ? "ціла" : "ПОШКОДЖЕНО");
        plat_sleep_ms(1500);  // хай камера попрацює, щоб зупинка припадала на живий кадр
    }
    LOGI("diag", "зупинки камери: %d, пошкоджень пам'яті %d", n, bad);
}

static void log_prev_get(http_req_t *r) {
    char *b = malloc(2800);
    if (!b) {
        http_json_err(r, 500, "бракує пам'яті");
        return;
    }
    size_t n = log_prev_copy(b, 2800);
    if (!n) n = (size_t)snprintf(b, 2800, "(журналу попереднього запуску немає: живлення вимикалось або це перший запуск)");
    http_send(r, 200, "text/plain; charset=utf-8", b, n, NOSTORE);
    free(b);
}

static void log_get(http_req_t *r) {
    char *b = malloc(12288);
    if (!b) {
        http_json_err(r, 500, "бракує пам'яті");
        return;
    }
    size_t n = log_copy(b, 12288);
    http_send(r, 200, "text/plain; charset=utf-8", b, n, NOSTORE);
    free(b);
}

// ---------------------------------------------------------------- маршрути
static bool is(const char *p, const char *a) { return !strcmp(p, a); }

static const web_asset_t *asset(const char *p) {
    if (is(p, "/") || is(p, "/index.html")) p = "/index.html";
    for (int i = 0; i < WEB_ASSET_COUNT; i++)
        if (is(p, WEB_ASSETS[i].path)) return &WEB_ASSETS[i];
    return NULL;
}

void web_handle(http_req_t *r) {
    const char *p = r->path;
    bool get = is(r->method, "GET") || is(r->method, "HEAD");
    bool post = is(r->method, "POST");

    if (!strncmp(p, "/onvif/", 7)) {
        if (!g_cfg.onvif_on) {
            http_send_str(r, 404, NULL, "ONVIF вимкнено");
            return;
        }
        // запис прошивки: запити регістраторів (Hikvision — щосекунди) не обробляємо — 18.12.2026 під час запису
        // 1.3.8 при таких запитах і перепідключеннях пошкодилась купа (assert TLSF у tiT) і камера перезапустилась
        if (s_ota) {
            http_send_str(r, 503, NULL, "оновлення прошивки");
            return;
        }
        onvif_handle(r);
        return;
    }
    const web_asset_t *a = get ? asset(p) : NULL;
    if (a) {
        http_send(r, 200, a->ctype, a->data, a->len,
                  a->gz ? "Content-Encoding: gzip\r\nCache-Control: no-cache\r\n"  // архів моста — як є, файлом
                        : "Content-Disposition: attachment\r\nCache-Control: no-cache\r\n");
        return;
    }
    // відкриті без входу
    if (get && is(p, "/api/status")) {
        status_json(r, authed(r));
        return;
    }
    if (post && is(p, "/api/login")) return login_post(r);
    if (post && is(p, "/api/logout")) {
        auth_session_drop(r->cookie);
        http_send(r, 200, JSON_CT, "{\"ok\":true}", 11, "Set-Cookie: sid=; Path=/; Max-Age=0\r\n");
        return;
    }
    if (post && is(p, "/api/setup")) return setup_post(r);
    if (get && is(p, "/api/wifi/scan") && cfg_setup_needed()) {
        char *b = malloc(4096);
        int n = b ? plat_wifi_scan(b, 4096) : -1;
        if (n < 0) http_json_err(r, 500, "пошук мереж не вдався");
        else http_send(r, 200, JSON_CT, b, (size_t)n, NOSTORE);
        free(b);
        return;
    }
    // перевірка зв'язку системами (Android/iOS/Windows) у режимі точки доступу
    if (is(p, "/generate_204") || is(p, "/hotspot-detect.html") || is(p, "/ncsi.txt") || is(p, "/connecttest.txt") ||
        is(p, "/fwlink")) {
        char loc[80];
        snprintf(loc, sizeof loc, "Location: http://%s/\r\n", r->local_ip);
        http_send(r, 302, NULL, "", 0, loc);
        return;
    }

    bool is_api = !strncmp(p, "/api/", 5);
    bool is_media = is(p, "/snapshot.jpg") || is(p, "/jpg/image.jpg") || is(p, "/image.jpg") || is(p, "/capture") ||
                    is(p, "/cgi-bin/snapshot.cgi") || is(p, "/mjpeg") || is(p, "/video") || is(p, "/stream") ||
                    is(p, "/mjpg/video.mjpg") || is(p, "/video.mjpg") || is(p, "/audio.wav");
    if (!is_api && !is_media) {
        http_send_str(r, 404, NULL, "404: сторінки немає");
        return;
    }
    if (!authed(r)) {
        deny(r);
        return;
    }
    if (is_media) {
        if (is(p, "/audio.wav")) audio_stream(r, true);
        else if (strstr(p, "jpg/video") || is(p, "/mjpeg") || is(p, "/video") || is(p, "/stream") ||
                 is(p, "/video.mjpg"))
            mjpeg(r);
        else snapshot(r);
        return;
    }
    if (get && is(p, "/api/live.h264")) return h264_live(r);
    if (get && is(p, "/api/config")) return config_get(r);
    if (post && is(p, "/api/config")) return config_post(r);
    if (post && is(p, "/api/save")) {
        if (cfg_save()) http_json_err(r, 500, "не вдалося записати");
        else s_dirty = false, send_ok(r, NULL);
        return;
    }
    if (post && is(p, "/api/revert")) {
        cfg_load();
        s_dirty = false;
        send_ok(r, NULL);
        cfg_apply(G_VIDEO | G_IMAGE | G_AUDIO | G_LED | G_TIME | G_SYS);
        return;
    }
    if (get && is(p, "/api/wifi/scan")) {
        char *b = malloc(4096);
        int n = b ? plat_wifi_scan(b, 4096) : -1;
        if (n < 0) http_json_err(r, 500, "пошук мереж не вдався");
        else http_send(r, 200, JSON_CT, b, (size_t)n, NOSTORE);
        free(b);
        return;
    }
    if (get && is(p, "/api/audio.pcm")) return audio_stream(r, false);
    if (get && is(p, "/api/sensor")) return sensor_get(r);
    if (get && is(p, "/api/log")) return log_get(r);
    if (get && is(p, "/api/log/prev")) return log_prev_get(r);
    if (get && is(p, "/api/speedtest")) return speedtest_get(r);
    if (get && is(p, "/api/export")) return export_get(r);
    if (get && is(p, "/api/crash")) return crash_get(r);
    if (get && is(p, "/api/diag/mem")) {
        char *m = plat_psram_alloc(3072);
        if (!m) return http_send_str(r, 503, NULL, "no memory");
        plat_mem_report(m, 3072);
        http_send_str(r, 200, JSON_CT, m);
        free(m);
        return;
    }
    if (get && is(p, "/api/diag/onvif")) {
        char *m = plat_psram_alloc(6144);
        if (!m) return http_send_str(r, 503, NULL, "no memory");
        onvif_trace_json(m, 6144);
        http_send_str(r, 200, JSON_CT, m);
        free(m);
        return;
    }
    if (post && !strncmp(p, "/api/wifi/rate/", 15)) {
        int rt = atoi(p + 15);
        send_ok(r, plat_wifi_rate(rt == 99 ? -1 : rt) == 0 ? NULL : "\"err\":1");
        return;
    }
    // Дослід (POST /api/diag/netdrop/<с>[n]): передача камери губиться 0–8 с; «n» — без межі паузи повторів (як до 1.3.20)
    if (post && !strncmp(p, "/api/diag/netdrop/", 18)) {
        int n = atoi(p + 18);
        bool cap = strchr(p + 18, 'n') == NULL;
        n = n < 0 ? 0 : n > 8 ? 8 : n;
        LOGI("diag", "%s: передача губиться %d с, межа паузи повторів %s", r->peer, n, cap ? "діє" : "вимкнена");
        send_ok(r, plat_net_drop(n, cap) == 0 ? NULL : "\"err\":1");
        return;
    }
    if (post && !strncmp(p, "/api/diag/flashtest/", 20)) {
        int n = atoi(p + 20);
        bool hold = strchr(p + 20, 'h') != NULL;
        if (n < 1) n = 1;
        if (n > 40) n = 40;
        LOGI("diag", "%s: %d стирань сектора флеш%s", r->peer, n, hold ? " під зупиненою камерою" : " при працюючій камері");
        int done = plat_flash_stress(n, hold);
        char x[32];
        snprintf(x, sizeof x, "\"done\":%d", done);
        send_ok(r, x);
        return;
    }
    if (post && !strncmp(p, "/api/diag/motion/", 17)) {
        // Налагодження подій руху: 1 — «рух почався», 0 — «закінчився» (перевірка регістратора без махання перед камерою)
        motion_force(atoi(p + 17) != 0);
        send_ok(r, NULL);
        return;
    }
    if (post && is(p, "/api/diag/holdreboot")) {
        // Дослід: той самий стан перед перезапуском, що й під час запису прошивки (камера й мікрофон зупинені, RTSP-сеанси скинуто), але без запису у флеш.
        // Для з'ясування, чому ~третина запусків відразу після прошивки закінчується скиданням «сторожовий таймер переривань».
        send_ok(r, "\"reboot\":true");
        rtsp_kick_all();
        plat_cam_hold(true);
        plat_audio_hold(true);
        LOGI("diag", "%s: перезапуск зі стану «як під час прошивки»", r->peer);
        plat_reboot(1500);
        return;
    }
    if (post && !strncmp(p, "/api/diag/camoff/", 17)) {
        int sec = atoi(p + 17);
        if (sec < 5) sec = 5;
        if (sec > 120) sec = 120;
        send_ok(r, NULL);
        plat_thread("camoff", diag_camoff_thread, (void *)(intptr_t)sec, 8192, 5, -1);
        return;
    }
    if (post && !strncmp(p, "/api/diag/camcycle/", 19)) {
        int n = atoi(p + 19);
        if (n < 1) n = 1;
        if (n > 100) n = 100;
        send_ok(r, NULL);
        plat_thread("camoff", diag_camcycle_thread, (void *)(intptr_t)n, 8192, 5, -1);
        return;
    }
    if (post && is(p, "/api/wifi/stat")) {
        plat_wifi_stat();  // лічильники радіо (повтори, збої передачі) — у «Події → Журнал»
        send_ok(r, NULL);
        return;
    }
    if (post && is(p, "/api/time")) return time_post(r);
    if (post && is(p, "/api/ota")) return ota_post(r);
    if (is(p, "/api/update")) {
        sbuf_t b;
        sb_init(&b, 1024);
        update_json(&b);
        send_json(r, &b);
        sb_free(&b);
        return;
    }
    if (post && (is(p, "/api/update/check") || is(p, "/api/update/install"))) {
        bool ins = is(p, "/api/update/install");
        if (ins) LOGI(TAG, "%s: встановити оновлення з GitHub", r->peer);
        if (ins ? update_install() : update_check()) http_json_err(r, 409, ins && !update_available()[0] ? "новішої версії немає" : "оновлення вже триває");
        else send_ok(r, NULL);
        return;
    }
    if (post && is(p, "/api/import")) {
        if (http_read_body(r, 8192)) {
            http_json_err(r, 413, "завеликий файл");
            return;
        }
        long g = config_apply_json(r, r->body, true);
        if (g < 0) return;
        send_ok(r, "\"reboot\":true");
        LOGI(TAG, "налаштування відновлено з файлу — перезавантаження");
        plat_reboot(1500);
        return;
    }
    if (post && is(p, "/api/reboot")) {
        send_ok(r, NULL);
        LOGI(TAG, "%s: перезавантаження з веб-меню", r->peer);
        plat_reboot(1000);
        return;
    }
    if (post && is(p, "/api/factory")) {
        plat_kv_erase_all();
        auth_session_clear();  // сеанси переживають перезапуск — після скидання їх бути не повинно
        send_ok(r, NULL);
        LOGW(TAG, "%s: скидання до заводських налаштувань", r->peer);
        plat_reboot(1000);
        return;
    }
    http_json_err(r, 404, "невідомий запит");
}
