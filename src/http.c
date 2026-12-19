#include "http.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "app.h"
#include "plat.h"
#include "util.h"

#define TAG "http"
#define MAX_CONN 5
#define HBUF 3072
#define CONN_STACK 8192  // 18.12: при 7168 потік http_c переповнив стек (віддача звуку при AMPDU) — камера перезапустилась
// Внутрішньої пам'яті, яку HTTP не чіпає: на сеанс RTSP (стек 6 КБ + завдання), буфери lwIP і Wi-Fi. Без цього сплеск з'єднань від регістратора
// (він відкриває до десятка запитів ONVIF за секунду) з'їдав усе й відповідь була «503» — регістратор показував камеру «Відключено» (17.12.2026).
#define MEM_RESERVE 7000
#define SPAWN_WAIT_MS 4000

static http_handler_t s_handler;
static int s_active;
static http_req_t *s_conns[MAX_CONN];  // живі з'єднання (під s_mx): щоб витіснити порожні, коли слотів бракує
static int s_stack_min = -1;
static int64_t s_busy_log;
// Страж: якщо потоки з'єднань не вдається створити (бракує внутрішньої пам'яті) довше 120 с поспіль — камера перезапускається сама.
// Без цього плата лишалась «живою» (RTSP йде, пінг є), але веб-меню, ONVIF і OTA відповідали лише «503» — до вимкнення живлення (17.12.2026).
static int64_t s_fail_since;
static int s_fail_n;

int http_stack_free_min(void) { return s_stack_min; }
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;

const char *http_reason(int c) {
    switch (c) {
        case 200: return "OK";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Status";
    }
}

int http_write(http_req_t *r, const void *d, size_t n) {
    const char *p = d;
    while (n) {
        ssize_t w = send(r->fd, p, n, 0);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

// Потік відео мовчить, коли камера не дає кадрів, — запис не виявляє, що вкладку закрито, і потік висів би вічно. Перегляди з автоперепідключенням
// так заповнювали усі слоти HTTP (16.12.2026: плата відповідала лише «503», навіть /api/reboot не проходив).
bool http_peer_gone(http_req_t *r) {
    char c;
    ssize_t n = recv(r->fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return true;
    if (n < 0) return errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR;
    return false;
}

void http_send(http_req_t *r, int code, const char *ctype, const void *body, size_t len, const char *extra) {
    char h[640];
    int n = snprintf(h, sizeof h,
                     "HTTP/1.1 %d %s\r\nServer: " FW_NAME "/" FW_VERSION
                     "\r\nContent-Type: %s\r\nContent-Length: %u\r\nConnection: %s\r\n%s\r\n",
                     code, http_reason(code), ctype ? ctype : "text/plain; charset=utf-8", (unsigned)len,
                     r->keepalive ? "keep-alive" : "close", extra ? extra : "");
    r->responded = true;
    if (n < 0 || n >= (int)sizeof h) return;
    if (http_write(r, h, (size_t)n) == 0 && len && strcmp(r->method, "HEAD")) http_write(r, body, len);
}

void http_send_str(http_req_t *r, int code, const char *ctype, const char *body) {
    http_send(r, code, ctype, body, body ? strlen(body) : 0, NULL);
}

void http_json_err(http_req_t *r, int code, const char *msg) {
    sbuf_t b;
    sb_init(&b, 128);
    sb_add(&b, "{\"ok\":false,\"error\":");
    sb_json_str(&b, msg);
    sb_add(&b, "}");
    http_send(r, code, "application/json; charset=utf-8", b.p, b.len, "Cache-Control: no-store\r\n");
    sb_free(&b);
}

bool http_query(const char *q, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        if (!strncmp(p, key, kl) && (p[kl] == '=' || p[kl] == '&' || !p[kl])) {
            const char *v = p[kl] == '=' ? p + kl + 1 : p + kl;
            size_t n = strcspn(v, "&");
            str_copyn(out, cap, v, n);
            url_decode(out);
            return true;
        }
    }
    return false;
}

int http_read_some(http_req_t *r, void *buf, size_t n) {
    if (r->body_left <= 0) return 0;
    if ((long)n > r->body_left) n = (size_t)r->body_left;
    int avail = r->buf_len - r->buf_pos;
    if (avail > 0) {
        size_t k = (size_t)avail < n ? (size_t)avail : n;
        memcpy(buf, r->buf + r->buf_pos, k);
        r->buf_pos += (int)k;
        r->body_left -= (long)k;
        return (int)k;
    }
    ssize_t g = recv(r->fd, buf, n, 0);
    if (g <= 0) return -1;
    r->body_left -= g;
    return (int)g;
}

int http_read_body(http_req_t *r, size_t max) {
    if (r->body) return 0;
    if (r->clen < 0 || (size_t)r->clen > max) return -1;
    r->body = malloc((size_t)r->clen + 1);
    if (!r->body) return -1;
    size_t got = 0;
    while (got < (size_t)r->clen) {
        int n = http_read_some(r, r->body + got, (size_t)r->clen - got);
        if (n <= 0) return -1;
        got += (size_t)n;
    }
    r->body[got] = 0;
    r->body_len = got;
    return 0;
}

// Із рядка Cookie — лише куки sid. Браузер шле куки всіх служб тієї самої адреси (порти він не розрізняє: за мостом це ще й
// довгі куки Synology), тож обрізаний до розміру поля рядок губив сеанс камери.
static void cookie_sids(const char *p, char *out, size_t cap) {
    size_t w = strlen(out);
    while (*p && *p != '\r') {
        p += strspn(p, " ;\t");
        size_t n = strcspn(p, ";\r");
        if (n == 36 && !strncmp(p, "sid=", 4) && w + n + 2 <= cap) {
            memcpy(out + w, p, n);
            w += n;
            out[w++] = ';';
            out[w] = 0;
        }
        p += n;
    }
}

static bool hdr_val(const char *line, const char *name, char *out, size_t cap) {
    size_t nl = strlen(name);
    if (strncasecmp(line, name, nl) || line[nl] != ':') return false;
    line += nl + 1;
    while (*line == ' ' || *line == '\t') line++;
    str_copyn(out, cap, line, strcspn(line, "\r\n"));
    return true;
}

// Чи вистачає внутрішньої пам'яті на потік з'єднання, не зачепивши запас для RTSP/Wi-Fi
static bool can_spawn(void) { return !plat_spawn_held() && plat_heap_block() >= CONN_STACK + 600 && plat_heap_free() >= CONN_STACK + 600 + MEM_RESERVE; }

// Витіснити найстаріше порожнє з'єднання (його потік побачить кінець і звільнить стек)
static bool evict_idle(void) {
    pthread_mutex_lock(&s_mx);
    http_req_t *old = NULL;
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conns[i] && s_conns[i]->idle && (!old || s_conns[i]->idle_since < old->idle_since)) old = s_conns[i];
    if (old) shutdown(old->fd, SHUT_RDWR);
    pthread_mutex_unlock(&s_mx);
    return old != NULL;
}

static void conn_thread(void *arg) {
    http_req_t *r = arg;
    int one = 1;
    setsockopt(r->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct timeval tv = {10, 0};
    setsockopt(r->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    tv.tv_sec = 15;
    setsockopt(r->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char *buf = plat_psram_alloc(HBUF + 1 + 460);  // PSRAM: внутрішня пам'ять потрібна потокам і Wi-Fi; хвіст — під ціль запиту (не на стеку)
    int len = 0;
    int served = 0;
    while (buf) {
        // чекаємо наступного запиту (keep-alive — не довше 5 с)
        if (len == 0) {
            // Браузер відкриває зайві з'єднання «про запас» і тримає їх порожніми: такі слоти витісняються (див. listener),
            // а чекати першого запиту довше 5 с немає сенсу
            struct pollfd pf = {r->fd, POLLIN, 0};
            r->idle_since = plat_mono_us();
            r->idle = true;
            int pr = poll(&pf, 1, served ? 3000 : 5000);
            r->idle = false;
            if (pr <= 0) break;
        }
        char *end = NULL;
        while (!(end = (len ? strstr(buf, "\r\n\r\n") : NULL))) {
            if (len >= HBUF) goto done;
            ssize_t g = recv(r->fd, buf + len, (size_t)(HBUF - len), 0);
            if (g <= 0) goto done;
            len += (int)g;
            buf[len] = 0;
        }
        int hl = (int)(end + 4 - buf);
        // розбір рядка запиту і заголовків
        char *target = buf + HBUF + 1;  // 460 байт у PSRAM замість стека
        target[0] = 0;
        char ver[16] = "";
        r->method[0] = 0;
        sscanf(buf, "%7s %459s %15s", r->method, target, ver);
        char *qm = strchr(target, '?');
        if (qm) {
            *qm = 0;
            str_copy(r->query, sizeof r->query, qm + 1);
        } else {
            r->query[0] = 0;
        }
        str_copy(r->path, sizeof r->path, target);
        url_decode(r->path);
        r->authz[0] = r->cookie[0] = r->ctype[0] = r->host[0] = r->xrw[0] = 0;
        r->clen = 0;
        r->keepalive = !strcmp(ver, "HTTP/1.1");
        char conn[24] = "";
        for (char *l = strstr(buf, "\r\n"); l && l < end; l = strstr(l + 2, "\r\n")) {
            char *line = l + 2;
            char tmp[24];
            if (hdr_val(line, "Authorization", r->authz, sizeof r->authz)) continue;
            if (!strncasecmp(line, "Cookie:", 7)) {
                cookie_sids(line + 7, r->cookie, sizeof r->cookie);
                continue;
            }
            if (hdr_val(line, "Content-Type", r->ctype, sizeof r->ctype)) continue;
            if (hdr_val(line, "Host", r->host, sizeof r->host)) continue;
            if (hdr_val(line, "X-Requested-With", r->xrw, sizeof r->xrw)) continue;
            if (hdr_val(line, "Connection", conn, sizeof conn)) continue;
            if (hdr_val(line, "Content-Length", tmp, sizeof tmp)) r->clen = atol(tmp);
        }
        if (stristr(conn, "close")) r->keepalive = false;
        if (stristr(conn, "keep-alive")) r->keepalive = true;
        r->buf = buf;
        r->buf_len = len;
        r->buf_pos = hl;
        r->body_left = r->clen;
        r->body = NULL;
        r->body_len = 0;
        r->responded = false;
        s_handler(r);
        if (!r->responded) http_send_str(r, 500, NULL, "no response");
        {  // запас стека: якщо якийсь запит з'їв майже весь — видно в журналі, який саме (до переповнення)
            static int s_warn = 1 << 30;
            int sf = plat_stack_free();
            if (sf >= 0 && sf < 1536 && sf < s_warn) {
                s_warn = sf;
                LOGW(TAG, "мало стека після %s %s: лишилось %d байт з %d", r->method, r->path, sf, CONN_STACK);
            }
        }
        free(r->body);
        r->body = NULL;
        served++;
        // недочитане тіло — дочитати або закрити
        if (r->body_left > 0) {
            if (r->body_left > 65536) break;
            while (r->body_left > 0)  // у хвіст буфера (не на стек)
                if (http_read_some(r, buf + HBUF + 1, 256) <= 0) goto done;
        }
        if (!r->keepalive) break;
        int rest = r->buf_len - r->buf_pos;
        if (rest > 0) memmove(buf, buf + r->buf_pos, (size_t)rest);
        len = rest > 0 ? rest : 0;
        buf[len] = 0;
    }
done:;
    int sfree = plat_stack_free();
    pthread_mutex_lock(&s_mx);  // спершу зняти з реєстру: інакше слухач міг би закрити вже чужий дескриптор
    for (int i = 0; i < MAX_CONN; i++)
        if (s_conns[i] == r) s_conns[i] = NULL;
    pthread_mutex_unlock(&s_mx);
    free(buf);
    shutdown(r->fd, SHUT_RDWR);
    close(r->fd);
    pthread_mutex_lock(&s_mx);
    s_active--;
    if (sfree >= 0 && (s_stack_min < 0 || sfree < s_stack_min)) s_stack_min = sfree;
    pthread_mutex_unlock(&s_mx);
    free(r);
}

static void listener(void *arg) {
    (void)arg;
    uint16_t port = g_cfg.http_port;
    int ls = -1;
    for (;;) {
        ls = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_in a = {0};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(port);
        if (ls >= 0 && !bind(ls, (struct sockaddr *)&a, sizeof a) && !listen(ls, 8)) break;
        if (ls >= 0) close(ls);
        LOGE(TAG, "порт %u зайнятий — повтор за 5 с", port);
        plat_sleep_ms(5000);
    }
    LOGI(TAG, "веб-сервер слухає порт %u", port);
    for (;;) {
        struct sockaddr_in a;
        socklen_t al = sizeof a;
        int fd = accept(ls, (struct sockaddr *)&a, &al);
        if (fd < 0) {
            plat_sleep_ms(50);
            continue;
        }
        // Слотів бракує — витісняємо найстаріше порожнє з'єднання (браузер відкрив «про запас» або забув); без цього
        // сторінка при кількох відкритих вкладках і потоці отримувала 503, а живий вигляд мовчки не з'являвся
        pthread_mutex_lock(&s_mx);
        bool busy = s_active >= MAX_CONN;
        if (busy) {
            http_req_t *old = NULL;
            for (int i = 0; i < MAX_CONN; i++)
                if (s_conns[i] && s_conns[i]->idle && (!old || s_conns[i]->idle_since < old->idle_since)) old = s_conns[i];
            if (old) shutdown(old->fd, SHUT_RDWR);  // його потік побачить кінець і звільнить слот
        }
        pthread_mutex_unlock(&s_mx);
        for (int w = 0; busy && w < 25; w++) {  // до 250 мс на звільнення слота
            plat_sleep_ms(10);
            pthread_mutex_lock(&s_mx);
            busy = s_active >= MAX_CONN;
            pthread_mutex_unlock(&s_mx);
        }
        pthread_mutex_lock(&s_mx);
        if (!busy) busy = s_active >= MAX_CONN;
        if (!busy) s_active++;
        pthread_mutex_unlock(&s_mx);
        if (busy) {
            const char *m = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nRetry-After: 1\r\n"
                            "Connection: close\r\n\r\n";
            send(fd, m, strlen(m), 0);
            close(fd);
            int64_t now = plat_mono_us();
            if (now - s_busy_log > 10000000) {
                s_busy_log = now;
                LOGW(TAG, "усі %d слотів зайняті справжніми запитами — відмовлено в з'єднанні (503)", MAX_CONN);
            }
            continue;
        }
        http_req_t *r = plat_psram_alloc(sizeof *r);  // PSRAM: структура запиту ~1,3 КБ
        if (!r) {
            const char *m = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nRetry-After: 1\r\nConnection: close\r\n\r\n";
            send(fd, m, strlen(m), 0);
            close(fd);
            pthread_mutex_lock(&s_mx);
            s_active--;
            pthread_mutex_unlock(&s_mx);
            continue;
        }
        memset(r, 0, sizeof *r);
        r->fd = fd;
        inet_ntop(AF_INET, &a.sin_addr, r->peer, sizeof r->peer);
        struct sockaddr_in l;
        socklen_t ll = sizeof l;
        getsockname(fd, (struct sockaddr *)&l, &ll);
        inet_ntop(AF_INET, &l.sin_addr, r->local_ip, sizeof r->local_ip);
        r->idle_since = plat_mono_us();
        pthread_mutex_lock(&s_mx);
        for (int i = 0; i < MAX_CONN; i++)
            if (!s_conns[i]) {
                s_conns[i] = r;
                break;
            }
        pthread_mutex_unlock(&s_mx);
        // Пам'яті на потік бракує — не відмовляємо одразу, а чекаємо (до SPAWN_WAIT_MS): звільняємо порожні з'єднання й даємо
        // завершитись активним. Решта з'єднань тим часом стоїть у черзі прослуховування і обслуговується по черзі.
        int rc = -1;
        for (int w = 0; w < SPAWN_WAIT_MS / 50; w++) {
            if (can_spawn()) {
                rc = plat_thread("http_c", conn_thread, r, CONN_STACK, 4, -1);
                if (!rc) {
                    s_fail_since = 0;
                    s_fail_n = 0;
                    break;
                }
            }
            evict_idle();
            plat_sleep_ms(50);
        }
        if (rc) {
            // не вистачило пам'яті на потік навіть після очікування: чесна відповідь замість мовчазного обриву
            const char *m = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nRetry-After: 1\r\nConnection: close\r\n\r\n";
            send(fd, m, strlen(m), 0);
            close(fd);
            pthread_mutex_lock(&s_mx);
            for (int i = 0; i < MAX_CONN; i++)
                if (s_conns[i] == r) s_conns[i] = NULL;
            s_active--;
            pthread_mutex_unlock(&s_mx);
            free(r);
            LOGW(TAG, "немає пам'яті на потік з'єднання (вільно %u, найбільший блок %u) — 503", (unsigned)plat_heap_free(),
                 (unsigned)plat_heap_block());
            int64_t now = plat_mono_us();
            if (!s_fail_since) s_fail_since = now;
            if (++s_fail_n >= 6 && now - s_fail_since > 120000000LL) {
                LOGE(TAG, "потоки з'єднань не створюються понад 120 с (вільно %u, блок %u) — перезапуск камери", (unsigned)plat_heap_free(),
                     (unsigned)plat_heap_block());
                plat_fault_note();
                plat_reboot(1500);
                s_fail_since = now;  // наступна перевірка не раніше ніж через ще 120 с (якщо перезапуск не вдався)
            }
        }
    }
}

void http_start(http_handler_t h) {
    s_handler = h;
    plat_thread("http", listener, NULL, 4096, 5, -1);
}
