// Оновлення з GitHub. Файли випуску:
//   latest.json — {"version":"1.4.0","date":"2026-12-19","notes":"…","firmware":{"file":"…bin","size":N,"sha256":"…"},…}
//   прошивка    — …/releases/download/v<версія>/<файл>
// Захист: з'єднання HTTPS із перевіркою сертифіката (plat_https_get), розмір і SHA-256 з latest.json, перевірка образу
// самим ESP-IDF, а після перезапуску — випробування: не піднялась — завантажувач повертає попередню прошивку.
#include "update.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app.h"
#include "auth.h"
#include "cJSON.h"
#include "plat.h"
#include "web.h"

#define TAG "update"
#define RELEASES "https://github.com/" UPDATE_REPO "/releases"
#define MANIFEST_MAX 8192
#define FW_MIN 200000
#define FW_MAX 0x1E0000  // розмір розділу ota_x (partitions.csv)

enum { ST_IDLE = 0, ST_CHECK, ST_INSTALL, ST_REBOOT };
static const char *const ST_NAMES[] = {"idle", "check", "install", "reboot"};

static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int st;
    char latest[16], date[12], file[80], sha[65], notes[600], err[120];
    long size;
    volatile long done;
    time_t checked;  // коли востаннє вдалося перевірити (0 — ще ні)
} U;
static char s_newer[16];  // версія, новіша за поточну; "" — немає (читають без замка: пишеться цілим рядком під замком)

int version_cmp(const char *a, const char *b) {
    for (int i = 0; i < 4; i++) {
        long x = strtol(a, (char **)&a, 10), y = strtol(b, (char **)&b, 10);
        if (x != y) return x < y ? -1 : 1;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    return 0;
}

const char *update_available(void) { return s_newer; }

static void set_err(const char *e) {
    pthread_mutex_lock(&s_mx);
    str_copy(U.err, sizeof U.err, e);
    U.st = ST_IDLE;
    pthread_mutex_unlock(&s_mx);
}

static bool take(int st) {
    pthread_mutex_lock(&s_mx);
    bool ok = U.st == ST_IDLE;
    if (ok) U.st = st, U.err[0] = 0, U.done = 0;
    pthread_mutex_unlock(&s_mx);
    return ok;
}

// ---------------------------------------------------------------- перевірка
typedef struct {
    char *p;
    size_t n;
} membuf_t;

static int mem_sink(void *ctx, const void *d, size_t n, long total) {
    membuf_t *m = ctx;
    (void)total;
    if (m->n + n >= MANIFEST_MAX) return -1;
    memcpy(m->p + m->n, d, n);
    m->n += n;
    m->p[m->n] = 0;
    return 0;
}

static bool safe_name(const char *s) {  // ім'я файла йде в адресу: лише букви, цифри, . _ -
    if (!*s || strstr(s, "..")) return false;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || strchr("._-", *s))) return false;
    return true;
}

static const char *jstr(const cJSON *o, const char *k) {
    const cJSON *i = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(i) && i->valuestring ? i->valuestring : "";
}

static int do_check(char *err, size_t cap) {
    membuf_t m = {malloc(MANIFEST_MAX), 0};
    if (!m.p) {
        str_copy(err, cap, "бракує пам'яті");
        return -1;
    }
    m.p[0] = 0;
    int code = plat_https_get(RELEASES "/latest/download/latest.json", mem_sink, &m, err, cap);
    if (code != 200) {
        if (code > 0) snprintf(err, cap, code == 404 ? "на GitHub ще немає випусків" : "GitHub відповів %d", code);
        free(m.p);
        return -1;
    }
    cJSON *j = cJSON_Parse(m.p);
    free(m.p);
    const cJSON *f = cJSON_GetObjectItemCaseSensitive(j, "firmware");
    const char *ver = jstr(j, "version"), *file = jstr(f, "file"), *sha = jstr(f, "sha256");
    const cJSON *sz = cJSON_GetObjectItemCaseSensitive(f, "size");
    long size = cJSON_IsNumber(sz) ? (long)sz->valuedouble : 0;
    bool ok = safe_name(ver) && strlen(ver) < sizeof U.latest && safe_name(file) && strlen(file) < sizeof U.file && strlen(sha) == 64 &&
              size >= FW_MIN && size <= FW_MAX;
    if (ok) {
        pthread_mutex_lock(&s_mx);
        str_copy(U.latest, sizeof U.latest, ver);
        str_copy(U.file, sizeof U.file, file);
        str_copy(U.sha, sizeof U.sha, sha);
        str_copy(U.date, sizeof U.date, jstr(j, "date"));
        str_copy(U.notes, sizeof U.notes, jstr(j, "notes"));
        U.size = size;
        U.checked = time(NULL);
        bool fresh = version_cmp(ver, FW_VERSION) > 0;
        if (fresh && strcmp(s_newer, ver)) LOGI(TAG, "на GitHub є новіша версія %s (зараз %s)", ver, FW_VERSION);
        str_copy(s_newer, sizeof s_newer, fresh ? ver : "");
        pthread_mutex_unlock(&s_mx);
    } else {
        str_copy(err, cap, "опис випуску на GitHub некоректний");
    }
    cJSON_Delete(j);
    return ok ? 0 : -1;
}

static void check_thread(void *arg) {
    (void)arg;
    char err[120] = "";
    if (do_check(err, sizeof err)) {
        LOGW(TAG, "перевірка на GitHub не вдалася: %s", err);
        set_err(err);
        return;
    }
    set_err("");
}

int update_check(void) {
    if (web_ota_active() || !take(ST_CHECK)) return -1;
    // HTTPS потребує ~7 КБ стека; флеш тут не пишемо — стек може бути в PSRAM
    if (plat_thread_ps("updchk", check_thread, NULL, 12288, 3, -1)) {
        set_err("бракує пам'яті");
        return -1;
    }
    return 0;
}

// ---------------------------------------------------------------- встановлення
typedef struct {
    void *h;
    sha256_t sha;
    long size;
    const char *err;
} fw_t;

static int fw_sink(void *ctx, const void *d, size_t n, long total) {
    fw_t *f = ctx;
    if (total > 0 && total != f->size) return f->err = "розмір файла на GitHub не збігається з описом випуску", -1;
    if (!U.done && n && *(const uint8_t *)d != 0xE9) return f->err = "файл на GitHub — не прошивка ESP32", -1;
    if (U.done + (long)n > f->size) return f->err = "файл більший, ніж в описі випуску", -1;
    if (plat_ota_write(f->h, d, n)) return f->err = "помилка запису у флеш", -1;
    sha256_update(&f->sha, d, n);
    U.done += (long)n;
    return 0;
}

static int fetch_fw(const char *url, long size, const char *want, char *err, size_t cap) {
    fw_t f = {0};
    f.size = size;
    f.h = plat_ota_begin(err, cap);
    if (!f.h) return -1;
    U.done = 0;
    sha256_init(&f.sha);
    char net[96] = "", hex[65];
    int code = plat_https_get(url, fw_sink, &f, net, sizeof net);
    uint8_t dg[32];
    sha256_final(&f.sha, dg);
    hex_str(dg, 32, hex);
    const char *bad = f.err ? f.err : code < 0 ? net : code != 200 ? "файла випуску немає на GitHub"
                    : U.done != size ? "файл завантажено не повністю" : !str_ieq(hex, want) ? "контрольна сума не збіглася" : NULL;
    if (plat_ota_end(f.h, !bad, err, cap) || bad) {
        if (bad) str_copy(err, cap, bad);
        return -1;
    }
    return 0;
}

static void install_thread(void *arg) {
    bool automatic = arg != NULL;
    char ver[16], sha[65], url[200], err[120] = "";
    pthread_mutex_lock(&s_mx);
    str_copy(ver, sizeof ver, U.latest);
    str_copy(sha, sizeof sha, U.sha);
    long size = U.size;
    snprintf(url, sizeof url, RELEASES "/download/v%s/%s", U.latest, U.file);
    pthread_mutex_unlock(&s_mx);
    if (automatic) {  // не піднялась і завантажувач повернув стару — вдруге сама не ставитиметься
        cfg_lock();
        str_copy(g_cfg.upd_tried, sizeof g_cfg.upd_tried, ver);
        cfg_unlock();
        cfg_save();
    }
    LOGI(TAG, "встановлюю %s з GitHub (%ld КБ)%s", ver, size / 1024, automatic ? " — за розкладом" : "");
    if (!web_ota_prepare()) {
        set_err("оновлення вже триває");
        return;
    }
    int rc = -1;
    for (int i = 0; i < 3 && rc; i++) {  // Wi-Fi міг урватися посередині — до трьох спроб
        if (i) {
            LOGW(TAG, "спроба %d не вдалася: %s", i, err);
            plat_sleep_ms(3000);
        }
        rc = fetch_fw(url, size, sha, err, sizeof err);
    }
    if (rc) {
        web_ota_release();
        LOGE(TAG, "оновлення не вдалося: %s", err);
        set_err(err);
        return;
    }
    pthread_mutex_lock(&s_mx);
    U.st = ST_REBOOT;
    pthread_mutex_unlock(&s_mx);
    LOGI(TAG, "версію %s записано — перезавантаження", ver);
    plat_reboot(2500);  // сторінка встигає побачити «записано»
}

static int install(bool automatic) {
    if (!s_newer[0] || web_ota_active() || !take(ST_INSTALL)) return -1;
    if (plat_thread("updins", install_thread, automatic ? &U : NULL, 10240, 4, -1)) {  // пише у флеш — стек у внутрішній пам'яті
        set_err("бракує пам'яті");
        return -1;
    }
    return 0;
}

int update_install(void) { return install(false); }

// ---------------------------------------------------------------- розклад
static void sched_thread(void *arg) {
    (void)arg;
    int64_t next = plat_mono_us() + 180 * 1000000LL;  // перша — через 3 хв після запуску, коли все вже працює
    for (;;) {
        plat_sleep_ms(20000);
        cfg_lock();
        int mode = g_cfg.upd_mode;
        bool tried = s_newer[0] && !strcmp(g_cfg.upd_tried, s_newer);
        cfg_unlock();
        if (mode == UPD_OFF) continue;
        int64_t now = plat_mono_us();
        if (now >= next) {
            time_t was = U.checked;
            if (!update_check()) {
                for (int i = 0; i < 300 && U.st == ST_CHECK; i++) plat_sleep_ms(200);
            }
            next = now + (U.checked != was ? 24 : 3) * 3600LL * 1000000;  // не вдалося — ще раз за 3 години
        }
        if (mode == UPD_AUTO && s_newer[0] && !tried && plat_time_synced()) {
            time_t t = time(NULL);
            struct tm tm;
            localtime_r(&t, &tm);
            if (tm.tm_hour == 3 || tm.tm_hour == 4) install(true);
        }
    }
}

void update_start(void) { plat_thread_ps("update", sched_thread, NULL, 4096, 2, -1); }

void update_json(sbuf_t *b) {
    pthread_mutex_lock(&s_mx);
    sb_printf(b, "{\"cur\":\"" FW_VERSION "\",\"state\":\"%s\",\"latest\":\"%s\",\"newer\":%s,\"size\":%ld,\"done\":%ld,\"checked\":%ld,\"date\":",
              ST_NAMES[U.st], U.latest, s_newer[0] ? "true" : "false", U.size, (long)U.done, (long)U.checked);
    sb_json_str(b, U.date);
    sb_add(b, ",\"notes\":");
    sb_json_str(b, U.notes);
    sb_add(b, ",\"err\":");
    sb_json_str(b, U.err);
    sb_add(b, ",\"page\":\"" RELEASES "/latest\"}");
    pthread_mutex_unlock(&s_mx);
}
