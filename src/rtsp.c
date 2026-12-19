#include "rtsp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "app.h"
#include "audio.h"
#include "auth.h"
#include "media.h"
#include "micv.h"
#include "plat.h"
#include "rtp.h"
#include "venc.h"
#include "web.h"

#define TAG "rtsp"
#define MAX_SESS 5
#define RBUF 2048
#define BATCH 8
#define HDRMAX (4 + 12 + 8 + 4 + 4 + 128)
#define MAX_PAYLOAD 1400
#define VC_STUB 2  // потік /audio: відео-заглушка H.264 (micv.c) замість кадрів камери

typedef struct {
    bool setup;
    int ch;
    int rtp_fd, rtcp_fd;
    uint16_t cport, sport;
    rtp_stream_t st;
} track_t;

typedef struct {
    int fd;
    volatile bool kill;
    char peer[16], local_ip[16];
    char sid[12];
    // Робочі буфери запитів: раніше лежали на стеку (запас стека сеансу падав до 160 байт — на межі переповнення), тепер — у PSRAM разом із сеансом
    char scr_a[512], scr_b[320];
    char base[160];
    int profile;
    bool playing, tcp, authed, consumer;
    int acodec;
    int vcodec;     // VC_JPEG / VC_H264 — на момент DESCRIBE (зміна кодека перериває сеанси)
    bool need_key;  // H.264: чекати повного кадру (початок або відставання)
    track_t tr[2];
    int64_t last_act;
    char rbuf[RBUF];
    int rlen;
    uint32_t vseq, aseq;
    int64_t next_frame_us;
    int64_t last_sr;
    rtp_wall_t wall;  // годинник сеансу для звітів відправника — не стрибає разом із системним
    uint8_t sr_mask;  // доріжки, для яких уже надіслано звіт відправника
    uint64_t bytes;
    int64_t rate_t0;
    uint64_t rate_b0;
    uint32_t frames_b0;
    uint32_t fps10;  // кадрів за секунду, що дійшли до цього клієнта, ×10
    uint32_t kbps;
    uint32_t frames;
    uint32_t apkts;      // надіслано звукових пакетів (для діагностики «реєстратор не бачить мікрофона»)
    const char *why;     // чому сеанс завершився (для журналу)
    char ua[64];
    char lm[16];    // останній метод і адреса запиту — для журналу (чому регістратор не підключається)
    char lu[72];
    apkt_t ap;
    uint8_t hdrs[BATCH][HDRMAX];
} sess_t;

static sess_t *s_sess[MAX_SESS];
static int s_stack_min = -1;
int rtsp_stack_free_min(void) { return s_stack_min; }
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static int s_bad_jpeg;

// ------------------------------------------------------------------ відправлення
static volatile int s_send_errno;  // errno останньої невдалої передачі (для журналу: чому сеанс обірвано)

static int send_iov_all(int fd, struct iovec *iov, int n) {
    int nomem = 0;
    while (n > 0) {
        struct msghdr m = {0};
        m.msg_iov = iov;
        m.msg_iovlen = n;
        ssize_t r = sendmsg(fd, &m, 0);
        if (r < 0) {
            if (errno == EINTR) continue;
            // Нестача буферів lwIP/Wi-Fi (ENOMEM/ENOBUFS) — стан тимчасовий: на великих кадрах (1080p і вище) вона виникає постійно, а раніше
            // з неї одразу ривався сеанс. Чекаємо до ~3 с (а зі збоєм «клієнт не приймає дані» — це EAGAIN після SO_SNDTIMEO 5 с).
            if ((errno == ENOMEM || errno == ENOBUFS) && nomem++ < 300) {
                plat_sleep_ms(10);
                continue;
            }
            s_send_errno = errno;
            return -1;
        }
        nomem = 0;
        size_t left = (size_t)r;
        while (n > 0 && left >= iov->iov_len) {
            left -= iov->iov_len;
            iov++, n--;
        }
        if (n > 0 && left) {
            iov->iov_base = (char *)iov->iov_base + left;
            iov->iov_len -= left;
        }
    }
    return 0;
}

static int udp_send(int fd, struct iovec *iov, int n) {
    struct msghdr m = {0};
    m.msg_iov = iov;
    m.msg_iovlen = n;
    for (int tries = 0; tries < 40; tries++) {
        if (sendmsg(fd, &m, 0) >= 0) return 0;
        if (errno == ENOMEM || errno == ENOBUFS || errno == EAGAIN) {
            plat_sleep_ms(1);  // черга Wi-Fi переповнена — зачекати
            continue;
        }
        return errno == ECONNREFUSED ? 0 : -1;
    }
    return 0;
}

static int send_rtp(sess_t *s, track_t *t, const uint8_t *hdr, size_t hl, const uint8_t *pay, size_t pl) {
    struct iovec iov[2] = {{(void *)hdr, hl}, {(void *)pay, pl}};
    s->bytes += hl + pl;
    if (s->tcp) return send_iov_all(s->fd, iov, pl ? 2 : 1);
    return udp_send(t->rtp_fd, iov, pl ? 2 : 1);
}

static bool send_audio(sess_t *s) {
    track_t *t = &s->tr[1];
    if (!t->setup) {
        s->aseq = media_audio_seq();
        return false;
    }
    bool any = false;
    apkt_t *p = &s->ap;
    while (media_audio_get(&s->aseq, p)) {
        if (p->codec != s->acodec) continue;
        uint8_t h[4 + 12 + 4];
        uint8_t *b = h + (s->tcp ? 4 : 0);
        uint32_t ts = p->rtp_ts + t->st.ts_off;
        bool aac = s->acodec == AC_AAC16 || s->acodec == AC_AAC32;
        rtp_header(b, &t->st, aac, ts);
        size_t hl = 12;
        if (aac) {
            b[12] = 0x00;
            b[13] = 0x10;  // довжина AU-заголовків: 16 біт
            b[14] = (uint8_t)((p->len << 3) >> 8);
            b[15] = (uint8_t)((p->len << 3) & 0xF8);
            hl += 4;
        }
        if (s->tcp) {
            size_t rl = hl + p->len;
            h[0] = '$';
            h[1] = (uint8_t)t->ch;
            h[2] = (uint8_t)(rl >> 8);
            h[3] = (uint8_t)rl;
            hl += 4;
        }
        s->apkts++;
        t->st.octets += (uint32_t)(p->len + (aac ? 4 : 0));
        t->st.last_rtp = ts;
        t->st.last_us = p->ts_us;
        t->st.sent = true;
        if (send_rtp(s, t, h, hl, p->data, p->len) < 0) {
            s->kill = true;
            return any;
        }
        any = true;
    }
    return any;
}

// пачка пакетів (TCP — одним викликом, UDP — по одному)
static int send_h264(sess_t *s, vframe_t *f) {
    track_t *t = &s->tr[0];
    uint32_t ts = rtp_video_ts(&t->st, f->ts_us);
    t->st.last_us = f->ts_us;
    h264_iter_t it;
    h264_iter_init(&it, f->data, f->len, MAX_PAYLOAD);
    for (;;) {
        struct iovec iov[2 * BATCH];
        int k = 0, iv = 0;
        while (k < BATCH) {
            const uint8_t *pay;
            uint16_t pl;
            int hl = h264_rtp_next(&it, &t->st, ts, s->tcp ? t->ch : -1, s->hdrs[k], &pay, &pl);
            if (!hl) break;
            s->bytes += (uint64_t)hl + pl;
            if (s->tcp) {
                iov[iv].iov_base = s->hdrs[k];
                iov[iv++].iov_len = (size_t)hl;
                iov[iv].iov_base = (void *)pay;
                iov[iv++].iov_len = pl;
            } else {
                struct iovec u[2] = {{s->hdrs[k], (size_t)hl}, {(void *)pay, pl}};
                if (udp_send(t->rtp_fd, u, 2) < 0) return -1;
            }
            k++;
        }
        if (s->tcp && iv && send_iov_all(s->fd, iov, iv) < 0) return -1;
        if (!k) break;
        send_audio(s);
        if (s->kill) return -1;
    }
    s->frames++;
    return 0;
}

static int send_frame(sess_t *s, vframe_t *f) {
    if (f->codec == VC_H264) return s->vcodec == VC_H264 ? send_h264(s, f) : 0;
    if (s->vcodec != VC_JPEG) return 0;
    track_t *t = &s->tr[0];
    jpeg_rtp_t j;
    int pr = jpeg_rtp_parse(f->data, f->len, &j);
    if (pr) {
        if (s_bad_jpeg++ % 100 == 0) LOGW(TAG, "кадр JPEG не розібрано (%d), %u байт", pr, (unsigned)f->len);
        media_video_error();
        return 0;
    }
    uint32_t ts = rtp_video_ts(&t->st, f->ts_us);
    t->st.last_us = f->ts_us;
    jpeg_iter_t it = {&j, 0, MAX_PAYLOAD};
    for (;;) {
        struct iovec iov[2 * BATCH];
        int k = 0, iv = 0;
        while (k < BATCH) {
            const uint8_t *pay;
            uint16_t pl;
            int hl = jpeg_rtp_next(&it, &t->st, ts, s->tcp ? t->ch : -1, s->hdrs[k], &pay, &pl);
            if (!hl) break;
            s->bytes += (uint64_t)hl + pl;
            if (s->tcp) {
                iov[iv].iov_base = s->hdrs[k];
                iov[iv++].iov_len = (size_t)hl;
                iov[iv].iov_base = (void *)pay;
                iov[iv++].iov_len = pl;
            } else {
                struct iovec u[2] = {{s->hdrs[k], (size_t)hl}, {(void *)pay, pl}};
                if (udp_send(t->rtp_fd, u, 2) < 0) return -1;
            }
            k++;
        }
        if (s->tcp && iv && send_iov_all(s->fd, iov, iv) < 0) return -1;
        if (!k) break;
        send_audio(s);  // звук між шматками великого кадру — без затримки
        if (s->kill) return -1;
    }
    s->frames++;
    return 0;
}

static void send_sr(sess_t *s) {
    char cname[48];
    snprintf(cname, sizeof cname, "ipcam@%s", s->local_ip);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t off = rtp_wall_update(&s->wall, (int64_t)tv.tv_sec * 1000000 + tv.tv_usec, plat_mono_us());
    for (int i = 0; i < 2; i++) {
        track_t *t = &s->tr[i];
        if (!t->setup || !t->st.sent) continue;
        uint8_t b[4 + 128];
        int n = rtcp_sr(b + 4, sizeof b - 4, &t->st, cname, off);
        if (n <= 0) continue;
        if (s->tcp) {
            b[0] = '$';
            b[1] = (uint8_t)(t->ch + 1);
            b[2] = (uint8_t)(n >> 8);
            b[3] = (uint8_t)n;
            struct iovec iov = {b, (size_t)n + 4};
            if (send_iov_all(s->fd, &iov, 1) < 0) s->kill = true;
        } else {
            send(t->rtcp_fd, b + 4, (size_t)n, 0);
        }
    }
}

static bool stream_step(sess_t *s) {
    bool did = send_audio(s);
    if (s->vcodec == VC_STUB) {  // потік /audio: той самий повний кадр-заглушка MICV_FPS разів на секунду
        if (!g_cfg.mic_stream) {
            s->why = "потік зі звуком вимкнено в налаштуваннях";
            s->kill = true;
            return did;
        }
        int64_t t = plat_mono_us();
        const micv_t *mv = s->tr[0].setup ? micv_get() : NULL;
        if (mv && t >= s->next_frame_us) {
            int k = (int)(s->frames & 1);
            vframe_t f = {0};
            f.data = mv->idr[k];
            f.len = mv->len[k];
            f.ts_us = t;
            f.codec = VC_H264;
            f.key = true;
            s->next_frame_us = t + 1000000 / MICV_FPS;
            if (send_h264(s, &f) < 0) s->kill = true;
            did = true;
        }
        goto stats;
    }
    if (s->vcodec == VC_H264) {  // кадри по порядку: кожен P-кадр спирається на попередній
        bool gap = false;
        vframe_t *f = s->tr[0].setup ? media_video_next(s->vseq, &gap) : NULL;
        if (gap) {  // відстали більше ніж на чергу — далі з нового повного кадру
            s->vseq = media_video_seq();
            if (!s->need_key) LOGW(TAG, "%s: мережа не встигає — пропущено кадри, чекаю повного", s->peer);
            s->need_key = true;
            media_key_request();
        }
        if (f) {
            s->vseq = f->seq;
            if (f->codec == VC_H264 && (f->key || !s->need_key)) {
                s->need_key = false;
                if (send_frame(s, f) < 0) s->kill = true;
                did = true;
            }
            media_video_release(f);
        } else if (!s->tr[0].setup) s->vseq = media_video_seq();
        goto stats;
    }
    vframe_t *f = media_video_get(s->vseq);
    if (f) {
        uint32_t missed = f->seq - s->vseq - 1;  // кадри, які клієнт не встиг узяти
        s->vseq = f->seq;
        bool skip = !s->tr[0].setup;
        if (!skip && s->profile == 0 && s->playing) media_net_report(1, s->frames > 1 && missed < 30 ? missed : 0);
        if (!skip && s->profile == 1) {
            int fps = g_cfg.sub_fps ? g_cfg.sub_fps : 5;
            int64_t per = 1000000 / fps;
            if (f->ts_us + 5000 < s->next_frame_us) skip = true;
            else s->next_frame_us = (s->next_frame_us + per > f->ts_us) ? s->next_frame_us + per : f->ts_us + per;
        }
        if (!skip) {
            if (send_frame(s, f) < 0) s->kill = true;
            did = true;
        }
        media_video_release(f);
    }
stats:;
    int64_t now = plat_mono_us();
    // перший звіт — щойно доріжка почала передачу (клієнт одразу зводить звук і відео), далі — щоп'ять секунд
    uint8_t mask = (uint8_t)((s->tr[0].setup && s->tr[0].st.sent ? 1 : 0) | (s->tr[1].setup && s->tr[1].st.sent ? 2 : 0));
    if (mask != s->sr_mask || now - s->last_sr > 5000000) {
        s->sr_mask = mask;
        s->last_sr = now;
        send_sr(s);
    }
    if (now - s->rate_t0 >= 2000000) {
        s->kbps = (uint32_t)((s->bytes - s->rate_b0) * 8 * 1000 / (uint64_t)(now - s->rate_t0));
        s->fps10 = (uint32_t)((uint64_t)(s->frames - s->frames_b0) * 10000000ULL / (uint64_t)(now - s->rate_t0));
        s->frames_b0 = s->frames;
        s->rate_t0 = now;
        s->rate_b0 = s->bytes;
    }
    return did;
}

// ------------------------------------------------------------------ запити
static bool hdr_get(const char *req, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    for (const char *p = strstr(req, "\r\n"); p; p = strstr(p + 2, "\r\n")) {
        const char *l = p + 2;
        if (!strncasecmp(l, name, nl) && l[nl] == ':') {
            l += nl + 1;
            while (*l == ' ' || *l == '\t') l++;
            size_t n = strcspn(l, "\r\n");
            str_copyn(out, cap, l, n);
            return true;
        }
    }
    return false;
}

static void date_hdr(char *out, size_t cap) {
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, cap, "%a, %d %b %Y %H:%M:%S GMT", &tm);
}

static void reply(sess_t *s, int code, const char *reason, const char *cseq, const char *extra, const char *body,
                  const char *ctype) {
    sbuf_t b;
    sb_init(&b, 1024);
    char date[48];
    date_hdr(date, sizeof date);
    sb_printf(&b, "RTSP/1.0 %d %s\r\nCSeq: %s\r\nServer: " FW_NAME "/" FW_VERSION "\r\nDate: %s\r\n", code, reason,
              cseq, date);
    if (s->sid[0] && code < 400) sb_printf(&b, "Session: %s;timeout=60\r\n", s->sid);
    if (extra) sb_add(&b, extra);
    if (body) sb_printf(&b, "Content-Type: %s\r\nContent-Length: %u\r\n", ctype, (unsigned)strlen(body));
    sb_add(&b, "\r\n");
    if (body) sb_add(&b, body);
    // журнал: відмови й початок сеансу (DESCRIBE/SETUP) — щоб було видно, чому регістратор не підключається
    if (code >= 300 || !strcmp(s->lm, "DESCRIBE") || !strcmp(s->lm, "SETUP"))
        LOGI(TAG, "%s: %s %s → %d %s [%s]", s->peer, s->lm, s->lu, code, reason, s->ua[0] ? s->ua : "?");
    if (!b.oom) {
        struct iovec iov = {b.p, b.len};
        if (send_iov_all(s->fd, &iov, 1) < 0) s->kill = true;
    }
    sb_free(&b);
}

static int profile_from_url(const char *url) {
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : url;
    if (!p) return 0;
    if (stristr(p, "/audio") || stristr(p, "/mic") || stristr(p, "stream3") || stristr(p, "profile_3")) return 2;
    if (stristr(p, "stream2") || stristr(p, "sub") || stristr(p, "/2") || stristr(p, "102") ||
        stristr(p, "profile_2"))
        return 1;
    return 0;
}

// профіль, звук і кодек сеансу за адресою запиту
static void sess_init_url(sess_t *s, const char *url) {
    s->profile = profile_from_url(url);
    s->acodec = audio_codec();
    s->vcodec = s->profile == 2 ? VC_STUB : (g_cfg.codec == VC_H264 ? VC_H264 : VC_JPEG);
}

static void make_sdp(sess_t *s, sbuf_t *b) {
    // лише потрібні поля, а не вся конфігурація (884 байти) на стеку сеансу
    struct {
        char devname[sizeof g_cfg.devname];
        int fps, sub_fps, fsize, vfs;
    } c;
    cfg_lock();
    str_copy(c.devname, sizeof c.devname, g_cfg.devname);
    c.fps = g_cfg.fps;
    c.sub_fps = g_cfg.sub_fps;
    c.fsize = g_cfg.fsize;
    c.vfs = video_fsize(&g_cfg);
    cfg_unlock();
    uint16_t w = 0, h = 0;
    media_video_stats(NULL, NULL, &w, &h, NULL);
    if (!w) w = FSIZES[c.fsize].w, h = FSIZES[c.fsize].h;
    uint32_t sessid;
    plat_random(&sessid, sizeof sessid);
    sb_printf(b, "v=0\r\no=- %u 1 IN IP4 %s\r\ns=", (unsigned)sessid, s->local_ip);
    sb_add(b, c.devname[0] ? c.devname : "IP Camera");
    sb_printf(b, "\r\ni=%s\r\nc=IN IP4 0.0.0.0\r\nt=0 0\r\na=tool:" FW_NAME "\r\na=type:broadcast\r\n"
                 "a=control:*\r\na=range:npt=0-\r\n",
              s->profile == 2 ? "Audio stream (H.264 placeholder + G.711)" : s->profile ? "Sub stream" : "Main stream");
    char fmtp[256];
    const micv_t *mv = s->vcodec == VC_STUB ? micv_get() : NULL;
    if (mv) {
        sb_printf(b, "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 %s\r\na=control:trackID=0\r\n"
                     "a=framerate:%d\r\na=x-dimensions:%d,%d\r\n",
                  mv->fmtp, MICV_FPS, mv->w, mv->h);
    } else if (s->vcodec == VC_H264 && !venc_fmtp(fmtp, sizeof fmtp)) {
        // H.264: один потік для обох профілів (P-кадри не можна проріджувати)
        int fs = c.vfs;
        sb_printf(b, "m=video 0 RTP/AVP 96\r\na=rtpmap:96 H264/90000\r\na=fmtp:96 %s\r\na=control:trackID=0\r\n"
                     "a=framerate:%d\r\na=x-dimensions:%u,%u\r\n",
                  fmtp, c.fps, FSIZES[fs].w, FSIZES[fs].h);
    } else {
        s->vcodec = VC_JPEG;
        sb_printf(b, "m=video 0 RTP/AVP 26\r\na=rtpmap:26 JPEG/90000\r\na=control:trackID=0\r\n"
                     "a=framerate:%d\r\na=x-dimensions:%u,%u\r\n",
                  s->profile ? c.sub_fps : c.fps, w, h);
    }
    if (s->acodec >= 0) {
        char a[320];
        audio_sdp(a, sizeof a, 0);
        sb_add(b, a);
        sb_add(b, "a=control:trackID=1\r\n");
    }
}

static int alloc_udp_pair(track_t *t, int slot, int track, const char *peer) {
    for (int attempt = 0; attempt < 20; attempt++) {
        uint16_t base = (uint16_t)(6970 + ((slot * 2 + track) * 2 + attempt * 20) % 2000);
        int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
        sa.sin_port = htons(base);
        bool ok = a >= 0 && b >= 0 && bind(a, (struct sockaddr *)&sa, sizeof sa) == 0;
        sa.sin_port = htons((uint16_t)(base + 1));
        ok = ok && bind(b, (struct sockaddr *)&sa, sizeof sa) == 0;
        if (ok) {
            struct sockaddr_in d = {0};
            d.sin_family = AF_INET;
            inet_pton(AF_INET, peer, &d.sin_addr);
            d.sin_port = htons(t->cport);
            connect(a, (struct sockaddr *)&d, sizeof d);
            d.sin_port = htons((uint16_t)(t->cport + 1));
            connect(b, (struct sockaddr *)&d, sizeof d);
            t->rtp_fd = a, t->rtcp_fd = b, t->sport = base;
            return 0;
        }
        if (a >= 0) close(a);
        if (b >= 0) close(b);
    }
    return -1;
}

static int sess_slot(sess_t *s) {
    for (int i = 0; i < MAX_SESS; i++)
        if (s_sess[i] == s) return i;
    return 0;
}

static bool need_auth(sess_t *s, const char *req, const char *method, const char *cseq) {
    if (s->authed || !g_cfg.rtsp_auth) return false;
    char *authz = s->scr_a;  // 512 байт у PSRAM, не на стеку
    authz[0] = 0;
    hdr_get(req, "Authorization", authz, 512);
    bool stale = false;
    if (auth_check_header(authz, method, &stale)) {
        s->authed = true;
        return false;
    }
    if (authz[0] && !stale) {
        LOGW(TAG, "невірний пароль RTSP від %s", s->peer);
        auth_fail_delay();
    }
    auth_challenge(s->scr_b, sizeof s->scr_b, stale);
    reply(s, 401, "Unauthorized", cseq, s->scr_b, NULL, NULL);
    return true;
}

static void start_play(sess_t *s) {
    if (s->playing) return;
    s->playing = true;
    s->vseq = media_video_seq() - 1;  // найсвіжіший кадр — одразу, без очікування наступного
    if (s->vcodec == VC_STUB) {
        // заглушка: кадри камери не потрібні (не тримаємо камеру «споживачем»), звук іде як завжди
    } else if (s->vcodec == VC_H264) {  // H.264: почати з повного кадру — просимо кодер зробити його зараз
        s->vseq = media_video_seq();
        s->need_key = true;
        media_key_request();
    }
    s->aseq = media_audio_seq();
    s->next_frame_us = 0;
    s->last_sr = 0;
    s->sr_mask = 0;
    s->rate_t0 = plat_mono_us();
    s->rate_b0 = s->bytes;
    if (!s->consumer && s->vcodec != VC_STUB) media_consumer(1), s->consumer = true;
    LOGI(TAG, "%s: відтворення %s (%s, %s)", s->peer, s->profile == 2 ? "потоку зі звуком" : s->profile ? "додаткового" : "основного",
         s->tcp ? "TCP" : "UDP", s->ua[0] ? s->ua : "клієнт");
}

// Потік /audio доступний, якщо його не вимкнено, звук увімкнено і заглушку підготовлено
static bool mic_stream_ok(sess_t *s) {
    if (!g_cfg.mic_stream) {
        LOGI(TAG, "%s: потік зі звуком /audio вимкнено в налаштуваннях («Мережа» → «Служби»)", s->peer);
        return false;
    }
    if (s->acodec < 0) {
        LOGI(TAG, "%s: потік /audio без звуку не має сенсу — звук вимкнено в налаштуваннях («Звук»)", s->peer);
        return false;
    }
    return micv_wait(3000) != NULL;
}

// Режим ретранслятора: Synology бере в ONVIF-адресі лише порт і шлях, а хост завжди підставляє адресою камери
// (перевірено: адреса-«пустушка» у GetStreamUri ігнорується). Тому камера віддає шлях /cam сама і перенаправляє (302)
// клієнта на ретранслятор, де живе H.264 + звук.
// ---- Ретранслятор (міст MJPEG→H.264 для Synology, bridge/) ----
// Камера від моста НЕ залежить (вимога 77): перенаправлення 302 на /cam отримують лише регістратори зі списку relay_clients
// і лише поки ретранслятор відповідає. Усі інші клієнти (Hikvision, VLC, браузер…) і всі — коли міст вимкнений — отримують
// потік камери напряму. Раніше (c51–c53) перенаправлялись усі, а Hikvision за 302 не йде → «camera exception».
static volatile int s_relay_up = -1;  // -1 невідомо, 0 недоступний, 1 доступний
static volatile int64_t s_relay_t;    // коли перевіряли, мкс

static bool relay_cfg_on(void) {
    return g_cfg.relay_on && g_cfg.relay_host[0] && (g_cfg.relay_clients[0] || g_cfg.h264_alias[0]) && g_cfg.codec == VC_JPEG;
}

static bool relay_listed(const char *peer) { return ip_listed(g_cfg.relay_clients, peer); }
// Регістратори без MJPEG (Hikvision): за 302 не йдуть, адресу ретранслятора отримують прямо в ONVIF GetStreamUri
static bool relay_direct(const char *peer) { return ip_listed(g_cfg.h264_alias, peer); }

static uint16_t relay_port(void) {
    const char *c = strchr(g_cfg.relay_host, ':');
    int p = c ? atoi(c + 1) : 8554;
    return p > 0 && p < 65536 ? (uint16_t)p : 8554;
}

// Адреса ретранслятора (IP або ім'я)
static bool relay_addr(struct sockaddr_in *a) {
    char host[64];
    str_copy(host, sizeof host, g_cfg.relay_host);
    host[strcspn(host, ":")] = 0;
    memset(a, 0, sizeof *a);
    a->sin_family = AF_INET;
    a->sin_port = htons(relay_port());
    if (inet_pton(AF_INET, host, &a->sin_addr) == 1) return true;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) || !res) return false;
    a->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return true;
}

static char s_relay_ip[16];  // адреса ретранслятора з останньої спроби з'єднання

// З'єднання з ретранслятором (TCP, до ms мс); -1 — не відповідає вчасно, -2 — комп'ютер є, а ретранслятор не запущений
// (відмова). Повертає блокуючий сокет.
static int relay_connect(int ms) {
    struct sockaddr_in a;
    if (!relay_addr(&a)) return -1;
    char ip[16] = "";
    inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
    if (strcmp(ip, s_relay_ip)) str_copy(s_relay_ip, sizeof s_relay_ip, ip);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    bool ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0, refused = !ok && errno == ECONNREFUSED;
    if (!ok && errno == EINPROGRESS) {
        struct pollfd pf = {fd, POLLOUT, 0};
        if (poll(&pf, 1, ms) == 1) {
            int e = 1;
            socklen_t el = sizeof e;
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el);
            ok = !e, refused = e == ECONNREFUSED || e == ECONNRESET;
        }
    }
    if (!ok) {
        close(fd);
        return refused ? -2 : -1;
    }
    fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    return fd;
}

// Відповідь моста на питання «чи береш мій потік?»: 200 — так, 404 — камери на мосту немає, 503 — додана, але потоку міст не
// має (пароль, зв'язок); 0 — міст не відповів
static volatile int s_relay_code;

// Шлях потоку цієї камери на мосту: міст приймає багато камер і розрізняє їх за адресою
static void relay_path(char *p, size_t cap) {
    plat_net_t n;
    plat_net_info(&n);
    snprintf(p, cap, "/cam-%s", n.connected ? n.ip : "0.0.0.0");
}

// Чи віддає міст потік саме цієї камери (OPTIONS, до 0,8 с на з'єднання й 0,8 с на відповідь): 1 — так, 0 — не встиг відповісти,
// -1 — ні (не запущений, камери на ньому немає або він не має її потоку) — регістратори одразу йдуть напряму
static int relay_probe(void) {
    int fd = relay_connect(800);
    if (fd < 0) {
        if (fd == -2) s_relay_code = 0;
        return fd == -2 ? -1 : 0;
    }
    char b[200], path[32];
    relay_path(path, sizeof path);
    int n = snprintf(b, sizeof b, "OPTIONS rtsp://%s%s RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: ipcam-probe\r\n\r\n", s_relay_ip, path);
    struct pollfd pf = {fd, POLLIN, 0};
    int code = 0;
    if (send(fd, b, (size_t)n, MSG_DONTWAIT) == n && poll(&pf, 1, 800) == 1 && (n = (int)recv(fd, b, sizeof b - 1, MSG_DONTWAIT)) > 0) {
        b[n] = 0;
        sscanf(b, "RTSP/1.0 %d", &code);
    }
    close(fd);
    if (!code) return 0;
    s_relay_code = code;
    return code == 200 ? 1 : -1;
}

// Сеанс самого моста. Міст і регістратор бувають на одному комп'ютері (Synology: міст у контейнері поруч із Surveillance
// Station) — адреса одна, тож розрізняємо за User-Agent; ретранслятор без нього — за адресою, якої немає серед регістраторів
static bool is_bridge(const sess_t *s) {
    if (!strncmp(s->ua, "ipcam-bridge", 12)) return true;
    return s_relay_ip[0] && !strcmp(s->peer, s_relay_ip) && !relay_listed(s->peer) && !relay_direct(s->peer);
}

// Міст із налаштувань зараз сам забирає потік камери — отже, живий, навіть коли перевірка не вклалася в час. Саме за адресою з
// налаштувань: 19.12 потік брав новий міст, а в адресі лишався вимкнений — камера відсилала регістратори в нікуди
static bool relay_pulling(void) {
    bool yes = false;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS && !yes; i++) yes = s_sess[i] && s_sess[i]->playing && !s_sess[i]->kill && is_bridge(s_sess[i]) && !strcmp(s_sess[i]->peer, s_relay_ip);
    pthread_mutex_unlock(&s_mx);
    return yes;
}

// Відправити регістратори, що грають напряму, на перепідключення: only_direct — лише «без MJPEG» (h264_alias)
static void relay_regroup(bool only_direct) {
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++)
        if (s_sess[i] && s_sess[i]->playing && s_sess[i]->profile != 2 && !is_bridge(s_sess[i]) &&
            (relay_direct(s_sess[i]->peer) || (!only_direct && relay_listed(s_sess[i]->peer)))) {
            s_sess[i]->kill = true;
            shutdown(s_sess[i]->fd, SHUT_RDWR);
        }
    pthread_mutex_unlock(&s_mx);
}

static uint16_t fwd_port_wanted(void);
// Оновити стан ретранслятора, якщо перевірка старша за max_age_ms
static void relay_check(int max_age_ms) {
    if (!relay_cfg_on()) {
        s_relay_up = -1;
        return;
    }
    int64_t now = plat_mono_us();
    if (s_relay_up >= 0 && now - s_relay_t < (int64_t)max_age_ms * 1000) return;
    s_relay_t = now;
    static int miss;
    int p = relay_probe();
    if (!p && relay_pulling()) p = 1;  // не встиг відповісти, але саме зараз тягне потік
    int up = p > 0;
    if (up) miss = 0;
    // Забитий ефір — не привід вважати міст мертвим: інакше регістратори разом переходять на прямі HD-потоки й добивають
    // ефір (19.12: 15 → 0,1 к/с на 1,5 хв). Не встиг відповісти — ще дві спроби через 3 с; відмова з'єднання — одразу.
    if (!p && s_relay_up == 1 && ++miss < 3) {
        s_relay_t = now - (int64_t)(max_age_ms > 3000 ? max_age_ms - 3000 : 0) * 1000;
        return;
    }
    // регістратор без MJPEG, що лишився на прямому потоці (напр., після зміни налаштувань), — на міст: показати MJPEG він не
    // може, а забирає до 6 Мбіт/с
    if (up && s_relay_up == 1 && fwd_port_wanted()) relay_regroup(true);
    if (up == s_relay_up) return;
    int was = s_relay_up;
    s_relay_up = up;
    if (up) {
        LOGI(TAG, "міст %s відповідає — регістратори %s%s%s отримують H.264 + звук через нього, решта — напряму",
             g_cfg.relay_host, g_cfg.relay_clients, g_cfg.relay_clients[0] && g_cfg.h264_alias[0] ? ", " : "", g_cfg.h264_alias);
    } else {
        LOGW(TAG, "міст %s %s — усі клієнти отримують потік камери напряму", g_cfg.relay_host,
             s_relay_code == 404   ? "не має цієї камери: додайте її на сторінці моста"
             : s_relay_code == 503 ? "не отримує потоку цієї камери: перевірте її пароль на сторінці моста"
                                   : "не відповідає");
    }
    if (up && was != 1) relay_regroup(false);  // міст з'явився: регістратори зі списку перепідключаться й підуть на нього
}

bool rtsp_relay_for(const char *peer) { return relay_cfg_on() && s_relay_up == 1 && relay_listed(peer); }

// Адреса потоку для GetStreamUri регістратора без MJPEG; false — ретранслятор вимкнений/не відповідає або не для нього.
// Адреса — камери з портом ретранслятора: камера сама перешле з'єднання (fwd_*), хоч би регістратор підставляв свій хост
// (як Synology і Hikvision), хоч ні. Порт пересилання недоступний — пряма адреса ретранслятора.
bool rtsp_relay_uri(const char *peer, const char *local_ip, char *uri, size_t cap) {
    if (!relay_cfg_on() || !relay_direct(peer)) return false;
    relay_check(3000);
    if (s_relay_up != 1) return false;
    uint16_t fp = fwd_port_wanted();
    char path[32];
    relay_path(path, sizeof path);
    if (fp) snprintf(uri, cap, "rtsp://%s:%u%s", local_ip, fp, path);
    else snprintf(uri, cap, "rtsp://%s%s%s", g_cfg.relay_host, strchr(g_cfg.relay_host, ':') ? "" : ":8554", path);
    return true;
}

int rtsp_relay_state(void) { return relay_cfg_on() ? s_relay_up : -2; }
int rtsp_relay_code(void) { return s_relay_code; }

static bool relay_redirect(const sess_t *s, const char *url, char *loc, size_t cap) {
    if (!relay_cfg_on() || !relay_listed(s->peer) || is_bridge(s)) return false;
    const char *p = strstr(url, "://");
    p = p ? strchr(p + 3, '/') : url;
    if (!p || strncmp(p, "/cam", 4) || (p[4] && p[4] != '/' && p[4] != '?')) return false;
    relay_check(3000);  // свіжий стан: вимкнений міст — потік напряму, а не 302 «в нікуди»
    if (s_relay_up != 1) return false;
    char path[32];
    relay_path(path, sizeof path);
    snprintf(loc, cap, "rtsp://%s%s%s", g_cfg.relay_host, strchr(g_cfg.relay_host, ':') ? "" : ":8554", path);
    return true;
}

static void handle(sess_t *s, const char *req) {
    char method[20] = "", url[256] = "", cseq[16] = "0";
    sscanf(req, "%19s %255s", method, url);
    hdr_get(req, "CSeq", cseq, sizeof cseq);
    if (!s->ua[0]) hdr_get(req, "User-Agent", s->ua, sizeof s->ua);
    str_copy(s->lm, sizeof s->lm, method);
    str_copy(s->lu, sizeof s->lu, url);
    s->last_act = plat_mono_us();
    char sess_hdr[32] = "";
    hdr_get(req, "Session", sess_hdr, sizeof sess_hdr);
    sess_hdr[strcspn(sess_hdr, ";")] = 0;

    if (!strcmp(method, "OPTIONS")) {
        reply(s, 200, "OK", cseq, "Public: OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n",
              NULL, NULL);
        return;
    }
    if (!strcmp(method, "DESCRIBE")) {
        if (need_auth(s, req, method, cseq)) return;
        char loc[160];
        if (relay_redirect(s, url, loc, sizeof loc)) {
            snprintf(s->scr_b, sizeof s->scr_b, "Location: %s\r\n", loc);
            reply(s, 302, "Moved Temporarily", cseq, s->scr_b, NULL, NULL);
            return;
        }
        sess_init_url(s, url);
        if (s->profile == 2 && !mic_stream_ok(s)) {
            reply(s, 404, "Not Found", cseq, NULL, NULL, NULL);
            return;
        }
        // Регістратор без MJPEG прийшов по прямий потік зі старою адресою, а міст живий: 404 → він перепитує адресу по ONVIF
        // (перевірено 19.12 — Hikvision робить це після кожного обриву) і отримує H.264
        if (s->profile != 2 && relay_cfg_on() && relay_direct(s->peer) && !is_bridge(s)) {
            relay_check(3000);
            if (s_relay_up == 1 && fwd_port_wanted()) {
                reply(s, 404, "Not Found", cseq, NULL, NULL, NULL);
                return;
            }
        }
        str_copy(s->base, sizeof s->base, url);
        size_t bl = strlen(s->base);
        if (bl && s->base[bl - 1] != '/' && bl + 1 < sizeof s->base) strcat(s->base, "/");
        sbuf_t sdp;
        sb_init(&sdp, 1024);
        make_sdp(s, &sdp);
        snprintf(s->scr_b, sizeof s->scr_b, "Content-Base: %s\r\n", s->base);
        reply(s, 200, "OK", cseq, s->scr_b, sdp.p, "application/sdp");
        sb_free(&sdp);
        return;
    }
    if (!strcmp(method, "SETUP")) {
        if (need_auth(s, req, method, cseq)) return;
        if (sess_hdr[0] && s->sid[0] && strcmp(sess_hdr, s->sid)) {
            reply(s, 454, "Session Not Found", cseq, NULL, NULL, NULL);
            return;
        }
        if (!s->base[0]) {  // SETUP без DESCRIBE
            sess_init_url(s, url);
            if (s->profile == 2 && !mic_stream_ok(s)) {
                reply(s, 404, "Not Found", cseq, NULL, NULL, NULL);
                return;
            }
        }
        const char *tid = stristr(url, "trackID=");
        int track = tid ? atoi(tid + 8) : 0;
        if (track < 0 || track > 1 || (track == 1 && s->acodec < 0)) {
            reply(s, 404, "Not Found", cseq, NULL, NULL, NULL);
            return;
        }
        char *tr = s->scr_a;
        tr[0] = 0;
        hdr_get(req, "Transport", tr, 200);
        bool tcp = stristr(tr, "TCP") || stristr(tr, "interleaved");
        // «Транспорт RTSP»: 1 — лише UDP, 2 — лише TCP. Відмовляємо клієнту в небажаному (461) — він повторює потрібним
        if ((tcp && g_cfg.rtsp_tr == 1) || (!tcp && g_cfg.rtsp_tr == 2)) {
            LOGI(TAG, "%s: запит %s відхилено налаштуванням «Транспорт RTSP» (клієнт має спробувати %s)", s->peer,
                 tcp ? "TCP" : "UDP", tcp ? "UDP" : "TCP");
            reply(s, 461, "Unsupported Transport", cseq, NULL, NULL, NULL);
            return;
        }
        if (stristr(tr, "multicast") || (s->tr[0].setup || s->tr[1].setup ? tcp != s->tcp : false)) {
            reply(s, 461, "Unsupported Transport", cseq, NULL, NULL, NULL);
            return;
        }
        track_t *t = &s->tr[track];
        if (t->setup) {  // повторний SETUP — закрити старе
            if (t->rtp_fd >= 0) close(t->rtp_fd);
            if (t->rtcp_fd >= 0) close(t->rtcp_fd);
        }
        memset(t, 0, sizeof *t);
        t->rtp_fd = t->rtcp_fd = -1;
        s->tcp = tcp;
        uint8_t pt = track == 0 ? (s->vcodec == VC_H264 || s->vcodec == VC_STUB ? 96 : 26) : audio_payload_type();
        rtp_stream_init(&t->st, pt);
        char *extra = s->scr_b;
        if (tcp) {
            const char *il = stristr(tr, "interleaved=");
            t->ch = il ? atoi(il + 12) : track * 2;
            snprintf(extra, sizeof s->scr_b, "Transport: RTP/AVP/TCP;unicast;interleaved=%d-%d;ssrc=%08X\r\n", t->ch,
                     t->ch + 1, (unsigned)t->st.ssrc);
        } else {
            const char *cp = stristr(tr, "client_port=");
            if (!cp) {
                reply(s, 461, "Unsupported Transport", cseq, NULL, NULL, NULL);
                return;
            }
            t->cport = (uint16_t)atoi(cp + 12);
            if (alloc_udp_pair(t, sess_slot(s), track, s->peer) < 0) {
                reply(s, 500, "Internal Server Error", cseq, NULL, NULL, NULL);
                return;
            }
            snprintf(extra, sizeof s->scr_b,
                     "Transport: RTP/AVP;unicast;client_port=%u-%u;server_port=%u-%u;ssrc=%08X\r\n", t->cport,
                     t->cport + 1, t->sport, t->sport + 1, (unsigned)t->st.ssrc);
        }
        t->setup = true;
        if (!s->sid[0]) {
            uint32_t r;
            plat_random(&r, sizeof r);
            snprintf(s->sid, sizeof s->sid, "%08X", (unsigned)r);
        }
        reply(s, 200, "OK", cseq, extra, NULL, NULL);
        return;
    }
    if (!strcmp(method, "PLAY") || !strcmp(method, "PAUSE") || !strcmp(method, "TEARDOWN") ||
        !strcmp(method, "GET_PARAMETER") || !strcmp(method, "SET_PARAMETER")) {
        if (strcmp(method, "TEARDOWN") && need_auth(s, req, method, cseq)) return;
        if (sess_hdr[0] && strcmp(sess_hdr, s->sid)) {
            reply(s, 454, "Session Not Found", cseq, NULL, NULL, NULL);
            return;
        }
        if (!strcmp(method, "PLAY")) {
            if (!s->tr[0].setup && !s->tr[1].setup) {
                reply(s, 455, "Method Not Valid in This State", cseq, NULL, NULL, NULL);
                return;
            }
            char *info = s->scr_a;
            strcpy(info, "RTP-Info: ");
            const size_t isz = 512;
            for (int i = 0; i < 2; i++) {
                track_t *t = &s->tr[i];
                if (!t->setup) continue;
                uint32_t rt;
                if (i == 0) {
                    rt = rtp_video_ts(&t->st, plat_mono_us());
                } else {
                    uint32_t a;
                    int64_t u;
                    rt = (media_audio_last(&a, &u) ? a : 0) + t->st.ts_off;
                }
                size_t l = strlen(info);
                snprintf(info + l, isz - l, "%surl=%strackID=%d;seq=%u;rtptime=%u",
                         l > 10 ? "," : "", s->base, i, t->st.seq, (unsigned)rt);
            }
            strcat(info, "\r\nRange: npt=0.000-\r\n");
            reply(s, 200, "OK", cseq, info, NULL, NULL);
            start_play(s);
        } else if (!strcmp(method, "PAUSE")) {
            s->playing = false;
            if (s->consumer) media_consumer(-1), s->consumer = false;
            reply(s, 200, "OK", cseq, NULL, NULL, NULL);
        } else if (!strcmp(method, "TEARDOWN")) {
            reply(s, 200, "OK", cseq, NULL, NULL, NULL);
            s->kill = true;
        } else {
            reply(s, 200, "OK", cseq, NULL, NULL, NULL);
        }
        return;
    }
    reply(s, 501, "Not Implemented", cseq, NULL, NULL, NULL);
}

// Прочитати вхідне: запити RTSP і кадри '$' (RTCP від клієнта). -1 — з'єднання закрито.
static int poll_in(sess_t *s, int ms) {
    struct pollfd pf[3];
    int n = 0;
    pf[n].fd = s->fd, pf[n++].events = POLLIN;
    for (int i = 0; i < 2; i++)
        if (!s->tcp && s->tr[i].setup && s->tr[i].rtcp_fd >= 0) pf[n].fd = s->tr[i].rtcp_fd, pf[n++].events = POLLIN;
    int r = poll(pf, (nfds_t)n, ms);
    if (r <= 0) return 0;
    for (int i = 1; i < n; i++)
        if (pf[i].revents & POLLIN) {
            uint8_t tmp[512];
            if (recv(pf[i].fd, tmp, sizeof tmp, 0) > 0) s->last_act = plat_mono_us();
        }
    if (!(pf[0].revents & (POLLIN | POLLHUP | POLLERR))) return 0;
    int got = (int)recv(s->fd, s->rbuf + s->rlen, (size_t)(RBUF - 1 - s->rlen), 0);
    if (got <= 0) return -1;
    s->rlen += got;
    s->rbuf[s->rlen] = 0;
    for (;;) {
        if (s->rlen >= 1 && s->rbuf[0] == '$') {
            if (s->rlen < 4) break;
            int fl = 4 + (((uint8_t)s->rbuf[2] << 8) | (uint8_t)s->rbuf[3]);
            if (fl > RBUF - 1) return -1;
            if (s->rlen < fl) break;
            s->last_act = plat_mono_us();
            memmove(s->rbuf, s->rbuf + fl, (size_t)(s->rlen - fl));
            s->rlen -= fl;
            s->rbuf[s->rlen] = 0;
            continue;
        }
        char *end = strstr(s->rbuf, "\r\n\r\n");
        if (!end) {
            if (s->rlen >= RBUF - 1) return -1;
            break;
        }
        int hl = (int)(end + 4 - s->rbuf);
        char clen[16] = "0";
        *end = 0;
        hdr_get(s->rbuf, "Content-Length", clen, sizeof clen);
        *end = '\r';
        int total = hl + atoi(clen);
        if (total > RBUF - 1) return -1;
        if (s->rlen < total) break;
        char save = s->rbuf[hl];
        s->rbuf[hl] = 0;
        handle(s, s->rbuf);
        s->rbuf[hl] = save;
        memmove(s->rbuf, s->rbuf + total, (size_t)(s->rlen - total));
        s->rlen -= total;
        s->rbuf[s->rlen] = 0;
        if (s->kill) break;
    }
    return 0;
}

static void sess_thread(void *arg) {
    sess_t *s = arg;
    int one = 1;
    setsockopt(s->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(s->fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    struct timeval tv = {5, 0};
    setsockopt(s->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    s->last_act = plat_mono_us();
    s->acodec = -2;
    const char *const why0 = "клієнт закрив з'єднання або TEARDOWN";
    s->why = why0;
    uint32_t pf = 0;  // кадрів на мить останньої перевірки застою
    int64_t pt = plat_mono_us();
    while (!s->kill) {
        int64_t now = plat_mono_us();
        if (s->playing) {
            bool did = stream_step(s);
            if (s->kill) {
                if (s->why == why0) s->why = "помилка передачі (клієнт не приймає дані) або перепідключення";
                break;
            }
            if (poll_in(s, 0) < 0) break;
            if (!did) media_wait(15);
            if (!s->tcp && now - s->last_act > 65000000) {
                s->why = "немає ознак життя 65 с";
                break;
            }
            if (now - pt >= 5000000) {  // раз на 5 с: застій передачі видно в журналі
                if (s->frames == pf)
                    LOGW(TAG, "%s: за 5 с жодного кадру (усього %u, звук %u пак., %s) — мережа або клієнт не встигають", s->peer,
                         (unsigned)s->frames, (unsigned)s->apkts, s->tcp ? "TCP" : "UDP");
                pf = s->frames;
                pt = now;
            }
        } else {
            if (poll_in(s, 300) < 0) break;
            if (now - s->last_act > 65000000) {
                s->why = "немає запитів 65 с";
                break;
            }
        }
    }
    {
        int sf = plat_stack_free();
        pthread_mutex_lock(&s_mx);
        if (sf >= 0 && (s_stack_min < 0 || sf < s_stack_min)) s_stack_min = sf;
        pthread_mutex_unlock(&s_mx);
    }
    if (s->consumer) media_consumer(-1);
    // Спершу виписатися зі списку: rtsp_kick_all() під тим самим замком робить shutdown(fd), і закритий дескриптор міг уже дістатися
    // іншому з'єднанню (наприклад, завантаженню прошивки) — тоді «kick» обривав би чужий сокет.
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++)
        if (s_sess[i] == s) s_sess[i] = NULL;
    pthread_mutex_unlock(&s_mx);
    for (int i = 0; i < 2; i++) {
        if (s->tr[i].rtp_fd >= 0) close(s->tr[i].rtp_fd);
        if (s->tr[i].rtcp_fd >= 0) close(s->tr[i].rtcp_fd);
    }
    close(s->fd);
    uint32_t rmax, rcaps;
    plat_tcp_rtx(&rmax, &rcaps);
    LOGI(TAG, "%s: сеанс завершено (кадрів %u, звукових пакетів %u; %s; errno %d; вільно %u, блок %u; повторів TCP до %u)", s->peer,
         (unsigned)s->frames, (unsigned)s->apkts, s->why ? s->why : "—", (int)s_send_errno, (unsigned)plat_heap_free(),
         (unsigned)plat_heap_block(), (unsigned)rmax);
    free(s);
}

static int open_listener(uint16_t port) {
    int ls = socket(AF_INET, SOCK_STREAM, 0);
    if (ls < 0) return -1;
    int one = 1;
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(ls, (struct sockaddr *)&a, sizeof a) || listen(ls, 4)) {
        close(ls);
        return -1;
    }
    return ls;
}

// Пересилання для регістраторів без MJPEG (h264_alias, Hikvision DS-7116HQHI-K1): як і Synology, з адреси потоку ONVIF вони
// беруть лише порт і шлях, а хост підставляють свій — камери (18.12: отримавши rtsp://192.168.1.20:8554/cam, Hikvision на Mac
// не підключився жодного разу). Тому камера слухає порт ретранслятора і ЛИШЕ цим регістраторам, поки ретранслятор живий,
// прозоро з'єднує їх із ним (RTSP через TCP). Через камеру йде H.264 (у рази менший за другу HD-копію MJPEG).
// Працює в потоці listener — без нових стеків у внутрішній пам'яті; буфери — у PSRAM.
// Прийняте від ретранслятора одразу переходить у кільце в PSRAM, а регістратору йде без блокування, скільки він бере: інакше
// (1.3.8–1.3.12) поки регістратор не підтвердив прийом, дрібні пакети лежали в 32 приймальних буферах Wi-Fi, ті
// закінчувались, губились і підтвердження основного потоку — HD падав з 15 до 1–3 к/с (виміряно 19.12).
#define FWD_MAX 2
#define FWD_RING 65536
static struct {
    int c, r;  // клієнт, ретранслятор; -1 — вільно
    char peer[16];
    char *ring;      // ретранслятор → регістратор
    int head, len;   // початок і заповнення кільця
    bool eof;        // ретранслятор закрив: лишилось віддати залишок кільця
    int64_t moved;   // коли регістратор востаннє щось узяв, мкс
    uint64_t bytes;
} s_fwd[FWD_MAX] = {{.c = -1, .r = -1}, {.c = -1, .r = -1}};
static char *s_fwd_buf;  // регістратор → ретранслятор (запити RTSP, звіти RTCP)
#define FWD_REQ 2048

static void fwd_close(int i, const char *why) {
    LOGI(TAG, "%s: пересилання на міст завершено (%u КБ; %s)", s_fwd[i].peer, (unsigned)(s_fwd[i].bytes / 1024), why);
    close(s_fwd[i].c);
    close(s_fwd[i].r);
    s_fwd[i].c = s_fwd[i].r = -1;
}

static bool send_all(int fd, const char *p, int n) {
    while (n > 0) {
        int k = send(fd, p, n, 0);
        if (k <= 0) return false;
        p += k, n -= k;
    }
    return true;
}

static void fwd_accept(int fls) {
    struct sockaddr_in a;
    socklen_t al = sizeof a;
    int fd = accept(fls, (struct sockaddr *)&a, &al);
    if (fd < 0) return;
    char peer[16];
    inet_ntop(AF_INET, &a.sin_addr, peer, sizeof peer);
    int slot = -1;
    for (int i = 0; i < FWD_MAX; i++)
        if (s_fwd[i].c < 0) slot = i;
    if (!relay_direct(peer) || s_relay_up != 1 || slot < 0 || plat_ota_pending() || web_ota_active()) {
        LOGW(TAG, "%s: з'єднання на порт моста відхилено (%s)", peer,
             !relay_direct(peer) ? "не в списку «Регістратори без MJPEG»" : slot < 0 ? "зайнято" : "міст не відповідає");
        close(fd);
        return;
    }
    int r = relay_connect(1500);
    if (r < 0) {
        LOGW(TAG, "%s: міст %s не відповідає — з'єднання закрито", peer, g_cfg.relay_host);
        close(fd);
        return;
    }
    if (!s_fwd[slot].ring) s_fwd[slot].ring = plat_psram_alloc(FWD_RING);
    if (!s_fwd_buf) s_fwd_buf = plat_psram_alloc(FWD_REQ);
    if (!s_fwd[slot].ring || !s_fwd_buf) {
        LOGW(TAG, "%s: немає пам'яті на пересилання", peer);
        close(fd);
        close(r);
        return;
    }
    struct timeval tv = {3, 0};
    setsockopt(r, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    // без TCP_NODELAY до регістратора: дрібні пакети (звук, хвости кадрів) склеюються — менше виходів в ефір
    s_fwd[slot].c = fd, s_fwd[slot].r = r;
    s_fwd[slot].eof = false, s_fwd[slot].head = s_fwd[slot].len = 0, s_fwd[slot].bytes = 0, s_fwd[slot].moved = plat_mono_us();
    str_copy(s_fwd[slot].peer, sizeof s_fwd[slot].peer, peer);
    LOGI(TAG, "%s: пересилаю на міст %s (H.264 + звук)", peer, g_cfg.relay_host);
}

static bool would_block(int n) { return n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR); }

// Один прохід пересилання (без блокувань). ix[i] — індекс пари i у pf (-1 — пара вільна)
static void fwd_pump(struct pollfd *pf, const int *ix) {
    for (int i = 0; i < FWD_MAX; i++) {
        if (s_fwd[i].c < 0 || ix[i] < 0) continue;
        struct pollfd *pc = &pf[ix[i]], *pr = &pf[ix[i] + 1];
        if ((pc->revents | pr->revents) & (POLLERR | POLLNVAL)) {
            fwd_close(i, "помилка з'єднання");
            continue;
        }
        for (int k = 0; k < 2 && !s_fwd[i].eof && s_fwd[i].len < FWD_RING && (pr->revents & (POLLIN | POLLHUP)); k++) {  // ≤ 2 шматки: до кінця кільця й з початку
            int pos = (s_fwd[i].head + s_fwd[i].len) % FWD_RING, room = FWD_RING - s_fwd[i].len;
            if (room > FWD_RING - pos) room = FWD_RING - pos;
            int n = (int)recv(s_fwd[i].r, s_fwd[i].ring + pos, (size_t)room, MSG_DONTWAIT);
            if (n <= 0) {
                s_fwd[i].eof = !would_block(n);
                break;
            }
            if (!s_fwd[i].len) s_fwd[i].moved = plat_mono_us();
            s_fwd[i].len += n, s_fwd[i].bytes += (uint64_t)n;
        }
        bool bad = false;
        for (int k = 0; k < 2 && s_fwd[i].len > 0; k++) {
            int n = s_fwd[i].len;
            if (n > FWD_RING - s_fwd[i].head) n = FWD_RING - s_fwd[i].head;
            n = (int)send(s_fwd[i].c, s_fwd[i].ring + s_fwd[i].head, (size_t)n, MSG_DONTWAIT);
            if (n <= 0) {
                bad = !would_block(n);
                break;
            }
            s_fwd[i].head = (s_fwd[i].head + n) % FWD_RING, s_fwd[i].len -= n;
            s_fwd[i].moved = plat_mono_us();
        }
        if (bad || (s_fwd[i].len > 0 && plat_mono_us() - s_fwd[i].moved > 10000000LL)) {
            fwd_close(i, "регістратор не приймає");
            continue;
        }
        if (s_fwd[i].eof && !s_fwd[i].len) {
            fwd_close(i, "міст закрив");
            continue;
        }
        if (pc->revents & (POLLIN | POLLHUP)) {
            int n = (int)recv(s_fwd[i].c, s_fwd_buf, FWD_REQ, MSG_DONTWAIT);
            if (would_block(n)) continue;
            if (n <= 0 || !send_all(s_fwd[i].r, s_fwd_buf, n)) fwd_close(i, n <= 0 ? "регістратор закрив" : "міст не приймає");
        }
    }
}

// Порт пересилання: лише коли ретранслятор увімкнено, є «Регістратори без MJPEG», порт не збігається з RTSP/HTTP
// камери, а ретранслятор — не сама камера (імітатор на одному комп'ютері з ретранслятором-заглушкою)
static uint16_t fwd_port_wanted(void) {
    if (!relay_cfg_on() || !g_cfg.h264_alias[0]) return 0;
    uint16_t p = relay_port();
    if (p == g_cfg.rtsp_port || p == g_cfg.http_port) return 0;
    if (!strncmp(g_cfg.relay_host, "127.", 4) || !strncmp(g_cfg.relay_host, "localhost", 9)) return 0;
    return p;
}

static void listener(void *arg) {
    (void)arg;
    uint16_t port = 0, fport = 0;
    int ls = -1, fls = -1;
    for (;;) {
        uint16_t want = fwd_port_wanted();
        if (web_ota_active())
            for (int i = 0; i < FWD_MAX; i++)
                if (s_fwd[i].c >= 0) fwd_close(i, "оновлення прошивки");
        if (want != fport) {
            if (fls >= 0) close(fls);
            for (int i = 0; i < FWD_MAX; i++)
                if (s_fwd[i].c >= 0) fwd_close(i, "налаштування змінено");
            fport = want, fls = -1;
            if (fport) {
                fls = open_listener(fport);
                if (fls < 0) LOGW(TAG, "порт %u для пересилання на міст зайнятий", fport);
                else LOGI(TAG, "порт %u: пересилання на міст для регістраторів %s", fport, g_cfg.h264_alias);
            }
        }
        if (port != g_cfg.rtsp_port || ls < 0) {
            if (ls >= 0) close(ls);
            port = g_cfg.rtsp_port;
            ls = open_listener(port);
            if (ls < 0) {
                LOGE(TAG, "порт %u зайнятий — повтор за 5 с", port);
                plat_sleep_ms(5000);
                continue;
            }
            LOGI(TAG, "RTSP слухає порт %u", port);
        }
        relay_check(10000);  // стан ретранслятора для ONVIF (раз на 10 с; до 0,8 с, лише коли міст увімкнено)
        // у poll лише живі сокети: poll() ESP-IDF для fd = -1 робить FD_ISSET(-1) (newlib/src/poll.c)
        struct pollfd pfs[2 + 2 * FWD_MAX];
        int np = 0, fi = -1, ix[FWD_MAX];
        pfs[np++] = (struct pollfd){ls, POLLIN, 0};
        if (fls >= 0) fi = np, pfs[np++] = (struct pollfd){fls, POLLIN, 0};
        for (int i = 0; i < FWD_MAX; i++) {
            ix[i] = -1;
            if (s_fwd[i].c < 0) continue;
            ix[i] = np;
            pfs[np++] = (struct pollfd){s_fwd[i].c, (short)(POLLIN | (s_fwd[i].len > 0 ? POLLOUT : 0)), 0};
            pfs[np++] = (struct pollfd){s_fwd[i].r, (short)(!s_fwd[i].eof && s_fwd[i].len < FWD_RING ? POLLIN : 0), 0};
        }
        if (poll(pfs, (nfds_t)np, 1000) <= 0) continue;
        fwd_pump(pfs, ix);
        if (fi >= 0 && (pfs[fi].revents & POLLIN)) fwd_accept(fls);
        if (!(pfs[0].revents & POLLIN)) continue;
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int fd = accept(ls, (struct sockaddr *)&a, &al);
        if (fd < 0) continue;
        // Перші ~10 с після оновлення прошивки (до підтвердження) потоки не віддаємо: запис підтвердження у флеш при двох
        // «важких» клієнтах (ретранслятор + регістратор) на льоту вішав обидва ядра → скидання сторожем і відкат на стару
        // прошивку (c51, 17.12.2026). Клієнти самі перепідключаться за секунду-дві.
        if (plat_ota_pending() || web_ota_active()) {  // і поки пишеться прошивка — нових сеансів не відкриваємо
            close(fd);
            continue;
        }
        sess_t *s = plat_psram_alloc(sizeof *s);
        int slot = -1;
        pthread_mutex_lock(&s_mx);
        for (int i = 0; s && i < MAX_SESS; i++)
            if (!s_sess[i]) {
                slot = i;
                break;
            }
        if (slot >= 0) {
            memset(s, 0, sizeof *s);
            s->fd = fd;
            s->tr[0].rtp_fd = s->tr[0].rtcp_fd = s->tr[1].rtp_fd = s->tr[1].rtcp_fd = -1;
            inet_ntop(AF_INET, &a.sin_addr, s->peer, sizeof s->peer);
            struct sockaddr_in l;
            socklen_t ll = sizeof l;
            getsockname(fd, (struct sockaddr *)&l, &ll);
            inet_ntop(AF_INET, &l.sin_addr, s->local_ip, sizeof s->local_ip);
            s_sess[slot] = s;
        }
        pthread_mutex_unlock(&s_mx);
        if (slot < 0) {
            const char *busy = "RTSP/1.0 453 Not Enough Bandwidth\r\nCSeq: 0\r\n\r\n";
            send(fd, busy, strlen(busy), 0);
            close(fd);
            free(s);
            LOGW(TAG, "забагато клієнтів RTSP — відмовлено");
            continue;
        }
        for (int w = 0; w < 60 && plat_spawn_held(); w++) plat_sleep_ms(50);  // не під час перезапуску драйвера камери (див. plat.h)
        if (plat_thread_ps("rtsp_s", sess_thread, s, 6144, 5, -1)) {
            pthread_mutex_lock(&s_mx);
            s_sess[slot] = NULL;
            pthread_mutex_unlock(&s_mx);
            close(fd);
            free(s);
            LOGE(TAG, "не вдалося створити потік сеансу");
        }
    }
}

void rtsp_start(void) {
    plat_thread("rtsp", listener, NULL, 4096, 5, -1);
    if (g_cfg.mic_stream && g_cfg.audio_on) micv_get();  // заглушку для /audio готуємо заздалегідь (перше підключення без очікування)
}

void rtsp_kick_all(void) {
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++)
        if (s_sess[i]) {
            s_sess[i]->kill = true;
            shutdown(s_sess[i]->fd, SHUT_RDWR);
        }
    pthread_mutex_unlock(&s_mx);
}

// Скільки сеансів ще живе (у т. ч. тих, що завершуються після rtsp_kick_all)
int rtsp_sessions(void) {
    int n = 0;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++) n += s_sess[i] != NULL;
    pthread_mutex_unlock(&s_mx);
    return n;
}

int rtsp_clients(void) {
    int n = 0;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++) n += s_sess[i] && s_sess[i]->playing;
    pthread_mutex_unlock(&s_mx);
    return n;
}

void rtsp_clients_json(sbuf_t *b) {
    sb_add(b, "[");
    bool first = true;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < MAX_SESS; i++) {
        sess_t *s = s_sess[i];
        if (!s) continue;
        sb_printf(b, "%s{\"ip\":\"%s\",\"proto\":\"RTSP/%s\",\"stream\":%d,\"playing\":%s,\"kbps\":%u,\"fps\":%u.%u,\"ua\":",
                  first ? "" : ",", s->peer, s->tcp ? "TCP" : "UDP", s->profile + 1, s->playing ? "true" : "false",
                  (unsigned)s->kbps, (unsigned)(s->fps10 / 10), (unsigned)(s->fps10 % 10));
        sb_json_str(b, s->ua);
        sb_add(b, "}");
        first = false;
    }
    pthread_mutex_unlock(&s_mx);
    sb_add(b, "]");
}
