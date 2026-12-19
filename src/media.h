// Розподіл кадрів і звуку між клієнтами (RTSP, MJPEG, знімок, веб-прослуховування).
// Кадр не копіюється: клієнти тримають посилання на буфер драйвера камери, поки надсилають.
// Кадри H.264 залежать від попередніх, тож для них є черга останніх кадрів (media_video_next): клієнт бере їх
// по порядку; якщо відстав і кадр уже витіснено — просить повний кадр (media_key_request) і чекає на нього.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct vframe {
    const uint8_t *data;
    size_t len;
    uint16_t w, h;
    int64_t ts_us;  // мить захоплення (plat_mono_us)
    uint32_t seq;
    int refs;
    void *priv;  // буфер драйвера
    void (*free_fn)(void *priv);  // як звільнити priv (NULL — plat_frame_free, буфер драйвера камери)
    uint8_t codec;  // VC_JPEG / VC_H264
    bool key;       // H.264: повний кадр (IDR, з SPS і PPS)
} vframe_t;

enum { VC_JPEG = 0, VC_H264 = 1 };

void media_init(void);
int media_wait(int timeout_ms);  // чекати будь-якої новини (кадр або звук)

// ---- відео ----
vframe_t *media_vframe_alloc(void);
void media_video_publish(vframe_t *f);
vframe_t *media_video_get(uint32_t after_seq);  // найновіший кадр з seq > after_seq (+посилання) або NULL
vframe_t *media_video_wait(uint32_t after_seq, int timeout_ms);
void media_video_release(vframe_t *f);
// H.264: наступний кадр після after по порядку (+посилання); NULL — ще немає або *gap — його вже витіснено
vframe_t *media_video_next(uint32_t after, bool *gap);
vframe_t *media_video_wait_next(uint32_t after, int timeout_ms, bool *gap);
void media_key_request(void);  // попросити кодер зробити повний кадр
bool media_key_take(void);     // кодер: чи просили (і скинути)
void media_video_flush(void);  // розподільник відпускає свій кадр
int media_video_held(void);
// Скільки кадрів клієнти взяли (sent) і скільки пропустили, бо мережа не встигала (skipped) — для автопідбору стиснення.
void media_net_report(uint32_t sent, uint32_t skipped);
void media_net_take(uint32_t *sent, uint32_t *skipped);
uint32_t media_video_seq(void);
void media_video_stats(float *fps, uint32_t *kbps, uint16_t *w, uint16_t *h, uint32_t *last_len);
void media_video_error(void);
uint32_t media_video_errors(void);
// споживачі (щоб камера знала, чи комусь потрібні кадри)
void media_consumer(int delta);
int media_consumers(void);

// ---- звук: закодовані пакети для RTSP ----
#define APKT_MAX 1100
typedef struct {
    uint32_t seq;
    uint32_t rtp_ts;  // у тактах кодека
    int64_t ts_us;    // мить першої вибірки
    uint16_t len;
    uint8_t codec;
    uint8_t data[APKT_MAX];
} apkt_t;
void media_audio_publish(uint8_t codec, uint32_t rtp_ts, int64_t ts_us, const uint8_t *d, size_t n);
bool media_audio_get(uint32_t *last_seq, apkt_t *out);
uint32_t media_audio_seq(void);
bool media_audio_last(uint32_t *rtp_ts, int64_t *ts_us);

// ---- звук: PCM для веб-прослуховування ----
#define PCM_BLOCK_MAX 1024
void media_pcm_publish(const int16_t *s, int n, int rate);
int media_pcm_get(uint32_t *last_seq, int16_t *out, int cap, int *rate);  // кількість вибірок або 0
uint32_t media_pcm_seq(void);

void media_audio_level_set(float peak_db, float rms_db, float gain_db);
void media_audio_level(float *peak_db, float *rms_db, float *gain_db);
