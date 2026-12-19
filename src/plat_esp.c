// Платформа ESP32: потоки, система, NVS, оновлення, дамп падіння, ліхтарик, час доби.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "driver/ledc.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_chip_info.h"
#include "esp_efuse.h"
#include "esp_idf_version.h"
#include "soc/efuse_reg.h"
#include "esp_core_dump.h"
#include "esp_crt_bundle.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include "lwip/inet.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/tcpip.h"
#include "esp_netif.h"
#include "lwip/netif.h"
#include "lwip/timeouts.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "plat.h"
#include "plat_esp.h"
#include "util.h"

// ---------- час і потоки ----------
int64_t plat_mono_us(void) { return esp_timer_get_time(); }

void plat_sleep_ms(int ms) {
    TickType_t t = pdMS_TO_TICKS(ms);
    vTaskDelay(t ? t : 1);
}

typedef struct {
    void (*fn)(void *);
    void *arg;
} tramp_t;

static void tramp(void *p) {
    tramp_t t = *(tramp_t *)p;
    free(p);
    t.fn(t.arg);
    vTaskDelete(NULL);
}

int plat_thread(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core) {
    // стек — у внутрішній пам'яті (запис у флеш з потоку зі стеком у PSRAM неможливий)
    tramp_t *t = heap_caps_malloc(sizeof *t, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!t) return -1;
    t->fn = fn, t->arg = arg;
    BaseType_t ok = xTaskCreatePinnedToCore(tramp, name, (uint32_t)stack, t, (UBaseType_t)prio, NULL,
                                            core < 0 ? tskNO_AFFINITY : core);
    if (ok != pdPASS) {
        free(t);
        return -1;
    }
    return 0;
}

// Потоки зі стеком у PSRAM. Штатний xTaskCreateWithCaps для самознищення запускає ще одну задачу і за браку пам'яті робить abort(),
// тому тут свій невеликий набір: потік, що завершився, засинає назавжди, а прибирає його (і повторно бере його стек) наступний виклик.
#define PS_MAX 16
typedef struct {
    tramp_t t;
    StaticTask_t *tcb;   // внутрішня пам'ять
    StackType_t *stack;  // PSRAM
    int size;
    TaskHandle_t h;
    volatile bool busy, done;
} ps_task_t;
static ps_task_t s_ps[PS_MAX];
static pthread_mutex_t s_ps_mx = PTHREAD_MUTEX_INITIALIZER;

static void ps_tramp(void *p) {
    ps_task_t *k = p;
    k->t.fn(k->t.arg);
    k->done = true;
    for (;;) vTaskSuspend(NULL);
}

int plat_thread_ps(const char *name, void (*fn)(void *), void *arg, int stack, int prio, int core) {
    pthread_mutex_lock(&s_ps_mx);
    ps_task_t *best = NULL, *fresh = NULL;
    for (int i = 0; i < PS_MAX; i++) {
        ps_task_t *k = &s_ps[i];
        if (k->busy && k->done && eTaskGetState(k->h) == eSuspended) {
            vTaskDelete(k->h);  // задача не виконується — ядро звільняє її одразу, тут
            k->h = NULL;
            k->busy = k->done = false;
        }
        if (k->busy) continue;
        if (k->stack && k->size == stack) best = k;
        if (!k->stack && !fresh) fresh = k;
    }
    ps_task_t *k = best ? best : fresh;
    int rc = -1;
    if (k) {
        if (!k->stack) {
            k->stack = heap_caps_malloc((size_t)stack, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            k->tcb = heap_caps_malloc(sizeof *k->tcb, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            k->size = stack;
        }
        if (k->stack && k->tcb) {
            k->t.fn = fn, k->t.arg = arg;
            k->done = false;
            k->busy = true;
            // під цим самим замком: потік може завершитись раніше, ніж ми запишемо його дескриптор
            k->h = xTaskCreateStaticPinnedToCore(ps_tramp, name, (uint32_t)stack, k, (UBaseType_t)prio, k->stack, k->tcb,
                                                 core < 0 ? tskNO_AFFINITY : core);
            if (k->h) rc = 0;
            else k->busy = false;
        } else {
            free(k->stack);
            free(k->tcb);
            k->stack = NULL;
            k->tcb = NULL;
        }
    }
    pthread_mutex_unlock(&s_ps_mx);
    return rc ? plat_thread(name, fn, arg, stack, prio, core) : 0;
}

size_t plat_heap_free(void) { return heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
static volatile int64_t s_spawn_hold_until;
void plat_spawn_hold(int on) { s_spawn_hold_until = on ? esp_timer_get_time() + 10000000LL : 0; }
bool plat_spawn_held(void) { return esp_timer_get_time() < s_spawn_hold_until; }
bool plat_heap_ok(void) { return heap_caps_check_integrity_all(true); }
size_t plat_heap_block(void) { return heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT); }
int plat_stack_free(void) { return (int)uxTaskGetStackHighWaterMark(NULL) * (int)sizeof(StackType_t); }

extern volatile uint32_t g_cam_ev_ovf;  // cam_hal.c: переповнення черги подій датчика (зазвичай — під час стирання флеша)

// Звіт про пам'ять для налагодження («куди поділась внутрішня пам'ять»): GET /api/diag/mem
int plat_mem_report(char *o, size_t cap) {
    multi_heap_info_t hi, hd, hp;
    heap_caps_get_info(&hi, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_caps_get_info(&hd, MALLOC_CAP_DMA);
    heap_caps_get_info(&hp, MALLOC_CAP_SPIRAM);
    int n = snprintf(o, cap,
                     "{\"int\":{\"total\":%u,\"free\":%u,\"min\":%u,\"block\":%u,\"nfree\":%u,\"nalloc\":%u},"
                     "\"dma\":{\"free\":%u,\"block\":%u},"
                     "\"psram\":{\"total\":%u,\"free\":%u,\"min\":%u,\"block\":%u},\"cam_ovf\":%u,\"tasks\":[",
                     (unsigned)(hi.total_free_bytes + hi.total_allocated_bytes), (unsigned)hi.total_free_bytes,
                     (unsigned)hi.minimum_free_bytes, (unsigned)hi.largest_free_block, (unsigned)hi.free_blocks,
                     (unsigned)hi.allocated_blocks, (unsigned)hd.total_free_bytes, (unsigned)hd.largest_free_block,
                     (unsigned)(hp.total_free_bytes + hp.total_allocated_bytes), (unsigned)hp.total_free_bytes,
                     (unsigned)hp.minimum_free_bytes, (unsigned)hp.largest_free_block, (unsigned)g_cam_ev_ovf);
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    UBaseType_t nt = uxTaskGetNumberOfTasks();
    TaskStatus_t *ts = plat_psram_alloc(nt * sizeof *ts);
    if (ts) {
        nt = uxTaskGetSystemState(ts, nt, NULL);
        for (UBaseType_t i = 0; i < nt && n > 0 && (size_t)n + 100 < cap; i++)
            n += snprintf(o + n, cap - (size_t)n, "%s[\"%s\",%u,%u]", i ? "," : "", ts[i].pcTaskName,
                          (unsigned)ts[i].usStackHighWaterMark * (unsigned)sizeof(StackType_t), (unsigned)ts[i].uxCurrentPriority);
        free(ts);
    }
#endif
    if (n > 0 && (size_t)n + 3 < cap) n += snprintf(o + n, cap - (size_t)n, "]}");
    return n;
}

void plat_random(void *buf, size_t n) { esp_fill_random(buf, n); }

void *plat_psram_alloc(size_t n) {
    void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return p ? p : malloc(n);
}

// ---------- система ----------
static void reboot_task(void *arg) {
    plat_sleep_ms((int)(intptr_t)arg);
    plat_cam_park();
    esp_restart();
}

void plat_reboot(int delay_ms) {
    LOGW("sys", "перезапуск через %d мс", delay_ms);
    if (plat_thread("reboot", reboot_task, (void *)(intptr_t)delay_ms, 3584, 10, -1) != 0) esp_restart();
}

void plat_mac(uint8_t mac[6]) { esp_read_mac(mac, ESP_MAC_WIFI_STA); }

static const char *reset_reason_str(esp_reset_reason_t r) {
    switch (r) {
        case ESP_RST_POWERON: return "увімкнення живлення";
        case ESP_RST_EXT: return "зовнішній скид";
        case ESP_RST_SW: return "програмний перезапуск";
        case ESP_RST_PANIC: return "збій програми (дамп у меню «Система»)";
        case ESP_RST_INT_WDT: return "сторожовий таймер переривань";
        case ESP_RST_TASK_WDT: return "сторожовий таймер завдань";
        case ESP_RST_WDT: return "сторожовий таймер";
        case ESP_RST_DEEPSLEEP: return "вихід зі сну";
        case ESP_RST_BROWNOUT: return "просідання живлення";
        case ESP_RST_SDIO: return "SDIO";
        default: return "невідомо";
    }
}

const char *plat_reset_reason(void) { return reset_reason_str(esp_reset_reason()); }

void plat_sys_info(plat_sys_t *s) {
    memset(s, 0, sizeof *s);
    s->heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    s->heap_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
    s->psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    s->psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    s->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000);
    s->reset_reason = plat_reset_reason();
    s->cpu_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    s->temp_c = NAN;  // у ESP32 (класичного) немає придатного датчика температури
}

// ---------- сховище NVS ----------
#define NVS_NS "ipcam"

char *plat_kv_get(const char *key) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) return NULL;
    size_t n = 0;
    char *v = NULL;
    if (nvs_get_blob(h, key, NULL, &n) == ESP_OK && n > 0) {
        v = malloc(n + 1);
        if (v && nvs_get_blob(h, key, v, &n) == ESP_OK)
            v[n] = 0;
        else
            free(v), v = NULL;
    }
    nvs_close(h);
    return v;
}

int plat_kv_set(const char *key, const char *val) {
    nvs_handle_t h;
    esp_err_t e = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) return -1;
    e = nvs_set_blob(h, key, val, strlen(val));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK) LOGE("nvs", "запис «%s»: %s", key, esp_err_to_name(e));
    return e == ESP_OK ? 0 : -1;
}

int plat_kv_erase_all(void) {
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) return -1;
    esp_err_t e = nvs_erase_all(h);
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

// ---------- оновлення прошивки ----------
typedef struct {
    esp_ota_handle_t h;
    const esp_partition_t *p;
    size_t n;
} ota_t;

void *plat_ota_begin(char *err, size_t errcap) {
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!p) {
        snprintf(err, errcap, "немає розділу для оновлення");
        return NULL;
    }
    ota_t *o = calloc(1, sizeof *o);
    if (!o) {
        snprintf(err, errcap, "бракує пам'яті");
        return NULL;
    }
    esp_err_t e = esp_ota_begin(p, OTA_WITH_SEQUENTIAL_WRITES, &o->h);
    if (e != ESP_OK) {
        snprintf(err, errcap, "esp_ota_begin: %s", esp_err_to_name(e));
        free(o);
        return NULL;
    }
    o->p = p;
    LOGI("ota", "запис у розділ %s", p->label);
    return o;
}

int plat_ota_write(void *h, const void *data, size_t n) {
    ota_t *o = h;
    if (esp_ota_write(o->h, data, n) != ESP_OK) return -1;
    o->n += n;
    return 0;
}

int plat_ota_end(void *h, bool commit, char *err, size_t errcap) {
    ota_t *o = h;
    int rc = 0;
    if (!commit) {
        esp_ota_abort(o->h);
        rc = -1;
    } else {
        esp_err_t e = esp_ota_end(o->h);
        if (e == ESP_OK) e = esp_ota_set_boot_partition(o->p);
        if (e != ESP_OK) {
            snprintf(err, errcap, "%s", e == ESP_ERR_OTA_VALIDATE_FAILED ? "файл не є прошивкою ESP32 або пошкоджений"
                                                                          : esp_err_to_name(e));
            rc = -1;
        } else {
            LOGI("ota", "нова прошивка записана (%u байт), розділ %s", (unsigned)o->n, o->p->label);
        }
    }
    free(o);
    return rc;
}

// HTTPS GET. GitHub віддає файли випуску через 1–2 перенаправлення на інший сервер, з адресою до ~1 КБ і довгими заголовками —
// звідси буфери 4 КБ (вони й пам'ять TLS лежать у PSRAM: CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC).
int plat_https_get(const char *url, int (*sink)(void *, const void *, size_t, long), void *ctx, char *err, size_t errcap) {
    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 4096,
        .buffer_size_tx = 4096,
        .user_agent = FW_NAME "/" FW_VERSION,
        .disable_auto_redirect = true,
        .keep_alive_enable = true,
    };
    if (strncmp(url, "https://", 8)) return str_copy(err, errcap, "лише https://"), -1;
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    char *buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);  // звідси пишеться флеш — внутрішня пам'ять
    int rc = -1;
    if (!c || !buf) {
        str_copy(err, errcap, "бракує пам'яті");
        goto out;
    }
    for (int hop = 0; hop < 6; hop++) {
        esp_err_t e = esp_http_client_open(c, 0);
        if (e != ESP_OK) {
            int tls = 0, flags = 0;
            esp_http_client_get_and_clear_last_tls_error(c, &tls, &flags);
            snprintf(err, errcap, "немає захищеного зв'язку з GitHub (%s%s%x)", esp_err_to_name(e), tls ? ", TLS -0x" : ", ", tls ? -tls : 0);
            goto out;
        }
        long total = (long)esp_http_client_fetch_headers(c);
        int code = esp_http_client_get_status_code(c);
        if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
            int skip = 0;
            esp_http_client_flush_response(c, &skip);
            if (esp_http_client_set_redirection(c) != ESP_OK) {
                str_copy(err, errcap, "некоректне перенаправлення");
                goto out;
            }
            char sch[160];
            if (esp_http_client_get_url(c, sch, sizeof sch) == ESP_OK && strncmp(sch, "https://", 8)) {  // на незахищену адресу не йдемо
                str_copy(err, errcap, "перенаправлення на незахищену адресу");
                goto out;
            }
            esp_http_client_close(c);
            continue;
        }
        if (code != 200) {
            rc = code > 0 ? code : -1;
            if (rc < 0) str_copy(err, errcap, "GitHub не відповів");
            goto out;
        }
        for (;;) {
            int n = esp_http_client_read(c, buf, 4096);
            if (n < 0) {
                str_copy(err, errcap, "зв'язок з GitHub обірвався");
                goto out;
            }
            if (!n) break;
            if (sink(ctx, buf, (size_t)n, total)) {
                str_copy(err, errcap, "зупинено");
                goto out;
            }
        }
        if (!esp_http_client_is_complete_data_received(c)) {
            str_copy(err, errcap, "файл завантажено не повністю");
            goto out;
        }
        rc = 200;
        goto out;
    }
    str_copy(err, errcap, "забагато перенаправлень");
out:
    free(buf);
    if (c) esp_http_client_cleanup(c);
    return rc;
}

const char *plat_running_partition(void) {
    const esp_partition_t *p = esp_ota_get_running_partition();
    return p ? p->label : "?";
}

// Нова прошивка після оновлення стартує «на випробуванні»; підтверджуємо, коли вона пропрацювала 10 с (HTTP піднято).
static volatile int s_ota_pend = -1;  // −1 — ще не з'ясовано, 1 — чекає підтвердження, 0 — ні

bool plat_ota_pending(void) {
    if (s_ota_pend < 0) {
        esp_ota_img_states_t st;
        const esp_partition_t *p = esp_ota_get_running_partition();
        s_ota_pend = (p && esp_ota_get_state_partition(p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) ? 1 : 0;
    }
    return s_ota_pend == 1;
}

void plat_ota_confirm_if_pending(void) {
    esp_ota_img_states_t st;
    const esp_partition_t *p = esp_ota_get_running_partition();
    if (p && esp_ota_get_state_partition(p, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
        // Підтверджуємо без зупинки камери й мікрофона: спроба зупинити їх на час запису (c30–c31, 16.12.2026) була ГІРШОЮ — повторний пуск драйвера
        // камери під живим Wi-Fi зависав (усі слоти HTTP зайняті → «503», далі скидання), 4 збої з 7. Сам запис у флеш під працюючою камерою безпечний
        // (30 стирань поспіль — без збою, POST /api/diag/flashtest/30). Підтверджуємо рано (див. main.c), щоб скидання за 30–75 с після запуску
        // не відкочувало на стару прошивку: той самий образ вдруге запускається нормально.
        esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
        if (e == ESP_OK) LOGI("ota", "нову прошивку підтверджено");
        else LOGE("ota", "підтвердити прошивку не вдалося: %s", esp_err_to_name(e));
    }
    s_ota_pend = 0;
}

// Дослід (POST /api/diag/flashtest/<n>[h]): n разів стирає й пише сектор 4 КБ у кінці розділу coredump (поза дампом) при працюючій камері;
// з hold — камера й мікрофон зупинені на час стирань. Повертає, скільки разів вдалося, −1 — немає розділу.
int plat_flash_stress(int n, bool hold) {
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_COREDUMP, NULL);
    if (!p || p->size < 0x8000) return -1;
    size_t off = p->size - 4096;
    uint8_t blk[256];
    memset(blk, 0xA5, sizeof blk);
    if (hold) {
        plat_cam_hold(true);
        plat_audio_hold(true);
    }
    int done = 0;
    for (int i = 0; i < n; i++) {
        if (esp_partition_erase_range(p, off, 4096) != ESP_OK) break;
        if (esp_partition_write(p, off, blk, sizeof blk) != ESP_OK) break;
        done++;
        plat_sleep_ms(150);
    }
    if (hold) {
        plat_audio_hold(false);
        plat_cam_hold(false);
    }
    return done;
}

// ---------- дамп падіння ----------
size_t plat_coredump_size(void) {
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK) return 0;
    return size;
}

int plat_coredump_read(size_t off, void *buf, size_t n) {
    size_t addr = 0, size = 0;
    if (esp_core_dump_image_get(&addr, &size) != ESP_OK || off + n > size) return -1;
    return esp_flash_read(NULL, buf, (uint32_t)(addr + off), (uint32_t)n) == ESP_OK ? 0 : -1;
}

// ---------- ліхтарик (GPIO4) ----------
// Лише вивід: що й коли світити, вирішує light.c. XCLK камери займає LEDC_TIMER_0 / LEDC_CHANNEL_0, тому
// ліхтарик — на таймері 1, каналі 2. Транзистор на платі вмикає світлодіод високим рівнем.
#define LED_GPIO 4
static bool s_led_inited;

void plat_led_release(void) {
    if (!s_led_inited) return;
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2, 0);
    s_led_inited = false;
}

void plat_led_hw(int duty) {
    if (!s_led_inited) {
        ledc_timer_config_t t = {
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .duty_resolution = LEDC_TIMER_8_BIT,
            .timer_num = LEDC_TIMER_1,
            .freq_hz = 5000,
            .clk_cfg = LEDC_AUTO_CLK,
        };
        ledc_channel_config_t ch = {
            .gpio_num = LED_GPIO,
            .speed_mode = LEDC_LOW_SPEED_MODE,
            .channel = LEDC_CHANNEL_2,
            .timer_sel = LEDC_TIMER_1,
            .duty = 0,
        };
        if (ledc_timer_config(&t) != ESP_OK || ledc_channel_config(&ch) != ESP_OK) {
            LOGE("led", "не вдалося налаштувати ліхтарик");
            return;
        }
        s_led_inited = true;
    }
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2, (uint32_t)(duty < 0 ? 0 : duty > 255 ? 255 : duty));
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_2);
}

// ---------- пам'ять, що переживає перезапуск ----------
// RTC (повільна) пам'ять не обнуляється при esp_restart() і оновленні — лише при вимкненні живлення.
#define KEEP_MAGIC 0x4B454550u
static RTC_NOINIT_ATTR struct {
    uint32_t magic, len;
    uint8_t data[512];
} s_keep;

void *plat_keep_mem(size_t n, bool *restored) {
    if (n > sizeof s_keep.data) n = sizeof s_keep.data;
    esp_reset_reason_t r = esp_reset_reason();
    bool ok = s_keep.magic == KEEP_MAGIC && s_keep.len == n && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT;
    if (!ok) {
        memset(s_keep.data, 0, sizeof s_keep.data);
        s_keep.len = (uint32_t)n;
        s_keep.magic = KEEP_MAGIC;
    }
    *restored = ok;
    return s_keep.data;
}

// ---------- збої запуску підряд ----------
#define BOOT_MAGIC 0x42303054u
static RTC_NOINIT_ATTR struct {
    uint32_t magic, streak, fault;
} s_boot;

void plat_fault_note(void) {
    s_boot.magic = BOOT_MAGIC;
    s_boot.fault = 1;
}

int plat_boot_streak(void) {
    static int s_val = -1;
    if (s_val >= 0) return s_val;
    esp_reset_reason_t r = esp_reset_reason();
    bool valid = s_boot.magic == BOOT_MAGIC && r != ESP_RST_POWERON;
    uint32_t st = valid ? s_boot.streak : 0;
    bool bad = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT || r == ESP_RST_BROWNOUT ||
               (r == ESP_RST_SW && valid && s_boot.fault);
    st = bad ? st + 1 : 0;
    s_boot.magic = BOOT_MAGIC;
    s_boot.streak = st;
    s_boot.fault = 0;
    s_val = (int)st;
    return s_val;
}

void plat_boot_stable(void) { s_boot.streak = 0; }

// Час FreeRTOS зупинився (19.12.2026: одне ядро в нескінченному очікуванні, друге — із зупиненим планувальником): мережі
// немає, усі таймаути стоять, а сторож завдань у ESP-IDF лише пише в порт. Два спрацювання сторожа (раз на 10 с) з тим самим
// лічильником часу — плата мертва: збій із дампом і перезапуск замість очікування кнопки RST.
void esp_task_wdt_isr_user_handler(void) {
    static TickType_t last;
    TickType_t now = xTaskGetTickCountFromISR();
    if (now && now == last) esp_system_abort("час зупинився: ядра заблокували одне одного");
    last = now;
}

// ---------- плата: чип, флеш, пам'ять (як ESP.getChipModel()/getFlashChipSpeed() в Arduino, лише через ESP-IDF) ----------
void plat_board(plat_board_t *b) {
    memset(b, 0, sizeof *b);
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    b->rev = ci.revision;
    b->cores = ci.cores;
    const char *m = "ESP32";
    switch (esp_efuse_get_pkg_ver()) {
        case EFUSE_RD_CHIP_VER_PKG_ESP32D0WDQ6: m = "ESP32-D0WDQ6"; break;
        case EFUSE_RD_CHIP_VER_PKG_ESP32D0WDQ5: m = "ESP32-D0WD"; break;
        case EFUSE_RD_CHIP_VER_PKG_ESP32D2WDQ5: m = "ESP32-D2WD"; break;
        case EFUSE_RD_CHIP_VER_PKG_ESP32PICOD4: m = "ESP32-PICO-D4"; break;
        case EFUSE_RD_CHIP_VER_PKG_ESP32PICOV302: m = "ESP32-PICO-V3-02"; break;
        case EFUSE_RD_CHIP_VER_PKG_ESP32D0WDR2V3: m = "ESP32-D0WDR2-V3"; break;
        default: break;
    }
    snprintf(b->chip, sizeof b->chip, "%s%s", m, ci.revision >= 300 && !strstr(m, "V3") ? "-V3" : "");
    b->cpu_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    uint32_t fs = 0;
    if (esp_flash_get_size(NULL, &fs) == ESP_OK) b->flash_mb = (int)(fs >> 20);
#if CONFIG_ESPTOOLPY_FLASHFREQ_80M
    b->flash_mhz = 80;
#elif CONFIG_ESPTOOLPY_FLASHFREQ_40M
    b->flash_mhz = 40;
#endif
#if CONFIG_SPIRAM_SPEED_80M
    b->psram_mhz = 80;
#elif CONFIG_SPIRAM_SPEED_40M
    b->psram_mhz = 40;
#endif
    b->heap_block = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    b->psram_block = (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    b->psram_min = (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM);
    snprintf(b->idf, sizeof b->idf, "%s", esp_get_idf_version());
}

// ---------- час доби ----------
// Власний клієнт SNTP (UDP 123) замість lwIP SNTP: на платі lwIP-модуль не отримував відповіді ні від одного сервера
// (pool.ntp.org, IP-адреса, Cloudflare, роутер — перевірено 15.12.2026), годинник стояв у 1970 році. Власний запит
// лишає в журналі причину (DNS не розв'язав / немає відповіді) і повторюється з наростаючою паузою; раз на годину
// уточнює час. Точність — до секунди (без поправки на затримку), для підпису в кадрі й журналу цього досить.
static volatile bool s_synced;
static char s_ntp_server[64];
static bool s_ntp_on;
static int s_ntp_ver;
static pthread_mutex_t s_ntp_mx = PTHREAD_MUTEX_INITIALIZER;

// Один запит до однієї адреси. 0 — час встановлено.
static int ntp_try(const struct addrinfo *ai, char *why, size_t wl) {
    char ip[16];
    inet_ntoa_r(((const struct sockaddr_in *)ai->ai_addr)->sin_addr, ip, sizeof ip);
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        snprintf(why, wl, "немає сокета");
        return -1;
    }
    struct timeval to = {.tv_sec = 2};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
    uint8_t pkt[48] = {0x23};  // LI 0, версія 4, режим 3 (клієнт)
    int rc = -1;
    if (sendto(sock, pkt, sizeof pkt, 0, ai->ai_addr, ai->ai_addrlen) != (int)sizeof pkt) {
        snprintf(why, wl, "запит до %s не надіслано (errno %d)", ip, errno);
    } else {
        uint8_t rx[48];
        int n = recv(sock, rx, sizeof rx, 0);
        if (n < 48) {
            snprintf(why, wl, "%s не відповів за 2 с", ip);
        } else {
            uint32_t sec = ((uint32_t)rx[40] << 24) | ((uint32_t)rx[41] << 16) | ((uint32_t)rx[42] << 8) | rx[43];
            if ((rx[0] & 7) != 4 || rx[1] == 0 || sec < 3908988800u) {
                // шар 0 — сервер сам не синхронізований (трапляється з членами pool.ntp.org): його час брати не можна
                snprintf(why, wl, "%s: сервер не синхронізований (режим %d, шар %d)", ip, rx[0] & 7, rx[1]);
            } else {
                uint32_t frac = ((uint32_t)rx[44] << 24) | ((uint32_t)rx[45] << 16) | ((uint32_t)rx[46] << 8) | rx[47];
                struct timeval tv = {.tv_sec = (time_t)(sec - 2208988800u),
                                     .tv_usec = (suseconds_t)(((uint64_t)frac * 1000000) >> 32)};
                settimeofday(&tv, NULL);
                snprintf(why, wl, "%s", ip);
                rc = 0;
            }
        }
    }
    close(sock);
    return rc;
}

// Ім'я може дати кілька адрес, і серед них трапляється «мертва» — пробуємо до чотирьох по черзі.
static int ntp_query(const char *host, char *why, size_t wl) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *res = NULL;
    int g = getaddrinfo(host, "123", &hints, &res);
    if (g != 0 || !res) {
        snprintf(why, wl, "DNS не розв'язав «%s» (код %d)", host, g);
        if (res) freeaddrinfo(res);
        return -1;
    }
    int rc = -1, n = 0;
    for (const struct addrinfo *a = res; a && n < 4 && rc != 0; a = a->ai_next, n++) rc = ntp_try(a, why, wl);
    freeaddrinfo(res);
    return rc;
}

// Запасні сервери: якщо вказаний у меню не відповідає, час усе одно має встановитись
static const char *const NTP_FALLBACK[] = {"time.google.com", "162.159.200.1", "91.207.66.2"};

static void ntp_task(void *arg) {
    (void)arg;
    int fails = 0, ver = -1;
    int64_t next = 0;
    for (;;) {
        plat_sleep_ms(1000);
        char host[64];
        pthread_mutex_lock(&s_ntp_mx);
        bool on = s_ntp_on;
        snprintf(host, sizeof host, "%s", s_ntp_server);
        int v = s_ntp_ver;
        pthread_mutex_unlock(&s_ntp_mx);
        if (v != ver) {  // налаштування змінили — запитати одразу
            ver = v;
            next = 0;
            fails = 0;
        }
        plat_net_t n;
        plat_net_info(&n);
        if (!on || !host[0] || !n.connected || !n.ip[0]) continue;  // без мережі не пробуємо
        int64_t now = plat_mono_us();
        if (now < next) continue;
        char why[112];
        int ok = ntp_query(host, why, sizeof why);
        char first[112];
        snprintf(first, sizeof first, "%s", why);
        const char *used = host;
        for (size_t i = 0; ok != 0 && i < sizeof NTP_FALLBACK / sizeof *NTP_FALLBACK; i++) {
            if (!strcmp(host, NTP_FALLBACK[i])) continue;
            ok = ntp_query(NTP_FALLBACK[i], why, sizeof why);
            used = NTP_FALLBACK[i];
        }
        if (ok == 0) {
            LOGI("time", "час синхронізовано з %s (%s)%s", used, why, used == host ? "" : " — вказаний сервер не відповів, взято запасний");
            s_synced = true;
            fails = 0;
            next = now + 3600LL * 1000000;
        } else {
            if (fails == 0 || fails % 10 == 9)
                LOGW("time", "час не синхронізовано: %s; запасні сервери теж: %s. Запис і журнал — з 1970 року; «Система → Взяти час з цього пристрою»", first, why);
            fails++;
            next = now + (fails < 6 ? 10 : fails < 12 ? 30 : 300) * 1000000LL;
        }
    }
}

void plat_time_apply(const cfg_t *c) {
    setenv("TZ", c->tz[0] ? c->tz : "UTC0", 1);
    tzset();
    pthread_mutex_lock(&s_ntp_mx);
    snprintf(s_ntp_server, sizeof s_ntp_server, "%s", c->ntp);
    s_ntp_on = c->ntp_on;
    s_ntp_ver++;
    pthread_mutex_unlock(&s_ntp_mx);
    static bool started;
    if (!started) {
        started = true;
        plat_thread_ps("ntp", ntp_task, NULL, 4096, 2, -1);
    }
}

bool plat_time_synced(void) {
    if (s_synced) return true;
    return time(NULL) > 1700000000;  // час задано вручну
}

void plat_set_utc(time_t t) {
    struct timeval tv = {.tv_sec = t, .tv_usec = 0};
    settimeofday(&tv, NULL);
    LOGI("time", "час задано вручну");
}

// ---- TCP: читання списку з'єднань і межа паузи між повторами — лише в потоці TCP/IP. До 1.3.20 список читав потік HTTP, а
// LOCK_TCPIP_CORE() без CONFIG_LWIP_TCPIP_CORE_LOCKING порожній: з'єднання могло зникнути посеред обходу.
typedef struct {
    char *buf;
    int cap, n;
} tcp_dump_t;

static esp_err_t tcp_dump_fn(void *arg) {
    tcp_dump_t *d = arg;
    int n = snprintf(d->buf, (size_t)d->cap, "[");
    int cnt = 0;
    for (struct tcp_pcb *p = tcp_active_pcbs; p && cnt < 10 && n < d->cap - 120; p = p->next, cnt++) {
        char ip[16];
        ip4addr_ntoa_r(ip_2_ip4(&p->remote_ip), ip, sizeof ip);
        unsigned mss = p->mss ? p->mss : 1440;
        n += snprintf(d->buf + n, (size_t)(d->cap - n), "%s{\"ip\":\"%s\",\"port\":%u,\"lport\":%u,\"st\":%d,\"cwnd\":%u,\"wnd\":%u,\"rto\":%d,\"rtx\":%u,\"q\":%u}",
                      cnt ? "," : "", ip, (unsigned)p->remote_port, (unsigned)p->local_port, (int)p->state,
                      (unsigned)(p->cwnd / mss), (unsigned)(p->snd_wnd / mss), (int)(p->rto * 500), (unsigned)p->nrtx,
                      (unsigned)p->snd_queuelen);
    }
    n += snprintf(d->buf + n, (size_t)(d->cap - n), "]");
    d->n = n;
    return ESP_OK;
}

int plat_tcp_dump(char *buf, int cap) {
    tcp_dump_t d = {buf, cap, 0};
    if (esp_netif_tcpip_exec(tcp_dump_fn, &d) != ESP_OK || d.n <= 0) return snprintf(buf, (size_t)cap, "[]");
    return d.n;
}

// lwIP подвоює паузу між повторами без межі: 1, 2, 4, 8, 16 с. Завада на 3–4 с оберталась мовчанням ще на 8 — ретранслятор бачив
// «10 с без даних» і рвав потік обом регістраторам (19.12.2026, 14:50). Межа 2 с (як TCP_RTO_MAX_MS у Linux): щойно ефір чистий,
// потік іде далі. Мережі це не шкодить: камера шле один сегмент на спробу.
#define RTO_CAP_TICKS 4  // ×500 мс
static volatile bool s_rto_cap = true;
static volatile uint32_t s_rto_caps, s_rtx_max;

static void rto_cap_tick(void *arg) {
    (void)arg;
    for (struct tcp_pcb *p = tcp_active_pcbs; p; p = p->next) {
        if (p->state != ESTABLISHED && p->state != CLOSE_WAIT) continue;
        if (p->nrtx > s_rtx_max) s_rtx_max = p->nrtx;
        if (s_rto_cap && p->nrtx && p->rto > RTO_CAP_TICKS) {
            p->rto = RTO_CAP_TICKS;
            s_rto_caps++;
        }
    }
    sys_timeout(TCP_SLOW_INTERVAL, rto_cap_tick, NULL);
}

void plat_tcp_start(void) { tcpip_callback(rto_cap_tick, NULL); }

void plat_tcp_rtx(uint32_t *max, uint32_t *caps) {
    *max = s_rtx_max;
    *caps = s_rto_caps;
}

// Дослід: усе, що камера передає, губиться n секунд (приймання працює) — як при завадах в ефірі; чи швидко потік оживає після цього.
static netif_linkoutput_fn s_drop_orig;
static struct netif *s_drop_if;

static err_t drop_output(struct netif *n, struct pbuf *p) { return ERR_OK; }

static void drop_end(void *arg) {
    if (s_drop_if) s_drop_if->linkoutput = s_drop_orig;
    s_drop_if = NULL;
}

static esp_err_t drop_fn(void *arg) {
    if (s_drop_if || !netif_default) return ESP_FAIL;
    s_drop_if = netif_default;
    s_drop_orig = s_drop_if->linkoutput;
    s_drop_if->linkoutput = drop_output;
    sys_timeout((uint32_t)(intptr_t)arg * 1000, drop_end, NULL);
    return ESP_OK;
}

int plat_net_drop(int sec, bool cap) {
    s_rto_cap = cap;
    s_rtx_max = 0;
    return sec > 0 && esp_netif_tcpip_exec(drop_fn, (void *)(intptr_t)sec) != ESP_OK ? -1 : 0;
}

// ---------- хвіст журналу, що переживає перезапуск ----------
#define TAIL_MAGIC 0x4C4F4754u
static RTC_NOINIT_ATTR struct {
    uint32_t magic, head;
    char data[2560];
} s_tail;

char *plat_logtail_mem(size_t *cap, bool *prev_valid) {
    esp_reset_reason_t r = esp_reset_reason();
    *prev_valid = s_tail.magic == TAIL_MAGIC && s_tail.head < sizeof s_tail.data && r != ESP_RST_POWERON && r != ESP_RST_BROWNOUT;
    *cap = sizeof s_tail.data;
    return (char *)&s_tail;  // розкладка (magic, head, data) відома лише журналу
}

void plat_ota_state_text(char *buf, size_t cap) {
    static const char *const NM[] = {"новий", "на випробуванні", "підтверджений", "відхилений", "скасований", "не визначений"};
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *inv = esp_ota_get_last_invalid_partition();
    esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
    if (run) esp_ota_get_state_partition(run, &st);
    snprintf(buf, cap, "запущено %s (%s)%s%s", run ? run->label : "?", (unsigned)st < 6 ? NM[st] : "?", inv ? "; останнім відхилено (відкат): " : "",
             inv ? inv->label : "");
}
