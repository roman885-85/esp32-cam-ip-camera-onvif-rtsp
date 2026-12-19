// micv.c — див. micv.h
#include "micv.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "auth.h"
#include "h264enc.h"
#include "plat.h"
#include "util.h"

#define TAG "micv"
#define MW 256
#define MH 144

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static micv_t s_v;
static volatile bool s_ok, s_started, s_done;

// Значок мікрофона: капсула, дужка-«підкова», ніжка й підставка — світле на темно-синьому
static bool glyph(int x, int y) {
    const float cx = MW / 2.0f;
    // капсула: відстань до відрізка (cx,46)…(cx,70) ≤ 18
    float py = (float)y < 46 ? 46 : ((float)y > 70 ? 70 : (float)y);
    float dx = (float)x - cx, dy = (float)y - py;
    if (dx * dx + dy * dy <= 18.0f * 18.0f) return true;
    // дужка: нижнє півколо навколо (cx,70), радіус 28…33
    if (y >= 70) {
        float r2 = dx * dx + (float)(y - 70) * (float)(y - 70);
        if (r2 >= 28.0f * 28.0f && r2 <= 33.0f * 33.0f) return true;
    }
    if (x >= cx - 3 && x < cx + 3 && y >= 100 && y < 116) return true;    // ніжка
    if (x >= cx - 22 && x < cx + 22 && y >= 116 && y < 121) return true;  // підставка
    return false;
}

// Кодування — окрема короткочасна задача: стек сеансу RTSP малий (6 КБ), а кодеру потрібно близько 2 КБ і виклики журналу
static void build_task(void *arg) {
    (void)arg;
    size_t ny = (size_t)MW * MH, nc = (size_t)(MW / 2) * (MH / 2);
    uint8_t *pl = plat_psram_alloc(ny + 2 * nc);
    size_t cap = 16384;
    uint8_t *out = plat_psram_alloc(cap);  // великі й постійні буфери — у PSRAM: внутрішньої пам'яті мало
    h264e_param_t p = {.width = MW, .height = MH, .fps = MICV_FPS, .gop = 1, .qp = 24, .kbps = 0};
    h264e_t *e = (pl && out) ? h264e_open(&p) : NULL;
    bool good = e != NULL;
    micv_t v = {0};
    if (good) {
        uint8_t *Y = pl, *U = pl + ny, *V = pl + ny + nc;
        for (int y = 0; y < MH; y++)
            for (int x = 0; x < MW; x++) Y[y * MW + x] = glyph(x, y) ? 215 : 34;
        for (int y = 0; y < MH / 2; y++)
            for (int x = 0; x < MW / 2; x++) {
                bool g = glyph(x * 2, y * 2);
                U[y * (MW / 2) + x] = g ? 128 : 142;  // фон — синюватий
                V[y * (MW / 2) + x] = g ? 128 : 120;
            }
        h264e_pic_t pic = {.fmt = H264E_I420, .y = Y, .u = U, .v = V, .ystride = MW, .cstride = MW / 2};
        for (int i = 0; i < 2 && good; i++) {
            h264e_force_idr(e);
            h264e_stat_t st;
            int n = h264e_encode(e, &pic, out, cap, &st);
            uint8_t *copy = n > 0 ? plat_psram_alloc((size_t)n) : NULL;
            if (!copy) {
                good = false;
                break;
            }
            memcpy(copy, out, (size_t)n);
            v.idr[i] = copy;
            v.len[i] = (size_t)n;
        }
        uint8_t sps[64], pps[16];
        int sl = 0, ppl = 0;
        uint32_t plid = 0;
        if (good && !h264e_param_headers(&p, sps, sizeof sps, &sl, pps, sizeof pps, &ppl, &plid)) {
            char s64[96], p64[32];
            b64_encode(sps, (size_t)sl, s64, sizeof s64);
            b64_encode(pps, (size_t)ppl, p64, sizeof p64);
            snprintf(v.fmtp, sizeof v.fmtp, "packetization-mode=1;profile-level-id=%06X;sprop-parameter-sets=%s,%s",
                     (unsigned)plid, s64, p64);
            v.w = MW;
            v.h = MH;
        } else {
            good = false;
        }
    }
    h264e_close(e);
    free(out);
    free(pl);
    pthread_mutex_lock(&s_mx);
    if (good) {
        s_v = v;
        s_ok = true;
    } else {
        s_started = false;  // невдача (мабуть, бракувало пам'яті) — наступний запит спробує знову
    }
    s_done = true;
    pthread_mutex_unlock(&s_mx);
    if (good) LOGI(TAG, "потік зі звуком /audio: заглушка H.264 %dx%d готова (%u і %u байт)", MW, MH, (unsigned)v.len[0], (unsigned)v.len[1]);
    else LOGE(TAG, "потік зі звуком /audio: не вдалося підготувати заглушку (немає пам'яті?)");
}

const micv_t *micv_get(void) {
    pthread_mutex_lock(&s_mx);
    if (!s_started) {
        s_started = true;
        if (plat_thread_ps("micv", build_task, NULL, 8192, 4, -1)) s_started = false;  // задачу не створено — спробуємо знову
    }
    const micv_t *r = s_ok ? &s_v : NULL;
    pthread_mutex_unlock(&s_mx);
    return r;
}

const micv_t *micv_wait(int timeout_ms) {
    for (int t = 0; t <= timeout_ms; t += 25) {
        const micv_t *r = micv_get();
        if (r) return r;
        plat_sleep_ms(25);
    }
    return NULL;
}
