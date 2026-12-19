// venc — кодування кадрів камери в H.264 власним кодером (h264enc.c) і передача розподільнику (media.c).
// Спільне для прошивки й імітатора: камера дає кадр YUV, venc_frame кодує його з поточними налаштуваннями.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "h264enc.h"

// Закодувати й опублікувати кадр; 0 — успіх
int venc_frame(const h264e_pic_t *pic, int w, int h, int64_t ts_us);
// Звільнити кодер (вимкнено H.264 або камеру перезапущено)
void venc_stop(void);
// Для SDP: a=fmtp (packetization-mode, profile-level-id, sprop-parameter-sets); 0 — успіх
int venc_fmtp(char *out, size_t cap);
// Стан для веб-меню: розміри кадрів, тип макроблоків, час кодування
typedef struct {
    bool on;
    int w, h, qp;
    float enc_ms;        // середній час кодування кадру
    uint32_t idr_bytes, p_bytes;  // останні розміри повного і проміжного кадрів
    float skip_pct;      // частка пропущених макроблоків (нерухомі місця) в останньому P-кадрі
    uint32_t errors;     // кадрів, що не вмістилися
} venc_stat_t;
void venc_stats(venc_stat_t *s);
