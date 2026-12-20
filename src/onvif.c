#include "onvif.h"
#include "light.h"

#include <pthread.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app.h"
#include "audio.h"
#include "auth.h"
#include "media.h"
#include "motion.h"
#include "plat.h"
#include "rtsp.h"
#include "util.h"

#define TAG "onvif"

static const char *ENV_OPEN =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<SOAP-ENV:Envelope xmlns:SOAP-ENV=\"http://www.w3.org/2003/05/soap-envelope\" "
    "xmlns:SOAP-ENC=\"http://www.w3.org/2003/05/soap-encoding\" "
    "xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\" xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\" "
    "xmlns:wsa=\"http://www.w3.org/2005/08/addressing\" xmlns:tt=\"http://www.onvif.org/ver10/schema\" "
    "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\" xmlns:trt=\"http://www.onvif.org/ver10/media/wsdl\" "
    "xmlns:timg=\"http://www.onvif.org/ver20/imaging/wsdl\" xmlns:ter=\"http://www.onvif.org/ver10/error\" "
    "xmlns:tev=\"http://www.onvif.org/ver10/events/wsdl\" xmlns:wsnt=\"http://docs.oasis-open.org/wsn/b-2\" "
    "xmlns:wstop=\"http://docs.oasis-open.org/wsn/t-1\" xmlns:tns1=\"http://www.onvif.org/ver10/topics\" "
    "xmlns:wsrf-bf=\"http://docs.oasis-open.org/wsrf/bf-2\">"
    "<SOAP-ENV:Body>";
static const char *ENV_CLOSE = "</SOAP-ENV:Body></SOAP-ENV:Envelope>";

typedef struct {
    http_req_t *r;
    const char *req;  // тіло запиту
    sbuf_t *b;        // вміст Body відповіді
    cfg_t c;          // знімок налаштувань
    char base[64];    // http://ip:порт
    int fault;        // 0 — гаразд
    const char *fcode, *fsub, *fsub2, *ftext;
    unsigned changed;
    bool persist;
} ctx_t;

static void fault(ctx_t *x, int http, const char *code, const char *sub, const char *sub2, const char *text) {
    x->fault = http;
    x->fcode = code;
    x->fsub = sub;
    x->fsub2 = sub2;
    x->ftext = text;
}

static void send_env(http_req_t *r, int code, const char *body, const char *extra) {
    sbuf_t o;
    sb_init(&o, strlen(body) + 1024);
    sb_add(&o, ENV_OPEN);
    sb_add(&o, body);
    sb_add(&o, ENV_CLOSE);
    http_send(r, code, "application/soap+xml; charset=utf-8", o.p, o.len, extra);
    sb_free(&o);
}

static void send_fault(http_req_t *r, int http, const char *code, const char *sub, const char *sub2, const char *text,
                       const char *extra) {
    sbuf_t f;
    sb_init(&f, 512);
    sb_printf(&f,
              "<SOAP-ENV:Fault><SOAP-ENV:Code><SOAP-ENV:Value>SOAP-ENV:%s</SOAP-ENV:Value>"
              "<SOAP-ENV:Subcode><SOAP-ENV:Value>%s</SOAP-ENV:Value>",
              code, sub);
    if (sub2) sb_printf(&f, "<SOAP-ENV:Subcode><SOAP-ENV:Value>%s</SOAP-ENV:Value></SOAP-ENV:Subcode>", sub2);
    sb_printf(&f,
              "</SOAP-ENV:Subcode></SOAP-ENV:Code><SOAP-ENV:Reason><SOAP-ENV:Text xml:lang=\"en\">%s"
              "</SOAP-ENV:Text></SOAP-ENV:Reason></SOAP-ENV:Fault>",
              text);
    send_env(r, http, f.p, extra);
    sb_free(&f);
}

// ---------------------------------------------------------------- перетворення значень
static int to_pct(int v, int mn, int mx) { return mx > mn ? (v - mn) * 100 / (mx - mn) : 50; }
static int from_pct(double p, int mn, int mx) {
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return (int)lround(mn + p * (mx - mn) / 100.0);
}
static int q_to_pct(int q) { return (63 - q) * 100 / 59; }
static int pct_to_q(double p) {
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return (int)lround(63 - p * 59 / 100.0);
}

static void cur_size(const cfg_t *c, int *w, int *h) {
    int fs = video_fsize(c);  // H.264 — не більше HD
    *w = FSIZES[fs].w;
    *h = FSIZES[fs].h;
}

// H.264: якість ONVIF 0…100 ↔ QP 40…18
static int qp_to_pct(int qp) { return (40 - qp) * 100 / 22; }
static int pct_to_qp(double p) {
    if (p < 0) p = 0;
    if (p > 100) p = 100;
    return (int)lround(40 - p * 22 / 100.0);
}

// ---------------------------------------------------------------- спільні шматки XML
static void xml_vsc(ctx_t *x) {
    int w, h;
    cur_size(&x->c, &w, &h);
    sb_printf(x->b,
              "<tt:Name>VideoSource</tt:Name><tt:UseCount>2</tt:UseCount><tt:SourceToken>VS_1</tt:SourceToken>"
              "<tt:Bounds x=\"0\" y=\"0\" width=\"%d\" height=\"%d\"/>",
              w, h);
    // Поворот і віддзеркалення (ONVIF: Rotate з атрибутом Mirror). Датчик вміє дзеркало за рядками і за стовпцями, тож будь-яка пара
    // «0°/180° + дзеркало» виражається ними: вертикаль = поворот 180°, горизонталь = дзеркало ^ поворот 180°
    bool rot = x->c.vflip, mir = x->c.hmirror != x->c.vflip;
    sb_printf(x->b, "<tt:Extension><tt:Rotate Mirror=\"%s\"><tt:Mode>%s</tt:Mode>%s</tt:Rotate></tt:Extension>",
              mir ? "true" : "false", rot ? "ON" : "OFF", rot ? "<tt:Degree>180</tt:Degree>" : "");
}

static void xml_multicast(ctx_t *x) {
    sb_add(x->b,
           "<tt:Multicast><tt:Address><tt:Type>IPv4</tt:Type><tt:IPv4Address>0.0.0.0</tt:IPv4Address></tt:Address>"
           "<tt:Port>0</tt:Port><tt:TTL>0</tt:TTL><tt:AutoStart>false</tt:AutoStart></tt:Multicast>"
           "<tt:SessionTimeout>PT60S</tt:SessionTimeout>");
}

// Режим ретранслятора: справжнє відео камери лишається MJPEG, а регістратору ЗІ СПИСКУ (relay_clients), поки міст живий,
// ONVIF каже «H.264 + G.711» — потік він отримує через перенаправлення /cam. Іншим регістраторам — правда про камеру (JPEG).
// Регістратори без MJPEG (h264_alias; Hikvision DS-7116HQHI-K1: IP-канали лише H.264/H.265, за 302 не йде): поки ретранслятор
// живий, ONVIF каже їм «H.264 + G.711» і в GetStreamUri дає ПРЯМУ адресу ретранслятора. Не відповідає — правда (JPEG): тоді
// Hikvision потоку не просить і не забирає даремно половину ефіру камери (18.12: MJPEG він брав, але картинки не показував).
// Запит переслав міст (bridge/bridge.py, порт ONVIF моста для Hikvision та ін.): відповідати «H.264 + G.711» — адресу потоку міст
// підставить свою, — і нічого в камері не змінювати. Заголовок лише зменшує права, тож довіряти йому безпечно.
static bool via_bridge(const ctx_t *x) { return !strcmp(x->r->xrw, "ipcam-bridge"); }

static bool relay_mode(const ctx_t *x) {
    if (x->c.codec != VC_JPEG) return false;
    if (via_bridge(x)) return true;
    if (rtsp_relay_for(x->r->peer)) return true;
    return ip_listed(x->c.h264_alias, x->r->peer) && rtsp_relay_state() == 1;  // стан з кешу (оновлюється кожні 10 с)
}

// Чи може цей регістратор змінювати налаштування камери (вимога 77: сторонні не впливають на камеру; 17.12 Hikvision
// через SetVideoEncoderConfiguration непомітно поставив якість JPEG 34 замість 4 — для всіх клієнтів)
static bool may_control(const ctx_t *x) { return !via_bridge(x) && (!x->c.onvif_ctl[0] || ip_listed(x->c.onvif_ctl, x->r->peer)); }

static void xml_vec(ctx_t *x, int idx) {
    int w, h;
    cur_size(&x->c, &w, &h);
    if (relay_mode(x)) {
        uint32_t kbps = 0;
        media_video_stats(NULL, &kbps, NULL, NULL, NULL);
        if (!kbps) kbps = (uint32_t)(w * h / 8 * x->c.fps / 1000 * 8 / 10);
        sb_printf(x->b,
                  "<tt:Name>%s</tt:Name><tt:UseCount>1</tt:UseCount><tt:Encoding>H264</tt:Encoding>"
                  "<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>"
                  "<tt:Quality>%d</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit>"
                  "<tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>%u</tt:BitrateLimit></tt:RateControl>"
                  "<tt:H264><tt:GovLength>%d</tt:GovLength><tt:H264Profile>Main</tt:H264Profile></tt:H264>",
                  idx ? "SubStream" : "MainStream", w, h, q_to_pct(x->c.quality), x->c.fps, (unsigned)kbps, x->c.fps);
        xml_multicast(x);
        return;
    }
    if (x->c.codec == VC_H264) {  // один потік H.264 для обох профілів
        unsigned lim = x->c.h264_kbps ? x->c.h264_kbps : 8000;
        sb_printf(x->b,
                  "<tt:Name>%s</tt:Name><tt:UseCount>1</tt:UseCount><tt:Encoding>H264</tt:Encoding>"
                  "<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>"
                  "<tt:Quality>%d</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit>"
                  "<tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>%u</tt:BitrateLimit></tt:RateControl>"
                  "<tt:H264><tt:GovLength>%d</tt:GovLength><tt:H264Profile>Baseline</tt:H264Profile></tt:H264>",
                  idx ? "SubStream" : "MainStream", w, h, qp_to_pct(x->c.h264_q), x->c.fps, lim,
                  x->c.gop * x->c.fps);
        xml_multicast(x);
        return;
    }
    int fps = idx ? x->c.sub_fps : x->c.fps;
    uint32_t kbps = 0;
    media_video_stats(NULL, &kbps, NULL, NULL, NULL);
    if (!kbps) kbps = (uint32_t)(w * h / 8 * fps / 1000 * 8 / 10);
    sb_printf(x->b,
              "<tt:Name>%s</tt:Name><tt:UseCount>1</tt:UseCount><tt:Encoding>JPEG</tt:Encoding>"
              "<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>"
              "<tt:Quality>%d</tt:Quality><tt:RateControl><tt:FrameRateLimit>%d</tt:FrameRateLimit>"
              "<tt:EncodingInterval>1</tt:EncodingInterval><tt:BitrateLimit>%u</tt:BitrateLimit></tt:RateControl>",
              idx ? "SubStream" : "MainStream", w, h, q_to_pct(x->c.quality), fps,
              (unsigned)(idx ? kbps * (unsigned)x->c.sub_fps / (unsigned)(x->c.fps ? x->c.fps : 1) : kbps));
    xml_multicast(x);
}

static void aenc_params(const cfg_t *c, const char **enc, int *kbps, int *khz) {
    switch (c->acodec) {
        case AC_PCMU:
        case AC_PCMA: *enc = "G711", *kbps = 64, *khz = 8; break;
        case AC_L16: *enc = "G711", *kbps = 256, *khz = 16; break;
        case AC_AAC16: *enc = "AAC", *kbps = 48, *khz = 16; break;
        default: *enc = "AAC", *kbps = 64, *khz = 32;
    }
}

static void xml_aec(ctx_t *x) {
    const char *enc;
    int kbps, khz;
    aenc_params(&x->c, &enc, &kbps, &khz);
    sb_printf(x->b,
              "<tt:Name>AudioEncoder</tt:Name><tt:UseCount>2</tt:UseCount><tt:Encoding>%s</tt:Encoding>"
              "<tt:Bitrate>%d</tt:Bitrate><tt:SampleRate>%d</tt:SampleRate>",
              enc, kbps, khz);
    xml_multicast(x);
}

static void xml_asc(ctx_t *x) {
    sb_add(x->b, "<tt:Name>AudioSource</tt:Name><tt:UseCount>2</tt:UseCount><tt:SourceToken>AS_1</tt:SourceToken>");
}

// Профілі, створені регістратором (CreateProfile): Synology сам збирає собі профіль із відео й звуку; раніше камера
// відповідала «дія не підтримується» і регістратор лишався без профілю зі звуком. Профіль одразу повний (відео + звук,
// якщо він увімкнений), тож подальші Add*/Remove*Configuration можна підтверджувати без дій. У пам'яті (до перезапуску).
#define NDYN 4
typedef struct {
    bool used;
    char token[40];
    char name[40];
    uint8_t stream;  // з якого потоку (VEC_1 — 0, VEC_2 — 1)
} dynprof_t;
static dynprof_t s_dyn[NDYN];
static pthread_mutex_t s_dyn_mx = PTHREAD_MUTEX_INITIALIZER;

static void xml_profile_tok(ctx_t *x, const char *el, const char *tok, const char *name, int idx, bool fixed) {
    bool audio = x->c.audio_on;
    sb_printf(x->b, "<%s token=\"", el);
    sb_xml(x->b, tok);
    sb_printf(x->b, "\" fixed=\"%s\"><tt:Name>", fixed ? "true" : "false");
    sb_xml(x->b, name);
    sb_add(x->b, "</tt:Name>");
    sb_add(x->b, "<tt:VideoSourceConfiguration token=\"VSC_1\">");
    xml_vsc(x);
    sb_add(x->b, "</tt:VideoSourceConfiguration>");
    if (audio) {
        sb_add(x->b, "<tt:AudioSourceConfiguration token=\"ASC_1\">");
        xml_asc(x);
        sb_add(x->b, "</tt:AudioSourceConfiguration>");
    }
    sb_printf(x->b, "<tt:VideoEncoderConfiguration token=\"VEC_%d\">", idx + 1);
    xml_vec(x, idx);
    sb_add(x->b, "</tt:VideoEncoderConfiguration>");
    if (audio) {
        sb_add(x->b, "<tt:AudioEncoderConfiguration token=\"AEC_1\">");
        xml_aec(x);
        sb_add(x->b, "</tt:AudioEncoderConfiguration>");
    }
    sb_printf(x->b, "</%s>", el);
}

static void xml_profile(ctx_t *x, const char *el, int idx) {
    char tok[16];
    snprintf(tok, sizeof tok, "Profile_%d", idx + 1);
    xml_profile_tok(x, el, tok, idx ? "SubStream" : "MainStream", idx, true);
}

// усі створені регістратором профілі — у відповідь на GetProfiles
static void xml_dyn_profiles(ctx_t *x, const char *el) {
    dynprof_t d[NDYN];
    pthread_mutex_lock(&s_dyn_mx);
    memcpy(d, s_dyn, sizeof d);
    pthread_mutex_unlock(&s_dyn_mx);
    for (int i = 0; i < NDYN; i++)
        if (d[i].used) xml_profile_tok(x, el, d[i].token, d[i].name, d[i].stream, false);
}

static int profile_idx(ctx_t *x, const char *field, bool *found) {
    char tok[48] = "";
    *found = xml_get(x->req, field, tok, sizeof tok) && tok[0];
    if (!*found) return 0;
    if (!strcmp(tok, "Profile_1") || !strcmp(tok, "VEC_1")) return 0;
    if (!strcmp(tok, "Profile_2") || !strcmp(tok, "VEC_2")) return 1;
    int r = -1;
    pthread_mutex_lock(&s_dyn_mx);
    for (int i = 0; i < NDYN; i++)
        if (s_dyn[i].used && !strcmp(s_dyn[i].token, tok)) r = s_dyn[i].stream;
    pthread_mutex_unlock(&s_dyn_mx);
    return r;
}

static void a_CreateProfile(ctx_t *x) {
    char name[40] = "", tok[40] = "";
    xml_get(x->req, "Name", name, sizeof name);
    xml_get(x->req, "Token", tok, sizeof tok);
    if (!name[0]) snprintf(name, sizeof name, "Profile");
    int slot = -1;
    pthread_mutex_lock(&s_dyn_mx);
    for (int i = 0; i < NDYN; i++)  // той самий токен — повторний виклик, віддаємо наявний
        if (s_dyn[i].used && tok[0] && !strcmp(s_dyn[i].token, tok)) slot = i;
    for (int i = 0; slot < 0 && i < NDYN; i++)
        if (!s_dyn[i].used) slot = i;
    if (slot >= 0) {
        dynprof_t *d = &s_dyn[slot];
        d->used = true;
        d->stream = 0;
        snprintf(d->name, sizeof d->name, "%s", name);
        if (tok[0]) snprintf(d->token, sizeof d->token, "%s", tok);
        else snprintf(d->token, sizeof d->token, "Dyn_%d", slot + 1);
        snprintf(tok, sizeof tok, "%s", d->token);
    }
    pthread_mutex_unlock(&s_dyn_mx);
    if (slot < 0) {
        fault(x, 400, "Receiver", "ter:Action", "ter:MaxNVTProfiles", "Maximum number of profiles reached");
        return;
    }
    LOGI(TAG, "%s: створено профіль «%s» (токен %s)", x->r->peer, name, tok);
    sb_add(x->b, "<trt:CreateProfileResponse>");
    xml_profile_tok(x, "trt:Profile", tok, name, 0, false);
    sb_add(x->b, "</trt:CreateProfileResponse>");
}

static void a_DeleteProfile(ctx_t *x) {
    char tok[40] = "";
    xml_get(x->req, "ProfileToken", tok, sizeof tok);
    bool fixed = !strcmp(tok, "Profile_1") || !strcmp(tok, "Profile_2");
    bool ok = false;
    pthread_mutex_lock(&s_dyn_mx);
    for (int i = 0; i < NDYN; i++)
        if (s_dyn[i].used && !strcmp(s_dyn[i].token, tok)) s_dyn[i].used = false, ok = true;
    pthread_mutex_unlock(&s_dyn_mx);
    if (fixed) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:DeletionOfFixedProfile", "Fixed profile cannot be deleted");
        return;
    }
    if (!ok) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoProfile", "Profile not found");
        return;
    }
    sb_add(x->b, "<trt:DeleteProfileResponse/>");
}

// AddVideoEncoderConfiguration: який потік (VEC_1/VEC_2) профіль несе — запам'ятати для GetStreamUri
static void a_AddVideoEncoderCfg(ctx_t *x) {
    char tok[40] = "", cfg[40] = "";
    xml_get(x->req, "ProfileToken", tok, sizeof tok);
    xml_get(x->req, "ConfigurationToken", cfg, sizeof cfg);
    pthread_mutex_lock(&s_dyn_mx);
    for (int i = 0; i < NDYN; i++)
        if (s_dyn[i].used && !strcmp(s_dyn[i].token, tok)) s_dyn[i].stream = !strcmp(cfg, "VEC_2") ? 1 : 0;
    pthread_mutex_unlock(&s_dyn_mx);
    sb_add(x->b, "<trt:AddVideoEncoderConfigurationResponse/>");
}

static void time_xml(sbuf_t *b, const char *el, struct tm *tm) {
    sb_printf(b,
              "<tt:%s><tt:Time><tt:Hour>%d</tt:Hour><tt:Minute>%d</tt:Minute><tt:Second>%d</tt:Second></tt:Time>"
              "<tt:Date><tt:Year>%d</tt:Year><tt:Month>%d</tt:Month><tt:Day>%d</tt:Day></tt:Date></tt:%s>",
              el, tm->tm_hour, tm->tm_min, tm->tm_sec, tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, el);
}

// ---------------------------------------------------------------- Device
static void dev_caps_inner(ctx_t *x) {
    sb_add(x->b,
           "<tds:Network IPFilter=\"false\" ZeroConfiguration=\"false\" IPVersion6=\"false\" DynDNS=\"false\" "
           "Dot11Configuration=\"false\" HostnameFromDHCP=\"false\" NTP=\"1\"/>"
           "<tds:Security TLS1.0=\"false\" TLS1.1=\"false\" TLS1.2=\"false\" OnboardKeyGeneration=\"false\" "
           "AccessPolicyConfig=\"false\" DefaultAccessPolicy=\"false\" Dot1X=\"false\" RemoteUserHandling=\"false\" "
           "X.509Token=\"false\" SAMLToken=\"false\" KerberosToken=\"false\" UsernameToken=\"true\" "
           "HttpDigest=\"true\" RELToken=\"false\"/>"
           "<tds:System DiscoveryResolve=\"false\" DiscoveryBye=\"true\" RemoteDiscovery=\"false\" "
           "SystemBackup=\"false\" SystemLogging=\"false\" FirmwareUpgrade=\"false\" HttpFirmwareUpgrade=\"false\" "
           "HttpSystemBackup=\"false\" HttpSystemLogging=\"false\" HttpSupportInformation=\"false\"/>");
}

static void media_caps_inner(ctx_t *x, const char *ns) {
    sb_printf(x->b,
              "<%s:Capabilities SnapshotUri=\"true\" Rotation=\"true\" VideoSourceMode=\"false\" OSD=\"false\">"
              "<%s:ProfileCapabilities MaximumNumberOfProfiles=\"6\"/>"
              "<%s:StreamingCapabilities RTPMulticast=\"false\" RTP_TCP=\"true\" RTP_RTSP_TCP=\"true\" "
              "NonAggregateControl=\"false\" NoRTSPStreaming=\"false\"/></%s:Capabilities>",
              ns, ns, ns, ns);
}

static void a_GetSystemDateAndTime(ctx_t *x) {
    time_t t = time(NULL);
    struct tm u, l;
    gmtime_r(&t, &u);
    localtime_r(&t, &l);
    sb_printf(x->b,
              "<tds:GetSystemDateAndTimeResponse><tds:SystemDateAndTime><tt:DateTimeType>%s</tt:DateTimeType>"
              "<tt:DaylightSavings>%s</tt:DaylightSavings><tt:TimeZone><tt:TZ>",
              x->c.ntp_on ? "NTP" : "Manual", l.tm_isdst > 0 ? "true" : "false");
    sb_xml(x->b, x->c.tz);
    sb_add(x->b, "</tt:TZ></tt:TimeZone>");
    time_xml(x->b, "UTCDateTime", &u);
    time_xml(x->b, "LocalDateTime", &l);
    sb_add(x->b, "</tds:SystemDateAndTime></tds:GetSystemDateAndTimeResponse>");
}

static void a_SetSystemDateAndTime(ctx_t *x) {
    char v[96];
    if (xml_get(x->req, "DateTimeType", v, sizeof v)) {
        x->c.ntp_on = !strcmp(v, "NTP");
        x->changed |= G_TIME;
    }
    if (xml_get(x->req, "TZ", v, sizeof v) && v[0] && strlen(v) < sizeof x->c.tz) {
        str_copy(x->c.tz, sizeof x->c.tz, v);
        x->changed |= G_TIME;
    }
    size_t n;
    const char *u = xml_section(x->req, "UTCDateTime", &n);
    // Годинник переставляє лише той, кому дозволено (20.12: Hikvision не зі списку збивав його на ≈2 с при кожному підключенні);
    // поки час камері ще невідомий (немає NTP), годиться від будь-кого
    if (u && !x->c.ntp_on && (may_control(x) || !plat_time_synced())) {
        char *s = strndup(u, n);
        char a[8];
        struct tm tm = {0};
        if (xml_get(s, "Year", a, sizeof a)) tm.tm_year = atoi(a) - 1900;
        if (xml_get(s, "Month", a, sizeof a)) tm.tm_mon = atoi(a) - 1;
        if (xml_get(s, "Day", a, sizeof a)) tm.tm_mday = atoi(a);
        if (xml_get(s, "Hour", a, sizeof a)) tm.tm_hour = atoi(a);
        if (xml_get(s, "Minute", a, sizeof a)) tm.tm_min = atoi(a);
        if (xml_get(s, "Second", a, sizeof a)) tm.tm_sec = atoi(a);
        free(s);
        // timegm немає всюди: рахуємо вручну
        int y = tm.tm_year + 1900, m = tm.tm_mon + 1;
        if (y >= 2000 && m >= 1 && m <= 12) {
            int a2 = (14 - m) / 12, yy = y + 4800 - a2, mm = m + 12 * a2 - 3;
            long jdn = tm.tm_mday + (153 * mm + 2) / 5 + 365L * yy + yy / 4 - yy / 100 + yy / 400 - 32045;
            time_t t = (time_t)((jdn - 2440588L) * 86400L + tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec);
            plat_set_utc(t);
            LOGI(TAG, "час встановлено регістратором");
        }
    }
    sb_add(x->b, "<tds:SetSystemDateAndTimeResponse/>");
}

static void a_GetCapabilities(ctx_t *x) {
    char cat[32] = "All";
    xml_get(x->req, "Category", cat, sizeof cat);
    bool all = !strcmp(cat, "All") || !cat[0];
    if (!all && strcmp(cat, "Device") && strcmp(cat, "Media") && strcmp(cat, "Imaging") && strcmp(cat, "Events")) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoSuchService", "Service not supported");
        return;
    }
    sb_add(x->b, "<tds:GetCapabilitiesResponse><tds:Capabilities>");
    if (all || !strcmp(cat, "Device"))
        sb_printf(x->b,
                  "<tt:Device><tt:XAddr>%s/onvif/device_service</tt:XAddr>"
                  "<tt:Network><tt:IPFilter>false</tt:IPFilter><tt:ZeroConfiguration>false</tt:ZeroConfiguration>"
                  "<tt:IPVersion6>false</tt:IPVersion6><tt:DynDNS>false</tt:DynDNS></tt:Network>"
                  "<tt:System><tt:DiscoveryResolve>false</tt:DiscoveryResolve><tt:DiscoveryBye>true</tt:DiscoveryBye>"
                  "<tt:RemoteDiscovery>false</tt:RemoteDiscovery><tt:SystemBackup>false</tt:SystemBackup>"
                  "<tt:SystemLogging>false</tt:SystemLogging><tt:FirmwareUpgrade>false</tt:FirmwareUpgrade>"
                  "<tt:SupportedVersions><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tt:SupportedVersions>"
                  "</tt:System><tt:IO><tt:InputConnectors>0</tt:InputConnectors><tt:RelayOutputs>0</tt:RelayOutputs>"
                  "</tt:IO><tt:Security><tt:TLS1.1>false</tt:TLS1.1><tt:TLS1.2>false</tt:TLS1.2>"
                  "<tt:OnboardKeyGeneration>false</tt:OnboardKeyGeneration>"
                  "<tt:AccessPolicyConfig>false</tt:AccessPolicyConfig><tt:X.509Token>false</tt:X.509Token>"
                  "<tt:SAMLToken>false</tt:SAMLToken><tt:KerberosToken>false</tt:KerberosToken>"
                  "<tt:RELToken>false</tt:RELToken></tt:Security></tt:Device>",
                  x->base);
    if (all || !strcmp(cat, "Events"))
        sb_printf(x->b,
                  "<tt:Events><tt:XAddr>%s/onvif/events_service</tt:XAddr><tt:WSSubscriptionPolicySupport>false"
                  "</tt:WSSubscriptionPolicySupport><tt:WSPullPointSupport>true</tt:WSPullPointSupport>"
                  "<tt:WSPausableSubscriptionManagerInterfaceSupport>false</tt:WSPausableSubscriptionManagerInterfaceSupport>"
                  "</tt:Events>",
                  x->base);
    if (all || !strcmp(cat, "Imaging"))
        sb_printf(x->b, "<tt:Imaging><tt:XAddr>%s/onvif/imaging_service</tt:XAddr></tt:Imaging>", x->base);
    if (all || !strcmp(cat, "Media"))
        sb_printf(x->b,
                  "<tt:Media><tt:XAddr>%s/onvif/media_service</tt:XAddr><tt:StreamingCapabilities>"
                  "<tt:RTPMulticast>false</tt:RTPMulticast><tt:RTP_TCP>true</tt:RTP_TCP>"
                  "<tt:RTP_RTSP_TCP>true</tt:RTP_RTSP_TCP></tt:StreamingCapabilities>"
                  "<tt:Extension><tt:ProfileCapabilities><tt:MaximumNumberOfProfiles>2</tt:MaximumNumberOfProfiles>"
                  "</tt:ProfileCapabilities></tt:Extension></tt:Media>",
                  x->base);
    sb_add(x->b, "</tds:Capabilities></tds:GetCapabilitiesResponse>");
}

static void a_GetServices(ctx_t *x) {
    char inc[8] = "false";
    xml_get(x->req, "IncludeCapability", inc, sizeof inc);
    bool caps = !strcmp(inc, "true") || !strcmp(inc, "1");
    sb_add(x->b, "<tds:GetServicesResponse>");
    // Device
    sb_printf(x->b,
              "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/device/wsdl</tds:Namespace>"
              "<tds:XAddr>%s/onvif/device_service</tds:XAddr>",
              x->base);
    if (caps) {
        sb_add(x->b, "<tds:Capabilities><tds:Capabilities>");
        dev_caps_inner(x);
        sb_add(x->b, "</tds:Capabilities></tds:Capabilities>");
    }
    sb_add(x->b, "<tds:Version><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tds:Version></tds:Service>");
    // Media
    sb_printf(x->b,
              "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/media/wsdl</tds:Namespace>"
              "<tds:XAddr>%s/onvif/media_service</tds:XAddr>",
              x->base);
    if (caps) {
        sb_add(x->b, "<tds:Capabilities>");
        media_caps_inner(x, "trt");
        sb_add(x->b, "</tds:Capabilities>");
    }
    sb_add(x->b, "<tds:Version><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tds:Version></tds:Service>");
    // Imaging
    sb_printf(x->b,
              "<tds:Service><tds:Namespace>http://www.onvif.org/ver20/imaging/wsdl</tds:Namespace>"
              "<tds:XAddr>%s/onvif/imaging_service</tds:XAddr>",
              x->base);
    if (caps) sb_add(x->b, "<tds:Capabilities><timg:Capabilities ImageStabilization=\"false\"/></tds:Capabilities>");
    sb_add(x->b, "<tds:Version><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tds:Version></tds:Service>");
    // Events
    sb_printf(x->b,
              "<tds:Service><tds:Namespace>http://www.onvif.org/ver10/events/wsdl</tds:Namespace>"
              "<tds:XAddr>%s/onvif/events_service</tds:XAddr>",
              x->base);
    if (caps)
        sb_add(x->b, "<tds:Capabilities><tev:Capabilities WSSubscriptionPolicySupport=\"false\" WSPullPointSupport=\"true\" "
                     "WSPausableSubscriptionManagerInterfaceSupport=\"false\" MaxNotificationProducers=\"1\" "
                     "MaxPullPoints=\"3\" PersistentNotificationStorage=\"false\"/></tds:Capabilities>");
    sb_add(x->b, "<tds:Version><tt:Major>2</tt:Major><tt:Minor>60</tt:Minor></tds:Version></tds:Service>");
    sb_add(x->b, "</tds:GetServicesResponse>");
}

static void a_GetServiceCapabilities(ctx_t *x) {
    const char *p = x->r->path;
    if (strstr(p, "media")) {
        sb_add(x->b, "<trt:GetServiceCapabilitiesResponse>");
        media_caps_inner(x, "trt");
        sb_add(x->b, "</trt:GetServiceCapabilitiesResponse>");
    } else if (strstr(p, "events")) {
        sb_add(x->b, "<tev:GetServiceCapabilitiesResponse><tev:Capabilities WSSubscriptionPolicySupport=\"false\" "
                     "WSPullPointSupport=\"true\" WSPausableSubscriptionManagerInterfaceSupport=\"false\" "
                     "MaxNotificationProducers=\"1\" MaxPullPoints=\"3\" PersistentNotificationStorage=\"false\"/>"
                     "</tev:GetServiceCapabilitiesResponse>");
    } else if (strstr(p, "imaging")) {
        sb_add(x->b,
               "<timg:GetServiceCapabilitiesResponse><timg:Capabilities ImageStabilization=\"false\"/>"
               "</timg:GetServiceCapabilitiesResponse>");
    } else {
        sb_add(x->b, "<tds:GetServiceCapabilitiesResponse><tds:Capabilities>");
        dev_caps_inner(x);
        sb_add(x->b, "</tds:Capabilities></tds:GetServiceCapabilitiesResponse>");
    }
}

static void a_GetDeviceInformation(ctx_t *x) {
    char sn[20];
    dev_serial(sn);
    sb_printf(x->b,
              "<tds:GetDeviceInformationResponse><tds:Manufacturer>" MANUFACTURER
              "</tds:Manufacturer><tds:Model>%s %s</tds:Model><tds:FirmwareVersion>" FW_VERSION
              "</tds:FirmwareVersion><tds:SerialNumber>%s</tds:SerialNumber>"
              "<tds:HardwareId>ESP32-%s</tds:HardwareId></tds:GetDeviceInformationResponse>",
              MODEL_NAME, plat_cam_caps()->sensor, sn, plat_cam_caps()->sensor);
}

static void scope(ctx_t *x, const char *def, const char *s) {
    sb_printf(x->b, "<tds:Scopes><tt:ScopeDef>%s</tt:ScopeDef><tt:ScopeItem>", def);
    sb_xml(x->b, s);
    sb_add(x->b, "</tt:ScopeItem></tds:Scopes>");
}

static void a_GetScopes(ctx_t *x) {
    char enc[160], s[220];
    sb_add(x->b, "<tds:GetScopesResponse>");
    scope(x, "Fixed", "onvif://www.onvif.org/type/video_encoder");
    scope(x, "Fixed", "onvif://www.onvif.org/type/audio_encoder");
    scope(x, "Fixed", "onvif://www.onvif.org/Profile/Streaming");
    scope(x, "Fixed", "onvif://www.onvif.org/hardware/ESP32-CAM");
    url_encode(x->c.devname, enc, sizeof enc);
    snprintf(s, sizeof s, "onvif://www.onvif.org/name/%s", enc);
    scope(x, "Configurable", s);
    url_encode(x->c.location, enc, sizeof enc);
    snprintf(s, sizeof s, "onvif://www.onvif.org/location/%s", enc);
    scope(x, "Configurable", s);
    sb_add(x->b, "</tds:GetScopesResponse>");
}

static void a_SetScopes(ctx_t *x, const char *resp) {
    // регістратор може передати назву/розташування як області
    const char *p = x->req;
    char item[200];
    while ((p = xml_find(p, "Scopes", NULL))) {
        const char *content;
        xml_find(p, "Scopes", &content);
        if (!content) break;
        size_t n = strcspn(content, "<");
        str_copyn(item, sizeof item, content, n);
        url_decode(item);
        if (!strncmp(item, "onvif://www.onvif.org/name/", 27)) {
            str_copy(x->c.devname, sizeof x->c.devname, item + 27);
            x->changed |= G_SYS;
        } else if (!strncmp(item, "onvif://www.onvif.org/location/", 31)) {
            str_copy(x->c.location, sizeof x->c.location, item + 31);
            x->changed |= G_SYS;
        }
        p = content;
    }
    sb_printf(x->b, "<tds:%s/>", resp);
}

static void a_GetHostname(ctx_t *x) {
    sb_printf(x->b,
              "<tds:GetHostnameResponse><tds:HostnameInformation><tt:FromDHCP>false</tt:FromDHCP>"
              "<tt:Name>%s</tt:Name></tds:HostnameInformation></tds:GetHostnameResponse>",
              x->c.hostname);
}

static void a_SetHostname(ctx_t *x) {
    char n[40];
    if (xml_get(x->req, "Name", n, sizeof n) && n[0] && strlen(n) < sizeof x->c.hostname) {
        bool ok = true;
        for (char *p = n; *p; p++)
            if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-'))
                ok = false;
        if (!ok) {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:InvalidHostname", "Invalid hostname");
            return;
        }
        str_copy(x->c.hostname, sizeof x->c.hostname, n);
        x->changed |= G_SYS;
    }
    sb_add(x->b, "<tds:SetHostnameResponse/>");
}

static int prefix_len(const char *mask) {
    unsigned a, b, c, d;
    if (sscanf(mask, "%u.%u.%u.%u", &a, &b, &c, &d) != 4) return 24;
    uint32_t m = (a << 24) | (b << 16) | (c << 8) | d;
    int n = 0;
    while (m & 0x80000000u) n++, m <<= 1;
    return n;
}

static void a_GetNetworkInterfaces(ctx_t *x) {
    plat_net_t n;
    plat_net_info(&n);
    const char *ip = n.connected ? n.ip : n.ap_ip;
    sb_printf(x->b,
              "<tds:GetNetworkInterfacesResponse><tds:NetworkInterfaces token=\"wlan0\"><tt:Enabled>true</tt:Enabled>"
              "<tt:Info><tt:Name>wlan0</tt:Name><tt:HwAddress>%s</tt:HwAddress><tt:MTU>1500</tt:MTU></tt:Info>"
              "<tt:IPv4><tt:Enabled>true</tt:Enabled><tt:Config>",
              n.mac);
    if (x->c.dhcp)
        sb_printf(x->b, "<tt:FromDHCP><tt:Address>%s</tt:Address><tt:PrefixLength>%d</tt:PrefixLength></tt:FromDHCP>",
                  ip, prefix_len(n.mask));
    else
        sb_printf(x->b, "<tt:Manual><tt:Address>%s</tt:Address><tt:PrefixLength>%d</tt:PrefixLength></tt:Manual>", ip,
                  prefix_len(n.mask));
    sb_printf(x->b, "<tt:DHCP>%s</tt:DHCP></tt:Config></tt:IPv4></tds:NetworkInterfaces>"
                    "</tds:GetNetworkInterfacesResponse>",
              x->c.dhcp ? "true" : "false");
}

static void a_GetDNS(ctx_t *x) {
    plat_net_t n;
    plat_net_info(&n);
    sb_printf(x->b,
              "<tds:GetDNSResponse><tds:DNSInformation><tt:FromDHCP>%s</tt:FromDHCP>"
              "<tt:%s><tt:Type>IPv4</tt:Type><tt:IPv4Address>%s</tt:IPv4Address></tt:%s>"
              "</tds:DNSInformation></tds:GetDNSResponse>",
              x->c.dhcp ? "true" : "false", x->c.dhcp ? "DNSFromDHCP" : "DNSManual", n.dns[0] ? n.dns : "0.0.0.0",
              x->c.dhcp ? "DNSFromDHCP" : "DNSManual");
}

static void a_GetNTP(ctx_t *x) {
    sb_add(x->b,
           "<tds:GetNTPResponse><tds:NTPInformation><tt:FromDHCP>false</tt:FromDHCP><tt:NTPManual>"
           "<tt:Type>DNS</tt:Type><tt:DNSname>");
    sb_xml(x->b, x->c.ntp);
    sb_add(x->b, "</tt:DNSname></tt:NTPManual></tds:NTPInformation></tds:GetNTPResponse>");
}

static void a_SetNTP(ctx_t *x) {
    char v[64];
    if ((xml_get(x->req, "DNSname", v, sizeof v) || xml_get(x->req, "IPv4Address", v, sizeof v)) && v[0]) {
        str_copy(x->c.ntp, sizeof x->c.ntp, v);
        x->c.ntp_on = true;
        x->changed |= G_TIME;
    }
    sb_add(x->b, "<tds:SetNTPResponse/>");
}

static void a_GetNetworkProtocols(ctx_t *x) {
    sb_printf(x->b,
              "<tds:GetNetworkProtocolsResponse><tds:NetworkProtocols><tt:Name>HTTP</tt:Name><tt:Enabled>true"
              "</tt:Enabled><tt:Port>%u</tt:Port></tds:NetworkProtocols><tds:NetworkProtocols><tt:Name>RTSP</tt:Name>"
              "<tt:Enabled>true</tt:Enabled><tt:Port>%u</tt:Port></tds:NetworkProtocols>"
              "</tds:GetNetworkProtocolsResponse>",
              x->c.http_port, x->c.rtsp_port);
}

static void a_GetNetworkDefaultGateway(ctx_t *x) {
    plat_net_t n;
    plat_net_info(&n);
    sb_printf(x->b,
              "<tds:GetNetworkDefaultGatewayResponse><tds:NetworkGateway><tt:IPv4Address>%s</tt:IPv4Address>"
              "</tds:NetworkGateway></tds:GetNetworkDefaultGatewayResponse>",
              n.gw[0] ? n.gw : "0.0.0.0");
}

// ---------------------------------------------------------------- Media
static void a_GetProfiles(ctx_t *x) {
    sb_add(x->b, "<trt:GetProfilesResponse>");
    xml_profile(x, "trt:Profiles", 0);
    xml_profile(x, "trt:Profiles", 1);
    xml_dyn_profiles(x, "trt:Profiles");
    sb_add(x->b, "</trt:GetProfilesResponse>");
}

static void a_GetProfile(ctx_t *x) {
    bool f;
    int i = profile_idx(x, "ProfileToken", &f);
    if (i < 0) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoProfile", "Profile not found");
        return;
    }
    sb_add(x->b, "<trt:GetProfileResponse>");
    char tok[48] = "";
    xml_get(x->req, "ProfileToken", tok, sizeof tok);
    if (tok[0] && strcmp(tok, "Profile_1") && strcmp(tok, "Profile_2") && strcmp(tok, "VEC_1") && strcmp(tok, "VEC_2")) {
        char nm[40] = "Profile";
        pthread_mutex_lock(&s_dyn_mx);
        for (int k = 0; k < NDYN; k++)
            if (s_dyn[k].used && !strcmp(s_dyn[k].token, tok)) snprintf(nm, sizeof nm, "%s", s_dyn[k].name);
        pthread_mutex_unlock(&s_dyn_mx);
        xml_profile_tok(x, "trt:Profile", tok, nm, i, false);
    } else
        xml_profile(x, "trt:Profile", i);
    sb_add(x->b, "</trt:GetProfileResponse>");
}

static void a_GetVideoSources(ctx_t *x) {
    const cam_caps_t *k = plat_cam_caps();
    sb_printf(x->b,
              "<trt:GetVideoSourcesResponse><trt:VideoSources token=\"VS_1\"><tt:Framerate>%d</tt:Framerate>"
              "<tt:Resolution><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height></tt:Resolution>"
              "</trt:VideoSources></trt:GetVideoSourcesResponse>",
              x->c.fps, FSIZES[fsize_largest(k->pid)].w, FSIZES[fsize_largest(k->pid)].h);
}

static void a_GetVideoSourceConfigurations(ctx_t *x, bool single) {
    sb_add(x->b, single ? "<trt:GetVideoSourceConfigurationResponse><trt:Configuration token=\"VSC_1\">"
                        : "<trt:GetVideoSourceConfigurationsResponse><trt:Configurations token=\"VSC_1\">");
    xml_vsc(x);
    sb_add(x->b, single ? "</trt:Configuration></trt:GetVideoSourceConfigurationResponse>"
                        : "</trt:Configurations></trt:GetVideoSourceConfigurationsResponse>");
}

static void a_GetVideoSourceConfigurationOptions(ctx_t *x) {
    const cam_caps_t *k = plat_cam_caps();
    sb_printf(x->b,
              "<trt:GetVideoSourceConfigurationOptionsResponse><trt:Options><tt:BoundsRange>"
              "<tt:XRange><tt:Min>0</tt:Min><tt:Max>0</tt:Max></tt:XRange><tt:YRange><tt:Min>0</tt:Min><tt:Max>0"
              "</tt:Max></tt:YRange><tt:WidthRange><tt:Min>96</tt:Min><tt:Max>%d</tt:Max></tt:WidthRange>"
              "<tt:HeightRange><tt:Min>96</tt:Min><tt:Max>%d</tt:Max></tt:HeightRange></tt:BoundsRange>"
              "<tt:VideoSourceTokensAvailable>VS_1</tt:VideoSourceTokensAvailable>"
              "<tt:Extension><tt:Rotate Reboot=\"false\" Mirror=\"true\"><tt:Mode>OFF</tt:Mode><tt:Mode>ON</tt:Mode>"
              "<tt:DegreeList><tt:Items>0</tt:Items><tt:Items>180</tt:Items></tt:DegreeList></tt:Rotate></tt:Extension>"
              "</trt:Options></trt:GetVideoSourceConfigurationOptionsResponse>",
              FSIZES[fsize_largest(k->pid)].w, FSIZES[fsize_largest(k->pid)].h);
}

// <tt:Rotate Mirror="true"><tt:Mode>ON</tt:Mode><tt:Degree>180</tt:Degree></tt:Rotate> → датчик: вертикаль = поворот 180°, горизонталь = дзеркало ^ поворот
static void a_SetVideoSourceConfiguration(ctx_t *x) {
    const char *t = x->req;
    const char *rot = NULL;
    while ((t = strstr(t, "Rotate")) != NULL) {  // початок елемента: «<…:Rotate» або «<Rotate», далі пробіл чи «>»
        if (t > x->req && (t[-1] == ':' || t[-1] == '<') && (t[6] == ' ' || t[6] == '>' || t[6] == '/')) {
            rot = t;
            break;
        }
        t += 6;
    }
    if (rot) {
        const char *gt = strchr(rot, '>');
        if (!gt) {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Bad Rotate");
            return;
        }
        bool mirror = false;
        for (const char *a = rot; a < gt; a++)
            if (!strncmp(a, "Mirror=", 7)) {
                const char *q = a + 8;
                mirror = !strncmp(q, "true", 4) || *q == '1';
                break;
            }
        char *body = strndup(gt + 1, strlen(gt + 1) > 200 ? 200 : strlen(gt + 1));
        char v[16];
        int deg = 0;
        if (body && xml_get(body, "Mode", v, sizeof v)) {
            if (!strcmp(v, "ON")) {
                deg = 180;
                char d[16];
                if (xml_get(body, "Degree", d, sizeof d)) deg = atoi(d);
            } else if (!strcmp(v, "AUTO")) {
                deg = x->c.vflip ? 180 : 0;  // автоповороту немає — лишаємо як є
            }
        }
        free(body);
        if (deg != 0 && deg != 180) {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Degree must be 0 or 180");
            return;
        }
        bool vf = deg == 180, hm = vf != mirror;
        if (vf != x->c.vflip || hm != x->c.hmirror) {
            x->c.vflip = vf;
            x->c.hmirror = hm;
            x->changed |= G_IMAGE;
        }
    }
    char v2[8];
    if (xml_get(x->req, "ForcePersistence", v2, sizeof v2)) x->persist = !strcmp(v2, "true") || !strcmp(v2, "1");
    sb_add(x->b, "<trt:SetVideoSourceConfigurationResponse/>");
}

static void a_GetVideoEncoderConfigurations(ctx_t *x) {
    sb_add(x->b, "<trt:GetVideoEncoderConfigurationsResponse>");
    for (int i = 0; i < 2; i++) {
        sb_printf(x->b, "<trt:Configurations token=\"VEC_%d\">", i + 1);
        xml_vec(x, i);
        sb_add(x->b, "</trt:Configurations>");
    }
    sb_add(x->b, "</trt:GetVideoEncoderConfigurationsResponse>");
}

static void a_GetVideoEncoderConfiguration(ctx_t *x) {
    bool f;
    int i = profile_idx(x, "ConfigurationToken", &f);
    if (i < 0) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoConfig", "Configuration not found");
        return;
    }
    sb_printf(x->b, "<trt:GetVideoEncoderConfigurationResponse><trt:Configuration token=\"VEC_%d\">", i + 1);
    xml_vec(x, i);
    sb_add(x->b, "</trt:Configuration></trt:GetVideoEncoderConfigurationResponse>");
}

static void a_GetVideoEncoderConfigurationOptions(ctx_t *x) {
    bool f1, f2;
    int i = profile_idx(x, "ConfigurationToken", &f1);
    if (!f1) i = profile_idx(x, "ProfileToken", &f2);
    if (i < 0) i = 0;
    const cam_caps_t *k = plat_cam_caps();
    int cw, ch;
    cur_size(&x->c, &cw, &ch);
    sb_add(x->b,
           "<trt:GetVideoEncoderConfigurationOptionsResponse><trt:Options><tt:QualityRange><tt:Min>0</tt:Min>"
           "<tt:Max>100</tt:Max></tt:QualityRange><tt:JPEG>");
    if (i == 0) {
        uint8_t ord[FSIZE_MAX_COUNT];
        int on = fsize_sorted(ord);  // усі режими сенсора за зростанням площі
        for (int r = 0; r < on; r++) {
            int s = ord[r];
            if (!fsize_allowed(k->pid, s)) continue;
            if (FSIZES[s].w > 2040 || FSIZES[s].h > 2040) continue;  // RTP/JPEG не передає розмір понад 2040
            sb_printf(x->b, "<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                            "</tt:ResolutionsAvailable>",
                      FSIZES[s].w, FSIZES[s].h);
        }
    } else {
        int w, h;
        cur_size(&x->c, &w, &h);
        sb_printf(x->b, "<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                        "</tt:ResolutionsAvailable>",
                  w, h);
    }
    sb_add(x->b,
           "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>30</tt:Max></tt:FrameRateRange>"
           "<tt:EncodingIntervalRange><tt:Min>1</tt:Min><tt:Max>1</tt:Max></tt:EncodingIntervalRange></tt:JPEG>");
    // H.264 (власний кодер): режими з fsize_h264_ok(), профіль Baseline. Пропонуємо лише коли це ввімкнено
    // («Відео» → «H.264 для регістратора»): Synology сам обирав H.264 і тим переводив камеру з 25 кадр/с MJPEG
    // на 1–2 кадр/с власного кодера (16.12.2026, зафіксовано в журналі камери).
    if (relay_mode(x)) {
        sb_add(x->b, "<tt:H264>");
        if (i == 0) {
            uint8_t ord[FSIZE_MAX_COUNT];
            int on = fsize_sorted(ord);
            for (int r = 0; r < on; r++) {
                int s = ord[r];
                if (!fsize_allowed(k->pid, s)) continue;
                if (FSIZES[s].w > 2040 || FSIZES[s].h > 2040) continue;
                sb_printf(x->b, "<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                                "</tt:ResolutionsAvailable>",
                          FSIZES[s].w, FSIZES[s].h);
            }
        } else {
            sb_printf(x->b, "<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                            "</tt:ResolutionsAvailable>",
                      cw, ch);
        }
        sb_add(x->b,
               "<tt:GovLengthRange><tt:Min>1</tt:Min><tt:Max>300</tt:Max></tt:GovLengthRange>"
               "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>30</tt:Max></tt:FrameRateRange>"
               "<tt:EncodingIntervalRange><tt:Min>1</tt:Min><tt:Max>1</tt:Max></tt:EncodingIntervalRange>"
               "<tt:H264ProfilesSupported>Main</tt:H264ProfilesSupported></tt:H264>");
        sb_add(x->b, "</trt:Options></trt:GetVideoEncoderConfigurationOptionsResponse>");
        return;
    }
    if (!x->c.onvif_h264 && x->c.codec != VC_H264) {
        sb_add(x->b, "</trt:Options></trt:GetVideoEncoderConfigurationOptionsResponse>");
        return;
    }
    // Параметри H.264 двічі: звичайні (Media 1) і в Extension з BitrateRange — лише тоді Synology показує керування швидкістю передачі
    // («Постійна») і межу кбіт/с; без нього в неї лишається єдиний пункт «Змінна» (17.12.2026).
    uint8_t hord[FSIZE_MAX_COUNT];
    int hn = fsize_sorted(hord);  // за зростанням площі кадру
    for (int pass = 0; pass < 2; pass++) {
        sb_add(x->b, pass ? "<tt:Extension><tt:H264>" : "<tt:H264>");
        for (int hi = 0; hi < hn; hi++) {
            int s = hord[hi];
            if (!fsize_allowed(k->pid, s) || !fsize_h264_good(s)) continue;
            if (i == 1 && (FSIZES[s].w != cw || FSIZES[s].h != ch)) continue;
            sb_printf(x->b, "<tt:ResolutionsAvailable><tt:Width>%d</tt:Width><tt:Height>%d</tt:Height>"
                            "</tt:ResolutionsAvailable>",
                      FSIZES[s].w, FSIZES[s].h);
        }
        sb_add(x->b,
               "<tt:GovLengthRange><tt:Min>1</tt:Min><tt:Max>300</tt:Max></tt:GovLengthRange>"
               "<tt:FrameRateRange><tt:Min>1</tt:Min><tt:Max>30</tt:Max></tt:FrameRateRange>"
               "<tt:EncodingIntervalRange><tt:Min>1</tt:Min><tt:Max>1</tt:Max></tt:EncodingIntervalRange>"
               "<tt:H264ProfilesSupported>Baseline</tt:H264ProfilesSupported>");
        sb_add(x->b, pass ? "<tt:BitrateRange><tt:Min>64</tt:Min><tt:Max>8000</tt:Max></tt:BitrateRange></tt:H264></tt:Extension>"
                          : "</tt:H264>");
    }
    sb_add(x->b, "</trt:Options></trt:GetVideoEncoderConfigurationOptionsResponse>");
}

static void a_SetVideoEncoderConfiguration(ctx_t *x) {
    const char *cfgtag = xml_find(x->req, "Configuration", NULL);
    char tok[32] = "";
    if (cfgtag) xml_attr(cfgtag, "token", tok, sizeof tok);
    int idx = !strcmp(tok, "VEC_2") ? 1 : !strcmp(tok, "VEC_1") || !tok[0] ? 0 : -1;
    if (idx < 0) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoConfig", "Configuration not found");
        return;
    }
    // Регістратор (Synology) при кожному підключенні записує свої налаштування (H.264 640×480, 10 кадр/с) і ЗБЕРІГАЄ їх,
    // з'їдаючи налаштоване в меню (16.12.2026: камера з 25 кадр/с стала 1–2). Типово такі запити лише підтверджуємо,
    // нічого не змінюючи; регістратор після цього читає справжні значення й працює з ними.
    if (!x->c.onvif_set) {
        static int64_t s_note;
        int64_t now = plat_mono_us();
        if (now - s_note > 60000000) {
            s_note = now;
            LOGI(TAG, "%s: регістратор просить змінити відео — не змінюю (вимкнено: «Мережа» → «Служби» → «Регістратор може змінювати відео»)",
                 x->r->peer);
        }
        x->persist = false;
        sb_add(x->b, "<trt:SetVideoEncoderConfigurationResponse/>");
        return;
    }
    char enc[16] = "";
    int codec = x->c.codec;
    if (xml_get(x->req, "Encoding", enc, sizeof enc)) {
        if (!strcmp(enc, "JPEG")) codec = VC_JPEG;
        else if (!strcmp(enc, "H264")) {
            if (relay_mode(x)) codec = VC_JPEG;  // кодує ретранслятор; камера лишається MJPEG, роздільність/кадр/с/якість застосовуються до неї
            else if (x->c.onvif_h264 || x->c.codec == VC_H264) codec = VC_H264;
            else {  // H.264 вимкнено: запит не виконуємо цілком (інакше з нього лишилась би чужа роздільність, напр. 320×320)
                LOGW(TAG, "%s: регістратор просить H.264 — вимкнено в налаштуваннях, нічого не міняю", x->r->peer);
                x->persist = false;
                sb_add(x->b, "<trt:SetVideoEncoderConfigurationResponse/>");
                return;
            }
        } else {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Only JPEG and H264 are supported");
            return;
        }
    }
    // додатковий профіль H.264 — той самий потік: змінювати кодек чи параметри з нього не даємо
    if (idx == 1 && (codec != x->c.codec || codec == VC_H264)) {
        if (codec != x->c.codec) {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Set encoding on the main stream");
            return;
        }
        if (xml_get(x->req, "ForcePersistence", enc, sizeof enc)) x->persist = !strcmp(enc, "true") || !strcmp(enc, "1");
        sb_add(x->b, "<trt:SetVideoEncoderConfigurationResponse/>");
        return;
    }
    if (codec != x->c.codec) x->c.codec = (uint8_t)codec, x->changed |= G_VIDEO | G_STREAMS;
    char v[24];
    size_t n;
    const char *res = xml_section(x->req, "Resolution", &n);
    if (res && idx == 0) {
        char *s = strndup(res, n);
        char a[12] = "", b[12] = "";
        xml_get(s, "Width", a, sizeof a);
        xml_get(s, "Height", b, sizeof b);
        free(s);
        int fs = fsize_find(atoi(a), atoi(b));
        if (fs < 0 || !fsize_allowed(plat_cam_caps()->pid, fs) || (codec == VC_H264 && !fsize_h264_ok(fs))) {
            fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Resolution not supported");
            return;
        }
        if (codec == VC_H264 && !fsize_h264_good(fs)) {  // регістратор просить розмір, на якому кодер плати дає менше 5 кадр/с — беремо найближчий придатний
            int g = fsize_h264_good_for(fs);
            LOGW(TAG, "%s: H.264 %dx%d дає менше 5 кадр/с — ставлю %dx%d", x->r->peer, FSIZES[fs].w, FSIZES[fs].h, FSIZES[g].w, FSIZES[g].h);
            fs = g;
        }
        if (fs != x->c.fsize) x->c.fsize = (uint8_t)fs, x->changed |= G_VIDEO;
    }
    if (codec == VC_H264) {
        if (xml_get(x->req, "Quality", v, sizeof v)) {
            int q = pct_to_qp(atof(v));
            if (q != x->c.h264_q) x->c.h264_q = (uint8_t)q, x->changed |= 0x100;
        }
        if (xml_get(x->req, "BitrateLimit", v, sizeof v)) {
            int b = atoi(v);
            if (b < 0) b = 0;
            if (b > 8000) b = 8000;
            if (b != x->c.h264_kbps) x->c.h264_kbps = (uint16_t)b, x->changed |= 0x100;
        }
    }
    if (codec == VC_H264 && xml_get(x->req, "GovLength", v, sizeof v)) {
        int fps = x->c.fps ? x->c.fps : 1, g = (atoi(v) + fps / 2) / fps;
        if (g < 1) g = 1;
        if (g > 10) g = 10;
        if (g != x->c.gop) x->c.gop = (uint8_t)g, x->changed |= 0x100;
    }
    if (codec == VC_JPEG && xml_get(x->req, "Quality", v, sizeof v) && idx == 0) {
        int q = pct_to_q(atof(v));
        if (q < 4) q = 4;
        if (q != x->c.quality) x->c.quality = (uint8_t)q, x->changed |= G_VIDEO;
    }
    if (xml_get(x->req, "FrameRateLimit", v, sizeof v)) {
        int f = atoi(v);
        if (f < 1) f = 1;
        if (f > 30) f = 30;
        if (idx == 0 && f != x->c.fps) x->c.fps = (uint8_t)f, x->changed |= G_VIDEO;
        if (idx == 1 && f != x->c.sub_fps) x->c.sub_fps = (uint8_t)f, x->changed |= 0x100;
    }
    if (xml_get(x->req, "ForcePersistence", v, sizeof v)) x->persist = !strcmp(v, "true") || !strcmp(v, "1");
    sb_add(x->b, "<trt:SetVideoEncoderConfigurationResponse/>");
}

static void a_GetStreamUri(ctx_t *x) {
    bool f;
    int i = profile_idx(x, "ProfileToken", &f);
    if (i < 0) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:NoProfile", "Profile not found");
        return;
    }
    char ru[96];
    if (x->c.codec == VC_JPEG && !via_bridge(x) && rtsp_relay_uri(x->r->peer, x->r->local_ip, ru, sizeof ru)) {  // регістратор без MJPEG — прямо на ретранслятор
        sb_printf(x->b,
                  "<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>%s</tt:Uri><tt:InvalidAfterConnect>false</tt:InvalidAfterConnect>"
                  "<tt:InvalidAfterReboot>false</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></trt:MediaUri>"
                  "</trt:GetStreamUriResponse>",
                  ru);
        LOGI(TAG, "%s: адреса потоку %s (H.264 + звук з моста)", x->r->peer, ru);
        return;
    }
    if (relay_mode(x)) {  // обидва профілі — той самий потік ретранслятора (H.264 + звук G.711)
        // адреса — самої камери: Synology однаково бере лише порт і шлях; камера перенаправляє /cam на ретранслятор
        sb_printf(x->b, "<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>rtsp://%s:%u", x->r->local_ip, x->c.rtsp_port);
        sb_add(x->b, "/cam</tt:Uri><tt:InvalidAfterConnect>false</tt:InvalidAfterConnect><tt:InvalidAfterReboot>false"
                     "</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></trt:MediaUri></trt:GetStreamUriResponse>");
        return;
    }
    sb_printf(x->b,
              "<trt:GetStreamUriResponse><trt:MediaUri><tt:Uri>rtsp://%s:%u/stream%d</tt:Uri>"
              "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect><tt:InvalidAfterReboot>false"
              "</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></trt:MediaUri></trt:GetStreamUriResponse>",
              x->r->local_ip, x->c.rtsp_port, i + 1);
}

static void a_GetSnapshotUri(ctx_t *x) {
    sb_printf(x->b,
              "<trt:GetSnapshotUriResponse><trt:MediaUri><tt:Uri>%s/snapshot.jpg</tt:Uri>"
              "<tt:InvalidAfterConnect>false</tt:InvalidAfterConnect><tt:InvalidAfterReboot>false"
              "</tt:InvalidAfterReboot><tt:Timeout>PT0S</tt:Timeout></trt:MediaUri></trt:GetSnapshotUriResponse>",
              x->base);
}

static void a_GetAudioSources(ctx_t *x) {
    sb_add(x->b, "<trt:GetAudioSourcesResponse>");
    if (x->c.audio_on) sb_add(x->b, "<trt:AudioSources token=\"AS_1\"><tt:Channels>1</tt:Channels></trt:AudioSources>");
    sb_add(x->b, "</trt:GetAudioSourcesResponse>");
}

static void a_GetAudioSourceConfigurations(ctx_t *x, bool single) {
    if (single) {
        sb_add(x->b, "<trt:GetAudioSourceConfigurationResponse><trt:Configuration token=\"ASC_1\">");
        xml_asc(x);
        sb_add(x->b, "</trt:Configuration></trt:GetAudioSourceConfigurationResponse>");
        return;
    }
    sb_add(x->b, "<trt:GetAudioSourceConfigurationsResponse>");
    if (x->c.audio_on) {
        sb_add(x->b, "<trt:Configurations token=\"ASC_1\">");
        xml_asc(x);
        sb_add(x->b, "</trt:Configurations>");
    }
    sb_add(x->b, "</trt:GetAudioSourceConfigurationsResponse>");
}

static void a_GetAudioEncoderConfigurations(ctx_t *x, bool single) {
    if (single) {
        sb_add(x->b, "<trt:GetAudioEncoderConfigurationResponse><trt:Configuration token=\"AEC_1\">");
        xml_aec(x);
        sb_add(x->b, "</trt:Configuration></trt:GetAudioEncoderConfigurationResponse>");
        return;
    }
    sb_add(x->b, "<trt:GetAudioEncoderConfigurationsResponse>");
    if (x->c.audio_on) {
        sb_add(x->b, "<trt:Configurations token=\"AEC_1\">");
        xml_aec(x);
        sb_add(x->b, "</trt:Configurations>");
    }
    sb_add(x->b, "</trt:GetAudioEncoderConfigurationsResponse>");
}

static void a_GetAudioEncoderConfigurationOptions(ctx_t *x) {
    sb_add(x->b,
           "<trt:GetAudioEncoderConfigurationOptionsResponse><trt:Options>"
           "<tt:Options><tt:Encoding>G711</tt:Encoding><tt:BitrateList><tt:Items>64</tt:Items></tt:BitrateList>"
           "<tt:SampleRateList><tt:Items>8</tt:Items></tt:SampleRateList></tt:Options>");
    if (acodec_ok(AC_AAC16))  // на платі AAC немає (падає стек задачі мікрофона) — лише G.711
        sb_add(x->b,
               "<tt:Options><tt:Encoding>AAC</tt:Encoding><tt:BitrateList><tt:Items>48</tt:Items><tt:Items>64</tt:Items></tt:BitrateList>"
               "<tt:SampleRateList><tt:Items>16</tt:Items><tt:Items>32</tt:Items></tt:SampleRateList></tt:Options>");
    sb_add(x->b, "</trt:Options></trt:GetAudioEncoderConfigurationOptionsResponse>");
}

static void a_SetAudioEncoderConfiguration(ctx_t *x) {
    char enc[16] = "", sr[8] = "", v[8];
    xml_get(x->req, "Encoding", enc, sizeof enc);
    xml_get(x->req, "SampleRate", sr, sizeof sr);
    int ac = x->c.acodec;
    if (!strcmp(enc, "G711")) ac = (ac == AC_PCMA || ac == AC_PCMU || ac == AC_L16) ? ac : AC_PCMU;
    else if (!strcmp(enc, "AAC")) {
        if (!acodec_ok(AC_AAC16)) {  // на платі AAC немає — запит не виконуємо
            LOGW(TAG, "%s: регістратор просить AAC — на платі немає, лишаю G.711", x->r->peer);
            x->persist = false;
            sb_add(x->b, "<trt:SetAudioEncoderConfigurationResponse/>");
            return;
        }
        ac = atoi(sr) >= 32 ? AC_AAC32 : AC_AAC16;
    }
    else if (enc[0]) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:ConfigModify", "Encoding not supported");
        return;
    }
    if (ac != x->c.acodec) x->c.acodec = (uint8_t)ac, x->changed |= G_AUDIO | G_STREAMS;
    if (xml_get(x->req, "ForcePersistence", v, sizeof v)) x->persist = !strcmp(v, "true") || !strcmp(v, "1");
    sb_add(x->b, "<trt:SetAudioEncoderConfigurationResponse/>");
}

static void a_GetCompatible(ctx_t *x, const char *action) {
    // фіксовані профілі: сумісна рівно одна конфігурація
    sb_printf(x->b, "<trt:%sResponse>", action);
    if (strstr(action, "VideoEncoder")) {
        for (int i = 0; i < 2; i++) {
            sb_printf(x->b, "<trt:Configurations token=\"VEC_%d\">", i + 1);
            xml_vec(x, i);
            sb_add(x->b, "</trt:Configurations>");
        }
    } else if (strstr(action, "VideoSource")) {
        sb_add(x->b, "<trt:Configurations token=\"VSC_1\">");
        xml_vsc(x);
        sb_add(x->b, "</trt:Configurations>");
    } else if (strstr(action, "AudioEncoder") && x->c.audio_on) {
        sb_add(x->b, "<trt:Configurations token=\"AEC_1\">");
        xml_aec(x);
        sb_add(x->b, "</trt:Configurations>");
    } else if (strstr(action, "AudioSource") && x->c.audio_on) {
        sb_add(x->b, "<trt:Configurations token=\"ASC_1\">");
        xml_asc(x);
        sb_add(x->b, "</trt:Configurations>");
    }
    sb_printf(x->b, "</trt:%sResponse>", action);
}

// ---------------------------------------------------------------- Imaging
// Пріоритет експозиції ONVIF ↔ межа підсилення датчика: «LowNoise» — підсилення обмежене (менше шуму вночі, темніше),
// «FrameRate» — майже без обмеження (світліше, більше шуму, експозиція коротша)
static const char *prio_of(const cfg_t *c, const cam_caps_t *k) { return k->gc_max > 0 && c->gainceiling * 10 <= k->gc_max * 6 ? "LowNoise" : "FrameRate"; }

static void a_GetImagingSettings(ctx_t *x) {
    const cam_caps_t *k = plat_cam_caps();
    sb_printf(x->b,
              "<timg:GetImagingSettingsResponse><timg:ImagingSettings><tt:Brightness>%d</tt:Brightness>"
              "<tt:ColorSaturation>%d</tt:ColorSaturation><tt:Contrast>%d</tt:Contrast>"
              "<tt:Exposure><tt:Mode>%s</tt:Mode><tt:Priority>%s</tt:Priority>",
              to_pct(x->c.brightness, k->bri_min, k->bri_max), to_pct(x->c.saturation, k->sat_min, k->sat_max),
              to_pct(x->c.contrast, k->con_min, k->con_max), x->c.aec ? "AUTO" : "MANUAL",
              prio_of(&x->c, k));
    if (!x->c.aec)
        sb_printf(x->b, "<tt:ExposureTime>%d</tt:ExposureTime><tt:Gain>%d</tt:Gain>", x->c.aec_value, x->c.agc_gain);
    sb_printf(x->b,
              "</tt:Exposure><tt:IrCutFilter>%s</tt:IrCutFilter><tt:Sharpness>%d</tt:Sharpness><tt:WhiteBalance>"
              "<tt:Mode>%s</tt:Mode></tt:WhiteBalance></timg:ImagingSettings></timg:GetImagingSettingsResponse>",
              x->c.led_mode == LED_AUTO || (x->c.led_mode == LED_OFF && x->c.night == NIGHT_AUTO) ? "AUTO"
              : x->c.led_mode == LED_ON || x->c.night == NIGHT_ON                                 ? "OFF"
                                                                                                   : "ON",
              to_pct(x->c.sharpness, k->shp_min, k->shp_max), x->c.awb ? "AUTO" : "MANUAL");
}

static void a_GetOptions(ctx_t *x) {
    const cam_caps_t *k = plat_cam_caps();
    sb_printf(x->b,
              "<timg:GetOptionsResponse><timg:ImagingOptions>"
              "<tt:Brightness><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:Brightness>"
              "<tt:ColorSaturation><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:ColorSaturation>"
              "<tt:Contrast><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:Contrast>"
              "<tt:Exposure><tt:Mode>AUTO</tt:Mode><tt:Mode>MANUAL</tt:Mode>"
              "<tt:Priority>LowNoise</tt:Priority><tt:Priority>FrameRate</tt:Priority>"
              "<tt:ExposureTime><tt:Min>0</tt:Min><tt:Max>%u</tt:Max></tt:ExposureTime>"
              "<tt:Gain><tt:Min>0</tt:Min><tt:Max>%u</tt:Max></tt:Gain></tt:Exposure>"
              "<tt:IrCutFilterModes>ON</tt:IrCutFilterModes><tt:IrCutFilterModes>OFF</tt:IrCutFilterModes>"
              "<tt:IrCutFilterModes>AUTO</tt:IrCutFilterModes>"
              "<tt:Sharpness><tt:Min>0</tt:Min><tt:Max>100</tt:Max></tt:Sharpness>"
              "<tt:WhiteBalance><tt:Mode>AUTO</tt:Mode><tt:Mode>MANUAL</tt:Mode></tt:WhiteBalance>"
              "</timg:ImagingOptions></timg:GetOptionsResponse>",
              k->aec_max, k->agc_max);
}

static void a_SetImagingSettings(ctx_t *x) {
    const cam_caps_t *k = plat_cam_caps();
    size_t n;
    const char *sec = xml_section(x->req, "ImagingSettings", &n);
    if (!sec) {
        fault(x, 400, "Sender", "ter:InvalidArgVal", "ter:SettingsInvalid", "No settings");
        return;
    }
    char *s = strndup(sec, n);
    char v[24];
    cfg_t *c = &x->c;
#define SETP(name, field, mn, mx)                                  \
    if (xml_get(s, name, v, sizeof v)) {                           \
        int nv = from_pct(atof(v), mn, mx);                        \
        if (nv != c->field) c->field = (int8_t)nv, x->changed |= G_IMAGE; \
    }
    SETP("Brightness", brightness, k->bri_min, k->bri_max);
    SETP("ColorSaturation", saturation, k->sat_min, k->sat_max);
    SETP("Contrast", contrast, k->con_min, k->con_max);
    SETP("Sharpness", sharpness, k->shp_min, k->shp_max);
#undef SETP
    size_t en;
    const char *ex = xml_section(s, "Exposure", &en);
    if (ex) {
        char *e = strndup(ex, en);
        if (xml_get(e, "Mode", v, sizeof v)) {
            bool aut = !strcmp(v, "AUTO");
            if (aut != c->aec || aut != c->agc) c->aec = c->agc = aut, x->changed |= G_IMAGE;
        }
        if (xml_get(e, "Priority", v, sizeof v)) {
            int gc = !strcmp(v, "LowNoise") ? k->gc_max / 4 : k->gc_max;
            if (k->gc_max > 0 && gc != c->gainceiling && (!strcmp(v, "LowNoise") || !strcmp(v, "FrameRate")))
                c->gainceiling = (uint16_t)gc, x->changed |= G_IMAGE;
        }
        if (xml_get(e, "ExposureTime", v, sizeof v)) {
            long t = atol(v);
            if (t < 0) t = 0;
            if (t > k->aec_max) t = k->aec_max;
            c->aec_value = (uint16_t)t, x->changed |= G_IMAGE;
        }
        if (xml_get(e, "Gain", v, sizeof v)) {
            long g = atol(v);
            if (g < 0) g = 0;
            if (g > k->agc_max) g = k->agc_max;
            c->agc_gain = (uint8_t)g, x->changed |= G_IMAGE;
        }
        free(e);
    }
    // День/ніч регістратора (IrCutFilter) керує підсвіткою і нічним режимом разом:
    // ON — день (підсвітка вимк., кольорове), OFF — ніч (підсвітка ввімк., чорно-біле), AUTO — обидва «Авто»
    if (xml_get(s, "IrCutFilter", v, sizeof v)) {
        int m = !strcmp(v, "AUTO") ? LED_AUTO : !strcmp(v, "OFF") ? LED_ON : LED_OFF;
        int n = m == LED_AUTO ? NIGHT_AUTO : m == LED_ON ? NIGHT_ON : NIGHT_OFF;
        if (m != c->led_mode) c->led_mode = (uint8_t)m, x->changed |= G_LED;
        if (n != c->night) c->night = (uint8_t)n, x->changed |= G_LED;
    }
    size_t wn;
    const char *wb = xml_section(s, "WhiteBalance", &wn);
    if (wb) {
        char *w = strndup(wb, wn);
        if (xml_get(w, "Mode", v, sizeof v)) {
            bool aut = !strcmp(v, "AUTO");
            if (aut != c->awb) c->awb = aut, x->changed |= G_IMAGE;
        }
        free(w);
    }
    free(s);
    if (xml_get(x->req, "ForcePersistence", v, sizeof v)) x->persist = !strcmp(v, "true") || !strcmp(v, "1");
    sb_add(x->b, "<timg:SetImagingSettingsResponse/>");
}


// ---------------------------------------------------------------- події (ONVIF Events, PullPoint)
// Теми: tns1:VideoSource/MotionAlarm (State) — Axis і Synology; tns1:RuleEngine/CellMotionDetector/Motion (IsMotion) —
// Hikvision/Dahua. Обидві надсилаємо разом: регістратор бере ту, яку знає. Передплат — до 3, кожна живе 60 с після
// останнього запиту (Renew або PullMessages продовжують).
#define NSUB 3
typedef struct {
    bool used;
    uint32_t last_seq;  // остання передана подія
    bool init;          // потрібно надіслати поточний стан (PropertyOperation=Initialized)
    int64_t until_us;
    int id;
} sub_t;
static sub_t s_sub[NSUB];
static pthread_mutex_t s_sub_mx = PTHREAD_MUTEX_INITIALIZER;
static int s_sub_next = 1;

static void iso_utc(char *o, size_t n, time_t t) {
    struct tm u;
    gmtime_r(&t, &u);
    snprintf(o, n, "%04d-%02d-%02dT%02d:%02d:%02dZ", u.tm_year + 1900, u.tm_mon + 1, u.tm_mday, u.tm_hour, u.tm_min,
             u.tm_sec);
}

static int sub_id_from_path(const char *p) {
    const char *q = strstr(p, "subscription_");
    return q ? atoi(q + 13) : 0;
}

static sub_t *sub_find(int id) {  // викликати під s_sub_mx
    for (int i = 0; i < NSUB; i++)
        if (s_sub[i].used && s_sub[i].id == id) return &s_sub[i];
    return NULL;
}

static void a_GetEventProperties(ctx_t *x) {
    sb_add(x->b,
           "<tev:GetEventPropertiesResponse><tev:TopicNamespaceLocation>http://www.onvif.org/onvif/ver10/topics/topicns.xml"
           "</tev:TopicNamespaceLocation><wsnt:FixedTopicSet>true</wsnt:FixedTopicSet><wstop:TopicSet>"
           "<tns1:VideoSource wstop:topic=\"true\"><tns1:MotionAlarm wstop:topic=\"true\">"
           "<tt:MessageDescription IsProperty=\"true\"><tt:Source><tt:SimpleItemDescription Name=\"Source\" "
           "Type=\"tt:ReferenceToken\"/></tt:Source><tt:Data><tt:SimpleItemDescription Name=\"State\" "
           "Type=\"xsd:boolean\"/></tt:Data></tt:MessageDescription></tns1:MotionAlarm></tns1:VideoSource>"
           "<tns1:RuleEngine wstop:topic=\"true\"><tns1:CellMotionDetector wstop:topic=\"true\"><tns1:Motion "
           "wstop:topic=\"true\"><tt:MessageDescription IsProperty=\"true\"><tt:Source><tt:SimpleItemDescription "
           "Name=\"VideoSourceConfigurationToken\" Type=\"tt:ReferenceToken\"/><tt:SimpleItemDescription "
           "Name=\"VideoAnalyticsConfigurationToken\" Type=\"tt:ReferenceToken\"/><tt:SimpleItemDescription "
           "Name=\"Rule\" Type=\"xsd:string\"/></tt:Source><tt:Data><tt:SimpleItemDescription Name=\"IsMotion\" "
           "Type=\"xsd:boolean\"/></tt:Data></tt:MessageDescription></tns1:Motion></tns1:CellMotionDetector>"
           "</tns1:RuleEngine></wstop:TopicSet>"
           "<wsnt:TopicExpressionDialect>http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet"
           "</wsnt:TopicExpressionDialect><wsnt:TopicExpressionDialect>"
           "http://docs.oasis-open.org/wsn/t-1/TopicExpression/Concrete</wsnt:TopicExpressionDialect>"
           "<tev:MessageContentFilterDialect>http://www.onvif.org/ver10/tev/messageContentFilter/ItemFilter"
           "</tev:MessageContentFilterDialect><tev:MessageContentSchemaLocation>"
           "http://www.onvif.org/onvif/ver10/schema/onvif.xsd</tev:MessageContentSchemaLocation>"
           "</tev:GetEventPropertiesResponse>");
}

// Нова підписка (спільний пул для PullPoint і Subscribe); повертає номер і термін у *ttl_out
static int sub_new(ctx_t *x, int *ttl_out) {
    char v[40] = "";
    int ttl = 60;
    if (xml_get(x->req, "InitialTerminationTime", v, sizeof v)) {
        const char *q = strstr(v, "PT");
        if (q) {
            int n = atoi(q + 2);
            const char *u = q + 2;
            while (*u >= '0' && *u <= '9') u++;
            ttl = *u == 'M' ? n * 60 : *u == 'H' ? n * 3600 : n;
        }
    }
    if (ttl < 10) ttl = 10;
    if (ttl > 3600) ttl = 3600;
    int64_t now = plat_mono_us();
    pthread_mutex_lock(&s_sub_mx);
    int slot = -1;
    for (int i = 0; i < NSUB; i++)
        if (!s_sub[i].used || s_sub[i].until_us < now) {
            slot = i;
            break;
        }
    if (slot < 0) {  // усі зайняті — витісняємо найстарішу (регістратор після перезапуску не встигає відписатись)
        slot = 0;
        for (int i = 1; i < NSUB; i++)
            if (s_sub[i].until_us < s_sub[slot].until_us) slot = i;
    }
    sub_t *s = &s_sub[slot];
    memset(s, 0, sizeof *s);
    s->used = true;
    s->id = s_sub_next++;
    s->init = true;
    s->last_seq = motion_event_seq();
    s->until_us = now + (int64_t)ttl * 1000000LL;
    int id = s->id;
    pthread_mutex_unlock(&s_sub_mx);
    *ttl_out = ttl;
    return id;
}

static void a_CreatePullPointSubscription(ctx_t *x) {
    int ttl;
    int id = sub_new(x, &ttl);
    char t0[24], t1[24];
    time_t tt = time(NULL);
    iso_utc(t0, sizeof t0, tt);
    iso_utc(t1, sizeof t1, tt + ttl);
    sb_printf(x->b,
              "<tev:CreatePullPointSubscriptionResponse><tev:SubscriptionReference><wsa:Address>%s/onvif/subscription_%d"
              "</wsa:Address></tev:SubscriptionReference><wsnt:CurrentTime>%s</wsnt:CurrentTime>"
              "<wsnt:TerminationTime>%s</wsnt:TerminationTime></tev:CreatePullPointSubscriptionResponse>",
              x->base, id, t0, t1);
    LOGI(TAG, "%s: підписка на події №%d (термін %d с)", x->r->peer, id, ttl);
}

// WS-BaseNotification Subscribe (Hikvision NVR). Без неї Hikvision повторював Subscribe ~1,3 раза на секунду (443 за 5 хв,
// 18.12.2026) — кожен запит займав потік HTTP і ефір. Підписку приймаємо; події надсилає лише PullPoint (рух у камері
// вимкнено), тож регістратор просто тримає підписку (Renew/Unsubscribe — ті самі, що для PullPoint).
static void a_Subscribe(ctx_t *x) {
    int ttl;
    int id = sub_new(x, &ttl);
    char t0[24], t1[24];
    time_t tt = time(NULL);
    iso_utc(t0, sizeof t0, tt);
    iso_utc(t1, sizeof t1, tt + ttl);
    sb_printf(x->b,
              "<wsnt:SubscribeResponse><wsnt:SubscriptionReference><wsa:Address>%s/onvif/subscription_%d</wsa:Address>"
              "</wsnt:SubscriptionReference><wsnt:CurrentTime>%s</wsnt:CurrentTime><wsnt:TerminationTime>%s"
              "</wsnt:TerminationTime></wsnt:SubscribeResponse>",
              x->base, id, t0, t1);
    LOGI(TAG, "%s: підписка Subscribe №%d (термін %d с)", x->r->peer, id, ttl);
}

static void ev_msg(sbuf_t *b, const char *topic, const char *op, time_t utc, bool st, bool rule) {
    char t[24];
    iso_utc(t, sizeof t, utc);
    sb_printf(b, "<wsnt:NotificationMessage><wsnt:Topic Dialect=\"http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet\">%s"
                 "</wsnt:Topic><wsnt:Message><tt:Message UtcTime=\"%s\" PropertyOperation=\"%s\"><tt:Source>",
              topic, t, op);
    if (rule)
        sb_add(b, "<tt:SimpleItem Name=\"VideoSourceConfigurationToken\" Value=\"VSC_1\"/>"
                  "<tt:SimpleItem Name=\"VideoAnalyticsConfigurationToken\" Value=\"VAC_1\"/>"
                  "<tt:SimpleItem Name=\"Rule\" Value=\"MyMotionDetectorRule\"/>");
    else
        sb_add(b, "<tt:SimpleItem Name=\"Source\" Value=\"VS_1\"/>");
    sb_printf(b, "</tt:Source><tt:Data><tt:SimpleItem Name=\"%s\" Value=\"%s\"/></tt:Data></tt:Message></wsnt:Message>"
                 "</wsnt:NotificationMessage>",
              rule ? "IsMotion" : "State", st ? "true" : "false");
}

static void a_PullMessages(ctx_t *x) {
    int id = sub_id_from_path(x->r->path);
    char v[24] = "PT1S";
    xml_get(x->req, "Timeout", v, sizeof v);
    int wait = 1;
    const char *q = strstr(v, "PT");
    if (q) {
        wait = atoi(q + 2);
        const char *u = q + 2;
        while (*u >= '0' && *u <= '9') u++;
        if (*u == 'M') wait *= 60;
    }
    if (wait < 0) wait = 0;
    if (wait > 3) wait = 3;  // слот HTTP дорогий: довге очікування віддаємо порожнім — регістратор спитає знову
    int limit = 20;
    if (xml_get(x->req, "MessageLimit", v, sizeof v)) limit = atoi(v);
    if (limit < 1) limit = 1;
    if (limit > 20) limit = 20;
    int64_t t_end = plat_mono_us() + (int64_t)wait * 1000000LL;
    motion_ev_t ev[10];
    int n = 0;
    bool init = false;
    for (;;) {
        pthread_mutex_lock(&s_sub_mx);
        sub_t *s = sub_find(id);
        if (!s || s->until_us < plat_mono_us()) {
            pthread_mutex_unlock(&s_sub_mx);
            fault(x, 400, "Sender", "wsrf-bf:ResourceUnknownFault", NULL, "Subscription not found or expired");
            return;
        }
        init = s->init;
        n = motion_events(s->last_seq, ev, limit > 10 ? 10 : limit);
        if (init || n > 0 || plat_mono_us() >= t_end) {
            if (n > 0) s->last_seq = ev[n - 1].seq;
            s->init = false;
            s->until_us = plat_mono_us() + 60000000LL;
            pthread_mutex_unlock(&s_sub_mx);
            break;
        }
        pthread_mutex_unlock(&s_sub_mx);
        plat_sleep_ms(100);
    }
    char t0[24], t1[24];
    time_t tt = time(NULL);
    iso_utc(t0, sizeof t0, tt);
    iso_utc(t1, sizeof t1, tt + 60);
    sb_printf(x->b, "<tev:PullMessagesResponse><tev:CurrentTime>%s</tev:CurrentTime><tev:TerminationTime>%s</tev:TerminationTime>", t0, t1);
    if (init) {  // поточний стан — те, що за стандартом надсилається на початку підписки для «властивостей»
        bool a = motion_active();
        ev_msg(x->b, "tns1:VideoSource/MotionAlarm", "Initialized", tt, a, false);
        ev_msg(x->b, "tns1:RuleEngine/CellMotionDetector/Motion", "Initialized", tt, a, true);
    }
    for (int i = 0; i < n; i++) {
        ev_msg(x->b, "tns1:VideoSource/MotionAlarm", "Changed", ev[i].utc, ev[i].active, false);
        ev_msg(x->b, "tns1:RuleEngine/CellMotionDetector/Motion", "Changed", ev[i].utc, ev[i].active, true);
    }
    sb_add(x->b, "</tev:PullMessagesResponse>");
}

static void a_Renew(ctx_t *x) {
    int id = sub_id_from_path(x->r->path);
    pthread_mutex_lock(&s_sub_mx);
    sub_t *s = sub_find(id);
    if (!s || s->until_us < plat_mono_us()) {
        pthread_mutex_unlock(&s_sub_mx);
        fault(x, 400, "Sender", "wsrf-bf:ResourceUnknownFault", NULL, "Subscription not found or expired");
        return;
    }
    s->until_us = plat_mono_us() + 60000000LL;
    pthread_mutex_unlock(&s_sub_mx);
    char t0[24], t1[24];
    time_t tt = time(NULL);
    iso_utc(t0, sizeof t0, tt);
    iso_utc(t1, sizeof t1, tt + 60);
    sb_printf(x->b, "<wsnt:RenewResponse><wsnt:TerminationTime>%s</wsnt:TerminationTime><wsnt:CurrentTime>%s</wsnt:CurrentTime>"
                    "</wsnt:RenewResponse>", t1, t0);
}

static void a_Unsubscribe(ctx_t *x) {
    int id = sub_id_from_path(x->r->path);
    pthread_mutex_lock(&s_sub_mx);
    sub_t *s = sub_find(id);
    if (s) s->used = false;
    pthread_mutex_unlock(&s_sub_mx);
    sb_add(x->b, "<wsnt:UnsubscribeResponse/>");
}

static void a_SetSynchronizationPoint(ctx_t *x) {
    int id = sub_id_from_path(x->r->path);
    pthread_mutex_lock(&s_sub_mx);
    sub_t *s = id ? sub_find(id) : NULL;
    if (s) s->init = true;
    pthread_mutex_unlock(&s_sub_mx);
    sb_add(x->b, "<tev:SetSynchronizationPointResponse/>");
}


// Що саме змінив регістратор — одним рядком для журналу («якість 13→20, кадр/с 20→10»): видно, хто і коли переписав налаштування.
static void diff_note(const cfg_t *a, const cfg_t *b, char *o, size_t n) {
    size_t l = 0;
    o[0] = 0;
#define NOTE(...)                                                  \
    do {                                                           \
        if (l < n) l += (size_t)snprintf(o + l, n - l, __VA_ARGS__); \
    } while (0)
#define D(lbl, f)                                                                  \
    if (a->f != b->f) NOTE("%s%s %d→%d", l ? ", " : "", lbl, (int)a->f, (int)b->f)
    if (a->codec != b->codec) NOTE("кодек %s→%s", a->codec == VC_H264 ? "H.264" : "MJPEG", b->codec == VC_H264 ? "H.264" : "MJPEG");
    if (a->fsize != b->fsize && a->fsize < FSIZE_COUNT && b->fsize < FSIZE_COUNT)
        NOTE("%sроздільність %dx%d→%dx%d", l ? ", " : "", FSIZES[a->fsize].w, FSIZES[a->fsize].h, FSIZES[b->fsize].w, FSIZES[b->fsize].h);
    D("якість", quality);
    D("кадр/с", fps);
    D("кадр/с підпотоку", sub_fps);
    D("якість H.264", h264_q);
    D("межа кбіт/с", h264_kbps);
    D("повний кадр кожні", gop);
    D("яскравість", brightness);
    D("контраст", contrast);
    D("насиченість", saturation);
    D("різкість", sharpness);
    D("автоекспозиція", aec);
    D("автобаланс білого", awb);
    D("нічний режим", night);
    D("підсвітка", led_mode);
    D("звук", acodec);
#undef D
#undef NOTE
}

// ---------------------------------------------------------------- диспетчер
static bool pre_auth(const char *a) {
    static const char *const L[] = {"GetSystemDateAndTime", "GetCapabilities", "GetServices",
                                    "GetServiceCapabilities", "GetWsdlUrl", "GetEndpointReference", NULL};
    for (int i = 0; L[i]; i++)
        if (!strcmp(a, L[i])) return true;
    return false;
}

static bool dispatch(ctx_t *x, const char *a) {
#define IS(n) (!strcmp(a, n))
    // Device
    if (IS("GetSystemDateAndTime")) a_GetSystemDateAndTime(x);
    else if (IS("SetSystemDateAndTime")) a_SetSystemDateAndTime(x);
    else if (IS("GetCapabilities")) a_GetCapabilities(x);
    else if (IS("GetServices")) a_GetServices(x);
    else if (IS("GetServiceCapabilities")) a_GetServiceCapabilities(x);
    // Events
    else if (IS("GetEventProperties")) a_GetEventProperties(x);
    else if (IS("CreatePullPointSubscription")) a_CreatePullPointSubscription(x);
    else if (IS("PullMessages")) a_PullMessages(x);
    else if (IS("Subscribe")) a_Subscribe(x);
    else if (IS("Renew")) a_Renew(x);
    else if (IS("Unsubscribe")) a_Unsubscribe(x);
    else if (IS("SetSynchronizationPoint")) a_SetSynchronizationPoint(x);
    else if (IS("GetDeviceInformation")) a_GetDeviceInformation(x);
    else if (IS("GetScopes")) a_GetScopes(x);
    else if (IS("SetScopes")) a_SetScopes(x, "SetScopesResponse");
    else if (IS("AddScopes")) a_SetScopes(x, "AddScopesResponse");
    else if (IS("GetHostname")) a_GetHostname(x);
    else if (IS("SetHostname")) a_SetHostname(x);
    else if (IS("GetNetworkInterfaces")) a_GetNetworkInterfaces(x);
    else if (IS("GetDNS")) a_GetDNS(x);
    else if (IS("GetNTP")) a_GetNTP(x);
    else if (IS("SetNTP")) a_SetNTP(x);
    else if (IS("GetNetworkProtocols")) a_GetNetworkProtocols(x);
    else if (IS("GetNetworkDefaultGateway")) a_GetNetworkDefaultGateway(x);
    else if (IS("GetDiscoveryMode"))
        sb_add(x->b, "<tds:GetDiscoveryModeResponse><tds:DiscoveryMode>Discoverable</tds:DiscoveryMode>"
                     "</tds:GetDiscoveryModeResponse>");
    else if (IS("GetUsers")) {
        sb_add(x->b, "<tds:GetUsersResponse><tds:User><tt:Username>");
        sb_xml(x->b, x->c.admin_user);
        sb_add(x->b, "</tt:Username><tt:UserLevel>Administrator</tt:UserLevel></tds:User></tds:GetUsersResponse>");
    } else if (IS("GetWsdlUrl"))
        sb_add(x->b, "<tds:GetWsdlUrlResponse><tds:WsdlUrl>http://www.onvif.org/Documents/Specifications.aspx"
                     "</tds:WsdlUrl></tds:GetWsdlUrlResponse>");
    else if (IS("GetEndpointReference")) {
        char u[40];
        dev_uuid(u);
        sb_printf(x->b, "<tds:GetEndpointReferenceResponse><tds:GUID>%s</tds:GUID></tds:GetEndpointReferenceResponse>",
                  u);
    } else if (IS("GetRelayOutputs")) sb_add(x->b, "<tds:GetRelayOutputsResponse/>");
    else if (IS("GetZeroConfiguration"))
        sb_add(x->b, "<tds:GetZeroConfigurationResponse><tds:ZeroConfiguration><tt:InterfaceToken>wlan0"
                     "</tt:InterfaceToken><tt:Enabled>false</tt:Enabled></tds:ZeroConfiguration>"
                     "</tds:GetZeroConfigurationResponse>");
    else if (IS("SystemReboot")) {
        sb_add(x->b, "<tds:SystemRebootResponse><tds:Message>Rebooting in 2 seconds</tds:Message>"
                     "</tds:SystemRebootResponse>");
        if (may_control(x)) {
            LOGI(TAG, "%s: перезавантаження за командою регістратора", x->r->peer);
            plat_reboot(2000);
        } else {
            LOGW(TAG, "%s: регістратор просить перезавантаження — не в списку тих, хто керує камерою, не виконую", x->r->peer);
        }
    }
    // Media
    else if (IS("GetProfiles")) a_GetProfiles(x);
    else if (IS("GetProfile")) a_GetProfile(x);
    else if (IS("CreateProfile")) a_CreateProfile(x);
    else if (IS("DeleteProfile")) a_DeleteProfile(x);
    else if (IS("AddVideoEncoderConfiguration")) a_AddVideoEncoderCfg(x);
    else if (IS("GetVideoSources")) a_GetVideoSources(x);
    else if (IS("GetVideoSourceConfigurations")) a_GetVideoSourceConfigurations(x, false);
    else if (IS("GetVideoSourceConfiguration")) a_GetVideoSourceConfigurations(x, true);
    else if (IS("GetVideoSourceConfigurationOptions")) a_GetVideoSourceConfigurationOptions(x);
    else if (IS("SetVideoSourceConfiguration")) a_SetVideoSourceConfiguration(x);
    else if (IS("SetVideoSourceConfiguration")) sb_add(x->b, "<trt:SetVideoSourceConfigurationResponse/>");
    else if (IS("GetVideoEncoderConfigurations")) a_GetVideoEncoderConfigurations(x);
    else if (IS("GetVideoEncoderConfiguration")) a_GetVideoEncoderConfiguration(x);
    else if (IS("GetVideoEncoderConfigurationOptions")) a_GetVideoEncoderConfigurationOptions(x);
    else if (IS("SetVideoEncoderConfiguration")) a_SetVideoEncoderConfiguration(x);
    else if (IS("GetGuaranteedNumberOfVideoEncoderInstances"))
        sb_add(x->b, "<trt:GetGuaranteedNumberOfVideoEncoderInstancesResponse><trt:TotalNumber>2</trt:TotalNumber>"
                     "<trt:JPEG>2</trt:JPEG><trt:H264>2</trt:H264></trt:GetGuaranteedNumberOfVideoEncoderInstancesResponse>");
    else if (IS("GetStreamUri")) a_GetStreamUri(x);
    else if (IS("GetSnapshotUri")) a_GetSnapshotUri(x);
    else if (IS("StartMulticastStreaming") || IS("StopMulticastStreaming"))
        fault(x, 500, "Receiver", "ter:ActionNotSupported", NULL, "Multicast not supported");
    else if (IS("SetSynchronizationPoint")) sb_add(x->b, "<trt:SetSynchronizationPointResponse/>");
    else if (IS("GetAudioSources")) a_GetAudioSources(x);
    else if (IS("GetAudioSourceConfigurations")) a_GetAudioSourceConfigurations(x, false);
    else if (IS("GetAudioSourceConfiguration")) a_GetAudioSourceConfigurations(x, true);
    else if (IS("GetAudioSourceConfigurationOptions"))
        sb_add(x->b, "<trt:GetAudioSourceConfigurationOptionsResponse><trt:Options><tt:InputTokensAvailable>AS_1"
                     "</tt:InputTokensAvailable></trt:Options></trt:GetAudioSourceConfigurationOptionsResponse>");
    else if (IS("GetAudioEncoderConfigurations")) a_GetAudioEncoderConfigurations(x, false);
    else if (IS("GetAudioEncoderConfiguration")) a_GetAudioEncoderConfigurations(x, true);
    else if (IS("GetAudioEncoderConfigurationOptions")) a_GetAudioEncoderConfigurationOptions(x);
    else if (IS("SetAudioEncoderConfiguration")) a_SetAudioEncoderConfiguration(x);
    else if (IS("GetCompatibleVideoEncoderConfigurations") || IS("GetCompatibleVideoSourceConfigurations") ||
             IS("GetCompatibleAudioEncoderConfigurations") || IS("GetCompatibleAudioSourceConfigurations"))
        a_GetCompatible(x, a);
    else if (!strncmp(a, "Add", 3) && strstr(a, "Configuration")) sb_printf(x->b, "<trt:%sResponse/>", a);
    else if (!strncmp(a, "Remove", 6) && strstr(a, "Configuration")) sb_printf(x->b, "<trt:%sResponse/>", a);
    else if (IS("GetOSDs")) sb_add(x->b, "<trt:GetOSDsResponse/>");
    else if (IS("GetMetadataConfigurations")) sb_add(x->b, "<trt:GetMetadataConfigurationsResponse/>");
    else if (IS("GetVideoAnalyticsConfigurations")) sb_add(x->b, "<trt:GetVideoAnalyticsConfigurationsResponse/>");
    else if (IS("GetAudioOutputs")) sb_add(x->b, "<trt:GetAudioOutputsResponse/>");
    else if (IS("GetAudioOutputConfigurations")) sb_add(x->b, "<trt:GetAudioOutputConfigurationsResponse/>");
    else if (IS("GetAudioDecoderConfigurations")) sb_add(x->b, "<trt:GetAudioDecoderConfigurationsResponse/>");
    // Imaging
    else if (IS("GetImagingSettings")) a_GetImagingSettings(x);
    else if (IS("SetImagingSettings")) a_SetImagingSettings(x);
    else if (IS("GetOptions")) a_GetOptions(x);
    else if (IS("GetMoveOptions")) sb_add(x->b, "<timg:GetMoveOptionsResponse><timg:MoveOptions/></timg:GetMoveOptionsResponse>");
    else if (IS("GetStatus")) sb_add(x->b, "<timg:GetStatusResponse><timg:Status/></timg:GetStatusResponse>");
    else if (IS("Stop")) sb_add(x->b, "<timg:StopResponse/>");
    else return false;
#undef IS
    return true;
}

// ---------------------------------------------------------------- журнал викликів (діагностика «що саме просить регістратор»)
typedef struct {
    char act[44];
    char ip[16];
    uint32_t n, bad;
    int64_t first_us, last_us;
    uint8_t last;  // 0 — гаразд, 1 — просить пароль, 2 — помилка/не підтримується
} trace_t;
#define NTRACE 64
static trace_t *s_trace;
static pthread_mutex_t s_trace_mx = PTHREAD_MUTEX_INITIALIZER;

static void trace_note(const char *act, const char *ip, int res) {
    pthread_mutex_lock(&s_trace_mx);
    if (!s_trace) {
        s_trace = plat_psram_alloc(sizeof(trace_t) * NTRACE);
        if (s_trace) memset(s_trace, 0, sizeof(trace_t) * NTRACE);
    }
    if (s_trace) {
        trace_t *t = NULL;
        for (int i = 0; i < NTRACE; i++) {
            if (!s_trace[i].act[0]) {
                t = &s_trace[i];
                str_copy(t->act, sizeof t->act, act);
                t->first_us = plat_mono_us();
                break;
            }
            if (!strcmp(s_trace[i].act, act)) {
                t = &s_trace[i];
                break;
            }
        }
        if (t) {
            t->n++;
            if (res) t->bad++;
            t->last = (uint8_t)res;
            t->last_us = plat_mono_us();
            str_copy(t->ip, sizeof t->ip, ip);
        }
    }
    pthread_mutex_unlock(&s_trace_mx);
}

// [["GetProfiles","192.168.1.50",виклики,з_них_невдалих,перший_с,останній_с,останній_результат],…] — час у секундах від запуску плати
int onvif_trace_json(char *out, size_t cap) {
    size_t n = 0;
    n += (size_t)snprintf(out + n, cap - n, "{\"up\":%u,\"calls\":[", (unsigned)(plat_mono_us() / 1000000));
    pthread_mutex_lock(&s_trace_mx);
    bool first = true;
    for (int i = 0; s_trace && i < NTRACE && s_trace[i].act[0] && n + 140 < cap; i++) {
        trace_t *t = &s_trace[i];
        n += (size_t)snprintf(out + n, cap - n, "%s[\"%s\",\"%s\",%u,%u,%u,%u,%u]", first ? "" : ",", t->act, t->ip, (unsigned)t->n,
                              (unsigned)t->bad, (unsigned)(t->first_us / 1000000), (unsigned)(t->last_us / 1000000), t->last);
        first = false;
    }
    pthread_mutex_unlock(&s_trace_mx);
    n += (size_t)snprintf(out + n, cap - n, "]}");
    return (int)n;
}

void onvif_handle(http_req_t *r) {
    if (strcmp(r->method, "POST")) {
        http_send_str(r, 405, NULL, "ONVIF: POST only");
        return;
    }
    if (http_read_body(r, 32768)) {
        http_send_str(r, 413, NULL, "too large");
        return;
    }
    char action[80] = "";
    if (!xml_body_action(r->body, action, sizeof action)) {
        send_fault(r, 400, "Sender", "ter:InvalidArgs", NULL, "Bad SOAP request", NULL);
        return;
    }
    if (!pre_auth(action)) {
        bool present = false;
        bool ok = auth_check_wsse(r->body, &present);
        if (!present) {
            bool stale;
            ok = auth_check_header(r->authz, "POST", &stale);
        }
        if (!ok) {
            if (present || r->authz[0]) {
                LOGW(TAG, "%s: відмовлено у %s (невірні облікові дані)", r->peer, action);
                auth_fail_delay();
            } else {
                // без пароля — звичайний перший крок програм; у журнал раз на хвилину, щоб було видно, хто стукає
                static int64_t last;
                int64_t now = plat_mono_us();
                if (now - last > 60000000LL) {
                    last = now;
                    LOGI(TAG, "%s: %s без пароля — попросив пароль (якщо програма далі не прийде з паролем, "
                              "перевірте користувача й пароль у ній)", r->peer, action);
                }
            }
            char ch[400];
            auth_challenge(ch, sizeof ch, false);
            trace_note(action, r->peer, 1);
            send_fault(r, present ? 400 : 401, "Sender", "ter:NotAuthorized", NULL, "Sender not Authorized",
                       present ? NULL : ch);
            return;
        }
    }
    // Контекст і знімок налаштувань (разом ~2,4 КБ) — у PSRAM, не на стеку потоку з'єднання: 18.12.2026 саме запит ONVIF
    // (PullMessages від Synology) з'їдав 6,8 КБ із 8 КБ стека, а при 7 КБ стек переповнився і камера перезапустилась
    struct octx {
        ctx_t x;
        cfg_t before;
        char note[200];
    } *o = plat_psram_alloc(sizeof(struct octx));
    if (!o) {
        send_fault(r, 500, "Receiver", "ter:Action", NULL, "Out of memory", NULL);
        return;
    }
    memset(o, 0, sizeof *o);
    ctx_t *X = &o->x;
    sbuf_t b;
    sb_init(&b, 4096);
    X->r = r;
    X->req = r->body;
    X->b = &b;
    X->persist = true;
    cfg_lock();
    X->c = g_cfg;
    cfg_unlock();
    o->before = X->c;
    snprintf(X->base, sizeof X->base, "http://%s%s%u", r->local_ip, X->c.http_port == 80 ? "" : ":",
             X->c.http_port == 80 ? 0 : X->c.http_port);
    if (X->c.http_port == 80) snprintf(X->base, sizeof X->base, "http://%s", r->local_ip);
    if (!dispatch(X, action)) {
        LOGW(TAG, "%s: дія %s не підтримується", r->peer, action);
        fault(X, 500, "Receiver", "ter:ActionNotSupported", NULL, "Action not supported");
    }
    trace_note(action, r->peer, X->fault ? 2 : 0);
    if (X->fault) {
        send_fault(r, X->fault, X->fcode, X->fsub, X->fsub2, X->ftext, NULL);
    } else {
        if (X->changed && !may_control(X)) {  // відповідь «гаразд», але камера не змінюється
            static int64_t s_deny;
            int64_t now = plat_mono_us();
            if (now - s_deny > 60000000 || !s_deny) {
                s_deny = now;
                diff_note(&o->before, &X->c, o->note, sizeof o->note);
                LOGW(TAG, "%s: %s — регістратор не в списку «Хто може змінювати налаштування», не застосовано: %s", r->peer, action,
                     o->note);
            }
            X->changed = 0;
        }
        if (X->changed) {
            cfg_lock();
            g_cfg = X->c;
            cfg_unlock();
            cfg_apply(X->changed);
            diff_note(&o->before, &X->c, o->note, sizeof o->note);
            LOGI(TAG, "%s: %s — налаштування змінено%s: %s", r->peer, action, X->persist ? " і збережено" : "", o->note);
            if (X->persist) cfg_save();
        }
        send_env(r, 200, b.p, NULL);
    }
    sb_free(&b);
    free(o);
}
