// MQTT для Home Assistant та інших. Власний мінімальний клієнт на звичайних сокетах (як і решта служб — працює й у
// імітаторі). Лише публікація: CONNECT (з «заповітом» offline), PUBLISH QoS 0, PINGREQ. Команд (SUBSCRIBE) немає.
//
// Теми (префікс <p> — з меню, типово ipcam/<hostname>):
//   <p>/status  online | offline (зберігається брокером; «заповіт» — offline, коли камера зникла)
//   <p>/motion  ON | OFF (зберігається; змінюється разом із подіями ONVIF)
//   <p>/rssi    сигнал Wi-Fi, дБм (раз на 30 с)
//   <p>/info    JSON: прошивка, аптайм, вільна пам'ять, кадр/с, адреса (раз на 30 с)
// Автовиявлення Home Assistant (homeassistant/<тип>/<uid>_<що>/config): рух (binary_sensor), сигнал (sensor).
#include "mqtt.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app.h"
#include "media.h"
#include "motion.h"
#include "plat.h"
#include "util.h"

#define TAG "mqtt"
#define PKT_MAX 1100

static volatile int s_state;
static char s_err[96];
static volatile unsigned s_sent;
static volatile bool s_poke;
static int s_running;  // задача MQTT існує (її стек — 5 КБ внутрішньої пам'яті, тому вона є лише поки MQTT ввімкнено)

int mqtt_state(void) { return s_state; }
const char *mqtt_last_error(void) { return s_err; }
unsigned mqtt_sent(void) { return s_sent; }
static void set_err(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_err, sizeof s_err, fmt, ap);
    va_end(ap);
}

static void mqtt_task(void *arg);

// ввімкнено й задано адресу брокера?
static bool want(void) {
    cfg_lock();
    bool w = g_cfg.mqtt_on && g_cfg.mqtt_host[0];
    cfg_unlock();
    return w;
}

// налаштування змінились: завести задачу, якщо MQTT тепер потрібен (вимкнений MQTT не займає пам'ять — задача сама завершується)
void mqtt_poke(void) {
    s_poke = true;
    bool on;
    cfg_lock();
    on = g_cfg.mqtt_on;
    cfg_unlock();
    if (on && !want()) {
        set_err("не задано адресу брокера");
        s_state = 3;
        return;
    }
    if (!on && !__atomic_load_n(&s_running, __ATOMIC_SEQ_CST)) s_state = 0, s_err[0] = 0;  // вимкнули — стан без залишків помилки
    if (!want() || __atomic_exchange_n(&s_running, 1, __ATOMIC_SEQ_CST)) return;
    if (plat_thread_ps("mqtt", mqtt_task, NULL, 5120, 3, -1) != 0) {
        __atomic_store_n(&s_running, 0, __ATOMIC_SEQ_CST);
        set_err("бракує пам'яті для задачі MQTT");
        s_state = 3;
    }
}


// ---- кодування пакетів MQTT 3.1.1 ----
static int put_str(uint8_t *p, const char *s) {
    size_t n = strlen(s);
    p[0] = (uint8_t)(n >> 8);
    p[1] = (uint8_t)n;
    memcpy(p + 2, s, n);
    return (int)n + 2;
}
// фіксований заголовок + залишок (1–2 байти довжини, тут тіло < 16 КБ)
static int frame(uint8_t *out, uint8_t first, const uint8_t *body, int blen) {
    int o = 0;
    out[o++] = first;
    int l = blen;
    do {
        uint8_t d = (uint8_t)(l % 128);
        l /= 128;
        if (l) d |= 0x80;
        out[o++] = d;
    } while (l);
    memcpy(out + o, body, (size_t)blen);
    return o + blen;
}

static int send_all(int fd, const uint8_t *b, int n) {
    int off = 0;
    while (off < n) {
        struct pollfd p = {fd, POLLOUT, 0};
        if (poll(&p, 1, 5000) <= 0) return -1;
        int w = (int)send(fd, b + off, (size_t)(n - off), 0);
        if (w <= 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            return -1;
        }
        off += w;
    }
    return 0;
}

static int publish(int fd, uint8_t *buf, const char *topic, const char *payload, bool retain) {
    int pl = (int)strlen(payload), tl = (int)strlen(topic);
    if (2 + tl + pl > PKT_MAX - 8) return -1;
    uint8_t *body = buf + PKT_MAX / 2;  // тіло складаємо в другій половині буфера, готовий пакет — у першій
    int o = put_str(body, topic);
    memcpy(body + o, payload, (size_t)pl);
    o += pl;
    int n = frame(buf, (uint8_t)(0x30 | (retain ? 1 : 0)), body, o);
    if (send_all(fd, buf, n)) return -1;
    s_sent++;
    return 0;
}

static int connect_to(const char *host, int port) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    int g = getaddrinfo(host, ps, &hints, &res);
    if (g != 0 || !res) {
        set_err("не знайдено адресу «%s»", host);
        return -1;
    }
    int fd = socket(res->ai_family, SOCK_STREAM, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        set_err("немає вільного сокета");
        return -1;
    }
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int c = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (c < 0 && errno != EINPROGRESS) {
        close(fd);
        set_err("брокер не відповідає (%s)", strerror(errno));
        return -1;
    }
    struct pollfd p = {fd, POLLOUT, 0};
    if (poll(&p, 1, 6000) <= 0) {
        close(fd);
        set_err("брокер %s:%d не відповів за 6 с", host, port);
        return -1;
    }
    int soerr = 0;
    socklen_t sl = sizeof soerr;
    getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
    if (soerr) {
        close(fd);
        set_err("брокер %s:%d: %s", host, port, strerror(soerr));
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static int read_exact(int fd, uint8_t *b, int n, int ms) {
    int off = 0;
    while (off < n) {
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, ms) <= 0) return -1;
        int r = (int)recv(fd, b + off, (size_t)(n - off), 0);
        if (r <= 0) return -1;
        off += r;
    }
    return 0;
}

static void topic_of(char *out, size_t cap, const char *prefix, const char *leaf) { snprintf(out, cap, "%s/%s", prefix, leaf); }

static int publish_discovery(int fd, uint8_t *buf, const char *prefix, const cfg_t *c, const char *uid) {
    char t[160], pl[PKT_MAX / 2 - 200], st[140], av[140];
    topic_of(av, sizeof av, prefix, "status");
    char dev[260], nm[48];
    snprintf(nm, sizeof nm, "%s", c->devname[0] ? c->devname : c->hostname);
    for (char *q = nm; *q; q++)
        if (*q == '"' || *q == '\\' || (unsigned char)*q < 32) *q = '\'';  // у JSON без екранування
    snprintf(dev, sizeof dev, "\"dev\":{\"ids\":[\"%s\"],\"name\":\"%s\",\"mf\":\"ESP32-CAM\",\"mdl\":\"" MODEL_NAME "\",\"sw\":\"" FW_VERSION "\"}", uid, nm);
    topic_of(st, sizeof st, prefix, "motion");
    snprintf(t, sizeof t, "homeassistant/binary_sensor/%s_motion/config", uid);
    snprintf(pl, sizeof pl,
             "{\"name\":\"Рух\",\"uniq_id\":\"%s_motion\",\"stat_t\":\"%s\",\"pl_on\":\"ON\",\"pl_off\":\"OFF\",\"dev_cla\":\"motion\","
             "\"avty_t\":\"%s\",%s}",
             uid, st, av, dev);
    if (publish(fd, buf, t, pl, true)) return -1;
    topic_of(st, sizeof st, prefix, "rssi");
    snprintf(t, sizeof t, "homeassistant/sensor/%s_rssi/config", uid);
    snprintf(pl, sizeof pl,
             "{\"name\":\"Сигнал Wi-Fi\",\"uniq_id\":\"%s_rssi\",\"stat_t\":\"%s\",\"unit_of_meas\":\"dBm\",\"dev_cla\":\"signal_strength\","
             "\"ent_cat\":\"diagnostic\",\"avty_t\":\"%s\",%s}",
             uid, st, av, dev);
    return publish(fd, buf, t, pl, true);
}

static void publish_info(int fd, uint8_t *buf, const char *prefix) {
    plat_net_t n;
    plat_net_info(&n);
    float fps;
    uint32_t kbps, flen;
    uint16_t w, h;
    media_video_stats(&fps, &kbps, &w, &h, &flen);
    char t[160], pl[300];
    topic_of(t, sizeof t, prefix, "rssi");
    snprintf(pl, sizeof pl, "%d", n.rssi);
    publish(fd, buf, t, pl, false);
    topic_of(t, sizeof t, prefix, "info");
    snprintf(pl, sizeof pl, "{\"fw\":\"" FW_VERSION "\",\"uptime\":%u,\"heap\":%u,\"fps\":%.1f,\"w\":%u,\"h\":%u,\"ip\":\"%s\",\"rssi\":%d}",
             (unsigned)(plat_mono_us() / 1000000), (unsigned)plat_heap_free(), fps, w, h, n.ip, n.rssi);
    publish(fd, buf, t, pl, false);
}

// налаштування MQTT ті самі, що були при підключенні (і MQTT усе ще ввімкнено)?
static bool cfg_same(const cfg_t *c) {
    cfg_lock();
    bool same = g_cfg.mqtt_on && g_cfg.mqtt_ha == c->mqtt_ha && g_cfg.mqtt_port == c->mqtt_port && !strcmp(g_cfg.mqtt_host, c->mqtt_host) &&
                !strcmp(g_cfg.mqtt_user, c->mqtt_user) && !strcmp(g_cfg.mqtt_pass, c->mqtt_pass) && !strcmp(g_cfg.mqtt_topic, c->mqtt_topic);
    cfg_unlock();
    return same;
}

static void session(const cfg_t *c, const char *prefix, uint8_t *buf) {
    int port = c->mqtt_port ? c->mqtt_port : 1883;
    int fd = connect_to(c->mqtt_host, port);
    if (fd < 0) return;
    char serial[20], uid[32], cid[40], will[160];
    dev_serial(serial);
    snprintf(uid, sizeof uid, "ipcam_%s", serial);
    snprintf(cid, sizeof cid, "ipcam-%s", serial);
    topic_of(will, sizeof will, prefix, "status");
    // CONNECT
    uint8_t *b = buf + PKT_MAX / 2;
    int o = 0;
    o += put_str(b + o, "MQTT");
    b[o++] = 4;  // рівень протоколу 3.1.1
    bool hasu = c->mqtt_user[0], hasp = c->mqtt_pass[0];
    b[o++] = (uint8_t)(0x02 | 0x04 | 0x20 | (hasu ? 0x80 : 0) | (hasp ? 0x40 : 0));  // clean session, will, will retain
    b[o++] = 0;
    b[o++] = 60;  // keepalive, с
    o += put_str(b + o, cid);
    o += put_str(b + o, will);
    o += put_str(b + o, "offline");
    if (hasu) o += put_str(b + o, c->mqtt_user);
    if (hasp) o += put_str(b + o, c->mqtt_pass);
    int n = frame(buf, 0x10, b, o);
    if (send_all(fd, buf, n)) {
        set_err("не вдалося надіслати CONNECT");
        close(fd);
        return;
    }
    uint8_t ack[4];
    if (read_exact(fd, ack, 4, 6000) || ack[0] != 0x20 || ack[1] != 2) {
        set_err("брокер не відповів на CONNECT");
        close(fd);
        return;
    }
    if (ack[3] != 0) {
        static const char *const why[] = {"", "версія протоколу не підходить", "ідентифікатор відхилено", "брокер недоступний",
                                          "хибні користувач або пароль", "доступ заборонено"};
        set_err("брокер відмовив: %s (код %d)", ack[3] < 6 ? why[ack[3]] : "?", ack[3]);
        close(fd);
        return;
    }
    s_state = 2;
    set_err("");
    LOGI(TAG, "підключено до %s:%d, префікс «%s»", c->mqtt_host, port, prefix);
    char t[160];
    publish(fd, buf, will, "online", true);
    if (c->mqtt_ha) publish_discovery(fd, buf, prefix, c, uid);
    uint32_t seq = motion_event_seq();
    topic_of(t, sizeof t, prefix, "motion");
    publish(fd, buf, t, motion_active() ? "ON" : "OFF", true);
    publish_info(fd, buf, prefix);
    int64_t t_info = plat_mono_us(), t_ping = t_info;
    for (;;) {
        if (s_poke) break;
        if (!cfg_same(c)) break;  // вимкнули або змінили налаштування: «offline», вихід і нове підключення з новими даними
        // нові події руху
        motion_ev_t ev[8];
        int cnt = motion_events(seq, ev, 8);
        for (int i = 0; i < cnt; i++) {
            seq = ev[i].seq;
            if (publish(fd, buf, t, ev[i].active ? "ON" : "OFF", true)) goto dead;
            t_ping = plat_mono_us();
        }
        int64_t now = plat_mono_us();
        if (now - t_info > 30000000LL) {
            t_info = now;
            publish_info(fd, buf, prefix);
            t_ping = now;
        } else if (now - t_ping > 30000000LL) {
            static const uint8_t ping[2] = {0xC0, 0};
            if (send_all(fd, ping, 2)) goto dead;
            t_ping = now;
        }
        // що надіслав брокер (PINGRESP тощо) — читаємо й відкидаємо; закриття з'єднання — вихід
        struct pollfd p = {fd, POLLIN, 0};
        if (poll(&p, 1, 400) > 0) {
            uint8_t tmp[64];
            int r = (int)recv(fd, tmp, sizeof tmp, 0);
            if (r <= 0 && errno != EAGAIN) goto dead;
        }
    }
    {  // свідомий вихід: «offline» і DISCONNECT
        topic_of(t, sizeof t, prefix, "status");
        publish(fd, buf, t, "offline", true);
        static const uint8_t bye[2] = {0xE0, 0};
        send_all(fd, bye, 2);
    }
    close(fd);
    return;
dead:
    set_err("з'єднання з брокером розірвано");
    LOGW(TAG, "з'єднання з брокером розірвано");
    close(fd);
}

static void mqtt_task(void *arg) {
    (void)arg;
    for (;;) {
        cfg_lock();
        cfg_t c = g_cfg;
        cfg_unlock();
        s_poke = false;
        if (!c.mqtt_on || !c.mqtt_host[0]) {
            // вимкнено — задача завершується й віддає пам'ять; якщо тим часом ввімкнули знову, лишається працювати
            if (!c.mqtt_on) s_state = 0, s_err[0] = 0;
            __atomic_store_n(&s_running, 0, __ATOMIC_SEQ_CST);
            if (want() && !__atomic_exchange_n(&s_running, 1, __ATOMIC_SEQ_CST)) continue;
            return;
        }
        plat_net_t n;
        plat_net_info(&n);
        if (!n.connected) {
            s_state = 1;
            plat_sleep_ms(2000);
            continue;
        }
        char prefix[80];
        if (c.mqtt_topic[0]) snprintf(prefix, sizeof prefix, "%s", c.mqtt_topic);
        else snprintf(prefix, sizeof prefix, "ipcam/%s", c.hostname);
        size_t pl = strlen(prefix);
        while (pl > 1 && prefix[pl - 1] == '/') prefix[--pl] = 0;
        s_state = 1;
        uint8_t *buf = malloc(PKT_MAX);  // буфер лише на час підключення: поки MQTT вимкнено, пам'ять вільна
        if (!buf) {
            set_err("бракує пам'яті");
            s_state = 3;
            plat_sleep_ms(5000);
            continue;
        }
        session(&c, prefix, buf);
        free(buf);
        if (!cfg_same(&c)) continue;  // вимкнули або змінили налаштування — одразу далі, без паузи
        s_state = s_err[0] ? 3 : 1;
        for (int i = 0; i < 100 && !s_poke && cfg_same(&c); i++) plat_sleep_ms(100);  // пауза 10 с перед повтором
    }
}

void mqtt_start(void) { mqtt_poke(); }  // задачу заведе лише ввімкнений MQTT
