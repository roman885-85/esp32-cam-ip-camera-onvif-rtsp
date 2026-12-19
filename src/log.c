// Журнал у пам'яті (кільце) + вивід у консоль. Сторінка «Система → Журнал» читає його через /api/log.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "plat.h"

#define LOG_CAP 12288
static char *s_ring;
static size_t s_head;  // куди писати
static bool s_wrapped;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;

// Хвіст журналу в RTC-пам'яті (розкладка: magic, head, дані) — після падіння видно, що було перед ним: «/api/log/prev».
#define TAIL_MAGIC 0x4C4F4754u
typedef struct {
    uint32_t magic, head;
    char data[1];
} tail_t;
static tail_t *s_tail;
static size_t s_tail_cap;
static char *s_prev;  // хвіст попереднього запуску (копія в PSRAM)
static size_t s_prev_n;

void log_init(void) {
    if (!s_ring) s_ring = plat_psram_alloc(LOG_CAP);
    bool valid = false;
    s_tail = (tail_t *)plat_logtail_mem(&s_tail_cap, &valid);
    if (valid) {  // розгорнути кільце в рядок і зберегти
        s_prev = plat_psram_alloc(s_tail_cap + 1);
        if (s_prev) {
            size_t h = s_tail->head;
            // найстаріші байти — після head (якщо кільце повне, байт там ненульовий)
            size_t n = 0;
            for (size_t i = 0; i < s_tail_cap; i++) {
                char c = s_tail->data[(h + i) % s_tail_cap];
                if (c) s_prev[n++] = c;
            }
            s_prev[n] = 0;
            s_prev_n = n;
        }
    }
    memset(s_tail->data, 0, s_tail_cap);
    s_tail->head = 0;
    s_tail->magic = TAIL_MAGIC;
}

size_t log_prev_copy(char *dst, size_t cap) {
    if (!s_prev || !cap) return 0;
    size_t n = s_prev_n < cap - 1 ? s_prev_n : cap - 1;
    memcpy(dst, s_prev + (s_prev_n - n), n);
    dst[n] = 0;
    return n;
}

void log_raw(const char *s, size_t n) {
    if (!s_ring) return;
    pthread_mutex_lock(&s_mx);
    for (size_t i = 0; i < n; i++) {
        s_ring[s_head++] = s[i];
        if (s_head == LOG_CAP) s_head = 0, s_wrapped = true;
        if (s_tail) {
            s_tail->data[s_tail->head] = s[i] ? s[i] : ' ';
            if (++s_tail->head == s_tail_cap) s_tail->head = 0;
        }
    }
    pthread_mutex_unlock(&s_mx);
}

// Однакові рядки не забивають журнал: клієнт, що повторює запит щосекунди (регістратор із невідповідним налаштуванням), інакше
// за хвилину витісняв би все корисне. Рядок, що вже був за останню хвилину, не пишемо; раз на хвилину — із лічильником «(+N повторів)».
#define DEDUP_N 24
#define DEDUP_US 60000000LL
static struct {
    uint32_t h;
    int64_t printed_us;
    uint32_t hidden;
} s_dd[DEDUP_N];
static pthread_mutex_t s_dmx = PTHREAD_MUTEX_INITIALIZER;
static unsigned s_dd_next;

// 0 — не писати; інакше скільки повторів приховано перед цим рядком (1 — писати без позначки)
static uint32_t dedup_check(uint32_t h, int64_t now) {
    uint32_t hidden = 0;
    bool write = true;
    pthread_mutex_lock(&s_dmx);
    int hit = -1;
    for (int i = 0; i < DEDUP_N; i++)
        if (s_dd[i].h == h && s_dd[i].printed_us) {
            hit = i;
            break;
        }
    if (hit >= 0) {
        if (now - s_dd[hit].printed_us < DEDUP_US) {
            s_dd[hit].hidden++;
            write = false;
        } else {
            hidden = s_dd[hit].hidden;
            s_dd[hit].hidden = 0;
            s_dd[hit].printed_us = now;
        }
    } else {
        int slot = (int)(s_dd_next++ % DEDUP_N);
        s_dd[slot].h = h;
        s_dd[slot].printed_us = now;
        s_dd[slot].hidden = 0;
    }
    pthread_mutex_unlock(&s_dmx);
    return write ? hidden + 1 : 0;
}

void log_write(char lvl, const char *tag, const char *fmt, ...) {
    char line[256];
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    int ts;
    if (t > 1700000000)
        ts = snprintf(line, sizeof line, "%02d.%02d %02d:%02d:%02d ", tm.tm_mday, tm.tm_mon + 1, tm.tm_hour, tm.tm_min,
                      tm.tm_sec);
    else
        ts = snprintf(line, sizeof line, "+%llus ", (unsigned long long)(plat_mono_us() / 1000000));
    int n = ts + snprintf(line + ts, sizeof line - (size_t)ts, "%c %s: ", lvl, tag);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 2, fmt, ap);
    va_end(ap);
    size_t l = strlen(line);
    // відбиток тексту без часу (FNV-1a): рівень, мітка й повідомлення
    uint32_t hv = 2166136261u;
    for (const char *q = line + ts; q < line + l; q++) hv = (hv ^ (uint8_t)*q) * 16777619u;
    uint32_t w = dedup_check(hv, plat_mono_us());
    if (!w) return;
    if (w > 1 && l + 24 < sizeof line - 2) l += (size_t)snprintf(line + l, sizeof line - l - 2, " (+%u повторів)", (unsigned)(w - 1));
    line[l++] = '\n';
    line[l] = 0;
    fputs(line, stdout);
    log_raw(line, l);
}

size_t log_copy(char *dst, size_t cap) {
    if (!s_ring || !cap) return 0;
    pthread_mutex_lock(&s_mx);
    size_t total = s_wrapped ? LOG_CAP : s_head;
    size_t start = s_wrapped ? s_head : 0;
    if (total > cap - 1) {
        start = (start + (total - (cap - 1))) % LOG_CAP;
        total = cap - 1;
    }
    for (size_t i = 0; i < total; i++) dst[i] = s_ring[(start + i) % LOG_CAP];
    pthread_mutex_unlock(&s_mx);
    dst[total] = 0;
    // почати з цілого рядка
    if (s_wrapped) {
        char *nl = strchr(dst, '\n');
        if (nl) {
            size_t skip = (size_t)(nl + 1 - dst);
            memmove(dst, nl + 1, total - skip + 1);
            total -= skip;
        }
    }
    return total;
}
