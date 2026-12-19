// Невеликий HTTP/1.1 сервер на сокетах: окремий потік на з'єднання, keep-alive, потокові відповіді.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int fd;
    char method[8];
    char path[200];
    char query[256];
    char authz[512];
    char cookie[160];
    char ctype[80];
    char host[64];
    char xrw[32];  // X-Requested-With: наш веб-клієнт
    long clen;
    bool keepalive;
    bool responded;
    char peer[16];
    char local_ip[16];
    // прочитане разом із заголовками
    char *buf;
    int buf_len, buf_pos;
    char *body;  // після http_read_body
    size_t body_len;
    long body_left;  // для потокового читання
    volatile bool idle;       // чекає на (перший чи наступний) запит — його можна витіснити, коли слотів бракує
    volatile int64_t idle_since;
    volatile bool kick;       // довгий потік (відео) мусить закінчитись: його витісняє новіший перегляд
} http_req_t;

int http_stack_free_min(void);  // найменший запас стека серед потоків з'єднань (байт); -1 — ще не вимірювали

typedef void (*http_handler_t)(http_req_t *r);
void http_start(http_handler_t h);
int http_read_body(http_req_t *r, size_t max);       // 0 — тіло в r->body (з нулем у кінці)
int http_read_some(http_req_t *r, void *buf, size_t n);  // потокове читання тіла; 0 — кінець
void http_send(http_req_t *r, int code, const char *ctype, const void *body, size_t len, const char *extra);
void http_send_str(http_req_t *r, int code, const char *ctype, const char *body);
void http_json_err(http_req_t *r, int code, const char *msg);
int http_write(http_req_t *r, const void *d, size_t n);  // сирий запис
bool http_peer_gone(http_req_t *r);  // клієнт закрив з'єднання (без читання даних)
bool http_query(const char *query, const char *key, char *out, size_t cap);
const char *http_reason(int code);
