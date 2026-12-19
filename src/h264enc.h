// h264enc.h — власний кодер H.264 (Constrained Baseline, CAVLC) для ESP32-CAM.
// Без залежностей: однаковий код у прошивці й імітаторі на Mac. Опис рішень — на початку h264enc.c.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum { H264E_I420 = 0, H264E_YUYV, H264E_UYVY } h264e_fmt_t;

typedef struct {
    int width, height;  // пікселі, парні (кодується блоками 16×16, зайве обрізається в SPS)
    int fps;            // для VUI і керування потоком
    int gop;            // повний кадр (IDR) кожні gop кадрів
    int qp;             // якість 16 (найкраща) … 51; керування потоком лише підвищує її від цієї
    int kbps;           // межа потоку, 0 — без межі (стала якість)
} h264e_param_t;

typedef struct {
    h264e_fmt_t fmt;
    const uint8_t *y, *u, *v;  // H264E_I420: площини
    int ystride, cstride;
    const uint8_t *packed;  // H264E_YUYV / H264E_UYVY: 4:2:2 у парах пікселів
    int pstride;
} h264e_pic_t;

typedef struct {
    bool idr;
    int qp;
    int bytes;
    int mb_skip, mb_inter, mb_intra;  // скільки макроблоків якого типу
} h264e_stat_t;

typedef struct h264e h264e_t;

h264e_t *h264e_open(const h264e_param_t *p);
void h264e_close(h264e_t *e);
// змінити якість, межу потоку, інтервал IDR на льоту (роздільність — лише новим h264e_open)
void h264e_set(h264e_t *e, int qp, int kbps, int gop);
void h264e_force_idr(h264e_t *e);
// Кадр у форматі Annex B (00 00 00 01 + NAL); перед кожним IDR — SPS і PPS.
// Повертає довжину або -1, якщо не вмістилось у cap (наступний кадр тоді буде IDR).
int h264e_encode(h264e_t *e, const h264e_pic_t *pic, uint8_t *out, size_t cap, h264e_stat_t *st);
// SPS / PPS без стартового коду (для SDP: sprop-parameter-sets); повертає довжину
int h264e_sps(h264e_t *e, uint8_t *out, size_t cap);
int h264e_pps(h264e_t *e, uint8_t *out, size_t cap);
// Ті самі SPS/PPS без відкриття кодера (без пам'яті під кадр): для SDP
int h264e_param_headers(const h264e_param_t *p, uint8_t *sps, size_t sps_cap, int *sps_len, uint8_t *pps,
                        size_t pps_cap, int *pps_len, uint32_t *plid);
// profile-level-id для SDP, напр. 0x42C01F
uint32_t h264e_profile_level_id(const h264e_t *e);
// Відновлений кадр кодера (те, що побачить декодер) — для перевірки біт у біт
void h264e_recon(const h264e_t *e, const uint8_t **y, const uint8_t **u, const uint8_t **v, int *ystride,
                 int *cstride);

#ifdef __cplusplus
}
#endif
