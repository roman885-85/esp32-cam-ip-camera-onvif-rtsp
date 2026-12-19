// h264enc.c — власний кодер H.264 (Constrained Baseline, CAVLC) для ESP32-CAM.
//
// Навіщо свій: готового кодера H.264 для ESP32 (не S3) немає, а регістратори (Synology Surveillance Station)
// приймають лише MJPEG, H.264, H.265. Кодер розрахований на нерухому камеру спостереження:
//  * повні кадри (IDR) — Intra 16×16 (передбачення згори / зліва / середнім) з цілочисельним перетворенням 4×4;
//  * проміжні (P) — без пошуку руху: макроблок або пропущено (P_Skip — на цьому місці нічого не змінилось),
//    або різниця з тим самим місцем попереднього кадру (вектор 0), або Intra 16×16, якщо так дешевше;
//  * «децимація» (як у x264): поодинокі ±1 від шуму сенсора не кодуються — нерухома сцена майже вся P_Skip;
//  * фільтр деблокінгу вимкнено в заголовку зрізу — менше роботи процесору (декодер теж не фільтрує);
//  * відновлений кадр зберігається «на місці» в одному буфері — з нульовим вектором руху це можливо, і на
//    ESP32 це економить цілий кадр PSRAM.
// Перевірка: tools/h264_check.sh — ffmpeg розкодовує потік, і результат має збігтися з відновленим кадром
// кодера біт у біт; якщо хоч один біт синтаксису неправильний — не збіжиться.
#include "h264enc.h"

#include <stdlib.h>
#include <string.h>

#include "h264_tab.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_timer.h"
// Профіль кодера (мкс за фазами макроблока, накопичується) — для пошуку, на що йде час на справжній платі
uint32_t h264e_prof_us[6];
#define PROF(i) do { int64_t _t = esp_timer_get_time(); h264e_prof_us[i] += (uint32_t)(_t - _pt); _pt = _t; } while (0)
#define PROF_INIT int64_t _pt = esp_timer_get_time()
static void *big_alloc(size_t n) {
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}
#define big_free heap_caps_free
#else
#define big_alloc malloc
#define big_free free
#define PROF(i) ((void)0)
#define PROF_INIT ((void)0)
#endif

#define QP_MIN 16             // нижче рівні коефіцієнтів виходять за межі CAVLC профілю Baseline
#define LOG2_MAX_FRAME_NUM 4  // frame_num — 4 біти (опорний кадр один)

struct h264e {
    h264e_param_t p;
    int mbw, mbh, ys, cs;
    uint8_t *ry, *ru, *rv;  // відновлений = опорний кадр (оновлюється на місці)
    uint8_t *nz[2];         // кількість коефіцієнтів у блоках 4×4: два ряди макроблоків × 24
    int level_idc;
    int frame_num, idr_id, since_idr, qp_rc;
    int64_t vbv;  // переповнення бітового «відра» керування потоком, біти
    bool have_ref, force_idr;
};

// ---------------- запис бітів із захистом від стартового коду (00 00 → 00 00 03) ----------------
typedef struct {
    uint8_t *p, *end;
    uint32_t acc;
    int n, zeros;
    bool ovf;
} bw_t;

static inline void bw_byte(bw_t *b, unsigned v) {
    if (b->zeros >= 2 && v <= 3) {
        if (b->p >= b->end) {
            b->ovf = true;
            return;
        }
        *b->p++ = 3;
        b->zeros = 0;
    }
    if (b->p >= b->end) {
        b->ovf = true;
        return;
    }
    *b->p++ = (uint8_t)v;
    b->zeros = v ? 0 : b->zeros + 1;
}

static inline void put(bw_t *b, uint32_t v, int n) {  // n ≤ 24, v < 2^n
    b->acc = (b->acc << n) | v;
    b->n += n;
    while (b->n >= 8) {
        b->n -= 8;
        bw_byte(b, (b->acc >> b->n) & 0xFF);
    }
    b->acc &= (1u << b->n) - 1;
}

static inline void put_ue(bw_t *b, uint32_t v) {
    v++;
    int len = 32 - __builtin_clz(v);
    if (len <= 12) put(b, v, 2 * len - 1);  // len−1 нулів попереду виходять самі
    else {
        put(b, 0, len - 1);
        put(b, v, len);
    }
}

static inline void put_se(bw_t *b, int v) { put_ue(b, v > 0 ? 2u * v - 1 : (uint32_t)(-2 * v)); }

static void put32(bw_t *b, uint32_t v) {
    put(b, v >> 16, 16);
    put(b, v & 0xFFFF, 16);
}

static void nal_start(bw_t *b, int ref_idc, int type) {
    if (b->end - b->p < 5) {
        b->ovf = true;
        return;
    }
    b->p[0] = b->p[1] = b->p[2] = 0;
    b->p[3] = 1;
    b->p += 4;
    b->acc = 0;
    b->n = 0;
    b->zeros = 0;
    put(b, (uint32_t)(ref_idc << 5 | type), 8);
}

static void nal_end(bw_t *b) {  // rbsp_trailing_bits
    put(b, 1, 1);
    if (b->n) put(b, 0, 8 - b->n);
}

// ---------------- таблиці стандарту ----------------
static const uint8_t ZZ[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};  // зигзаг → растр
static const uint8_t CLS[16] = {0, 2, 0, 2, 2, 1, 2, 1, 0, 2, 0, 2, 2, 1, 2, 1};      // клас позиції
static const uint16_t MF[6][3] = {{13107, 5243, 8066}, {11916, 4660, 7490}, {10082, 4194, 6554},
                                  {9362, 3647, 5825},  {8192, 3355, 5243},  {7282, 2893, 4559}};
static const uint8_t VS[6][3] = {{10, 16, 13}, {11, 18, 14}, {13, 20, 16}, {14, 23, 18}, {16, 25, 20}, {18, 29, 23}};
static const uint8_t QPC[52] = {0,  1,  2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16, 17,
                                18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 29, 30, 31, 32, 32, 33,
                                34, 34, 35, 35, 36, 36, 37, 37, 37, 38, 38, 38, 39, 39, 39, 39};
static const uint8_t BLK_X[16] = {0, 1, 0, 1, 2, 3, 2, 3, 0, 1, 0, 1, 2, 3, 2, 3};  // luma4x4BlkIdx → x/4
static const uint8_t BLK_Y[16] = {0, 0, 1, 1, 0, 0, 1, 1, 2, 2, 3, 3, 2, 2, 3, 3};

typedef struct {
    int qp, qbits, f_intra, f_inter, ls0;
    int32_t mf[16], deq[16];
    int zmax;    // SAD блоку 4×4, до якого (включно) всі коефіцієнти P-блоку гарантовано 0
    int zmax_dc; // те саме для суми SAD чотирьох блоків кольоровості (DC 2×2)
} qtab_t;

static void qtab_init(qtab_t *q, int qp) {
    int r = qp % 6, s = qp / 6;
    q->qp = qp;
    q->qbits = 15 + s;
    q->f_intra = (1 << q->qbits) / 3;
    q->f_inter = (1 << q->qbits) / 6;
    q->ls0 = 16 * VS[r][0];
    for (int k = 0; k < 16; k++) {
        q->mf[k] = MF[r][CLS[k]];
        q->deq[k] = VS[r][CLS[k]] << s;
    }
    // |W(i,j)| ≤ wi·wj·SAD (wi = 1 для парних рядків базису, 2 — для непарних);
    // коефіцієнт нульовий, якщо |W|·MF < 2^qbits − f
    int t = (1 << q->qbits) - q->f_inter - 1;
    int a = t / MF[r][0], b = t / (4 * MF[r][1]), c = t / (2 * MF[r][2]);
    q->zmax = a < b ? (a < c ? a : c) : (b < c ? b : c);
    q->zmax_dc = (2 * ((1 << q->qbits) - q->f_inter) - 1) / MF[r][0];
}

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline int quant(int w, int mf, int f, int qbits) {
    int a = w < 0 ? -w : w;
    int z = (a * mf + f) >> qbits;
    if (z > 2047) z = 2047;  // межа CAVLC Baseline (level_prefix ≤ 15)
    return w < 0 ? -z : z;
}

// ---------------- перетворення ----------------
static void fdct4(const uint8_t *s, int ss, const uint8_t *p, int ps, int16_t w[16]) {
    int t[16];
    for (int i = 0; i < 4; i++) {
        const uint8_t *a = s + i * ss, *b = p + i * ps;
        int d0 = a[0] - b[0], d1 = a[1] - b[1], d2 = a[2] - b[2], d3 = a[3] - b[3];
        int s03 = d0 + d3, x03 = d0 - d3, s12 = d1 + d2, x12 = d1 - d2;
        t[i * 4 + 0] = s03 + s12;
        t[i * 4 + 1] = 2 * x03 + x12;
        t[i * 4 + 2] = s03 - s12;
        t[i * 4 + 3] = x03 - 2 * x12;
    }
    for (int j = 0; j < 4; j++) {
        int s03 = t[j] + t[12 + j], x03 = t[j] - t[12 + j];
        int s12 = t[4 + j] + t[8 + j], x12 = t[4 + j] - t[8 + j];
        w[j] = (int16_t)(s03 + s12);
        w[4 + j] = (int16_t)(2 * x03 + x12);
        w[8 + j] = (int16_t)(s03 - s12);
        w[12 + j] = (int16_t)(x03 - 2 * x12);
    }
}

// Обернене перетворення точно як у декодері (H.264, 8.5.12.2): спершу рядки, потім стовпці
static void idct4_add(const int32_t d[16], const uint8_t *p, int ps, uint8_t *dst, int ds) {
    int t[16];
    for (int i = 0; i < 4; i++) {
        const int32_t *r = d + i * 4;
        int e0 = r[0] + r[2], e1 = r[0] - r[2], e2 = (r[1] >> 1) - r[3], e3 = r[1] + (r[3] >> 1);
        t[i * 4 + 0] = e0 + e3;
        t[i * 4 + 1] = e1 + e2;
        t[i * 4 + 2] = e1 - e2;
        t[i * 4 + 3] = e0 - e3;
    }
    for (int j = 0; j < 4; j++) {
        int g0 = t[j] + t[8 + j], g1 = t[j] - t[8 + j];
        int g2 = (t[4 + j] >> 1) - t[12 + j], g3 = t[4 + j] + (t[12 + j] >> 1);
        int h[4] = {g0 + g3, g1 + g2, g1 - g2, g0 - g3};
        for (int i = 0; i < 4; i++) dst[i * ds + j] = (uint8_t)clamp255(p[i * ps + j] + ((h[i] + 32) >> 6));
    }
}

static void copy4(const uint8_t *p, int ps, uint8_t *dst, int ds) {
    for (int i = 0; i < 4; i++) memcpy(dst + i * ds, p + i * ps, 4);
}

static int sad4(const uint8_t *a, int as, const uint8_t *b, int bs) {
    int s = 0;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) s += abs(a[i * as + j] - b[i * bs + j]);
    return s;
}

static int sad_n(const uint8_t *a, const uint8_t *b, int n) {
    int s = 0;
    for (int i = 0; i < n; i++) s += abs(a[i] - b[i]);
    return s;
}

// «Децимація» (як у x264): оцінка, чи варто кодувати блок, у якому лише поодинокі ±1
static int decimate_score(const int16_t *lv, int n) {
    static const uint8_t ds[16] = {3, 2, 2, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int score = 0, i = n - 1;
    while (i >= 0 && !lv[i]) i--;
    while (i >= 0) {
        if (lv[i] > 1 || lv[i] < -1) return 9;
        i--;
        int run = 0;
        while (i >= 0 && !lv[i]) i--, run++;
        score += ds[run];
    }
    return score;
}

// ---------------- CAVLC: один блок коефіцієнтів (9.2) ----------------
static int write_block(bw_t *b, const int16_t *lv, int max, int nc) {
    int idx[16], n = 0;
    for (int i = 0; i < max; i++)
        if (lv[i]) idx[n++] = i;
    int t1 = 0;
    for (int k = n - 1; k >= 0 && t1 < 3; k--) {
        if (lv[idx[k]] == 1 || lv[idx[k]] == -1) t1++;
        else break;
    }
    if (nc < 0) put(b, T_chroma_dc_coeff_token_bits[n * 4 + t1], T_chroma_dc_coeff_token_len[n * 4 + t1]);
    else {
        int tab = nc < 2 ? 0 : nc < 4 ? 1 : nc < 8 ? 2 : 3;
        put(b, T_coeff_token_bits[tab][n * 4 + t1], T_coeff_token_len[tab][n * 4 + t1]);
    }
    if (!n) return 0;
    int sl = (n > 10 && t1 < 3) ? 1 : 0;
    for (int j = 0; j < n; j++) {
        int lev = lv[idx[n - 1 - j]];
        if (j < t1) {
            put(b, lev < 0, 1);
            continue;
        }
        int code = lev > 0 ? 2 * lev - 2 : -2 * lev - 1;
        if (j == t1 && t1 < 3) code -= 2;
        if (sl == 0) {
            if (code < 14) put(b, 1, code + 1);  // level_prefix = code
            else if (code < 30) {
                put(b, 1, 15);  // level_prefix 14
                put(b, code - 14, 4);
            } else {
                put(b, 1, 16);  // level_prefix 15
                put(b, code - 30, 12);
            }
        } else {
            if (code < (15 << sl)) {
                int pre = code >> sl;
                put(b, 1, pre + 1);
                put(b, code & ((1 << sl) - 1), sl);
            } else {
                put(b, 1, 16);
                put(b, code - (15 << sl), 12);
            }
        }
        if (sl == 0) sl = 1;
        int al = lev < 0 ? -lev : lev;
        if (al > (3 << (sl - 1)) && sl < 6) sl++;
    }
    if (n < max) {
        int tz = idx[n - 1] + 1 - n;
        if (nc < 0) put(b, T_chroma_dc_total_zeros_bits[n - 1][tz], T_chroma_dc_total_zeros_len[n - 1][tz]);
        else put(b, T_total_zeros_bits[n - 1][tz], T_total_zeros_len[n - 1][tz]);
        int left = tz;
        for (int k = n - 1; k > 0 && left > 0; k--) {
            int run = idx[k] - idx[k - 1] - 1;
            int t = (left > 7 ? 7 : left) - 1;
            put(b, T_run_bits[t][run], T_run_len[t][run]);
            left -= run;
        }
    }
    return n;
}

// ---------------- макроблок ----------------
enum { MB_SKIP, MB_INTER, MB_I16 };

typedef struct {
    uint8_t sy[256], su[64], sv[64];  // джерело
    uint8_t py[256], pc[2][64];       // передбачення (опорний кадр або intra)
    int16_t lv[16][16];               // рівні блоків 4×4 яскравості (растр by*4+bx), порядок зигзагу
    int16_t ldc[16];                  // Intra16x16: рівні DC (зигзаг)
    int16_t clv[2][4][16];            // кольоровість: AC (зигзаг, [0] не використовується)
    int16_t cdc[2][4];                // кольоровість: DC 2×2
    int sad[16];                      // SAD блоків 4×4 до опорного кадру
    uint8_t top[3][16], left[3][16];  // сусіди для intra: Y, U, V
    bool ht, hl;
    int mode, cmode, cbpl, cbpc;
} mb_t;

static void load_src(const h264e_t *e, const h264e_pic_t *pic, int mbx, int mby, mb_t *m) {
    int W = e->p.width, H = e->p.height, x0 = mbx * 16, y0 = mby * 16;
    bool full = x0 + 16 <= W;
    for (int i = 0; i < 16; i++) {
        int y = y0 + i < H ? y0 + i : H - 1;
        uint8_t *d = m->sy + i * 16;
        if (pic->fmt == H264E_I420) {
            const uint8_t *s = pic->y + (size_t)y * pic->ystride;
            if (full) memcpy(d, s + x0, 16);
            else
                for (int j = 0; j < 16; j++) d[j] = s[x0 + j < W ? x0 + j : W - 1];
        } else {
            const uint8_t *s = pic->packed + (size_t)y * pic->pstride + (pic->fmt == H264E_UYVY);
            for (int j = 0; j < 16; j++) d[j] = s[2 * (x0 + j < W ? x0 + j : W - 1)];
        }
    }
    int cw = W / 2, ch = H / 2, cx0 = mbx * 8, cy0 = mby * 8;
    for (int i = 0; i < 8; i++) {
        int y = cy0 + i < ch ? cy0 + i : ch - 1;
        uint8_t *du = m->su + i * 8, *dv = m->sv + i * 8;
        if (pic->fmt == H264E_I420) {
            const uint8_t *su = pic->u + (size_t)y * pic->cstride, *sv = pic->v + (size_t)y * pic->cstride;
            for (int j = 0; j < 8; j++) {
                int x = cx0 + j < cw ? cx0 + j : cw - 1;
                du[j] = su[x];
                dv[j] = sv[x];
            }
        } else {
            // 4:2:2 → 4:2:0: середнє двох рядків
            int uo = pic->fmt == H264E_UYVY ? 0 : 1;
            const uint8_t *r0 = pic->packed + (size_t)(2 * y) * pic->pstride;
            const uint8_t *r1 = 2 * y + 1 < H ? r0 + pic->pstride : r0;
            for (int j = 0; j < 8; j++) {
                int x = cx0 + j < cw ? cx0 + j : cw - 1;
                du[j] = (uint8_t)((r0[4 * x + uo] + r1[4 * x + uo] + 1) >> 1);
                dv[j] = (uint8_t)((r0[4 * x + uo + 2] + r1[4 * x + uo + 2] + 1) >> 1);
            }
        }
    }
}

static void load_neighbours(const h264e_t *e, int mbx, int mby, mb_t *m) {
    m->ht = mby > 0;
    m->hl = mbx > 0;
    const uint8_t *y = e->ry + (size_t)mby * 16 * e->ys + mbx * 16;
    const uint8_t *c[2] = {e->ru + (size_t)mby * 8 * e->cs + mbx * 8, e->rv + (size_t)mby * 8 * e->cs + mbx * 8};
    if (m->ht) {
        memcpy(m->top[0], y - e->ys, 16);
        memcpy(m->top[1], c[0] - e->cs, 8);
        memcpy(m->top[2], c[1] - e->cs, 8);
    }
    if (m->hl) {
        for (int i = 0; i < 16; i++) m->left[0][i] = y[i * e->ys - 1];
        for (int i = 0; i < 8; i++) {
            m->left[1][i] = c[0][i * e->cs - 1];
            m->left[2][i] = c[1][i * e->cs - 1];
        }
    }
}

static void pred16(const mb_t *m, int mode, uint8_t *d) {
    if (mode == 0) {  // згори
        for (int i = 0; i < 16; i++) memcpy(d + i * 16, m->top[0], 16);
    } else if (mode == 1) {  // зліва
        for (int i = 0; i < 16; i++) memset(d + i * 16, m->left[0][i], 16);
    } else {  // середнім
        int st = 0, sl = 0, v;
        for (int i = 0; i < 16; i++) st += m->top[0][i], sl += m->left[0][i];
        v = m->ht && m->hl ? (st + sl + 16) >> 5 : m->hl ? (sl + 8) >> 4 : m->ht ? (st + 8) >> 4 : 128;
        memset(d, v, 256);
    }
}

static void pred8c(const mb_t *m, int c, int mode, uint8_t *d) {
    const uint8_t *top = m->top[1 + c], *left = m->left[1 + c];
    if (mode == 1) {  // зліва
        for (int i = 0; i < 8; i++) memset(d + i * 8, left[i], 8);
    } else if (mode == 2) {  // згори
        for (int i = 0; i < 8; i++) memcpy(d + i * 8, top, 8);
    } else {  // середнім — окремо для кожного 4×4 (8.3.4.1–3)
        for (int yo = 0; yo < 8; yo += 4)
            for (int xo = 0; xo < 8; xo += 4) {
                int st = 0, sl = 0, v;
                for (int i = 0; i < 4; i++) st += top[xo + i], sl += left[yo + i];
                int both = (st + sl + 4) >> 3, l = (sl + 2) >> 2, t = (st + 2) >> 2;
                if ((!xo && !yo) || (xo && yo)) v = m->ht && m->hl ? both : m->hl ? l : m->ht ? t : 128;
                else if (xo) v = m->ht ? t : m->hl ? l : 128;
                else v = m->hl ? l : m->ht ? t : 128;
                for (int i = 0; i < 4; i++) memset(d + (yo + i) * 8 + xo, v, 4);
            }
    }
}

// Найкращий режим Intra16x16 і кольоровості за SAD; повертає SAD яскравості
static int choose_intra(mb_t *m) {
    uint8_t tmp[256];
    int best = 1 << 30;
    for (int mode = 0; mode < 3; mode++) {
        if ((mode == 0 && !m->ht) || (mode == 1 && !m->hl)) continue;
        pred16(m, mode, tmp);
        int s = sad_n(m->sy, tmp, 256);
        if (s < best) best = s, m->mode = mode;
    }
    int bc = 1 << 30;
    for (int mode = 0; mode < 3; mode++) {
        if ((mode == 2 && !m->ht) || (mode == 1 && !m->hl)) continue;
        uint8_t a[64], b[64];
        pred8c(m, 0, mode, a);
        pred8c(m, 1, mode, b);
        int s = sad_n(m->su, a, 64) + sad_n(m->sv, b, 64);
        if (s < bc) bc = s, m->cmode = mode;
    }
    return best;
}

// --- яскравість: Intra16x16 ---
static void luma_i16(mb_t *m, const qtab_t *q) {
    int16_t w[16];
    int dc[16];
    m->cbpl = 0;
    for (int i = 0; i < 16; i++) {
        int bx = i & 3, by = i >> 2;
        fdct4(m->sy + by * 64 + bx * 4, 16, m->py + by * 64 + bx * 4, 16, w);
        dc[i] = w[0];
        m->lv[i][0] = 0;
        for (int k = 1; k < 16; k++) {
            int z = quant(w[ZZ[k]], q->mf[ZZ[k]], q->f_intra, q->qbits);
            m->lv[i][k] = (int16_t)z;
            if (z) m->cbpl = 15;
        }
    }
    // Адамар 4×4 над DC (рядки, потім стовпці), ділення на 2
    int t[16], y[16];
    for (int r = 0; r < 4; r++) {
        int *x = dc + r * 4;
        t[r * 4 + 0] = x[0] + x[1] + x[2] + x[3];
        t[r * 4 + 1] = x[0] + x[1] - x[2] - x[3];
        t[r * 4 + 2] = x[0] - x[1] - x[2] + x[3];
        t[r * 4 + 3] = x[0] - x[1] + x[2] - x[3];
    }
    for (int c = 0; c < 4; c++) {
        int a = t[c], b = t[4 + c], d = t[8 + c], e = t[12 + c];
        y[c] = (a + b + d + e) >> 1;
        y[4 + c] = (a + b - d - e) >> 1;
        y[8 + c] = (a - b - d + e) >> 1;
        y[12 + c] = (a - b + d - e) >> 1;
    }
    for (int k = 0; k < 16; k++) m->ldc[k] = (int16_t)quant(y[ZZ[k]], q->mf[0], 2 * q->f_intra, q->qbits + 1);
}

// --- яскравість: P (вектор 0); повертає cbp яскравості ---
static void luma_inter(mb_t *m, const qtab_t *q) {
    int16_t w[16];
    int score8[4] = {0, 0, 0, 0};
    bool nzb[16];
    for (int i = 0; i < 16; i++) {
        int bx = i & 3, by = i >> 2, i8 = (by >> 1) * 2 + (bx >> 1);
        nzb[i] = false;
        if (m->sad[i] <= q->zmax) {  // гарантовано нулі — без перетворення
            memset(m->lv[i], 0, sizeof m->lv[i]);
            continue;
        }
        fdct4(m->sy + by * 64 + bx * 4, 16, m->py + by * 64 + bx * 4, 16, w);
        for (int k = 0; k < 16; k++) {
            int z = quant(w[ZZ[k]], q->mf[ZZ[k]], q->f_inter, q->qbits);
            m->lv[i][k] = (int16_t)z;
            if (z) nzb[i] = true;
        }
        if (nzb[i]) score8[i8] += decimate_score(m->lv[i], 16);
    }
    m->cbpl = 0;
    int total = score8[0] + score8[1] + score8[2] + score8[3];
    for (int i = 0; i < 16; i++) {
        int bx = i & 3, by = i >> 2, i8 = (by >> 1) * 2 + (bx >> 1);
        if (!nzb[i]) continue;
        if (total < 6 || score8[i8] < 4) memset(m->lv[i], 0, sizeof m->lv[i]);
        else m->cbpl |= 1 << i8;
    }
}

// --- кольоровість однієї площини; повертає 0 (нічого), 1 (лише DC), 2 (є AC) ---
static int chroma_code(mb_t *m, int c, const qtab_t *q, bool inter) {
    const uint8_t *s = c ? m->sv : m->su, *p = m->pc[c];
    int f = inter ? q->f_inter : q->f_intra;
    int sads[4], sum = 0;
    if (inter) {
        for (int b = 0; b < 4; b++) sum += sads[b] = sad4(s + (b >> 1) * 32 + (b & 1) * 4, 8, p + (b >> 1) * 32 + (b & 1) * 4, 8);
        bool allz = sum <= q->zmax_dc;
        for (int b = 0; b < 4 && allz; b++) allz = sads[b] <= q->zmax;
        if (allz) {
            memset(m->clv[c], 0, sizeof m->clv[c]);
            memset(m->cdc[c], 0, sizeof m->cdc[c]);
            return 0;
        }
    }
    int16_t w[16];
    int dc[4], score = 0;
    bool ac = false;
    for (int b = 0; b < 4; b++) {
        int off = (b >> 1) * 32 + (b & 1) * 4;
        fdct4(s + off, 8, p + off, 8, w);
        dc[b] = w[0];
        m->clv[c][b][0] = 0;
        for (int k = 1; k < 16; k++) {
            int z = quant(w[ZZ[k]], q->mf[ZZ[k]], f, q->qbits);
            m->clv[c][b][k] = (int16_t)z;
            if (z) ac = true;
        }
        if (inter && ac) score += decimate_score(m->clv[c][b] + 1, 15);
    }
    if (inter && ac && score < 7) {
        memset(m->clv[c], 0, sizeof m->clv[c]);
        ac = false;
    }
    int t[4] = {dc[0] + dc[1] + dc[2] + dc[3], dc[0] - dc[1] + dc[2] - dc[3], dc[0] + dc[1] - dc[2] - dc[3],
                dc[0] - dc[1] - dc[2] + dc[3]};
    bool hasdc = false;
    for (int k = 0; k < 4; k++) {
        m->cdc[c][k] = (int16_t)quant(t[k], q->mf[0], 2 * f, q->qbits + 1);
        if (m->cdc[c][k]) hasdc = true;
    }
    return ac ? 2 : hasdc ? 1 : 0;
}

// --- відновлення (точно як декодер) просто в кадр-буфер ---
static void luma_recon(const mb_t *m, const qtab_t *q, bool i16, uint8_t *dst, int ds) {
    int dcy[16] = {0};
    if (i16) {
        int c[16], t[16];
        for (int k = 0; k < 16; k++) c[ZZ[k]] = m->ldc[k];
        for (int r = 0; r < 4; r++) {
            int *x = c + r * 4;
            t[r * 4 + 0] = x[0] + x[1] + x[2] + x[3];
            t[r * 4 + 1] = x[0] + x[1] - x[2] - x[3];
            t[r * 4 + 2] = x[0] - x[1] - x[2] + x[3];
            t[r * 4 + 3] = x[0] - x[1] + x[2] - x[3];
        }
        int s = q->qp / 6;
        for (int col = 0; col < 4; col++) {
            int a = t[col], b = t[4 + col], d = t[8 + col], e = t[12 + col];
            int f[4] = {a + b + d + e, a + b - d - e, a - b - d + e, a - b + d - e};
            for (int r = 0; r < 4; r++)
                dcy[r * 4 + col] = q->qp >= 36 ? f[r] * q->ls0 * (1 << (s - 6))
                                               : (f[r] * q->ls0 + (1 << (5 - s))) >> (6 - s);
        }
    }
    for (int i = 0; i < 16; i++) {
        int bx = i & 3, by = i >> 2;
        const uint8_t *p = m->py + by * 64 + bx * 4;
        uint8_t *o = dst + by * 4 * ds + bx * 4;
        int32_t d[16];
        bool any = false;
        for (int k = 0; k < 16; k++) {
            d[ZZ[k]] = m->lv[i][k] * q->deq[ZZ[k]];
            if (m->lv[i][k]) any = true;
        }
        if (i16) {
            d[0] = dcy[i];
            if (dcy[i]) any = true;
        }
        if (any) idct4_add(d, p, 16, o, ds);
        else if (i16) copy4(p, 16, o, ds);  // для P нульовий блок уже в буфері (опорний = передбачення)
    }
}

static void chroma_recon(const mb_t *m, int c, const qtab_t *q, bool copy_zero, uint8_t *dst, int ds) {
    const int16_t *z = m->cdc[c];
    int f[4] = {z[0] + z[1] + z[2] + z[3], z[0] - z[1] + z[2] - z[3], z[0] + z[1] - z[2] - z[3],
                z[0] - z[1] - z[2] + z[3]};
    for (int b = 0; b < 4; b++) {
        int off = (b >> 1) * 32 + (b & 1) * 4;
        int32_t d[16];
        bool any = false;
        d[0] = (f[b] * q->ls0 * (1 << (q->qp / 6))) >> 5;  // множення, не << (від'ємні)
        if (d[0]) any = true;
        for (int k = 1; k < 16; k++) {
            d[ZZ[k]] = m->clv[c][b][k] * q->deq[ZZ[k]];
            if (m->clv[c][b][k]) any = true;
        }
        uint8_t *o = dst + (b >> 1) * 4 * ds + (b & 1) * 4;
        if (any) idct4_add(d, m->pc[c] + off, 8, o, ds);
        else if (copy_zero) copy4(m->pc[c] + off, 8, o, ds);
    }
}

// --- кількість коефіцієнтів сусідів (nC, 9.2.1) ---
static int nc_luma(const uint8_t *cur, const uint8_t *L, const uint8_t *T, int bx, int by) {
    int a = 0, b = 0;
    bool ha = true, hb = true;
    if (bx) a = cur[by * 4 + bx - 1];
    else if (L) a = L[by * 4 + 3];
    else ha = false;
    if (by) b = cur[(by - 1) * 4 + bx];
    else if (T) b = T[12 + bx];
    else hb = false;
    return ha && hb ? (a + b + 1) >> 1 : ha ? a : hb ? b : 0;
}

static int nc_chroma(const uint8_t *cur, const uint8_t *L, const uint8_t *T, int c, int bx, int by) {
    int base = 16 + 4 * c, a = 0, b = 0;
    bool ha = true, hb = true;
    if (bx) a = cur[base + by * 2];
    else if (L) a = L[base + by * 2 + 1];
    else ha = false;
    if (by) b = cur[base + bx];
    else if (T) b = T[base + 2 + bx];
    else hb = false;
    return ha && hb ? (a + b + 1) >> 1 : ha ? a : hb ? b : 0;
}

static void write_chroma(bw_t *b, const mb_t *m, uint8_t *cur, const uint8_t *L, const uint8_t *T) {
    if (m->cbpc)
        for (int c = 0; c < 2; c++) write_block(b, m->cdc[c], 4, -1);
    if (m->cbpc == 2)
        for (int c = 0; c < 2; c++)
            for (int k = 0; k < 4; k++) {
                int bx = k & 1, by = k >> 1;
                cur[16 + 4 * c + k] = (uint8_t)write_block(b, m->clv[c][k] + 1, 15, nc_chroma(cur, L, T, c, bx, by));
            }
}

static void encode_mb(h264e_t *e, bw_t *b, const h264e_pic_t *pic, int mbx, int mby, bool islice, int *skip,
                      const qtab_t *ql, const qtab_t *qc, h264e_stat_t *st) {
    mb_t m;
    PROF_INIT;
    load_src(e, pic, mbx, mby, &m);
    PROF(0);
    uint8_t *ry = e->ry + (size_t)mby * 16 * e->ys + mbx * 16;
    uint8_t *rc[2] = {e->ru + (size_t)mby * 8 * e->cs + mbx * 8, e->rv + (size_t)mby * 8 * e->cs + mbx * 8};
    uint8_t *cur = e->nz[mby & 1] + mbx * 24;
    const uint8_t *L = mbx ? e->nz[mby & 1] + (mbx - 1) * 24 : NULL;
    const uint8_t *T = mby ? e->nz[(mby - 1) & 1] + mbx * 24 : NULL;
    memset(cur, 0, 24);

    int type = MB_I16;
    if (!islice) {
        for (int i = 0; i < 16; i++) memcpy(m.py + i * 16, ry + i * e->ys, 16);
        for (int c = 0; c < 2; c++)
            for (int i = 0; i < 8; i++) memcpy(m.pc[c] + i * 8, rc[c] + i * e->cs, 8);
        int sad = 0;
        for (int i = 0; i < 16; i++) sad += m.sad[i] = sad4(m.sy + (i >> 2) * 64 + (i & 3) * 4, 16, m.py + (i >> 2) * 64 + (i & 3) * 4, 16);
        type = MB_INTER;
        PROF(1);
        // помітна зміна — чи не дешевше закодувати заново (intra), ніж різницю
        if (sad > 768) {
            load_neighbours(e, mbx, mby, &m);  // сусіди потрібні лише для intra — на P-кадрі майже завжди не потрібні
            int si = choose_intra(&m);
            if (si + 256 < sad - (sad >> 3)) type = MB_I16;
        }
    } else {
        load_neighbours(e, mbx, mby, &m);
        choose_intra(&m);
    }

    if (type == MB_INTER) {
        luma_inter(&m, ql);
        int c0 = chroma_code(&m, 0, qc, true), c1 = chroma_code(&m, 1, qc, true);
        m.cbpc = c0 > c1 ? c0 : c1;
        PROF(2);
        if (!m.cbpl && !m.cbpc) {  // P_Skip: відновлене = опорне, вже в буфері
            (*skip)++;
            st->mb_skip++;
            return;
        }
        luma_recon(&m, ql, false, ry, e->ys);
        for (int c = 0; c < 2; c++) chroma_recon(&m, c, qc, false, rc[c], e->cs);
        PROF(3);
        put_ue(b, (uint32_t)*skip);
        *skip = 0;
        put_ue(b, 0);  // P_L0_16x16
        put_se(b, 0);  // mvd x
        put_se(b, 0);  // mvd y
        int cbp = m.cbpl | m.cbpc << 4;
        put_ue(b, T_inter_cbp_code[cbp]);
        if (cbp) {
            put_se(b, 0);  // mb_qp_delta
            for (int k = 0; k < 16; k++) {
                int bx = BLK_X[k], by = BLK_Y[k];
                if (!(m.cbpl >> (k >> 2) & 1)) continue;
                cur[by * 4 + bx] = (uint8_t)write_block(b, m.lv[by * 4 + bx], 16, nc_luma(cur, L, T, bx, by));
            }
            write_chroma(b, &m, cur, L, T);
        }
        st->mb_inter++;
        PROF(4);
        return;
    }

    // Intra 16×16
    pred16(&m, m.mode, m.py);
    pred8c(&m, 0, m.cmode, m.pc[0]);
    pred8c(&m, 1, m.cmode, m.pc[1]);
    luma_i16(&m, ql);
    int c0 = chroma_code(&m, 0, qc, false), c1 = chroma_code(&m, 1, qc, false);
    m.cbpc = c0 > c1 ? c0 : c1;
    luma_recon(&m, ql, true, ry, e->ys);
    for (int c = 0; c < 2; c++) chroma_recon(&m, c, qc, true, rc[c], e->cs);
    if (!islice) {
        put_ue(b, (uint32_t)*skip);
        *skip = 0;
    }
    put_ue(b, (uint32_t)((islice ? 0 : 5) + 1 + m.mode + 4 * m.cbpc + (m.cbpl ? 12 : 0)));
    put_ue(b, (uint32_t)m.cmode);
    put_se(b, 0);  // mb_qp_delta
    write_block(b, m.ldc, 16, nc_luma(cur, L, T, 0, 0));
    if (m.cbpl)
        for (int k = 0; k < 16; k++) {
            int bx = BLK_X[k], by = BLK_Y[k];
            cur[by * 4 + bx] = (uint8_t)write_block(b, m.lv[by * 4 + bx] + 1, 15, nc_luma(cur, L, T, bx, by));
        }
    write_chroma(b, &m, cur, L, T);
    st->mb_intra++;
    PROF(5);
}

// ---------------- заголовки ----------------
static void write_sps(const h264e_t *e, bw_t *b) {
    nal_start(b, 3, 7);
    put(b, 66, 8);    // profile_idc: Baseline
    put(b, 0xC0, 8);  // constraint_set0 і set1: Constrained Baseline
    put(b, (uint32_t)e->level_idc, 8);
    put_ue(b, 0);                       // seq_parameter_set_id
    put_ue(b, LOG2_MAX_FRAME_NUM - 4);  // log2_max_frame_num_minus4
    put_ue(b, 2);                       // pic_order_cnt_type 2: порядок = порядок декодування
    put_ue(b, 1);                       // max_num_ref_frames
    put(b, 0, 1);                       // gaps_in_frame_num_value_allowed_flag
    put_ue(b, (uint32_t)e->mbw - 1);
    put_ue(b, (uint32_t)e->mbh - 1);
    put(b, 1, 1);  // frame_mbs_only_flag
    put(b, 1, 1);  // direct_8x8_inference_flag
    int cr = (e->mbw * 16 - e->p.width) / 2, cb = (e->mbh * 16 - e->p.height) / 2;
    put(b, cr || cb, 1);  // frame_cropping_flag
    if (cr || cb) {
        put_ue(b, 0);
        put_ue(b, (uint32_t)cr);
        put_ue(b, 0);
        put_ue(b, (uint32_t)cb);
    }
    put(b, 1, 1);  // vui_parameters_present_flag
    put(b, 1, 1);  // aspect_ratio_info_present_flag
    put(b, 1, 8);  // 1:1
    put(b, 0, 1);  // overscan_info_present_flag
    put(b, 1, 1);  // video_signal_type_present_flag
    put(b, 5, 3);  // video_format: не вказано
    put(b, 1, 1);  // video_full_range_flag: сенсор дає 0…255
    put(b, 1, 1);  // colour_description_present_flag
    put(b, 1, 8);  // colour_primaries BT.709
    put(b, 1, 8);  // transfer_characteristics BT.709
    put(b, 6, 8);  // matrix_coefficients BT.601 (як у JPEG сенсора)
    put(b, 0, 1);  // chroma_loc_info_present_flag
    put(b, 1, 1);  // timing_info_present_flag
    put32(b, 1000);
    put32(b, (uint32_t)e->p.fps * 2000);
    put(b, 0, 1);  // fixed_frame_rate_flag (частота кадрів «плаває»)
    put(b, 0, 1);  // nal_hrd_parameters_present_flag
    put(b, 0, 1);  // vcl_hrd_parameters_present_flag
    put(b, 0, 1);  // pic_struct_present_flag
    put(b, 1, 1);  // bitstream_restriction_flag
    put(b, 1, 1);  // motion_vectors_over_pic_boundaries_flag
    put_ue(b, 0);  // max_bytes_per_pic_denom
    put_ue(b, 0);  // max_bits_per_mb_denom
    put_ue(b, 10);
    put_ue(b, 10);
    put_ue(b, 0);  // max_num_reorder_frames: кадри не переставляються — без затримки
    put_ue(b, 1);  // max_dec_frame_buffering
    nal_end(b);
}

static void write_pps(bw_t *b) {
    nal_start(b, 3, 8);
    put_ue(b, 0);  // pic_parameter_set_id
    put_ue(b, 0);  // seq_parameter_set_id
    put(b, 0, 1);  // entropy_coding_mode_flag: CAVLC
    put(b, 0, 1);  // bottom_field_pic_order_in_frame_present_flag
    put_ue(b, 0);  // num_slice_groups_minus1
    put_ue(b, 0);  // num_ref_idx_l0_default_active_minus1
    put_ue(b, 0);  // num_ref_idx_l1_default_active_minus1
    put(b, 0, 1);  // weighted_pred_flag
    put(b, 0, 2);  // weighted_bipred_idc
    put_se(b, 0);  // pic_init_qp_minus26
    put_se(b, 0);  // pic_init_qs_minus26
    put_se(b, 0);  // chroma_qp_index_offset
    put(b, 1, 1);  // deblocking_filter_control_present_flag
    put(b, 0, 1);  // constrained_intra_pred_flag
    put(b, 0, 1);  // redundant_pic_cnt_present_flag
    nal_end(b);
}

static void slice_header(const h264e_t *e, bw_t *b, bool idr, int qp) {
    put_ue(b, 0);          // first_mb_in_slice
    put_ue(b, idr ? 7 : 5);  // slice_type: I / P (усі зрізи кадру такі)
    put_ue(b, 0);          // pic_parameter_set_id
    put(b, (uint32_t)e->frame_num, LOG2_MAX_FRAME_NUM);
    if (idr) put_ue(b, (uint32_t)e->idr_id);
    if (!idr) {
        put(b, 0, 1);  // num_ref_idx_active_override_flag
        put(b, 0, 1);  // ref_pic_list_modification_flag_l0
    }
    if (idr) {
        put(b, 0, 1);  // no_output_of_prior_pics_flag
        put(b, 0, 1);  // long_term_reference_flag
    } else put(b, 0, 1);  // adaptive_ref_pic_marking_mode_flag
    put_se(b, qp - 26);  // slice_qp_delta
    put_ue(b, 1);        // disable_deblocking_filter_idc: вимкнено
}

// ---------------- зовнішній інтерфейс ----------------
static int pick_level(int mbs, int fps) {
    static const int L[][3] = {{30, 1620, 40500},   {31, 3600, 108000},  {32, 5120, 216000}, {40, 8192, 245760},
                               {42, 8704, 522240},  {50, 22080, 589824}, {51, 36864, 983040}};
    for (unsigned i = 0; i < sizeof L / sizeof L[0]; i++)
        if (mbs <= L[i][1] && mbs * fps <= L[i][2]) return L[i][0];
    return 51;
}

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void h264e_set(h264e_t *e, int qp, int kbps, int gop) {
    e->p.qp = clampi(qp, QP_MIN, 51);
    e->p.kbps = kbps > 0 ? kbps : 0;
    e->p.gop = gop > 0 ? gop : 1;
    if (!e->p.kbps) e->qp_rc = 0, e->vbv = 0;
}

h264e_t *h264e_open(const h264e_param_t *p) {
    if (p->width < 16 || p->height < 16 || (p->width & 1) || (p->height & 1)) return NULL;
    h264e_t *e = calloc(1, sizeof *e);
    if (!e) return NULL;
    e->p = *p;
    if (e->p.fps < 1) e->p.fps = 1;
    h264e_set(e, p->qp, p->kbps, p->gop);
    e->mbw = (p->width + 15) / 16;
    e->mbh = (p->height + 15) / 16;
    e->ys = e->mbw * 16;
    e->cs = e->mbw * 8;
    size_t ny = (size_t)e->ys * e->mbh * 16, nc = (size_t)e->cs * e->mbh * 8;
    e->ry = big_alloc(ny + 2 * nc);
    e->nz[0] = calloc(2, (size_t)e->mbw * 24);
    if (!e->ry || !e->nz[0]) {
        h264e_close(e);
        return NULL;
    }
    e->ru = e->ry + ny;
    e->rv = e->ru + nc;
    e->nz[1] = e->nz[0] + e->mbw * 24;
    e->level_idc = pick_level(e->mbw * e->mbh, e->p.fps);
    return e;
}

void h264e_close(h264e_t *e) {
    if (!e) return;
    if (e->ry) big_free(e->ry);
    free(e->nz[0]);
    free(e);
}

void h264e_force_idr(h264e_t *e) { e->force_idr = true; }

uint32_t h264e_profile_level_id(const h264e_t *e) { return 0x42C000u | (uint32_t)e->level_idc; }

void h264e_recon(const h264e_t *e, const uint8_t **y, const uint8_t **u, const uint8_t **v, int *ystride,
                 int *cstride) {
    *y = e->ry;
    *u = e->ru;
    *v = e->rv;
    *ystride = e->ys;
    *cstride = e->cs;
}

static int one_nal(const h264e_t *e, bool sps, uint8_t *out, size_t cap) {
    uint8_t tmp[96];
    bw_t b = {tmp, tmp + sizeof tmp, 0, 0, 0, false};
    if (sps) write_sps(e, &b);
    else write_pps(&b);
    int n = (int)(b.p - tmp) - 4;
    if (b.ovf || n <= 0 || (size_t)n > cap) return -1;
    memcpy(out, tmp + 4, (size_t)n);
    return n;
}

int h264e_sps(h264e_t *e, uint8_t *out, size_t cap) { return one_nal(e, true, out, cap); }
int h264e_pps(h264e_t *e, uint8_t *out, size_t cap) { return one_nal(e, false, out, cap); }

// Ті самі SPS/PPS без відкриття кодера (для SDP, поки камера ще не дала кадрів)
int h264e_param_headers(const h264e_param_t *p, uint8_t *sps, size_t sps_cap, int *sps_len, uint8_t *pps,
                        size_t pps_cap, int *pps_len, uint32_t *plid) {
    if (p->width < 16 || p->height < 16 || (p->width & 1) || (p->height & 1)) return -1;
    h264e_t e;
    memset(&e, 0, sizeof e);
    e.p = *p;
    if (e.p.fps < 1) e.p.fps = 1;
    e.mbw = (p->width + 15) / 16;
    e.mbh = (p->height + 15) / 16;
    e.level_idc = pick_level(e.mbw * e.mbh, e.p.fps);
    *sps_len = one_nal(&e, true, sps, sps_cap);
    *pps_len = one_nal(&e, false, pps, pps_cap);
    if (plid) *plid = h264e_profile_level_id(&e);
    return *sps_len > 0 && *pps_len > 0 ? 0 : -1;
}

int h264e_encode(h264e_t *e, const h264e_pic_t *pic, uint8_t *out, size_t cap, h264e_stat_t *st) {
    h264e_stat_t dummy;
    if (!st) st = &dummy;
    memset(st, 0, sizeof *st);
    bool idr = !e->have_ref || e->force_idr || e->since_idr >= e->p.gop;
    int qp = clampi(e->p.qp + e->qp_rc, QP_MIN, 51);
    qtab_t ql, qc;
    qtab_init(&ql, qp);
    qtab_init(&qc, QPC[qp]);
    bw_t b = {out, out + cap, 0, 0, 0, false};
    if (idr) {
        e->frame_num = 0;
        write_sps(e, &b);
        write_pps(&b);
    }
    nal_start(&b, 3, idr ? 5 : 1);
    slice_header(e, &b, idr, qp);
    int skip = 0;
    for (int y = 0; y < e->mbh && !b.ovf; y++)
        for (int x = 0; x < e->mbw && !b.ovf; x++) encode_mb(e, &b, pic, x, y, idr, &skip, &ql, &qc, st);
    if (skip) put_ue(&b, (uint32_t)skip);
    nal_end(&b);
    if (b.ovf) {  // опорний кадр уже частково переписано — далі лише з IDR, і грубіше, щоб уміщалось
        e->have_ref = false;
        e->qp_rc = clampi(e->qp_rc + 6, 0, 51 - e->p.qp);
        return -1;
    }
    int len = (int)(b.p - out);
    if (idr) {
        e->idr_id = (e->idr_id + 1) & 0xFF;
        e->since_idr = 0;
        e->force_idr = false;
        e->have_ref = true;
    }
    e->since_idr++;
    e->frame_num = (e->frame_num + 1) & ((1 << LOG2_MAX_FRAME_NUM) - 1);
    st->idr = idr;
    st->qp = qp;
    st->bytes = len;
    // керування потоком: «відро» на 1 с; переповнення понад половину — якість нижче, спорожніло — назад
    if (e->p.kbps) {
        int64_t budget = (int64_t)e->p.kbps * 1000, target = budget / e->p.fps;
        e->vbv += (int64_t)len * 8 - target;
        if (e->vbv < -budget / 2) e->vbv = -budget / 2;
        if (e->vbv > budget / 2) e->qp_rc += e->vbv > budget ? 2 : 1;
        else if (e->vbv < 0 && e->qp_rc > 0) e->qp_rc--;
        e->qp_rc = clampi(e->qp_rc, 0, 51 - e->p.qp);
    } else if (e->qp_rc > 0 && len * 2 < (int)(b.end - out))
        e->qp_rc--;  // після переповнення — поступово назад
    return len;
}
