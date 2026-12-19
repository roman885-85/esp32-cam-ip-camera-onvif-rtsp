#include "media.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "plat.h"

#define NVF 16
#define NHIST 10  // черга кадрів H.264: ~0,7 с при 15 кадр/с
static vframe_t s_pool[NVF];
static bool s_pool_used[NVF];
static vframe_t *s_latest;
static vframe_t *s_hist[NHIST];
static int s_hn;
static volatile bool s_key_req;
static uint32_t s_vseq;
static int s_consumers;
static uint32_t s_verr;

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_cv = PTHREAD_COND_INITIALIZER;

// статистика
static float s_fps;
static uint32_t s_kbps, s_last_len;
static int64_t s_prev_ts, s_win_start;
static uint64_t s_win_bytes;
static uint32_t s_win_frames;
static uint16_t s_w, s_h;

#define NAP 48
static apkt_t *s_ap;
static uint32_t s_aseq;

#define NPCM 32
typedef struct {
    uint32_t seq;
    int n, rate;
    int16_t s[PCM_BLOCK_MAX];
} pcmblk_t;
static pcmblk_t *s_pcm;
static uint32_t s_pseq;

static float s_peak = -120, s_rms = -120, s_gain = 0;

void media_init(void) {
    if (!s_ap) s_ap = plat_psram_alloc(sizeof(apkt_t) * NAP);
    if (!s_pcm) s_pcm = plat_psram_alloc(sizeof(pcmblk_t) * NPCM);
    memset(s_ap, 0, sizeof(apkt_t) * NAP);
    memset(s_pcm, 0, sizeof(pcmblk_t) * NPCM);
}

static void abstime_ms(struct timespec *ts, int ms) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t ns = (int64_t)tv.tv_usec * 1000 + (int64_t)ms * 1000000;
    ts->tv_sec = tv.tv_sec + (time_t)(ns / 1000000000);
    ts->tv_nsec = (long)(ns % 1000000000);
}

int media_wait(int timeout_ms) {
    struct timespec ts;
    abstime_ms(&ts, timeout_ms);
    pthread_mutex_lock(&s_mx);
    int r = pthread_cond_timedwait(&s_cv, &s_mx, &ts);
    pthread_mutex_unlock(&s_mx);
    return r == 0;
}

vframe_t *media_vframe_alloc(void) {
    vframe_t *f = NULL;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < NVF; i++)
        if (!s_pool_used[i]) {
            s_pool_used[i] = true;
            f = &s_pool[i];
            memset(f, 0, sizeof *f);
            break;
        }
    pthread_mutex_unlock(&s_mx);
    return f;
}

// що звільнити поза замком
typedef struct {
    void *priv;
    void (*fn)(void *);
} vfree_t;

static void vfree(vfree_t v) {
    if (!v.priv) return;
    if (v.fn) v.fn(v.priv);
    else plat_frame_free(v.priv);
}

// викликати під s_mx
static vfree_t unref_locked(vframe_t *f) {
    vfree_t v = {NULL, NULL};
    if (--f->refs > 0) return v;
    v.priv = f->priv;
    v.fn = f->free_fn;
    s_pool_used[f - s_pool] = false;
    return v;
}

// черга H.264 (під s_mx); звільнене — у out (до NHIST+1)
static int hist_clear_locked(vfree_t *out) {
    int n = 0;
    for (int i = 0; i < s_hn; i++) out[n++] = unref_locked(s_hist[i]);
    s_hn = 0;
    return n;
}

void media_video_publish(vframe_t *f) {
    vfree_t fr[NHIST + 2];
    int nf = 0;
    pthread_mutex_lock(&s_mx);
    f->seq = ++s_vseq;
    f->refs = 1;  // посилання самого розподільника
    if (s_latest) fr[nf++] = unref_locked(s_latest);
    s_latest = f;
    if (f->codec == VC_H264) {
        if (s_hn == NHIST) {
            fr[nf++] = unref_locked(s_hist[0]);
            memmove(s_hist, s_hist + 1, sizeof s_hist[0] * (NHIST - 1));
            s_hn--;
        }
        f->refs++;
        s_hist[s_hn++] = f;
    } else if (s_hn) nf += hist_clear_locked(fr + nf);
    // статистика: кадри й байти за вікно ~2 с (середнє за миттєвими інтервалами брехало: два кадри поспіль
    // із буферів драйвера — і «380 кадр/с»)
    s_prev_ts = f->ts_us;
    if (!s_win_start || f->ts_us < s_win_start) s_win_start = f->ts_us, s_win_bytes = 0, s_win_frames = 0;
    else s_win_bytes += f->len, s_win_frames++;  // перший кадр вікна — лише точка відліку
    if (f->ts_us - s_win_start >= 2000000) {
        uint64_t us = (uint64_t)(f->ts_us - s_win_start);
        s_kbps = (uint32_t)(s_win_bytes * 8 * 1000 / us);
        s_fps = (float)(s_win_frames * 1e6 / (double)us);
        s_win_bytes = 0;
        s_win_frames = 0;
        s_win_start = f->ts_us;
    }
    s_w = f->w, s_h = f->h, s_last_len = (uint32_t)f->len;
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
    for (int i = 0; i < nf; i++) vfree(fr[i]);
}

// Відпустити кадр, який тримає сам розподільник (перед перезапуском камери).
void media_video_flush(void) {
    vfree_t fr[NHIST + 2];
    int nf = 0;
    pthread_mutex_lock(&s_mx);
    if (s_latest) fr[nf++] = unref_locked(s_latest), s_latest = NULL;
    nf += hist_clear_locked(fr + nf);
    pthread_mutex_unlock(&s_mx);
    for (int i = 0; i < nf; i++) vfree(fr[i]);
}

vframe_t *media_video_next(uint32_t after, bool *gap) {
    vframe_t *f = NULL;
    *gap = false;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < s_hn; i++)
        if (s_hist[i]->seq == after + 1) {
            f = s_hist[i];
            f->refs++;
            break;
        }
    if (!f && (int32_t)(s_vseq - after) > 0) *gap = true;
    pthread_mutex_unlock(&s_mx);
    return f;
}

vframe_t *media_video_wait_next(uint32_t after, int timeout_ms, bool *gap) {
    int64_t end = plat_mono_us() + (int64_t)timeout_ms * 1000;
    for (;;) {
        vframe_t *f = media_video_next(after, gap);
        if (f || *gap) return f;
        int64_t left = end - plat_mono_us();
        if (left <= 0) return NULL;
        media_wait(left > 100000 ? 100 : (int)(left / 1000) + 1);
    }
}

void media_key_request(void) { s_key_req = true; }

bool media_key_take(void) {
    if (!s_key_req) return false;
    s_key_req = false;
    return true;
}

vframe_t *media_video_get(uint32_t after) {
    vframe_t *f = NULL;
    pthread_mutex_lock(&s_mx);
    if (s_latest && (int32_t)(s_latest->seq - after) > 0) {
        f = s_latest;
        f->refs++;
    }
    pthread_mutex_unlock(&s_mx);
    return f;
}

vframe_t *media_video_wait(uint32_t after, int timeout_ms) {
    int64_t end = plat_mono_us() + (int64_t)timeout_ms * 1000;
    for (;;) {
        vframe_t *f = media_video_get(after);
        if (f) return f;
        int64_t left = end - plat_mono_us();
        if (left <= 0) return NULL;
        media_wait(left > 100000 ? 100 : (int)(left / 1000) + 1);
    }
}

void media_video_release(vframe_t *f) {
    if (!f) return;
    pthread_mutex_lock(&s_mx);
    vfree_t v = unref_locked(f);
    pthread_mutex_unlock(&s_mx);
    vfree(v);
}

static volatile uint32_t s_net_sent, s_net_skip;

void media_net_report(uint32_t sent, uint32_t skipped) {
    __atomic_add_fetch(&s_net_sent, sent, __ATOMIC_RELAXED);
    __atomic_add_fetch(&s_net_skip, skipped, __ATOMIC_RELAXED);
}

void media_net_take(uint32_t *sent, uint32_t *skipped) {
    *sent = __atomic_exchange_n(&s_net_sent, 0, __ATOMIC_RELAXED);
    *skipped = __atomic_exchange_n(&s_net_skip, 0, __ATOMIC_RELAXED);
}

int media_video_held(void) {
    int n = 0;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < NVF; i++) n += s_pool_used[i];
    pthread_mutex_unlock(&s_mx);
    return n;
}

uint32_t media_video_seq(void) {
    pthread_mutex_lock(&s_mx);
    uint32_t s = s_vseq;
    pthread_mutex_unlock(&s_mx);
    return s;
}

void media_video_stats(float *fps, uint32_t *kbps, uint16_t *w, uint16_t *h, uint32_t *last_len) {
    pthread_mutex_lock(&s_mx);
    bool stale = !s_prev_ts || plat_mono_us() - s_prev_ts > 3000000;
    if (fps) *fps = stale ? 0 : s_fps;
    if (kbps) *kbps = stale ? 0 : s_kbps;
    if (w) *w = s_w;
    if (h) *h = s_h;
    if (last_len) *last_len = s_last_len;
    pthread_mutex_unlock(&s_mx);
}

void media_video_error(void) {
    pthread_mutex_lock(&s_mx);
    s_verr++;
    pthread_mutex_unlock(&s_mx);
}

uint32_t media_video_errors(void) { return s_verr; }

void media_consumer(int d) {
    pthread_mutex_lock(&s_mx);
    s_consumers += d;
    if (s_consumers < 0) s_consumers = 0;
    pthread_mutex_unlock(&s_mx);
}

int media_consumers(void) { return s_consumers; }

// ---------------- звук ----------------
void media_audio_publish(uint8_t codec, uint32_t rtp_ts, int64_t ts_us, const uint8_t *d, size_t n) {
    if (!s_ap || n > APKT_MAX) return;
    pthread_mutex_lock(&s_mx);
    uint32_t seq = ++s_aseq;
    apkt_t *p = &s_ap[seq % NAP];
    p->seq = seq;
    p->rtp_ts = rtp_ts;
    p->ts_us = ts_us;
    p->codec = codec;
    p->len = (uint16_t)n;
    memcpy(p->data, d, n);
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
}

bool media_audio_get(uint32_t *last, apkt_t *out) {
    bool ok = false;
    pthread_mutex_lock(&s_mx);
    if (s_aseq != *last) {
        uint32_t want = *last + 1;
        if ((int32_t)(s_aseq - want) >= NAP - 2 || (int32_t)(want - s_aseq) > 0) want = s_aseq;  // відстали — наздогнати
        apkt_t *p = &s_ap[want % NAP];
        if (p->seq == want) {
            memcpy(out, p, offsetof(apkt_t, data) + p->len);
            ok = true;
        }
        *last = want;
    }
    pthread_mutex_unlock(&s_mx);
    return ok;
}

uint32_t media_audio_seq(void) {
    pthread_mutex_lock(&s_mx);
    uint32_t s = s_aseq;
    pthread_mutex_unlock(&s_mx);
    return s;
}

bool media_audio_last(uint32_t *rtp_ts, int64_t *ts_us) {
    bool ok = false;
    pthread_mutex_lock(&s_mx);
    if (s_ap && s_aseq) {
        apkt_t *p = &s_ap[s_aseq % NAP];
        *rtp_ts = p->rtp_ts;
        *ts_us = p->ts_us;
        ok = true;
    }
    pthread_mutex_unlock(&s_mx);
    return ok;
}

void media_pcm_publish(const int16_t *s, int n, int rate) {
    if (!s_pcm || n <= 0) return;
    if (n > PCM_BLOCK_MAX) n = PCM_BLOCK_MAX;
    pthread_mutex_lock(&s_mx);
    uint32_t seq = ++s_pseq;
    pcmblk_t *b = &s_pcm[seq % NPCM];
    b->seq = seq;
    b->n = n;
    b->rate = rate;
    memcpy(b->s, s, (size_t)n * 2);
    pthread_cond_broadcast(&s_cv);
    pthread_mutex_unlock(&s_mx);
}

int media_pcm_get(uint32_t *last, int16_t *out, int cap, int *rate) {
    int n = 0;
    pthread_mutex_lock(&s_mx);
    if (s_pcm && s_pseq != *last) {
        uint32_t want = *last + 1;
        if ((int32_t)(s_pseq - want) >= NPCM - 2 || (int32_t)(want - s_pseq) > 0) want = s_pseq;
        pcmblk_t *b = &s_pcm[want % NPCM];
        if (b->seq == want) {
            n = b->n < cap ? b->n : cap;
            memcpy(out, b->s, (size_t)n * 2);
            *rate = b->rate;
        }
        *last = want;
    }
    pthread_mutex_unlock(&s_mx);
    return n;
}

uint32_t media_pcm_seq(void) { return s_pseq; }

void media_audio_level_set(float peak_db, float rms_db, float gain_db) {
    s_peak = peak_db, s_rms = rms_db, s_gain = gain_db;
}

void media_audio_level(float *peak_db, float *rms_db, float *gain_db) {
    *peak_db = s_peak, *rms_db = s_rms, *gain_db = s_gain;
}
