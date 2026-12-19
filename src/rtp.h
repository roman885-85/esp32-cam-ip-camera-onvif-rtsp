// RTP: JPEG за RFC 2435, H.264 за RFC 6184, AAC за RFC 3640, G.711/L16; звіти відправника RTCP.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t pt;
    uint16_t seq;
    uint32_t ssrc;
    uint32_t ts_off;  // випадковий зсув RTP-часу
    uint32_t pkts, octets;
    uint32_t last_rtp;  // RTP-час останнього пакета
    int64_t last_us;    // його мить захоплення (монотонний годинник)
    bool sent;
} rtp_stream_t;

void rtp_stream_init(rtp_stream_t *s, uint8_t pt);
// Записує 12 байт заголовка, збільшує seq.
void rtp_header(uint8_t *b, rtp_stream_t *s, bool marker, uint32_t ts);
// Відповідність RTP-часу і монотонного часу для відео (90 кГц)
uint32_t rtp_video_ts(const rtp_stream_t *s, int64_t ts_us);

typedef struct {
    const uint8_t *scan;  // ентропійні дані між SOS і EOI
    size_t scan_len;
    uint8_t type;  // 0 — 4:2:2, 1 — 4:2:0 (+64 з інтервалом перезапуску)
    uint16_t w, h;
    uint16_t dri;
    uint8_t qt[128];
    uint8_t qt_len;
    uint8_t qt_prec;
    bool std_huff;  // таблиці Хаффмана стандартні (інакше приймач покаже сміття)
} jpeg_rtp_t;

int jpeg_rtp_parse(const uint8_t *d, size_t n, jpeg_rtp_t *j);

// Ітератор пакетів кадру JPEG. hdr має вміщати 4+12+8+4+4+128 байт.
typedef struct {
    const jpeg_rtp_t *j;
    size_t off;
    uint16_t max_payload;
} jpeg_iter_t;
// Повертає довжину заголовка (з урахуванням interleave_ch >= 0 — 4 байти '$'), 0 — кінець кадру.
int jpeg_rtp_next(jpeg_iter_t *it, rtp_stream_t *st, uint32_t ts, int interleave_ch, uint8_t *hdr,
                  const uint8_t **pay, uint16_t *pay_len);

// Ітератор пакетів кадру H.264 (Annex B: 00 00 00 01 + NAL). Малий NAL — один пакет, великий — FU-A.
// hdr має вміщати 4+12+2 байти. Маркер — на останньому пакеті кадру.
typedef struct {
    const uint8_t *nal, *end;  // поточний NAL і кінець кадру
    size_t nal_len, off;       // довжина NAL і скільки вже надіслано (FU-A)
    const uint8_t *next;       // наступний NAL (NULL — поточний останній)
    uint16_t max_payload;
} h264_iter_t;
void h264_iter_init(h264_iter_t *it, const uint8_t *d, size_t n, uint16_t max_payload);
int h264_rtp_next(h264_iter_t *it, rtp_stream_t *st, uint32_t ts, int interleave_ch, uint8_t *hdr,
                  const uint8_t **pay, uint16_t *pay_len);

// RTCP SR + SDES(CNAME). Повертає довжину.
// wall_off — зсув «годинник мінус монотонний час», спільний для відео й звуку сеансу (rtp_wall_update перед кожним звітом).
int rtcp_sr(uint8_t *b, size_t cap, rtp_stream_t *s, const char *cname, int64_t wall_off);

// Годинник сеансу для RTCP SR. Системний час стрибає: після ввімкнення він 1970-й, за кілька секунд NTP ставить справжній. Якщо цей
// стрибок потрапляє у звіти посеред сеансу, отримувач рахує мітки кадрів на 56 років уперед (19.12.2026: ffmpeg ретранслятора
// відкидав мітки до свого перезапуску). Тому зсув береться один раз на сеанс, а дрібні поправки (< 10 с) вводяться по ≤ 1 мс на звіт.
typedef struct {
    bool set;
    int64_t off;
} rtp_wall_t;
int64_t rtp_wall_update(rtp_wall_t *w, int64_t wall_us, int64_t mono_us);
