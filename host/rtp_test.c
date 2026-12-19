// Перевірка годинника звітів RTCP SR: стрибок системного часу (1970 → NTP) не повинен міняти мітки вже початого сеансу.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "rtp.h"
#include "plat.h"

static int64_t s_mono;
int64_t plat_mono_us(void) { return s_mono; }
void plat_random(void *p, size_t n) { memset(p, 7, n); }

static double sr_ntp(rtp_wall_t *w, rtp_stream_t *st, int64_t wall) {
    uint8_t b[128];
    int64_t off = rtp_wall_update(w, wall, s_mono);
    int n = rtcp_sr(b, sizeof b, st, "ipcam@test", off);
    assert(n > 28 && n % 4 == 0);
    uint32_t sec = (uint32_t)b[8] << 24 | b[9] << 16 | b[10] << 8 | b[11], fr = (uint32_t)b[12] << 24 | b[13] << 16 | b[14] << 8 | b[15];
    return (double)sec + fr / 4294967296.0 - 2208988800.0;
}

int main(void) {
    const int64_t S = 1000000, NTP = 1797681000LL * S;
    rtp_stream_t v, a;
    rtp_stream_init(&v, 26), rtp_stream_init(&a, 0);
    rtp_wall_t w = {0};
    // запуск: системний час = час від увімкнення
    s_mono = 5 * S, v.last_us = s_mono - 40000, a.last_us = s_mono - 10000;
    double v0 = sr_ntp(&w, &v, s_mono), a0 = sr_ntp(&w, &a, s_mono);
    assert(v0 > 4.95 && v0 < 4.97 && a0 - v0 > 0.029 && a0 - v0 < 0.031);
    // через 5 с NTP поставив 2026 рік — сеанс іде далі рівно
    s_mono += 5 * S, v.last_us += 5 * S, a.last_us += 5 * S;
    double v1 = sr_ntp(&w, &v, NTP), a1 = sr_ntp(&w, &a, NTP);
    assert(v1 - v0 > 4.999 && v1 - v0 < 5.001 && a1 - a0 > 4.999 && a1 - a0 < 5.001);
    // новий сеанс одразу бере справжній час
    rtp_wall_t w2 = {0};
    double v2 = sr_ntp(&w2, &v, NTP);
    assert(v2 > 1797680999.9 && v2 < 1797681000.0);
    // дрібна поправка (0,7 с) входить по 1 мс за звіт, не стрибком
    double p = v2;
    for (int i = 0; i < 800; i++) {
        s_mono += 5 * S, v.last_us += 5 * S;
        double x = sr_ntp(&w2, &v, NTP + (i + 1) * 5 * S + 700000);
        assert(x - p > 4.9999 && x - p < 5.0011);
        p = x;
    }
    assert(p - (v2 + 4000.0) > 0.699 && p - (v2 + 4000.0) < 0.701);
    puts("rtp_test: гаразд");
    return 0;
}
