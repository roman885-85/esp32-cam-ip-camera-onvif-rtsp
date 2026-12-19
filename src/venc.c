// venc.c — H.264 для камери: кодер h264enc + розподільник кадрів media.
// Параметри (якість, межа потоку, інтервал повних кадрів) читаються з налаштувань щокадру — змінюються на льоту;
// роздільність або частота змінилися — кодер відкривається заново (перший кадр — повний).
#include "venc.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "media.h"
#include "plat.h"
#include "auth.h"
#include "util.h"

#define TAG "h264"

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static h264e_t *s_enc;
static h264e_param_t s_p;
static uint8_t *s_out;
static size_t s_cap;
static venc_stat_t s_st;
static int64_t s_err_log;

static void free_frame(void *p) { free(p); }

void venc_stop(void) {
    pthread_mutex_lock(&s_mx);
    h264e_close(s_enc);
    s_enc = NULL;
    free(s_out);
    s_out = NULL;
    s_cap = 0;
    s_st.on = false;
    pthread_mutex_unlock(&s_mx);
}

static void params_from_cfg(h264e_param_t *p, int w, int h) {
    cfg_lock();
    int fps = g_cfg.fps, q = g_cfg.h264_q, kbps = g_cfg.h264_kbps, gop = g_cfg.gop;
    cfg_unlock();
    if (fps < 1) fps = 1;
    p->width = w;
    p->height = h;
    p->fps = fps;
    p->qp = q;
    p->kbps = kbps;
    p->gop = (gop ? gop : 2) * fps;
}

int venc_frame(const h264e_pic_t *pic, int w, int h, int64_t ts_us) {
    h264e_param_t p;
    params_from_cfg(&p, w, h);
    pthread_mutex_lock(&s_mx);
    if (!s_enc || s_p.width != w || s_p.height != h || s_p.fps != p.fps) {
        h264e_close(s_enc);
        s_enc = h264e_open(&p);
        // вихідний буфер: пів байта на піксель (стиснений кадр рідко більший; не вмістився — кодер сам огрубить)
        size_t cap = (size_t)w * h / 2 + 4096;
        if (cap != s_cap) {
            free(s_out);
            s_out = plat_psram_alloc(cap);
            s_cap = s_out ? cap : 0;
        }
        if (!s_enc || !s_out) {
            pthread_mutex_unlock(&s_mx);
            LOGE(TAG, "немає пам'яті для кодера %dx%d", w, h);
            venc_stop();
            return -1;
        }
        s_p = p;
        memset(&s_st, 0, sizeof s_st);
        LOGI(TAG, "кодер H.264 %dx%d, %d кадр/с, якість %d, межа %d кбіт/с, повний кадр кожні %d кадрів", w, h,
             p.fps, p.qp, p.kbps, p.gop);
    } else if (s_p.qp != p.qp || s_p.kbps != p.kbps || s_p.gop != p.gop) {
        h264e_set(s_enc, p.qp, p.kbps, p.gop);
        s_p = p;
    }
    if (media_key_take()) h264e_force_idr(s_enc);
    h264e_stat_t st;
    int64_t t0 = plat_mono_us();
    int len = h264e_encode(s_enc, pic, s_out, s_cap, &st);
    float ms = (float)(plat_mono_us() - t0) / 1000.0f;
    s_st.on = true;
    s_st.w = w, s_st.h = h;
    s_st.enc_ms = s_st.enc_ms ? s_st.enc_ms * 0.9f + ms * 0.1f : ms;
#ifdef ESP_PLATFORM
    {   // профіль кодера раз на 5 с: мс на кадр по фазах (0 читання, 1 порівняння з опорним, 2 перетворення/квантування, 3 відновлення, 4 запис P, 5 повний макроблок)
        extern uint32_t h264e_prof_us[6];
        static int nfr;
        static int64_t last;
        nfr++;
        if (t0 - last >= 5000000) {
            if (last) LOGI(TAG, "кодер, мс/кадр: читання %.1f, порівняння %.1f, квантування %.1f, відновлення %.1f, запис %.1f, повний мб %.1f (кадрів %d, разом %.0f)",
                           h264e_prof_us[0] / 1000.0f / nfr, h264e_prof_us[1] / 1000.0f / nfr, h264e_prof_us[2] / 1000.0f / nfr,
                           h264e_prof_us[3] / 1000.0f / nfr, h264e_prof_us[4] / 1000.0f / nfr, h264e_prof_us[5] / 1000.0f / nfr, nfr, ms);
            memset(h264e_prof_us, 0, sizeof h264e_prof_us);
            nfr = 0;
            last = t0;
        }
    }
#endif
    if (len < 0) {
        s_st.errors++;
        pthread_mutex_unlock(&s_mx);
        media_video_error();
        if (plat_mono_us() - s_err_log > 10000000LL) {
            s_err_log = plat_mono_us();
            LOGW(TAG, "кадр не вмістився в %u КБ — наступний буде повним і грубішим", (unsigned)(s_cap / 1024));
        }
        return -1;
    }
    s_st.qp = st.qp;
    if (st.idr) s_st.idr_bytes = (uint32_t)len;
    else {
        s_st.p_bytes = (uint32_t)len;
        int mbs = st.mb_skip + st.mb_inter + st.mb_intra;
        s_st.skip_pct = mbs ? 100.0f * (float)st.mb_skip / (float)mbs : 0;
    }
    uint8_t *buf = plat_psram_alloc((size_t)len);
    if (buf) memcpy(buf, s_out, (size_t)len);
    pthread_mutex_unlock(&s_mx);
    if (!buf) {
        media_key_request();  // кадр втрачено — далі лише з повного
        media_video_error();
        return -1;
    }
    vframe_t *f = media_vframe_alloc();
    if (!f) {
        free(buf);
        media_key_request();
        return -1;
    }
    f->data = buf;
    f->len = (size_t)len;
    f->w = (uint16_t)w;
    f->h = (uint16_t)h;
    f->ts_us = ts_us;
    f->priv = buf;
    f->free_fn = free_frame;
    f->codec = VC_H264;
    f->key = st.idr;
    media_video_publish(f);
    return 0;
}

int venc_fmtp(char *out, size_t cap) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    int fs = video_fsize(&c);
    h264e_param_t p;
    params_from_cfg(&p, FSIZES[fs].w, FSIZES[fs].h);
    uint8_t sps[64], pps[16];
    int sl, pl;
    uint32_t plid;
    if (h264e_param_headers(&p, sps, sizeof sps, &sl, pps, sizeof pps, &pl, &plid)) return -1;
    char s64[96], p64[32];
    b64_encode(sps, (size_t)sl, s64, sizeof s64);
    b64_encode(pps, (size_t)pl, p64, sizeof p64);
    snprintf(out, cap, "packetization-mode=1;profile-level-id=%06X;sprop-parameter-sets=%s,%s", (unsigned)plid, s64,
             p64);
    return 0;
}

void venc_stats(venc_stat_t *s) {
    pthread_mutex_lock(&s_mx);
    *s = s_st;
    pthread_mutex_unlock(&s_mx);
}
