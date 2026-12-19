#include "rtp.h"

#include <string.h>
#include <sys/time.h>

#include "plat.h"

void rtp_stream_init(rtp_stream_t *s, uint8_t pt) {
    memset(s, 0, sizeof *s);
    s->pt = pt;
    plat_random(&s->seq, sizeof s->seq);
    plat_random(&s->ssrc, sizeof s->ssrc);
    plat_random(&s->ts_off, sizeof s->ts_off);
}

void rtp_header(uint8_t *b, rtp_stream_t *s, bool marker, uint32_t ts) {
    b[0] = 0x80;
    b[1] = (uint8_t)((marker ? 0x80 : 0) | (s->pt & 0x7f));
    b[2] = (uint8_t)(s->seq >> 8);
    b[3] = (uint8_t)s->seq;
    b[4] = (uint8_t)(ts >> 24);
    b[5] = (uint8_t)(ts >> 16);
    b[6] = (uint8_t)(ts >> 8);
    b[7] = (uint8_t)ts;
    b[8] = (uint8_t)(s->ssrc >> 24);
    b[9] = (uint8_t)(s->ssrc >> 16);
    b[10] = (uint8_t)(s->ssrc >> 8);
    b[11] = (uint8_t)s->ssrc;
    s->seq++;
    s->pkts++;
}

uint32_t rtp_video_ts(const rtp_stream_t *s, int64_t ts_us) { return (uint32_t)((ts_us * 9) / 100) + s->ts_off; }

static const uint8_t STD_BITS[4][16] = {
    {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0},         // DC яскравість
    {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0},         // DC колір
    {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d},      // AC яскравість
    {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77},      // AC колір
};

int jpeg_rtp_parse(const uint8_t *d, size_t n, jpeg_rtp_t *j) {
    memset(j, 0, sizeof *j);
    j->std_huff = true;
    if (n < 4 || d[0] != 0xFF || d[1] != 0xD8) return -1;
    size_t p = 2;
    uint8_t qt[4][128];
    uint8_t qprec[4] = {0};
    bool qhave[4] = {false};
    uint8_t comp_q[3] = {0, 1, 1};
    int y_h = 0, y_v = 0;
    while (p + 4 <= n) {
        if (d[p] != 0xFF) return -2;
        uint8_t m = d[p + 1];
        if (m == 0xFF) {
            p++;
            continue;
        }
        if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7)) {
            p += 2;
            continue;
        }
        size_t len = ((size_t)d[p + 2] << 8) | d[p + 3];
        if (len < 2 || p + 2 + len > n) return -3;
        const uint8_t *s = d + p + 4;
        size_t sl = len - 2;
        switch (m) {
            case 0xDB: {  // DQT
                size_t q = 0;
                while (q < sl) {
                    uint8_t pq = s[q] >> 4, tq = s[q] & 15;
                    size_t tl = pq ? 128 : 64;
                    if (tq > 3 || q + 1 + tl > sl) return -4;
                    memcpy(qt[tq], s + q + 1, tl);
                    qprec[tq] = pq;
                    qhave[tq] = true;
                    q += 1 + tl;
                }
                break;
            }
            case 0xC0:
            case 0xC1: {  // SOF0/1 базовий
                if (sl < 6) return -5;
                j->h = (uint16_t)((s[1] << 8) | s[2]);
                j->w = (uint16_t)((s[3] << 8) | s[4]);
                int nf = s[5];
                if (nf != 3 || sl < 6 + 3 * 3) return -6;
                for (int c = 0; c < 3; c++) {
                    uint8_t hv = s[6 + c * 3 + 1];
                    comp_q[c] = s[6 + c * 3 + 2];
                    if (c == 0) y_h = hv >> 4, y_v = hv & 15;
                    else if (hv != 0x11) return -7;
                }
                break;
            }
            case 0xC2:
            case 0xC3: return -8;  // прогресивний — RTP не підтримує
            case 0xC4: {  // DHT
                size_t q = 0;
                while (q + 17 <= sl) {
                    uint8_t tc = s[q] >> 4, th = s[q] & 15;
                    int idx = (tc ? 2 : 0) + (th ? 1 : 0);
                    size_t cnt = 0;
                    for (int i = 0; i < 16; i++) cnt += s[q + 1 + i];
                    if (th > 1 || memcmp(s + q + 1, STD_BITS[idx], 16)) j->std_huff = false;
                    q += 17 + cnt;
                }
                break;
            }
            case 0xDD:  // DRI
                if (sl >= 2) j->dri = (uint16_t)((s[0] << 8) | s[1]);
                break;
            case 0xDA: {  // SOS — далі ентропійні дані
                size_t start = p + 2 + len;
                size_t e = n;
                while (e >= start + 2 && !(d[e - 2] == 0xFF && d[e - 1] == 0xD9)) e--;
                if (e < start + 2) return -9;
                j->scan = d + start;
                j->scan_len = e - 2 - start;
                if (y_h == 2 && y_v == 1) j->type = 0;
                else if (y_h == 2 && y_v == 2) j->type = 1;
                else return -10;
                if (j->dri) j->type += 64;
                // таблиці квантування: компонент 0 і 1 (у RFC 2435 — у такому порядку)
                uint8_t a = comp_q[0], b = comp_q[1];
                if (a > 3 || b > 3 || !qhave[a] || !qhave[b]) return -11;
                size_t la = qprec[a] ? 128 : 64, lb = qprec[b] ? 128 : 64;
                if (la + lb > sizeof j->qt) return -12;
                memcpy(j->qt, qt[a], la);
                memcpy(j->qt + la, qt[b], lb);
                j->qt_len = (uint8_t)(la + lb);
                j->qt_prec = (uint8_t)((qprec[a] ? 1 : 0) | (qprec[b] ? 2 : 0));
                return j->w && j->h ? 0 : -13;
            }
            default: break;
        }
        p += 2 + len;
    }
    return -14;
}

int jpeg_rtp_next(jpeg_iter_t *it, rtp_stream_t *st, uint32_t ts, int ch, uint8_t *hdr, const uint8_t **pay,
                  uint16_t *pay_len) {
    const jpeg_rtp_t *j = it->j;
    if (it->off >= j->scan_len) return 0;
    uint8_t *b = hdr + (ch >= 0 ? 4 : 0);
    size_t h = 12 + 8;
    bool first = it->off == 0;
    if (j->type >= 64) h += 4;
    if (first) h += 4 + j->qt_len;
    size_t room = it->max_payload > h ? it->max_payload - h : 64;
    size_t take = j->scan_len - it->off;
    if (take > room) take = room;
    bool last = it->off + take >= j->scan_len;
    rtp_header(b, st, last, ts);
    uint8_t *q = b + 12;
    q[0] = 0;
    q[1] = (uint8_t)(it->off >> 16);
    q[2] = (uint8_t)(it->off >> 8);
    q[3] = (uint8_t)it->off;
    q[4] = j->type;
    q[5] = 255;  // таблиці квантування в кожному кадрі
    q[6] = j->w > 2040 ? 0 : (uint8_t)(j->w / 8);
    q[7] = j->h > 2040 ? 0 : (uint8_t)(j->h / 8);
    q += 8;
    if (j->type >= 64) {
        q[0] = (uint8_t)(j->dri >> 8);
        q[1] = (uint8_t)j->dri;
        q[2] = 0xFF;  // F=1 L=1, лічильник 0x3FFF
        q[3] = 0xFF;
        q += 4;
    }
    if (first) {
        q[0] = 0;
        q[1] = j->qt_prec;
        q[2] = 0;
        q[3] = j->qt_len;
        memcpy(q + 4, j->qt, j->qt_len);
        q += 4 + j->qt_len;
    }
    *pay = j->scan + it->off;
    *pay_len = (uint16_t)take;
    it->off += take;
    size_t rtp_len = h + take;
    st->octets += (uint32_t)(rtp_len - 12);
    st->last_rtp = ts;
    st->sent = true;
    if (ch >= 0) {
        hdr[0] = '$';
        hdr[1] = (uint8_t)ch;
        hdr[2] = (uint8_t)(rtp_len >> 8);
        hdr[3] = (uint8_t)rtp_len;
        return (int)h + 4;
    }
    return (int)h;
}

// ---------------- H.264 (RFC 6184, packetization-mode=1) ----------------
// початок NAL після стартового коду 00 00 01 (або 00 00 00 01), починаючи з p; NULL — немає
static const uint8_t *nal_find(const uint8_t *p, const uint8_t *end) {
    for (; p + 3 <= end; p++)
        if (p[0] == 0 && p[1] == 0 && p[2] == 1) return p + 3;
    return NULL;
}

static void h264_set_nal(h264_iter_t *it, const uint8_t *nal) {
    it->nal = nal;
    it->off = 0;
    it->next = nal ? nal_find(nal, it->end) : NULL;
    const uint8_t *stop = it->next ? it->next - 3 : it->end;
    while (it->next && stop > nal && stop[-1] == 0) stop--;  // нуль 4-байтного стартового коду
    it->nal_len = nal ? (size_t)(stop - nal) : 0;
}

void h264_iter_init(h264_iter_t *it, const uint8_t *d, size_t n, uint16_t max_payload) {
    it->end = d + n;
    it->max_payload = max_payload;
    h264_set_nal(it, nal_find(d, it->end));
}

int h264_rtp_next(h264_iter_t *it, rtp_stream_t *st, uint32_t ts, int ch, uint8_t *hdr, const uint8_t **pay,
                  uint16_t *pay_len) {
    while (it->nal && (it->nal_len == 0 || it->off >= it->nal_len)) h264_set_nal(it, it->next);
    if (!it->nal) return 0;
    uint8_t *b = hdr + (ch >= 0 ? 4 : 0);
    size_t h = 12, take;
    bool last_nal = it->next == NULL, last;
    if (it->off == 0 && it->nal_len <= it->max_payload) {  // NAL цілком в одному пакеті
        take = it->nal_len;
        *pay = it->nal;
        last = last_nal;
        rtp_header(b, st, last, ts);
    } else {  // FU-A: [індикатор][заголовок] + шматок без першого байта NAL
        size_t off = it->off ? it->off : 1;
        size_t room = it->max_payload - 2;
        take = it->nal_len - off;
        if (take > room) take = room;
        bool start = it->off == 0, endf = off + take >= it->nal_len;
        last = last_nal && endf;
        rtp_header(b, st, last, ts);
        b[12] = (uint8_t)((it->nal[0] & 0xE0) | 28);
        b[13] = (uint8_t)((start ? 0x80 : 0) | (endf ? 0x40 : 0) | (it->nal[0] & 0x1F));
        h += 2;
        *pay = it->nal + off;
        it->off = off;
    }
    it->off += take;
    *pay_len = (uint16_t)take;
    size_t rtp_len = h + take;
    st->octets += (uint32_t)(rtp_len - 12);
    st->last_rtp = ts;
    st->sent = true;
    if (ch >= 0) {
        hdr[0] = '$';
        hdr[1] = (uint8_t)ch;
        hdr[2] = (uint8_t)(rtp_len >> 8);
        hdr[3] = (uint8_t)rtp_len;
        return (int)h + 4;
    }
    return (int)h;
}

int64_t rtp_wall_update(rtp_wall_t *w, int64_t wall_us, int64_t mono_us) {
    int64_t now = wall_us - mono_us, d = now - w->off;
    if (!w->set) {
        w->set = true;
        w->off = now;
    } else if (d > -10000000 && d < 10000000) {
        w->off += d > 1000 ? 1000 : d < -1000 ? -1000 : d;
    }
    return w->off;
}

int rtcp_sr(uint8_t *b, size_t cap, rtp_stream_t *s, const char *cname, int64_t wall_off) {
    size_t cl = strlen(cname);
    if (cl > 64) cl = 64;
    size_t sdes_len = 4 + 4 + 2 + cl + 1;  // заголовок, SSRC, CNAME, END
    sdes_len = (sdes_len + 3) & ~(size_t)3;
    size_t total = 28 + sdes_len;
    if (cap < total) return 0;
    int64_t wall = (s->last_us ? s->last_us : plat_mono_us()) + wall_off;
    uint32_t ntp_sec = (uint32_t)(wall / 1000000 + 2208988800LL);
    uint32_t ntp_frac = (uint32_t)(((uint64_t)(wall % 1000000) << 32) / 1000000);
    uint32_t v[] = {s->ssrc, ntp_sec, ntp_frac, s->last_rtp, s->pkts, s->octets};
    b[0] = 0x80;
    b[1] = 200;
    b[2] = 0;
    b[3] = 6;
    for (int i = 0; i < 6; i++) {
        b[4 + i * 4] = (uint8_t)(v[i] >> 24);
        b[5 + i * 4] = (uint8_t)(v[i] >> 16);
        b[6 + i * 4] = (uint8_t)(v[i] >> 8);
        b[7 + i * 4] = (uint8_t)v[i];
    }
    uint8_t *q = b + 28;
    memset(q, 0, sdes_len);
    q[0] = 0x81;
    q[1] = 202;
    q[2] = 0;
    q[3] = (uint8_t)(sdes_len / 4 - 1);
    q[4] = (uint8_t)(s->ssrc >> 24);
    q[5] = (uint8_t)(s->ssrc >> 16);
    q[6] = (uint8_t)(s->ssrc >> 8);
    q[7] = (uint8_t)s->ssrc;
    q[8] = 1;
    q[9] = (uint8_t)cl;
    memcpy(q + 10, cname, cl);
    return (int)total;
}
