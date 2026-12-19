// h264test — перевірка власного кодера H.264 на Mac.
// Читає сирі кадри I420, кодує, пише потік .264 і відновлені кадри кодера (I420, обрізані до W×H).
// tools/h264_check.sh порівнює їх із розкодованим ffmpeg — мають збігтися біт у біт.
//   h264test вхід.yuv W H вихід.264 відновлене.yuv [qp] [kbps] [gop] [yuyv]
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../src/h264enc.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "h264test in.yuv W H out.264 recon.yuv [qp] [kbps] [gop] [yuyv]\n");
        return 2;
    }
    int W = atoi(argv[2]), H = atoi(argv[3]);
    h264e_param_t p = {W, H, 15, argc > 8 ? atoi(argv[8]) : 30, argc > 6 ? atoi(argv[6]) : 28,
                       argc > 7 ? atoi(argv[7]) : 0};
    int yuyv = argc > 9 && !strcmp(argv[9], "yuyv");
    FILE *in = fopen(argv[1], "rb"), *out = fopen(argv[4], "wb"), *rec = fopen(argv[5], "wb");
    if (!in || !out || !rec) return perror("fopen"), 1;
    h264e_t *e = h264e_open(&p);
    if (!e) return fprintf(stderr, "h264e_open\n"), 1;
    size_t fs = (size_t)W * H * 3 / 2, cap = (size_t)W * H * 2;
    uint8_t *f = malloc(fs), *pk = malloc((size_t)W * H * 2), *bs = malloc(cap);
    int n = 0;
    long total = 0;
    double t = 0;
    int skip = 0, inter = 0, intra = 0;
    while (fread(f, 1, fs, in) == fs) {
        h264e_pic_t pic = {H264E_I420, f, f + W * H, f + W * H + W * H / 4, W, W / 2, NULL, 0};
        if (yuyv) {  // I420 → YUYV (кольоровість дублюється на обидва рядки) — перевірка шляху камери
            for (int y = 0; y < H; y++)
                for (int x = 0; x < W; x += 2) {
                    uint8_t *d = pk + (size_t)y * W * 2 + x * 2;
                    d[0] = f[y * W + x];
                    d[1] = f[W * H + (y / 2) * (W / 2) + x / 2];
                    d[2] = f[y * W + x + 1];
                    d[3] = f[W * H + W * H / 4 + (y / 2) * (W / 2) + x / 2];
                }
            pic.fmt = H264E_YUYV;
            pic.packed = pk;
            pic.pstride = W * 2;
        }
        h264e_stat_t st;
        double t0 = now();
        int len = h264e_encode(e, &pic, bs, cap, &st);
        t += now() - t0;
        if (len < 0) return fprintf(stderr, "кадр %d: не вмістився\n", n), 1;
        fwrite(bs, 1, (size_t)len, out);
        const uint8_t *ry, *ru, *rv;
        int ys, cs;
        h264e_recon(e, &ry, &ru, &rv, &ys, &cs);
        for (int y = 0; y < H; y++) fwrite(ry + (size_t)y * ys, 1, (size_t)W, rec);
        for (int y = 0; y < H / 2; y++) fwrite(ru + (size_t)y * cs, 1, (size_t)W / 2, rec);
        for (int y = 0; y < H / 2; y++) fwrite(rv + (size_t)y * cs, 1, (size_t)W / 2, rec);
        if (getenv("V")) printf("%3d %s qp %d %7d Б  пропущено %d різниця %d заново %d\n", n, st.idr ? "IDR" : "P  ", st.qp, len,
                                st.mb_skip, st.mb_inter, st.mb_intra);
        skip += st.mb_skip, inter += st.mb_inter, intra += st.mb_intra;
        total += len;
        n++;
    }
    int mbs = skip + inter + intra;
    printf("кадрів %d, %.1f КБ/кадр, %.0f кбіт/с при 15 кадр/с; на кадр %.2f мс; МБ: пропущено %.0f%%, різниця "
           "%.0f%%, заново %.0f%%\n",
           n, total / 1024.0 / n, total * 8.0 / n * 15 / 1000, t * 1000 / n, 100.0 * skip / mbs, 100.0 * inter / mbs,
           100.0 * intra / mbs);
    h264e_close(e);
    fclose(in), fclose(out), fclose(rec);
    return 0;
}
