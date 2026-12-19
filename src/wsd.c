#include "wsd.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app.h"
#include "plat.h"
#include "util.h"

#define TAG "wsd"
#define WSD_ADDR "239.255.255.250"
#define WSD_PORT 3702

static int s_fd = -1;
static uint32_t s_msgnum;
static uint32_t s_instance;
static volatile bool s_hello_pending;
static char s_joined_ip[16];

static void new_uuid(char out[48]) {
    uint8_t r[16];
    plat_random(r, sizeof r);
    r[6] = (r[6] & 0x0F) | 0x40;
    r[8] = (r[8] & 0x3F) | 0x80;
    snprintf(out, 48, "urn:uuid:%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", r[0], r[1],
             r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13], r[14], r[15]);
}

static void current_ip(char ip[16]) {
    plat_net_t n;
    plat_net_info(&n);
    str_copy(ip, 16, n.connected ? n.ip : (n.ap_active ? n.ap_ip : ""));
}

static void body_match(sbuf_t *b, const char *ip) {
    char uuid[40], name[160], loc[160];
    dev_uuid(uuid);
    cfg_lock();
    url_encode(g_cfg.devname, name, sizeof name);
    url_encode(g_cfg.location, loc, sizeof loc);
    uint16_t port = g_cfg.http_port;
    cfg_unlock();
    sb_printf(b,
              "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
              "<d:Types>dn:NetworkVideoTransmitter tds:Device</d:Types>"
              "<d:Scopes>onvif://www.onvif.org/type/video_encoder onvif://www.onvif.org/type/audio_encoder "
              "onvif://www.onvif.org/Profile/Streaming onvif://www.onvif.org/hardware/ESP32-CAM "
              "onvif://www.onvif.org/name/%s onvif://www.onvif.org/location/%s</d:Scopes>",
              uuid, name, loc);
    if (port == 80) sb_printf(b, "<d:XAddrs>http://%s/onvif/device_service</d:XAddrs>", ip);
    else sb_printf(b, "<d:XAddrs>http://%s:%u/onvif/device_service</d:XAddrs>", ip, port);
    sb_add(b, "<d:MetadataVersion>1</d:MetadataVersion>");
}

static void envelope(sbuf_t *b, const char *action, const char *relates, const char *to) {
    char mid[48];
    new_uuid(mid);
    sb_printf(b,
              "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
              "<SOAP-ENV:Envelope xmlns:SOAP-ENV=\"http://www.w3.org/2003/05/soap-envelope\" "
              "xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
              "xmlns:d=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
              "xmlns:dn=\"http://www.onvif.org/ver10/network/wsdl\" "
              "xmlns:tds=\"http://www.onvif.org/ver10/device/wsdl\"><SOAP-ENV:Header>"
              "<wsa:MessageID>%s</wsa:MessageID>",
              mid);
    if (relates) {
        sb_add(b, "<wsa:RelatesTo>");
        sb_xml(b, relates);
        sb_add(b, "</wsa:RelatesTo>");
    }
    sb_printf(b,
              "<wsa:To SOAP-ENV:mustUnderstand=\"true\">%s</wsa:To>"
              "<wsa:Action SOAP-ENV:mustUnderstand=\"true\">http://schemas.xmlsoap.org/ws/2005/04/discovery/%s"
              "</wsa:Action><d:AppSequence SOAP-ENV:mustUnderstand=\"true\" MessageNumber=\"%u\" "
              "InstanceId=\"%u\"/></SOAP-ENV:Header><SOAP-ENV:Body>",
              to, action, (unsigned)++s_msgnum, (unsigned)s_instance);
}

static void send_to(const sbuf_t *b, const struct sockaddr_in *dst) {
    if (s_fd < 0 || b->oom) return;
    sendto(s_fd, b->p, b->len, 0, (const struct sockaddr *)dst, sizeof *dst);
}

static void send_multicast(sbuf_t *b) {
    struct sockaddr_in d = {0};
    d.sin_family = AF_INET;
    d.sin_port = htons(WSD_PORT);
    inet_pton(AF_INET, WSD_ADDR, &d.sin_addr);
    send_to(b, &d);
}

static void do_hello(bool bye) {
    char ip[16];
    current_ip(ip);
    if (!ip[0]) return;
    sbuf_t b;
    sb_init(&b, 2048);
    envelope(&b, bye ? "Bye" : "Hello", NULL, "urn:schemas-xmlsoap-org:ws:2005:04:discovery");
    sb_add(&b, bye ? "<d:Bye>" : "<d:Hello>");
    body_match(&b, ip);
    sb_add(&b, bye ? "</d:Bye>" : "</d:Hello>");
    sb_add(&b, "</SOAP-ENV:Body></SOAP-ENV:Envelope>");
    send_multicast(&b);
    sb_free(&b);
}

static bool types_match(const char *msg) {
    char types[256] = "";
    if (!xml_get(msg, "Types", types, sizeof types) || !types[0]) return true;  // без фільтра — всім
    return strstr(types, "NetworkVideoTransmitter") || strstr(types, "Device");
}

static void handle(const char *msg, const struct sockaddr_in *from) {
    char action[64] = "";
    if (!xml_body_action(msg, action, sizeof action) || strcmp(action, "Probe")) return;
    if (!types_match(msg)) return;
    char mid[128] = "";
    xml_get(msg, "MessageID", mid, sizeof mid);
    char ip[16];
    current_ip(ip);
    if (!ip[0]) return;
    sbuf_t b;
    sb_init(&b, 2048);
    envelope(&b, "ProbeMatches", mid, "http://schemas.xmlsoap.org/ws/2004/08/addressing/role/anonymous");
    sb_add(&b, "<d:ProbeMatches><d:ProbeMatch>");
    body_match(&b, ip);
    sb_add(&b, "</d:ProbeMatch></d:ProbeMatches></SOAP-ENV:Body></SOAP-ENV:Envelope>");
    send_to(&b, from);
    sb_free(&b);
}

static void join_group(void) {
    char ip[16];
    current_ip(ip);
    if (!ip[0] || !strcmp(ip, s_joined_ip)) return;
    struct ip_mreq m;
    inet_pton(AF_INET, WSD_ADDR, &m.imr_multiaddr);
    m.imr_interface.s_addr = htonl(INADDR_ANY);
    if (s_joined_ip[0]) setsockopt(s_fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &m, sizeof m);
    if (setsockopt(s_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &m, sizeof m) == 0) {
        str_copy(s_joined_ip, sizeof s_joined_ip, ip);
        LOGI(TAG, "пошук ONVIF: слухаю %s:%d на %s", WSD_ADDR, WSD_PORT, ip);
        s_hello_pending = true;
    }
}

static void wsd_thread(void *arg) {
    (void)arg;
    s_fd = socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    setsockopt(s_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
    setsockopt(s_fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
    struct sockaddr_in a = {0};
    a.sin_family = AF_INET;
    a.sin_port = htons(WSD_PORT);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_fd, (struct sockaddr *)&a, sizeof a)) {
        LOGE(TAG, "порт %d недоступний — пошук ONVIF вимкнено", WSD_PORT);
        close(s_fd);
        s_fd = -1;
        return;
    }
    uint8_t ttl = 4;
    setsockopt(s_fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
    char *buf = malloc(4096);
    int64_t last_join = 0;
    for (;;) {
        int64_t now = plat_mono_us();
        if (now - last_join > 5000000) {
            last_join = now;
            join_group();
        }
        if (s_hello_pending && g_cfg.wsd_on) {
            s_hello_pending = false;
            do_hello(false);
        }
        struct pollfd pf = {s_fd, POLLIN, 0};
        if (poll(&pf, 1, 1000) <= 0) continue;
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = (int)recvfrom(s_fd, buf, 4095, 0, (struct sockaddr *)&from, &fl);
        if (n <= 0 || !g_cfg.wsd_on || !g_cfg.onvif_on) continue;
        buf[n] = 0;
        handle(buf, &from);
    }
}

void wsd_start(void) {
    plat_random(&s_instance, sizeof s_instance);
    s_instance &= 0x7fffffff;
    plat_thread_ps("wsd", wsd_thread, NULL, 5120, 3, -1);
}

void wsd_announce(void) { s_hello_pending = true; }

void wsd_bye(void) {
    if (g_cfg.wsd_on) do_hello(true);
}
