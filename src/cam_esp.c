// Камера ESP32-CAM (AI-Thinker): OV3660 (також OV2640/OV5640).
// MJPEG: JPEG з апаратного кодера сенсора; кадри не копіюються — буфер драйвера передається розподільнику (media.c)
// і повертається, коли всі клієнти його відправили.
// H.264: сенсор дає YUV 4:2:2, кадр одразу стискає власний кодер (venc.c → h264enc.c) і буфер повертається драйверу;
// знімок JPEG стискається з наступного кадру лише на запит (plat_cam_jpeg).
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>

#include "driver/gpio.h"
#include "esp_camera.h"
#include "esp_rom_sys.h"
#include "esp_heap_caps.h"
#include "img_converters.h"
#include "light.h"
#include "media.h"
#include "plat.h"
#include "plat_esp.h"
#include "venc.h"

#define TAG "cam"

// Виводи плати AI-Thinker ESP32-CAM
#define PIN_PWDN 32
#define PIN_RESET -1
#define PIN_XCLK 0
#define PIN_SIOD 26
#define PIN_SIOC 27
#define PIN_Y9 35
#define PIN_Y8 34
#define PIN_Y7 39
#define PIN_Y6 36
#define PIN_Y5 21
#define PIN_Y4 19
#define PIN_Y3 18
#define PIN_Y2 5
#define PIN_VSYNC 25
#define PIN_HREF 23
#define PIN_PCLK 22

static const framesize_t FS_MAP[] = {FRAMESIZE_QVGA, FRAMESIZE_VGA,  FRAMESIZE_SVGA, FRAMESIZE_XGA, FRAMESIZE_HD,
                                     FRAMESIZE_SXGA, FRAMESIZE_UXGA, FRAMESIZE_FHD,  FRAMESIZE_QXGA,
                                     // решта режимів сенсора — у порядку FSIZES (cfg.c)
                                     FRAMESIZE_96X96, FRAMESIZE_QQVGA, FRAMESIZE_128X128, FRAMESIZE_QCIF,
                                     FRAMESIZE_HQVGA, FRAMESIZE_240X240, FRAMESIZE_320X320, FRAMESIZE_CIF,
                                     FRAMESIZE_HVGA, FRAMESIZE_P_HD, FRAMESIZE_P_3MP};

static cam_caps_t s_caps = {.sensor = "немає"};
static bool s_ok;
static int s_fb_count;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;  // доступ до сенсора
// Кадр у драйвері: esp_camera_fb_get() до 4 с чекає на чергу, яку esp_camera_deinit() звільняє. Без цього замка запис
// прошивки через Wi-Fi знищував чергу під потоком камери: пам'ять черги діставалась буферу OTA, спінлок «черги» читався з байтів
// прошивки й крутився вічно — перезавантаження «сторожовий таймер переривань» (знято з дампу падіння 15.12.2026).
static pthread_mutex_t s_fbmx = PTHREAD_MUTEX_INITIALIZER;
static cfg_t s_applied;                                   // що вже записано в сенсор
static bool s_applied_valid;
static volatile bool s_pause;  // перезапуск драйвера
int SCCB_Retries(void);  // components/esp32-camera/driver/sccb-bb.c (програмна шина): повтори невдалих записів у датчик
static volatile bool s_yuv;    // драйвер запущено в YUV (режим H.264)
static uint8_t *s_tnr;         // попередній кадр для усереднення (H.264), PSRAM; звільняється, щойно камера повертається в JPEG
static size_t s_tnr_len;
static int s_drv_fs = -1;      // H.264: роздільність, під яку виділено буфери драйвера
static bool s_drv_y2;           // H.264: драйвер запущено з двома буферами кадру (чи просили їх)
static volatile int s_light = -1;  // освітленість 0..100 (light_index), раз на секунду

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

// Автопідбір стиснення JPEG під Wi-Fi (MJPEG). Кадр із сенсора вже стиснутий, тож інакше «підігнати» потік під канал
// нічим: коли Wi-Fi віддає менше, ніж дає камера, клієнти беруть кожен 2-й–5-й кадр і картинка смикається.
// Тому кожну секунду дивимось, скільки кадрів клієнти
// пропустили (media_net_report): ≥10 % — підвищуємо число стиснення (кадр менший), ≤2 % десять секунд поспіль —
// потроху повертаємо назад. Налаштоване в меню стиснення — найкраща межа, вище 40 автоматика не йде.
static int s_q_extra;  // на скільки автоматика підвищила число стиснення (0 — як у налаштуваннях)
static int s_q_calm;   // секунд поспіль без пропусків

// ---- Межа каналу «датчик → пам'ять» (17.12.2026) ----
// Датчик не віддає кадри JPEG понад ≈190 КБ: заміряно на платі в 1080p при фіксованій якості — число 16: 99 КБ, 14,4 кадр/с; 10: 153 КБ, 14 кадр/с;
// 7: 214 КБ, 1,7 кадр/с; 4: 301 КБ, жодного кадру («Failed to get frame: timeout», перезапуск камери не допомагає). Регістратор, якому
// поставили «найвища якість» (число 4), одразу отримував мертву камеру. Тому число якості не може бути меншим за нижню межу s_q_floor:
// початкове значення — за площею кадру, далі підлаштовується під сцену (кадр вищий за межу → підняти; кадри малі 60 с → трохи знизити).
#define JPEG_FRAME_MAX (190 * 1024)
#define JPEG_FRAME_AIM (160 * 1024)
static volatile int s_q_floor;     // нижня межа числа якості (менше число — краще); 0 — не обмежено (H.264)
static int s_q_floor_init;         // початкова межа для поточної роздільності (знижуватись нижче неї немає сенсу)
static short s_q_floor_learned[32];  // підібране за сесію для кожної роздільності
static int s_fmax;                 // найбільший кадр за поточну секунду
static int s_floor_calm;           // секунд поспіль із малими кадрами, поки межа утримує якість

// розмір кадру 1080p (КБ) за числом якості: заміряно на платі (зал, помірне світло); між точками — лінійно
static int est_kb_1080p(int q) {
    static const short Q[] = {4, 7, 10, 16, 30, 40, 63}, K[] = {301, 214, 153, 99, 65, 56, 35};
    if (q <= Q[0]) return K[0];
    for (int i = 1; i < 7; i++)
        if (q <= Q[i]) return K[i - 1] + (K[i] - K[i - 1]) * (q - Q[i - 1]) / (Q[i] - Q[i - 1]);
    return K[6];
}

static int q_floor_for(int fs) {
    long px = (long)FSIZES[fs].w * FSIZES[fs].h;
    for (int q = 4; q <= 63; q++)
        if (est_kb_1080p(q) * 1024L * px / 2073600 <= JPEG_FRAME_AIM) return q;
    return 63;
}

// число якості, яке справді ставимо на датчик
static int eff_quality(int q0) {
    int q = q0 + (s_yuv ? 0 : s_q_extra);
    if (!s_yuv && q < s_q_floor) q = s_q_floor;
    return clampi(q, 4, 63);
}
int plat_cam_q_floor(void) { return s_yuv ? 0 : s_q_floor; }


int plat_cam_light(void) { return s_ok ? s_light : -1; }

// ---------- підвищена частота сенсора (OV3660) — прибрано ----------
// 1.1.1–1.2.0 ставили SYSCLK 55 МГц замість 40–50: на платі кадри йшли зі смугами (15.12.2026). Тепер завжди 0.
static volatile int s_turbo;
static int64_t s_y_t0;  // H.264: коли закінчилась обробка попереднього кадру (для журналу циклу)
int plat_cam_turbo(void) { return s_turbo; }

// ---------- нічний режим: чорно-біле ----------
// Ефект «Чорно-біле» (2) у самому сенсорі: кольоровий шум у темряві зникає, JPEG менший (кольорова частина порожня),
// а в ІЧ-світлі кольори все одно неправильні. Вибраний у меню ефект повертається вдень.
static volatile bool s_night;
void plat_cam_night(bool on) {
    pthread_mutex_lock(&s_mx);
    s_night = on;
    sensor_t *s = esp_camera_sensor_get();
    if (s && s_ok) s->set_special_effect(s, on ? 2 : clampi(s_applied.special, 0, 6));
    pthread_mutex_unlock(&s_mx);
}

const cam_caps_t *plat_cam_caps(void) { return &s_caps; }
bool camera_ok(void) { return s_ok; }

void plat_frame_free(void *priv) { esp_camera_fb_return((camera_fb_t *)priv); }

// Копії кадрів JPEG для клієнтів: сумарно не більше COPY_MAX байт (кадр FHD ~300 КБ, XGA ~40 КБ)
#define COPY_MAX (700 * 1024)
static volatile uint32_t s_copy_bytes;
static volatile uint32_t s_copy_drops;
static void jpeg_copy_free(void *priv) {
    __atomic_sub_fetch(&s_copy_bytes, *(uint32_t *)priv + 8, __ATOMIC_RELAXED);
    free(priv);
}
uint32_t plat_cam_copy_drops(void) { return s_copy_drops; }

static void set_caps(int pid) {
    s_caps.pid = pid;
    switch (pid) {
        case OV3660_PID:
            s_caps = (cam_caps_t){"OV3660", pid, -3, 3, -3, 3, -4, 4, -3, 3, -5, 5, 8, 1200, 1023, 64};
            break;
        case OV5640_PID:
            // QXGA — найбільше, що вміщується в пам'ять з кількома буферами
            s_caps = (cam_caps_t){"OV5640", pid, -3, 3, -3, 3, -4, 4, -3, 3, -5, 5, 8, 1200, 1023, 64};
            break;
        case OV2640_PID:
            s_caps = (cam_caps_t){"OV2640", pid, -2, 2, -2, 2, -2, 2, 0, 0, -2, 2, 0, 1200, 6, 30};
            break;
        default:
            s_caps = (cam_caps_t){"невідомий", pid, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1200, 6, 30};
            break;
    }
}


// Записати в сенсор лише змінене (кожен запис регістрів може смикнути картинку).
// Шумозаглушення DSP датчика (OV3660/OV5640: регістри 5306/5307 — пороги, 5308 біт 4 — ручний режим).
// Драйвер esp32-camera ставив «рівень n» як ручний поріг (n−1)·4 = 0…28 — це слабше за автомат (28…40), тож повзунок не
// прибирав шум, а додавав його (заміряно на платі 15.12.2026: у меню було 7 — картинка шуміла сильніше, ніж на 0).
// Тепер: 0 — авто (поріг росте разом із підсиленням сенсора: 40 при слабкому, 96 при сильному), 1…8 — постійний
// поріг 12·n (12…96). Заміряно: поріг 64–96 зменшує шум приблизно на 40 % (JPEG менший на третину), краї лишаються;
// від 128 кадр ламається (розмір JPEG ×2, «сіль-перець») — тому вище 96 не ставимо.
static void set_denoise_dsp(sensor_t *s, int lvl) {
    if (lvl <= 0) {
        s->set_reg(s, 0x5306, 0xFF, 40);
        s->set_reg(s, 0x5307, 0xFF, 96);
        s->set_reg(s, 0x5308, 0x10, 0x00);
    } else {
        s->set_reg(s, 0x5306, 0xFF, 12 * lvl);
        s->set_reg(s, 0x5307, 0xFF, 12 * lvl);
        s->set_reg(s, 0x5308, 0x10, 0x10);
    }
    s->status.denoise = lvl;
}

// Сила вихідних сигналів камери. Типово OV3660 ставить найсильніші виходи (регістр 0x302C[7:6] = 3), а драйвер ESP32 — 20 мА
// на виводі XCLK (GPIO0). Різкі фронти 20 МГц і шини даних з гармоніками потрапляють у приймач Wi-Fi: антена плати за кілька
// міліметрів. Заміряно 16.12.2026 лічильниками Wi-Fi: 6 630 помилок OFDM/с з камерою, 126/с без неї і 114/с з найслабшими
// виходами (XCLK сильний, сенсор слабкий — лінк мертвий; XCLK слабкий, сенсор сильний — 2 999/с). Через це відео доходило
// до регістратора по ~1 кадр/с, а з найслабшими виходами — 27 кадр/с. Регістр 0x302C є в OV3660 і OV5640; XCLK — у всіх.
static void set_drive(sensor_t *s, int lvl) {
    if (s_caps.pid == OV3660_PID || s_caps.pid == OV5640_PID) s->set_reg(s, 0x302C, 0xC0, lvl << 6);
    gpio_set_drive_capability(GPIO_NUM_0, (gpio_drive_cap_t)lvl);  // GPIO_DRIVE_CAP_0..3 = 5/10/20/40 мА
}

static void apply_locked(const cfg_t *c, bool force) {
    sensor_t *s = esp_camera_sensor_get();
    if (!s) return;
    const cfg_t *o = &s_applied;
    bool f = force || !s_applied_valid;
#define CH(field) (f || c->field != o->field)
    const cam_caps_t *k = &s_caps;
    // Підвищеної частоти сенсора (55 МГц) більше немає: на платі вона давала смуги й зсуви в кадрі (пошкоджені байти
    // всередині JPEG, які не помітити, не розкодувавши кадр), — 15.12.2026. Частоти — лише ті, що ставить драйвер.
    s_turbo = 0;
    if (CH(cam_drive)) set_drive(s, clampi(c->cam_drive, 0, 3));
    if (CH(fsize) || CH(codec)) {
        int fs = fsize_clamp(k->pid, video_fsize(c));
        if (s->set_framesize(s, FS_MAP[fs]) != 0) LOGE(TAG, "роздільність %s не встановлено", FSIZES[fs].name);
        int m = fsize_fps_max(k->pid, fs);
        if (m) LOGI(TAG, "%s: камера дає до %.1f кадр/с (заміряно)", FSIZES[fs].name, m / 10.0);
        else LOGI(TAG, "%s", FSIZES[fs].name);
    }
    if (CH(fsize) || CH(codec)) {
        int fs = fsize_clamp(k->pid, video_fsize(c));
        s_q_floor_init = q_floor_for(fs);
        s_q_floor = s_q_floor_init > s_q_floor_learned[fs] ? s_q_floor_init : s_q_floor_learned[fs];
        s_fmax = 0;
        s_floor_calm = 0;
    }
    if (CH(quality) || CH(fsize) || CH(codec)) s->set_quality(s, eff_quality(c->quality));
    if (CH(brightness)) s->set_brightness(s, clampi(c->brightness, k->bri_min, k->bri_max));
    if (CH(contrast)) s->set_contrast(s, clampi(c->contrast, k->con_min, k->con_max));
    if (CH(saturation)) s->set_saturation(s, clampi(c->saturation, k->sat_min, k->sat_max));
    if (CH(sharpness) && k->shp_max > k->shp_min) s->set_sharpness(s, clampi(c->sharpness, k->shp_min, k->shp_max));
    if (CH(denoise) && k->dn_max > 0) set_denoise_dsp(s, clampi(c->denoise, 0, k->dn_max));
    if (CH(special)) s->set_special_effect(s, s_night ? 2 : clampi(c->special, 0, 6));
    if (CH(awb)) s->set_whitebal(s, c->awb);
    if (CH(awb_gain)) s->set_awb_gain(s, c->awb_gain);
    if (CH(wb_mode)) s->set_wb_mode(s, clampi(c->wb_mode, 0, 4));
    if (CH(aec)) s->set_exposure_ctrl(s, c->aec);
    if (CH(aec2)) s->set_aec2(s, c->aec2);
    if (CH(ae_level)) s->set_ae_level(s, clampi(c->ae_level, k->ael_min, k->ael_max));
    // ручна витримка/підсилення — лише коли автоматика вимкнена. Раніше при кожному (примусовому) застосуванні
    // у сенсор писалась витримка 0 навіть за ввімкненої автоекспозиції: у режимі YUV (H.264) автоекспозиція з нуля
    // не виходила, і кадр лишався чорним (Y≈18) — заміряно на платі 15.12.2026.
    if (!c->aec && (CH(aec_value) || CH(aec))) s->set_aec_value(s, clampi(c->aec_value, 0, k->aec_max));
    if (CH(agc)) s->set_gain_ctrl(s, c->agc);
    if (!c->agc && (CH(agc_gain) || CH(agc))) s->set_agc_gain(s, clampi(c->agc_gain, 0, k->agc_max));
    if (CH(gainceiling)) s->set_gainceiling(s, (gainceiling_t)clampi(c->gainceiling, 0, k->gc_max));
    if (CH(bpc)) s->set_bpc(s, c->bpc);
    if (CH(wpc)) s->set_wpc(s, c->wpc);
    if (CH(raw_gma)) s->set_raw_gma(s, c->raw_gma);
    if (CH(lenc)) s->set_lenc(s, c->lenc);
    if (CH(hmirror)) s->set_hmirror(s, c->hmirror);
    if (CH(vflip)) s->set_vflip(s, c->vflip);
    if (CH(dcw)) s->set_dcw(s, c->dcw);
    if (!f && c->xclk != o->xclk && k->pid != OV3660_PID && k->pid != OV5640_PID) {
        if (s->set_xclk(s, LEDC_TIMER_0, clampi(c->xclk, 8, 24)) == 0)
            LOGI(TAG, "XCLK %d МГц", c->xclk);
        else
            LOGE(TAG, "XCLK %d МГц не встановлено", c->xclk);
    }
#undef CH
    s_applied = *c;
    s_applied_valid = true;
}

// Освітленість з того, як сенсор виставив експозицію: частка кадру з відкритим затвором × підсилення.
// OV3660/OV5640: експозиція {0x3500[3:0],0x3501,0x3502}/16 рядків, кадр — 0x380E (VTS), підсилення {0x350A[1:0],0x350B}/16.
// OV2640 (банк сенсора): експозиція {0x45[5:0],0x10,0x04[1:0]} рядків із ~1248, підсилення — множники в 0x00.
static int measure_light_locked(void) {
    sensor_t *s = esp_camera_sensor_get();
    if (!s || !s->get_reg) return -1;
    double ef, gx;
    if (s_caps.pid == OV3660_PID || s_caps.pid == OV5640_PID) {
        int e = s->get_reg(s, 0x3500, 0xFFFFFF);
        int vts = s->get_reg(s, 0x380E, 0xFFFF);
        int g = s->get_reg(s, 0x350A, 0x3FF);
        if (e < 0 || vts <= 0 || g < 0) return -1;
        e = (e >> 4) & 0xFFFF;
        ef = (double)(e ? e : 1) / vts;
        gx = (g ? g : 16) / 16.0;
    } else if (s_caps.pid == OV2640_PID) {
        int r45 = s->get_reg(s, 0x145, 0x3F), r10 = s->get_reg(s, 0x110, 0xFF), r04 = s->get_reg(s, 0x104, 0x03);
        int g = s->get_reg(s, 0x100, 0xFF);
        if (r45 < 0 || r10 < 0 || r04 < 0 || g < 0) return -1;
        int e = (r45 << 10) | (r10 << 2) | r04;
        ef = (double)(e ? e : 1) / 1248.0;
        gx = (1 + ((g >> 7) & 1)) * (1 + ((g >> 6) & 1)) * (1 + ((g >> 5) & 1)) * (1 + ((g >> 4) & 1)) *
             (1 + (g & 15) / 16.0);
    } else {
        return -1;
    }
    if (ef > 4) ef = 4;  // нічний режим сенсора може тягнути експозицію довше за кадр
    int L = light_index(ef, gx);
    // у журнал — коли освітленість змінилась на 5 і більше (не частіше ніж раз на 5 с): для підбору порогу
    static int logged = -100;
    static int64_t logged_at;
    int64_t t = plat_mono_us();
    if ((L - logged >= 5 || logged - L >= 5) && t - logged_at >= 5000000) {
        logged = L;
        logged_at = t;
        LOGI(TAG, "освітленість %d (експозиція %.3f кадру, підсилення ×%.1f)", L, ef, gx);
    }
    return L;
}

int plat_cam_apply(const cfg_t *c, unsigned groups) {
    (void)groups;
    if (!s_ok) return -1;
    pthread_mutex_lock(&s_mx);
    apply_locked(c, false);
    pthread_mutex_unlock(&s_mx);
    return 0;
}

// Відновлення шини SCCB (I2C сенсора) перед запуском драйвера. Якщо плату скинуло посеред передачі (сторожовий таймер,
// збій живлення), сенсор лишається із затиснутою лінією SDA і чекає тактів — тоді драйвер камери 10 секунд поспіль
// пише «probe device timeout», а решта системи (HTTP, мережа) тим часом стоїть (16.12.2026: плата після такого скидання
// не бачила сенсора). Стандартне лікування I2C — до 9 тактів на SCL, поки SDA не відпуститься, і умова STOP.
// Повертає 0, якщо шина вільна (SDA і SCL високі), інакше −1 — тоді запуск драйвера марний, і ми не гаємо 10 с.
static int sccb_recover(void) {
    gpio_reset_pin(PIN_SIOD);
    gpio_reset_pin(PIN_SIOC);
    gpio_config_t io = {
        .pin_bit_mask = (1ULL << PIN_SIOD) | (1ULL << PIN_SIOC),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io);
    gpio_set_level(PIN_SIOD, 1);
    gpio_set_level(PIN_SIOC, 1);
    esp_rom_delay_us(50);
    int sda0 = gpio_get_level(PIN_SIOD), scl0 = gpio_get_level(PIN_SIOC), pulses = 0;
    if (!sda0 && scl0) {
        for (; pulses < 9 && !gpio_get_level(PIN_SIOD); pulses++) {
            gpio_set_level(PIN_SIOC, 0);
            esp_rom_delay_us(10);
            gpio_set_level(PIN_SIOC, 1);
            esp_rom_delay_us(10);
        }
        // STOP: SDA піднімається при високому SCL
        gpio_set_level(PIN_SIOD, 0);
        esp_rom_delay_us(10);
        gpio_set_level(PIN_SIOC, 1);
        esp_rom_delay_us(10);
        gpio_set_level(PIN_SIOD, 1);
        esp_rom_delay_us(50);
    }
    int sda1 = gpio_get_level(PIN_SIOD), scl1 = gpio_get_level(PIN_SIOC), sda_pd = -1, sda2 = 0;
    if (!sda1 || !scl1) {
        // Розрізнити «тримає сенсор» і «лінія замкнена/затиснута платою»: у режимі PWDN сенсор відпускає лінії.
        gpio_reset_pin(PIN_PWDN);
        gpio_set_direction(PIN_PWDN, GPIO_MODE_OUTPUT);
        gpio_set_level(PIN_PWDN, 1);
        plat_sleep_ms(30);
        sda_pd = gpio_get_level(PIN_SIOD) | (gpio_get_level(PIN_SIOC) << 1);
        gpio_set_level(PIN_PWDN, 0);
        plat_sleep_ms(30);
        sda2 = gpio_get_level(PIN_SIOD) & gpio_get_level(PIN_SIOC);
    }
    gpio_reset_pin(PIN_SIOD);
    gpio_reset_pin(PIN_SIOC);
    if (sda0 && scl0) return 0;
    LOGW(TAG, "шина сенсора SCCB: до відновлення SDA %d, SCL %d; після %d тактів — SDA %d, SCL %d%s", sda0, scl0, pulses,
         sda1, scl1, sda1 && scl1 ? " (відновлено)" : "");
    if (sda_pd >= 0)
        LOGW(TAG, "шина SCCB із сенсором у режимі PWDN: SDA %d, SCL %d; після повернення з PWDN — %s", sda_pd & 1, sda_pd >> 1,
             sda2 ? "лінії вільні, сенсор відновлено (він «завис» і тримав SDA низько)"
                  : (sda_pd & 3) == 3 ? "SDA усе ще низько: сенсор несправний або без живлення — вимкніть і ввімкніть живлення плати"
                                      : "лінія низька й у PWDN: замикання або поганий контакт шлейфа/роз'єму, перевстановіть шлейф");
    return (sda1 && scl1) || sda2 ? 0 : -1;
}

static bool s_init_failed;  // попередня спроба запуску драйвера не знайшла сенсор

// H.264: чи брати два буфери кадру YUV (малий кадр ≤ 260 КБ і не вимкнено в налаштуваннях)
static bool want_yuv2(const cfg_t *c) {
    int fs = clampi(video_fsize(c), 0, FSIZE_COUNT - 1);
    return c->codec == VC_H264 && c->yuv2buf && (size_t)FSIZES[fs].w * FSIZES[fs].h * 2 <= 260000;
}

static esp_err_t driver_init(int xclk_mhz, const cfg_t *c) {
    if (sccb_recover() != 0) return ESP_ERR_NOT_FOUND;
    if (s_init_failed) {
        // сенсор мовчить: драйвер сам вмикає PWDN лише на 10 мс, цього мало, щоб він скинув внутрішній стан після збою
        // живлення чи скидання посеред кадру. Тримаємо сенсор вимкненим пів секунди (без XCLK), потім драйвер запускає як звичайно.
        // 19.12.2026: самого PWDN мало — датчик підживлюється через підтяжки SDA/SCL і вивід XCLK, тож справжнього скидання не було
        // (допомагало лише вимкнення живлення плати). Тепер ці лінії на час паузи притиснуто до нуля, а пауза — 3 с.
        static const gpio_num_t LOW[] = {PIN_XCLK, PIN_SIOD, PIN_SIOC};
        gpio_reset_pin(PIN_PWDN);
        gpio_set_direction(PIN_PWDN, GPIO_MODE_OUTPUT);
        gpio_set_level(PIN_PWDN, 1);
        for (size_t i = 0; i < sizeof LOW / sizeof LOW[0]; i++) {
            gpio_reset_pin(LOW[i]);
            gpio_set_pull_mode(LOW[i], GPIO_FLOATING);
            gpio_set_level(LOW[i], 0);
            gpio_set_direction(LOW[i], GPIO_MODE_OUTPUT);
        }
        // решта ліній датчика — слабка підтяжка до нуля (34–39 — лише входи, підтяжок не мають)
        static const gpio_num_t PD[] = {PIN_Y2, PIN_Y3, PIN_Y4, PIN_Y5, PIN_VSYNC, PIN_HREF, PIN_PCLK};
        for (size_t i = 0; i < sizeof PD / sizeof PD[0]; i++) {
            gpio_set_direction(PD[i], GPIO_MODE_INPUT);
            gpio_set_pull_mode(PD[i], GPIO_PULLDOWN_ONLY);
        }
        static int n_off;  // перша пауза коротка, далі — 20 с: конденсатори стабілізаторів датчика розряджаються повільно
        int off_s = n_off++ ? 20 : 3;
        plat_sleep_ms(off_s * 1000);
        for (size_t i = 0; i < sizeof LOW / sizeof LOW[0]; i++) gpio_reset_pin(LOW[i]);
        for (size_t i = 0; i < sizeof PD / sizeof PD[0]; i++) gpio_set_pull_mode(PD[i], GPIO_FLOATING);
        plat_sleep_ms(20);
        gpio_set_level(PIN_PWDN, 0);
        plat_sleep_ms(50);
        LOGW(TAG, "датчик не відповідав — знеструмлено його на %d с (PWDN, лінії SDA/SCL/XCLK у нулі), пробую знову", off_s);
    }
    bool yuv = c->codec == VC_H264;
    int fs = clampi(video_fsize(c), 0, FSIZE_COUNT - 1);
    bool yuv2 = yuv && want_yuv2(c);
    camera_config_t cc = {
        .pin_pwdn = PIN_PWDN,
        .pin_reset = PIN_RESET,
        .pin_xclk = PIN_XCLK,
        .pin_sccb_sda = PIN_SIOD,
        .pin_sccb_scl = PIN_SIOC,
        .pin_d7 = PIN_Y9,
        .pin_d6 = PIN_Y8,
        .pin_d5 = PIN_Y7,
        .pin_d4 = PIN_Y6,
        .pin_d3 = PIN_Y5,
        .pin_d2 = PIN_Y4,
        .pin_d1 = PIN_Y3,
        .pin_d0 = PIN_Y2,
        .pin_vsync = PIN_VSYNC,
        .pin_href = PIN_HREF,
        .pin_pclk = PIN_PCLK,
        .xclk_freq_hz = xclk_mhz * 1000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = yuv ? PIXFORMAT_YUV422 : PIXFORMAT_JPEG,
        // MJPEG: буфери — під найбільшу роздільність (драйвер сам зменшить до межі сенсора); YUV — під вибрану
        .frame_size = yuv ? FS_MAP[fs] : FRAMESIZE_QXGA,
        .jpeg_quality = 10,
        // YUV: на малих кадрах (≤ 260 КБ) — два буфери й «останній кадр»: датчик знімає наступний кадр, поки кодер стискає
        // попередній (інакше цикл = очікування кадру ≈ 190 мс + кодер ≈ 140 мс: 3 кадр/с, а датчик здатен ≈ 8). На великих кадрах PSRAM
        // не вистачає на другий буфер — один буфер і «лише коли порожній»: драйвер не пише, поки кодер стискає (інакше він на тому ж ядрі з
        // вищим пріоритетом переписує кожен рядок наступного кадру й забирає в кодера час і PSRAM)
        .fb_count = yuv ? (yuv2 ? 2 : 1) : 4,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = yuv ? (yuv2 ? CAMERA_GRAB_LATEST : CAMERA_GRAB_WHEN_EMPTY) : CAMERA_GRAB_LATEST,
        // 2048×1536/5 ≈ 630 КБ на кадр: із запасом для якості 4..10
        .jpeg_buffer_size = 2048 * 1536 / 5,
    };
    s_yuv = yuv;
    s_drv_fs = yuv ? fs : -1;
    s_drv_y2 = yuv2;
    // у JPEG буфер усереднення кадрів не потрібен: він (до 614 КБ) не давав місця четвертому буферу HD — камера лишалась
    // мертвою після H.264 → MJPEG (заміряно на платі 15.12.2026)
    if (!yuv && s_tnr) {
        free(s_tnr);
        s_tnr = NULL;
        s_tnr_len = 0;
    }
    esp_err_t e = esp_camera_init(&cc);
    if (e == ESP_FAIL && yuv2) {  // не вистачило PSRAM на другий буфер YUV — як раніше, один
        LOGW(TAG, "бракує PSRAM для двох буферів YUV — один");
        cc.fb_count = 1;
        cc.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
        e = esp_camera_init(&cc);
    }
    // не вистачило PSRAM на 4 буфери JPEG — менше буферів, але камера працює (драйвер після збою сам себе вимикає)
    while (e == ESP_FAIL && !yuv && cc.fb_count > 2) {
        cc.fb_count--;
        LOGW(TAG, "бракує PSRAM для буферів кадру — пробую %d", (int)cc.fb_count);
        e = esp_camera_init(&cc);
    }
    s_fb_count = (int)cc.fb_count;
    s_init_failed = e != ESP_OK && e != ESP_FAIL;  // ESP_FAIL — нестача пам'яті, а не мовчання сенсора
    return e;
}

// XCLK: OV3660/OV5640 у JPEG — 20 МГц (під неї розраховані частоти драйвера); у YUV драйвер налаштований
// на 16 МГц (PCLK 8 МГц — стільки ESP32 встигає переписувати в PSRAM). Інші сенсори — з налаштувань.
static int drv_xclk(const cfg_t *c) {
    bool ov = s_caps.pid == OV3660_PID || s_caps.pid == OV5640_PID;
    if (ov) return c->codec == VC_H264 ? 16 : 20;
    return c->xclk;
}

static int64_t s_frame_interval_us(void) {
    cfg_lock();
    int fps = g_cfg.fps;
    cfg_unlock();
    if (fps <= 0) fps = 1;
    // коли нікого немає — 2 кадри/с: експозиція тримається, знімок готовий одразу
    if (media_consumers() == 0 && fps > 2) fps = 2;
    return 1000000 / fps;
}

// Вимкнути датчик по порядку: програмний сон → PWDN → і лише потім драйвер забирає такт XCLK. Раніше такт зникав посеред кадру
// (а при звичайному перезапуску плати датчик узагалі не зупиняли) — OV3660 зрідка після цього не відповідав на SCCB, і
// допомагало лише повне знеструмлення плати (15–16.12, 19.12.2026).
static void sensor_power_down(void) {
    sensor_t *s = esp_camera_sensor_get();
    if (s && s->set_reg && (s->id.PID == OV3660_PID || s->id.PID == OV5640_PID)) {
        s->set_reg(s, 0x3008, 0xFF, 0x42);
        plat_sleep_ms(80);  // дописати поточний кадр
    }
    gpio_set_direction(PIN_PWDN, GPIO_MODE_OUTPUT);
    gpio_set_level(PIN_PWDN, 1);
    plat_sleep_ms(10);
}

// Перед esp_restart(): датчик спить (PWDN тримає підтяжка плати), драйвер уже не потрібен
void plat_cam_park(void) {
    for (int i = 0; i < 40; i++) {
        if (!pthread_mutex_trylock(&s_mx)) {  // не відпускаємо: далі лише перезапуск
            sensor_power_down();
            return;
        }
        plat_sleep_ms(50);
    }
}

static int reinit_inner(void) {
    s_pause = true;
    media_video_flush();
    // Кадри JPEG — копії в PSRAM: драйвер їх не тримає, тож чекати клієнтів не треба. Раніше чекали завжди, і на слабкому Wi-Fi, де
    // регістратор або браузер увесь час щось дописують, камеру не вдавалось перезапустити зовсім: після зупинки на час підтвердження прошивки
    // вона лишалась вимкненою (повтори через 5 с, 60 с, 5 хв), а перегляди з автоперепідключенням займали всі слоти HTTP —
    // плата відповідала лише «503» (16.12.2026, прошивка 5 з 6 у серії). Лише в режимі YUV (H.264) клієнти тримають виходи кодера,
    // які venc_stop() звільняє, — там чекаємо.
    if (s_yuv) {
        for (int i = 0; i < 100 && media_video_held() > 0; i++) plat_sleep_ms(20);
        if (media_video_held() > 0) {
            LOGE(TAG, "кадри не повернуто — перезапуск камери відкладено");
            s_pause = false;
            return -1;
        }
    }
    pthread_mutex_lock(&s_fbmx);  // потік камери не в esp_camera_fb_get()
    pthread_mutex_lock(&s_mx);
    sensor_power_down();
    esp_camera_deinit();
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    if (s_yuv && c.codec != VC_H264) venc_stop();
    esp_err_t e = driver_init(drv_xclk(&c), &c);
    s_ok = e == ESP_OK;
    if (s_ok) {
        // під час запуску плати сенсор міг не відповісти — тоді його можливості ще не відомі
        sensor_t *sn = esp_camera_sensor_get();
        if (sn && sn->id.PID != s_caps.pid) set_caps(sn->id.PID);
        apply_locked(&c, true);
    }
    pthread_mutex_unlock(&s_mx);
    pthread_mutex_unlock(&s_fbmx);
    s_pause = false;
    LOGW(TAG, "перезапуск камери: %s", s_ok ? "успішно" : esp_err_to_name(e));
    if (s_ok) LOGI(TAG, "%s, %d буфер(и) в PSRAM; повторів запису в датчик (SCCB) від запуску: %d; внутрішня пам'ять: вільно %u, блок %u", s_yuv ? "YUV для H.264" : "JPEG",
                   s_fb_count, SCCB_Retries(), (unsigned)plat_heap_free(), (unsigned)plat_heap_block());
    return s_ok ? 0 : -1;
}

static int reinit(void) {
    plat_spawn_hold(1);
    int rc = reinit_inner();
    plat_sleep_ms(400);  // дати кодеру й драйверу осісти, поки нові потоки ще не беруть пам'ять
    plat_spawn_hold(0);
    return rc;
}

// Чи треба перезапустити драйвер: змінився кодек (JPEG ↔ YUV) або, в YUV, роздільність (інший розмір буферів)
static bool need_reinit(void) {
    cfg_lock();
    bool h = g_cfg.codec == VC_H264;
    int fs = video_fsize(&g_cfg);
    bool y2 = want_yuv2(&g_cfg);
    cfg_unlock();
    return h != s_yuv || (h && (clampi(fs, 0, FSIZE_COUNT - 1) != s_drv_fs || y2 != s_drv_y2));
}

// ---------- знімок JPEG у режимі H.264 ----------
// Хто чекає — збільшує s_jwait; потік камери стискає наступний кадр (frame2jpg) і будить усіх.
static pthread_mutex_t s_jmx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t s_jcv = PTHREAD_COND_INITIALIZER;
static volatile int s_jwait;
static uint8_t *s_jbuf;
static size_t s_jlen;
static uint32_t s_jgen;

uint8_t *plat_cam_jpeg(size_t *len, int timeout_ms) {
    if (!s_ok) return NULL;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    int64_t us = (int64_t)tv.tv_sec * 1000000 + tv.tv_usec + (int64_t)timeout_ms * 1000;
    struct timespec ts = {.tv_sec = (time_t)(us / 1000000), .tv_nsec = (long)(us % 1000000) * 1000};
    pthread_mutex_lock(&s_jmx);
    uint32_t gen = s_jgen;
    s_jwait++;
    while (s_jgen == gen)
        if (pthread_cond_timedwait(&s_jcv, &s_jmx, &ts) != 0) break;
    s_jwait--;
    uint8_t *b = NULL;
    if (s_jgen != gen && s_jbuf && (b = malloc(s_jlen)) != NULL) {
        memcpy(b, s_jbuf, s_jlen);
        *len = s_jlen;
    }
    pthread_mutex_unlock(&s_jmx);
    return b;
}

static void make_jpeg(camera_fb_t *fb) {
    cfg_lock();
    int q = g_cfg.quality;
    cfg_unlock();
    // frame2jpg: якість 0..100 (більше — краще), у налаштуваннях MJPEG — 4..63 (менше — краще)
    int pq = clampi(100 - (q - 4) * 60 / 59, 40, 95);
    uint8_t *out = NULL;
    size_t n = 0;
    bool ok = frame2jpg(fb, (uint8_t)pq, &out, &n);
    pthread_mutex_lock(&s_jmx);
    free(s_jbuf);
    s_jbuf = ok ? out : NULL;
    s_jlen = ok ? n : 0;
    if (!ok) free(out);
    s_jgen++;
    pthread_cond_broadcast(&s_jcv);
    pthread_mutex_unlock(&s_jmx);
    if (!ok) LOGE(TAG, "знімок JPEG із кадру YUV не вдався");
}

// ---------- H.264 не запустився — назад на MJPEG ----------
// Буфери YUV не вмістилися в пам'ять або датчик у YUV не віддає кадрів: камера сама вмикає MJPEG (у робочих
// налаштуваннях, не збережених), щоб ніколи не лишитися без відео. Причину видно у «Відео» і в журналі.
static char s_h264_fail[112];
const char *plat_cam_h264_fail(void) { return s_h264_fail; }

static void h264_fallback(const char *why) {
    cfg_lock();
    int fs = video_fsize(&g_cfg);
    g_cfg.codec = VC_JPEG;
    cfg_unlock();
    snprintf(s_h264_fail, sizeof s_h264_fail, "H.264 на %d×%d не запустився: %s — камера повернулась на MJPEG",
             FSIZES[fs].w, FSIZES[fs].h, why);
    LOGE(TAG, "%s", s_h264_fail);
    cfg_apply(G_STREAMS);  // регістратор перепід'єднається й отримає MJPEG
}

int plat_cam_reg(int reg) {
    int v = -1;
    pthread_mutex_lock(&s_mx);
    sensor_t *s = esp_camera_sensor_get();
    if (s_ok && s && s->get_reg) v = s->get_reg(s, reg, 0xFF);
    pthread_mutex_unlock(&s_mx);
    return v;
}

// ---------- зупинка на час запису прошивки ----------
static volatile bool s_hold;

void plat_cam_hold(bool on) {
    if (on) {
        if (s_hold) return;
        s_hold = true;  // потік камери більше нічого не робить
        s_pause = true;
        media_video_flush();
        // Кадри JPEG віддаються клієнтам без копіювання (буфер драйвера повертається, коли клієнт дописав). Якщо
        // зупинити драйвер, поки хтось ще пише кадр у слабкий Wi-Fi (регістратор, перегляд), потім esp_camera_fb_return()
        // потрапить у вже звільнену чергу кадрів → «сторожовий таймер переривань» посеред запису прошивки (16.12.2026,
        // та сама адреса черги, що в падінні 15.12; а після скидання посеред кадру сенсор перестав відповідати на SCCB).
        // Тому чекаємо до 10 с; якщо клієнти так і не віддали кадри — драйвер не чіпаємо (запис прошивки йде при працюючій камері).
        // (з 1.2.2 кадри JPEG — копії в PSRAM, тож драйвер клієнти не тримають; чекаємо лише на кадри H.264 з кодера)
        for (int i = 0; i < 100 && s_yuv && media_video_held() > 0; i++) {
            if (i % 25 == 0) media_video_flush();
            plat_sleep_ms(20);
        }
        bool busy = s_yuv && media_video_held() > 0;
        if (busy) LOGW(TAG, "клієнти ще тримають кадри — драйвер камери не зупиняю на час запису прошивки");
        pthread_mutex_lock(&s_fbmx);  // дочекатись, поки потік камери вийде з esp_camera_fb_get()
        pthread_mutex_lock(&s_mx);
        if (s_ok && !busy) {
            sensor_power_down();
            esp_camera_deinit();
            s_ok = false;
        }
        pthread_mutex_unlock(&s_mx);
        pthread_mutex_unlock(&s_fbmx);
        if (s_yuv && !s_ok) venc_stop();
        s_pause = false;
        LOGI(TAG, "датчик %s на час запису прошивки", s_ok ? "лишено працювати (клієнти тримають кадри)" : "зупинено");
    } else {
        if (!s_hold) return;
        reinit();  // s_hold ще true — потік камери не втрутиться
        s_hold = false;
    }
}

// Часове усереднення кадру YUYV перед кодером H.264 (рекурсивний фільтр): ділянки, що не змінилися, усереднюються з
// попереднім кадром (різниця до 6 — у чверть, до 14 — навпіл), рух (різниця більша) іде без змін — шлейфу немає.
// «Зерно» сенсора в темряві зникає на нерухомій сцені, а кодеру лишається менше залишків для кодування.
static void tnr_yuyv(uint8_t *p, size_t len) {
    if (len != s_tnr_len || !s_tnr) {  // перший кадр або нова роздільність
        free(s_tnr);
        s_tnr = heap_caps_malloc(len, MALLOC_CAP_SPIRAM);
        s_tnr_len = s_tnr ? len : 0;
        if (s_tnr) memcpy(s_tnr, p, len);
        return;
    }
    for (size_t i = 0; i < len; i++) {
        int d = (int)p[i] - s_tnr[i], ad = d < 0 ? -d : d;
        int v = ad < 6 ? s_tnr[i] + d / 4 : ad < 14 ? s_tnr[i] + d / 2 : p[i];
        p[i] = s_tnr[i] = (uint8_t)v;
    }
}

static volatile uint32_t s_dsent, s_dskip;  // за останню секунду: кадрів віддано клієнтам / пропущено ними (для «доходить до глядачів»)

void plat_cam_deliv(uint32_t *sent, uint32_t *skip) {
    *sent = s_dsent;
    *skip = s_dskip;
}

// піднімає (d>0) або опускає нижню межу числа якості й одразу ставить на датчик
static void q_floor_move(int d, const char *why) {
    int nf = clampi(s_q_floor + d, s_q_floor_init, 63);
    if (nf == s_q_floor) return;
    int old = s_q_floor;
    s_q_floor = nf;
    int fs = fsize_clamp(s_caps.pid, video_fsize(&g_cfg));
    if (fs >= 0 && fs < 32) s_q_floor_learned[fs] = (short)nf;
    cfg_lock();
    int q0 = g_cfg.quality;
    cfg_unlock();
    pthread_mutex_lock(&s_mx);
    sensor_t *sn = esp_camera_sensor_get();
    if (sn && s_ok) sn->set_quality(sn, eff_quality(q0));
    pthread_mutex_unlock(&s_mx);
    LOGW(TAG, "JPEG: нижня межа числа якості %d → %d (%s)", old, nf, why);
}

static void auto_quality_tick(void) {
    // межа каналу датчика: кадри вже кілька секунд малі, а межа утримує якість — повертаємо по одиниці
    if (!s_yuv && s_q_floor > s_q_floor_init) {
        cfg_lock();
        int q0 = g_cfg.quality;
        cfg_unlock();
        bool binding = q0 + s_q_extra <= s_q_floor;
        if (binding && s_fmax > 0 && s_fmax < JPEG_FRAME_MAX * 55 / 100) {
            if (++s_floor_calm >= 60) {
                s_floor_calm = 0;
                q_floor_move(-1, "кадри давно малі");
            }
        } else {
            s_floor_calm = 0;
        }
    }
    s_fmax = 0;
    uint32_t sent, skip;
    media_net_take(&sent, &skip);
    s_dsent = sent;
    s_dskip = skip;
    cfg_lock();
    bool on = g_cfg.auto_q;
    int q0 = g_cfg.quality;
    cfg_unlock();
    int old = s_q_extra;
    uint32_t total = sent + skip;
    if (s_yuv || !on) {
        s_q_extra = 0;
    } else if (total >= 5 && skip * 100 >= total * 10) {
        s_q_calm = 0;
        int step = skip * 100 >= total * 40 ? 6 : 3;
        int room = 40 - q0;
        s_q_extra = clampi(s_q_extra + step, 0, room > 0 ? room : 0);
    } else if (total >= 5 && skip * 100 <= total * 2) {
        if (s_q_extra > 0 && ++s_q_calm >= 5) s_q_extra = clampi(s_q_extra - 3, 0, 40), s_q_calm = 0;
    } else {
        s_q_calm = 0;
    }
    if (s_q_extra == old) return;
    pthread_mutex_lock(&s_mx);
    sensor_t *s = esp_camera_sensor_get();
    if (s && s_ok) s->set_quality(s, eff_quality(q0));
    pthread_mutex_unlock(&s_mx);
    LOGI(TAG, "Wi-Fi: стиснення JPEG %d → %d (клієнти пропустили %u з %u кадрів)", q0 + old, q0 + s_q_extra,
         (unsigned)skip, (unsigned)total);
}

int plat_cam_q_extra(void) { return s_yuv ? 0 : s_q_extra; }

static void grab_task(void *arg) {
    (void)arg;
    int64_t next = 0, light_at = 0, retry_at = 0;
    int fails = 0, tries = 0;
    for (;;) {
        if (s_pause || s_hold) {
            plat_sleep_ms(50);
            continue;
        }
        if (!s_ok) {
            // драйвер не запустився: не чекати перезавантаження — пробувати знову (зміна налаштувань теж підхопиться)
            int64_t t = plat_mono_us();
            if (t < retry_at) {
                plat_sleep_ms(100);
                continue;
            }
            // перші 3 спроби — щоп'ять секунд, далі щохвилини, потім щоп'ять хвилин: невдала спроба тримає замки камери до 12 с
            retry_at = t + (tries++ < 3 ? 5000000 : tries < 8 ? 60000000 : 300000000);
            if (s_yuv) h264_fallback("камера не ініціалізувалась (бракує пам'яті під кадр YUV або збій шини датчика, див. журнал)");
            if (reinit() == 0) tries = 0;
            next = 0;
            continue;
        }
        int64_t now = plat_mono_us();
        if (now < next) {
            int64_t d = next - now;
            plat_sleep_ms(d > 50000 ? 50 : (int)(d / 1000) + 1);
            continue;
        }
        if (need_reinit()) {
            cfg_lock();
            if (g_cfg.codec == VC_H264) s_h264_fail[0] = 0;  // H.264 увімкнено знову — нова спроба
            cfg_unlock();
            reinit();
            retry_at = 0;
            tries = 0;
            next = 0;
            fails = 0;
            continue;
        }
        // (було: «чекати, поки клієнти віддадуть буфери драйвера» — зупиняло камеру на 0,8 кадр/с, коли регістратор на слабкому
        // Wi-Fi тримав кадри. Тепер кадр JPEG одразу копіюється в PSRAM, а буфер драйвера повертається; обмеження — COPY_MAX)
        pthread_mutex_lock(&s_fbmx);
        // перевірка під замком: зупинку (OTA) могли запросити, поки ми готувались до кадру
        int64_t tg0 = plat_mono_us();
        camera_fb_t *fb = (s_pause || s_hold || !s_ok) ? NULL : esp_camera_fb_get();
        int64_t tg1 = plat_mono_us();
        pthread_mutex_unlock(&s_fbmx);
        if (fb && s_yuv) {  // H.264: скільки кадр чекає датчик, скільки йде на усереднення+кодер (раз на 5 с в журнал)
            static int64_t y_wait, y_work, y_at;
            static int y_n;
            if (s_y_t0) y_work += tg0 - s_y_t0;
            y_wait += tg1 - tg0;
            y_n++;
            if (!y_at) y_at = tg1;
            if (tg1 - y_at >= 5000000) {
                LOGI(TAG, "H.264, цикл на кадр: очікування кадру датчика %.0f мс, усереднення+кодер+решта %.0f мс (кадрів %d)",
                     (double)y_wait / 1000.0 / y_n, (double)y_work / 1000.0 / (y_n > 1 ? y_n - 1 : 1), y_n);
                y_wait = y_work = 0;
                y_n = 0;
                y_at = tg1;
            }
        }

        if (!fb && (s_pause || s_hold || !s_ok)) continue;
        if (!fb) {
            media_video_error();
            if (s_yuv && ++fails >= 3) {  // у YUV кадр або йде одразу, або не піде зовсім — не чекати 20 с
                h264_fallback("датчик не віддає кадри YUV (шина не встигає)");
                fails = 0;
                continue;
            }
            if (!s_yuv && fails == 1 && eff_quality(g_cfg.quality) < 40) {
                // два таймаути поспіль (≈8 с без кадру) при «дорогій» якості — це межа каналу датчика, а не обрив шлейфа
                q_floor_move(6, "камера не віддає кадри — якість завелика");
            }
            if (!s_yuv && ++fails >= 5) {
                LOGE(TAG, "камера не віддає кадри");
                if (reinit() != 0) plat_sleep_ms(2000);
                fails = 0;
            }
            continue;
        }
        if (s_yuv) {
            if (fb->format != PIXFORMAT_YUV422 || fb->len < (size_t)fb->width * fb->height * 2) {
                esp_camera_fb_return(fb);
                media_video_error();
                continue;
            }
            fails = 0;
            // діагностика (раз на 3 с): чи справжній кадр приходить із датчика, а не чорний/порожній
            static int64_t s_yd_at;
            if (now - s_yd_at >= 3000000) {
                s_yd_at = now;
                const uint8_t *q = fb->buf;
                size_t total = (size_t)fb->width * fb->height * 2;
                unsigned ymin = 255, ymax = 0, nz = 0;
                uint64_t ys = 0, us = 0, vs = 0, n = 0;
                for (size_t i = 0; i + 3 < total; i += 64) {  // кожні 16 пікселів: Y0 U Y1 V
                    unsigned y = q[i], u = q[i + 1], v = q[i + 3];
                    ys += y; us += u; vs += v; n++;
                    if (y < ymin) ymin = y;
                    if (y > ymax) ymax = y;
                    if (y | u | v) nz++;
                }
                LOGI(TAG, "кадр YUV %ux%u, %u байт (формат %d): Y %u..%u, середня Y=%u U=%u V=%u, ненульових %u з %u; перші байти %02x %02x %02x %02x",
                     (unsigned)fb->width, (unsigned)fb->height, (unsigned)fb->len, (int)fb->format, ymin, ymax,
                     n ? (unsigned)(ys / n) : 0, n ? (unsigned)(us / n) : 0, n ? (unsigned)(vs / n) : 0, nz, (unsigned)n,
                     q[0], q[1], q[2], q[3]);
            }
            int64_t ts = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
            if (ts <= 0 || ts > plat_mono_us()) ts = plat_mono_us();
            if (g_cfg.tnr) tnr_yuyv(fb->buf, (size_t)fb->width * fb->height * 2);
            h264e_pic_t pic = {.fmt = H264E_YUYV, .packed = fb->buf, .pstride = (int)fb->width * 2};
            venc_frame(&pic, (int)fb->width, (int)fb->height, ts);
            if (s_jwait > 0) make_jpeg(fb);
            esp_camera_fb_return(fb);
            s_y_t0 = plat_mono_us();
        } else {
            if (fb->len < 128 || fb->buf[0] != 0xFF || fb->buf[1] != 0xD8) {
                esp_camera_fb_return(fb);
                media_video_error();
                continue;
            }
            fails = 0;
            if ((int)fb->len > s_fmax) s_fmax = (int)fb->len;
            {
                static int over;
                if ((int)fb->len > JPEG_FRAME_MAX) {
                    if (++over >= 2) {
                        over = 0;
                        q_floor_move(3, "кадр завеликий для каналу датчика");
                    }
                } else {
                    over = 0;
                }
            }
            // Кадр копіюється в PSRAM, буфер драйвера повертається одразу: інакше повільний клієнт (регістратор у слабкому
            // Wi-Fi) тримає буфери секундами, у драйвера не лишається вільних і камера зупиняється (fps 0, «held 3», 16.12.2026)
            vframe_t *f = media_vframe_alloc();
            uint8_t *cp = NULL;
            if (f && fb->len + 8 + __atomic_load_n(&s_copy_bytes, __ATOMIC_RELAXED) <= COPY_MAX)
                cp = heap_caps_malloc(fb->len + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!cp) {  // немає вільного місця для копії (клієнти не встигають) — кадр пропускаємо
                if (f) media_video_release(f);
                esp_camera_fb_return(fb);
                s_copy_drops++;
                plat_sleep_ms(5);
                continue;
            }
            *(uint32_t *)cp = (uint32_t)fb->len;
            memcpy(cp + 8, fb->buf, fb->len);
            __atomic_add_fetch(&s_copy_bytes, (uint32_t)fb->len + 8, __ATOMIC_RELAXED);
            f->data = cp + 8;
            f->len = fb->len;
            f->w = (uint16_t)fb->width;
            f->h = (uint16_t)fb->height;
            f->ts_us = (int64_t)fb->timestamp.tv_sec * 1000000 + fb->timestamp.tv_usec;
            if (f->ts_us <= 0 || f->ts_us > plat_mono_us()) f->ts_us = plat_mono_us();
            f->priv = cp;
            f->free_fn = jpeg_copy_free;
            esp_camera_fb_return(fb);
            media_video_publish(f);
        }
        if (now - light_at >= 1000000) {
            light_at = now;
            auto_quality_tick();
            pthread_mutex_lock(&s_mx);
            s_light = measure_light_locked();
            pthread_mutex_unlock(&s_mx);
        }
        int64_t iv = s_frame_interval_us();
        next = (next && now - next < iv) ? next + iv : now + iv;
    }
}

int camera_start(void) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    esp_err_t e = driver_init(c.xclk, &c);
    if (e != ESP_OK) {
        LOGE(TAG, "камеру не знайдено: %s (перевірте шлейф)", esp_err_to_name(e));
        s_ok = false;
    } else {
        sensor_t *s = esp_camera_sensor_get();
        set_caps(s ? s->id.PID : 0);
        // частоти PLL драйвера OV3660/OV5640 розраховані на XCLK 20 МГц (інша дає смуги, «не ті» кадр/с)
        int xk = drv_xclk(&c);
        if (s && (s_caps.pid == OV3660_PID || s_caps.pid == OV5640_PID) && c.xclk != xk) {
            s->set_xclk(s, LEDC_TIMER_0, xk);
            if (!s_yuv) LOGW(TAG, "XCLK %d МГц не підходить для %s — %d МГц", c.xclk, s_caps.sensor, xk);
        }
        LOGI(TAG, "сенсор %s (PID 0x%04X), %s, %d буфер(и) в PSRAM", s_caps.sensor, s_caps.pid,
             s_yuv ? "YUV для H.264" : "JPEG", s_fb_count);
        s_ok = true;
        pthread_mutex_lock(&s_mx);
        apply_locked(&c, true);
        pthread_mutex_unlock(&s_mx);
    }
    plat_thread("cam", grab_task, NULL, 8192, 6, 1);  // H.264: кодер тримає макроблок (~2 КБ) на стеку
    return s_ok ? 0 : -1;
}
