#include "audio.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "media.h"
#include "plat.h"

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;

static struct {
    bool on;
    int codec;
    int rate;  // частота захоплення
    int shift;
    int ch;
    bool hpf, agc;
    float gain_db, gain;  // поточне підсилення
    float fixed_gain_db;
    // зріз низьких: біквад Баттерворта 2-го порядку
    float b0, b1, b2, a1, a2, x1, x2, y1, y2;
    float lim_env;
    // пониження частоти 16→8 кГц
    float fir[31], hist[31];
    int hpos, dec_phase;
    // накопичення пакета
    int16_t acc[1024];
    int acc_n;
    int64_t acc_ts;
    uint32_t codec_ts;  // RTP-час у тактах кодека
    void *aac;
    // прив'язка часу
    int64_t anchor_us;
    uint64_t anchor_n, cap_n;
    // рівні
    float blk_peak, blk_sq;
    int blk_cnt;
} A;

uint8_t g711_ulaw(int16_t pcm) {
    const int BIAS = 0x84, CLIP = 32635;
    int s = pcm;
    int sign = (s >> 8) & 0x80;
    if (sign) s = -s;
    if (s > CLIP) s = CLIP;
    s += BIAS;
    int exp = 7;
    for (int m = 0x4000; !(s & m) && exp > 0; m >>= 1) exp--;
    int mant = (s >> (exp + 3)) & 0x0F;
    return (uint8_t)~(sign | (exp << 4) | mant);
}

uint8_t g711_alaw(int16_t pcm) {
    int s = pcm;
    int mask;
    if (s >= 0) {
        mask = 0xD5;
    } else {
        mask = 0x55;
        s = -s - 1;
        if (s < 0) s = 0;
    }
    s >>= 3;  // 13 біт
    int seg = 0;
    static const int seg_end[8] = {0x1F, 0x3F, 0x7F, 0xFF, 0x1FF, 0x3FF, 0x7FF, 0xFFF};
    while (seg < 8 && s > seg_end[seg]) seg++;
    uint8_t a;
    if (seg >= 8) a = 0x7F;
    else a = (uint8_t)((seg << 4) | ((seg < 2 ? s >> 1 : s >> seg) & 0x0F));
    return a ^ (uint8_t)mask;
}

static void design_hpf(float fc, float fs) {
    float w = 2.0f * (float)M_PI * fc / fs;
    float cw = cosf(w), sw = sinf(w);
    float alpha = sw / (2.0f * 0.7071f);
    float a0 = 1 + alpha;
    A.b0 = (1 + cw) / 2 / a0;
    A.b1 = -(1 + cw) / a0;
    A.b2 = (1 + cw) / 2 / a0;
    A.a1 = -2 * cw / a0;
    A.a2 = (1 - alpha) / a0;
    A.x1 = A.x2 = A.y1 = A.y2 = 0;
}

static void design_fir(void) {
    // низькочастотний фільтр 3,6 кГц при 16 кГц, вікно Хеммінга
    const int N = 31, M = N - 1;
    const float fc = 3600.0f / 16000.0f;
    float sum = 0;
    for (int i = 0; i < N; i++) {
        float n = (float)i - M / 2.0f;
        float h = n == 0 ? 2 * fc : sinf(2 * (float)M_PI * fc * n) / ((float)M_PI * n);
        h *= 0.54f - 0.46f * cosf(2 * (float)M_PI * (float)i / (float)M);
        A.fir[i] = h;
        sum += h;
    }
    for (int i = 0; i < N; i++) A.fir[i] /= sum;
    memset(A.hist, 0, sizeof A.hist);
    A.hpos = 0;
    A.dec_phase = 0;
}

int audio_capture_rate(void) { return A.rate ? A.rate : 16000; }
int audio_codec(void) { return A.on ? A.codec : -1; }

uint8_t audio_payload_type(void) {
    switch (A.codec) {
        case AC_PCMU: return 0;
        case AC_PCMA: return 8;
        case AC_L16: return 96;
        default: return 97;
    }
}

void audio_sdp(char *out, size_t cap, int unused) {
    (void)unused;
    int c = A.codec;
    switch (c) {
        case AC_PCMU: snprintf(out, cap, "m=audio 0 RTP/AVP 0\r\na=rtpmap:0 PCMU/8000\r\na=ptime:20\r\n"); break;
        case AC_PCMA: snprintf(out, cap, "m=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000\r\na=ptime:20\r\n"); break;
        case AC_L16: snprintf(out, cap, "m=audio 0 RTP/AVP 96\r\na=rtpmap:96 L16/16000/1\r\na=ptime:20\r\n"); break;
        default: {
            int rate = acodec_rate(c);
            const char *conf = rate == 32000 ? "1288" : "1408";
            snprintf(out, cap,
                     "m=audio 0 RTP/AVP 97\r\na=rtpmap:97 MPEG4-GENERIC/%d/1\r\n"
                     "a=fmtp:97 streamtype=5;profile-level-id=15;mode=AAC-hbr;config=%s;sizelength=13;"
                     "indexlength=3;indexdeltalength=3\r\n",
                     rate, conf);
        }
    }
}

void audio_init(void) {
    design_fir();
    audio_reconfig();
}

void audio_reconfig(void) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    int new_rate = acodec_capture_rate(c.acodec);
    bool restart_capture = new_rate != A.rate || c.audio_on != A.on;
    pthread_mutex_lock(&s_mx);
    bool codec_changed = A.codec != c.acodec || A.on != c.audio_on;
    A.on = c.audio_on;
    A.codec = c.acodec;
    A.rate = new_rate;
    A.shift = c.mic_shift;
    A.ch = c.mic_ch;
    A.fixed_gain_db = c.again;
    if (!A.agc || !c.agc_audio) A.gain_db = c.again;
    A.agc = c.agc_audio;
    A.hpf = c.hpf;
    design_hpf(100.0f, (float)A.rate);
    if (codec_changed || restart_capture) {
        A.acc_n = 0;
        design_fir();
        if (A.aac) plat_aac_close(A.aac), A.aac = NULL;
        if (A.on && (A.codec == AC_AAC16 || A.codec == AC_AAC32)) {
            A.aac = plat_aac_open(acodec_rate(A.codec), A.codec == AC_AAC32 ? 64000 : 48000);
            if (!A.aac) LOGE("audio", "кодер AAC не відкрився");
        }
    }
    pthread_mutex_unlock(&s_mx);
    // виводи й частоту застосовує платформа (перезапуск I2S)
    plat_audio_apply(&c);
    LOGI("audio", "звук %s, кодек %s, підсилення %d дБ%s", c.audio_on ? "увімк." : "вимк.",
         ACODEC_NAMES[c.acodec], c.again, c.agc_audio ? " (авто)" : "");
}

static inline int64_t sample_time(uint64_t n) {
    return A.anchor_us + (int64_t)((n - A.anchor_n) * 1000000ULL / (uint64_t)A.rate);
}

static void emit(const uint8_t *d, size_t n, int samples) {
    media_audio_publish((uint8_t)A.codec, A.codec_ts, A.acc_ts, d, n);
    A.codec_ts += (uint32_t)samples;
}

// одна вибірка на частоті кодека
static void push_codec_sample(int16_t s, uint64_t cap_index) {
    if (A.acc_n == 0) A.acc_ts = sample_time(cap_index);
    A.acc[A.acc_n++] = s;
    uint8_t out[APKT_MAX];
    switch (A.codec) {
        case AC_PCMU:
        case AC_PCMA:
            if (A.acc_n == 160) {
                for (int i = 0; i < 160; i++) out[i] = A.codec == AC_PCMU ? g711_ulaw(A.acc[i]) : g711_alaw(A.acc[i]);
                emit(out, 160, 160);
                A.acc_n = 0;
            }
            break;
        case AC_L16:
            if (A.acc_n == 320) {
                for (int i = 0; i < 320; i++) {
                    out[2 * i] = (uint8_t)((uint16_t)A.acc[i] >> 8);
                    out[2 * i + 1] = (uint8_t)A.acc[i];
                }
                emit(out, 640, 320);
                A.acc_n = 0;
            }
            break;
        default:
            if (A.acc_n == 1024) {
                if (A.aac) {
                    int n = plat_aac_encode(A.aac, A.acc, out, sizeof out);
                    if (n > 0) emit(out, (size_t)n, 1024);
                    else A.codec_ts += 1024;
                }
                A.acc_n = 0;
            }
    }
}

void audio_feed(const int32_t *lr, int frames, int64_t ts_first_us) {
    static int16_t pcm[PCM_BLOCK_MAX];
    if (frames > PCM_BLOCK_MAX) frames = PCM_BLOCK_MAX;
    pthread_mutex_lock(&s_mx);
    if (!A.on) {
        pthread_mutex_unlock(&s_mx);
        return;
    }
    // Прив'язка часу вибірок до монотонного годинника (для звітів RTCP SR; мітки RTP звуку — неперервний лічильник вибірок).
    // Читання блоку з DMA запізнюється на десятки мс (Wi-Fi, процесор). Раніше кожне відхилення > 40 мс перев'язувало час
    // туди-сюди → звіти SR суперечили міткам RTP → у приймача стрибки часу звуку (ffmpeg ретранслятора: «Non-monotonic DTS»,
    // 18.12). Тепер оцінка плавна: блок прийшов РАНІШЕ за оцінку — вона запізнилась, підтягуємо швидко (1/8); ПІЗНІШЕ —
    // це затримка читання, а не годинник, — ледь-ледь (1/256, лише дрейф кварцу). Розрив > 0,5 с — нова прив'язка.
    int64_t expect = sample_time(A.cap_n);
    int64_t err = ts_first_us - expect;
    if (!A.anchor_us || llabs(err) > 500000) {
        A.anchor_us = ts_first_us;
        A.anchor_n = A.cap_n;
    } else {
        A.anchor_us += err < 0 ? err / 8 : err / 256;
    }
    const float scale = 1.0f / (float)(1u << (31 - A.shift));
    float g = powf(10.0f, A.gain_db / 20.0f);
    float pk = 0, sq = 0, pre_sq = 0;
    const float rel = expf(-1.0f / (0.15f * (float)A.rate));
    for (int i = 0; i < frames; i++) {
        int32_t raw = lr[2 * i + A.ch];
        float x = (float)(raw >> A.shift) * scale;
        if (A.hpf) {
            float y = A.b0 * x + A.b1 * A.x1 + A.b2 * A.x2 - A.a1 * A.y1 - A.a2 * A.y2;
            A.x2 = A.x1, A.x1 = x, A.y2 = A.y1, A.y1 = y;
            x = y;
        }
        pre_sq += x * x;
        float y = x * g;
        float ay = fabsf(y);
        A.lim_env = ay > A.lim_env ? ay : A.lim_env * rel;
        if (A.lim_env > 0.89f) y *= 0.89f / A.lim_env;
        if (!isfinite(y)) {  // захист від «не числа» у фільтрі
            y = 0;
            A.x1 = A.x2 = A.y1 = A.y2 = A.lim_env = 0;
        }
        float yc = y * 32767.0f;
        if (yc > 32767) yc = 32767;
        if (yc < -32768) yc = -32768;
        int16_t s = (int16_t)lrintf(yc);
        pcm[i] = s;
        float a = fabsf(y);
        if (a > pk) pk = a;
        sq += y * y;
        uint64_t ci = A.cap_n + (uint64_t)i;
        if (A.codec == AC_PCMU || A.codec == AC_PCMA) {
            // 16 → 8 кГц через ФНЧ
            A.hist[A.hpos] = (float)s;
            A.hpos = (A.hpos + 1) % 31;
            if (++A.dec_phase == 2) {
                A.dec_phase = 0;
                float acc = 0;
                int p = A.hpos;
                for (int k = 0; k < 31; k++) {
                    acc += A.fir[k] * A.hist[p];
                    p = (p + 1) % 31;
                }
                if (acc > 32767) acc = 32767;
                if (acc < -32768) acc = -32768;
                push_codec_sample((int16_t)lrintf(acc), ci);
            }
        } else {
            push_codec_sample(s, ci);
        }
    }
    A.cap_n += (uint64_t)frames;
    // автопідсилення: ціль −20 дБ ПШ середньоквадратичного, межі 0…40 дБ
    if (A.agc && frames) {
        float r = sqrtf(pre_sq / (float)frames);
        float rdb = r > 1e-7f ? 20.0f * log10f(r) : -140;
        if (rdb > -75) {
            float want = -20.0f - rdb;
            if (want > 40) want = 40;
            if (want < 0) want = 0;
            if (want < A.gain_db) A.gain_db += (want - A.gain_db) * 0.5f;
            else A.gain_db += (want - A.gain_db) * 0.01f;
        }
    } else {
        A.gain_db = A.fixed_gain_db;
    }
    // рівні для індикатора (вікно ~0,25 с)
    if (pk > A.blk_peak) A.blk_peak = pk;
    A.blk_sq += sq;
    A.blk_cnt += frames;
    if (A.blk_cnt >= A.rate / 4) {
        float pdb = A.blk_peak > 1e-6f ? 20.0f * log10f(A.blk_peak) : -120;
        float r = sqrtf(A.blk_sq / (float)A.blk_cnt);
        float rdb = r > 1e-6f ? 20.0f * log10f(r) : -120;
        media_audio_level_set(pdb, rdb, A.gain_db);
        A.blk_peak = A.blk_sq = 0;
        A.blk_cnt = 0;
    }
    int rate = A.rate;
    pthread_mutex_unlock(&s_mx);
    media_pcm_publish(pcm, frames, rate);
}
