// Спільні оголошення IP-камери: налаштування, групи змін, журнал.
// Код у src/ (крім *_esp.c і main.c) переносний: збирається і для ESP32, і для імітатора на Mac (host/).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#define FW_NAME "esp32cam-ipcam"
#define FW_VERSION "1.4.2"
#define MANUFACTURER "ESP32-CAM"
#define MODEL_NAME "ESP32-CAM IPC"

// ---------- журнал ----------
void log_init(void);
void log_write(char lvl, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
size_t log_prev_copy(char *dst, size_t cap);  // хвіст журналу ДО останнього перезапуску (після падіння — що було перед ним)
size_t log_copy(char *dst, size_t cap);  // останні рядки журналу (кільце в пам'яті)
void log_raw(const char *s, size_t n);   // сирий текст у кільце (для перехоплення ESP_LOG)
#define LOGI(tag, ...) log_write('I', tag, __VA_ARGS__)
#define LOGW(tag, ...) log_write('W', tag, __VA_ARGS__)
#define LOGE(tag, ...) log_write('E', tag, __VA_ARGS__)

// ---------- роздільність ----------
typedef struct {
    const char *name;
    uint16_t w, h;
} fsize_t;
extern const fsize_t FSIZES[];
// Найбільша частота кадрів, яку сенсор дає на цій роздільності (×10, 0 — невідомо).
int fsize_fps_max(int pid, int fsize);
extern const int FSIZE_COUNT;
int fsize_find(int w, int h);  // індекс або -1
#define FSIZE_MAX_COUNT 24
bool fsize_allowed(int pid, int i);   // чи дає сенсор з цим PID такий режим
bool acodec_ok(int ac);  // чи є такий кодек звуку на цій платі (AAC — лише в імітаторі)
int fsize_h264_good_for(int i);  // режим H.264 з ≥5 кадр/с, найближчий до побажаного
bool fsize_h264_good(int i);          // H.264 від 2,5 кадр/с — те, що пропонуємо регістратору
bool fsize_h264_ok(int i);            // чи потягне цей режим власний кодер H.264
int fsize_h264_for(int i);            // режим для H.264, найближчий до побажаного (як video_fsize())
int fsize_h264_largest(void);         // найбільший режим, який потягне кодер H.264
int fsize_h264_fps(int i);            // H.264: скільки кадр/с дає режим (×10, заміряно на платі), 0 — не для H.264
int fsize_sorted(uint8_t *out);       // індекси за зростанням площі кадру → кількість
int fsize_clamp(int pid, int i);      // найближчий дозволений режим
int fsize_largest(int pid);           // найбільший за площею режим сенсора

// ---------- аудіокодеки RTSP ----------
enum { AC_PCMU = 0, AC_PCMA, AC_L16, AC_AAC16, AC_AAC32, AC_COUNT };
extern const char *const ACODEC_NAMES[];
int acodec_rate(int ac);       // частота дискретизації кодека
int acodec_capture_rate(int ac);  // частота захоплення з мікрофона

// ---------- налаштування ----------
typedef struct {
    // система
    char devname[48];
    char location[48];
    char hostname[32];
    char admin_user[32];
    char admin_pass[64];
    char tz[64];
    char ntp[64];
    bool ntp_on;
    // мережа
    char wifi_ssid[33];
    char wifi_pass[65];
    bool dhcp;
    char ip[16], mask[16], gw[16], dns[16];
    uint16_t http_port;
    uint16_t rtsp_port;
    bool rtsp_auth;
    bool onvif_on;
    bool wsd_on;
    bool ap_fallback;
    char ap_pass[65];
    // відео
    uint8_t fsize;     // індекс у FSIZES
    uint8_t quality;   // якість JPEG сенсора 4..63 (менше — краще)
    uint8_t fps;       // межа кадрів основного потоку
    uint8_t sub_fps;   // межа кадрів додаткового потоку
    uint8_t cam_drive; // сила вихідних сигналів камери 0..3 (0 — найслабша): сильні фронти XCLK/даних глушать приймач Wi-Fi
    uint8_t xclk;      // частота XCLK, МГц (OV3660/OV5640 — завжди 20: на неї розраховані частоти драйвера)
    bool turbo;        // не діє з 1.2.0: підвищена частота OV3660 давала на платі смуги в кадрі
    uint8_t codec;     // VC_JPEG — MJPEG із сенсора; VC_H264 — власний кодер H.264 (h264enc.c, venc.c)
    uint8_t h264_q;    // H.264: якість (QP) 18..40, менше — краще й більший потік
    uint16_t h264_kbps;  // H.264: межа потоку, кбіт/с (0 — без межі)
    uint8_t gop;       // H.264: повний кадр кожні gop секунд
    bool tnr;          // H.264: усереднення з попереднім кадром (менше «зерна» й менший потік), рух не чіпає
    bool yuv2buf;      // H.264: два буфери кадру на малих розмірах — датчик знімає, поки кодер стискає (≈ у 2 рази більше кадр/с)
    uint8_t wifi_txp;  // потужність передавача Wi-Fi, дБм (2…20): слабке живлення плати «заїдає» радіо на повній потужності
    uint8_t rtsp_tr;   // транспорт RTSP: 0 — як просить клієнт, 1 — лише UDP, 2 — лише TCP (відмова 461 — клієнт повторює іншим)
    bool wifi_ampdu;   // агрегація кадрів Wi-Fi (AMPDU): швидше, але на деяких роутерах дає зупинки потоку по 0,5–1 с; діє після перезапуску
    bool wifi_ht40;    // канал 40 МГц (швидше в чистому ефірі, гірше в забитому); типово 20 МГц
    bool onvif_set;    // чи дозволено регістратору (ONVIF SetVideoEncoderConfiguration) змінювати розділність, кадр/с, стиснення, кодек; типово так
    bool onvif_h264;   // чи пропонувати H.264 регістратору (ONVIF) і приймати його запит; типово ні — власний кодер плати дає лише 2–6 кадр/с, а Synology обирає H.264 сам
    bool relay_on;     // ONVIF каже регістратору «H.264 + G.711, потік на ретрансляторі» (bridge/ перекодовує MJPEG камери в H.264 і віддає з тим самим звуком): єдиний спосіб дати звук у Synology при HD
    char relay_host[64];  // адреса ретранслятора: IP або ім'я, за потреби :порт (типово 8554), шлях /cam
    char relay_clients[64];  // IP регістраторів, яким потрібен ретранслятор (через кому); решта клієнтів — завжди напряму з камери
    char onvif_ctl[64];      // IP регістраторів, яким дозволено ЗМІНЮВАТИ налаштування камери (порожньо — будь-якому)
    char h264_alias[64];     // IP регістраторів, що не беруть JPEG у ONVIF (Hikvision): їм ONVIF показує H.264, потік — MJPEG камери
    bool mic_stream;   // RTSP-потік /audio: крихітне H.264-відео (значок) + звук G.711 — єдиний спосіб дати мікрофон Synology, який не приймає звук при MJPEG
    bool auto_q;       // MJPEG: сама підвищувати стиснення JPEG, коли Wi-Fi не встигає віддати кадри, і повертати назад, коли встигає
    bool mqtt_on;         // MQTT: публікувати рух, доступність і сигнал Wi-Fi (Home Assistant)
    bool mqtt_ha;         // і «автовиявлення» Home Assistant (homeassistant/…/config)
    uint16_t mqtt_port;   // типово 1883
    char mqtt_host[64];   // адреса брокера (IP або ім'я)
    char mqtt_user[32];
    char mqtt_pass[64];
    char mqtt_topic[64];  // префікс тем; порожньо — ipcam/<ім'я в мережі>
    bool motion_on;    // детекція руху (лише MJPEG): події для регістратора (ONVIF) і позначка в статусі
    uint8_t motion_sens;  // чутливість 1…10 (типово 5)
    uint8_t motion_hold;  // скільки секунд після останнього руху вважати, що рух триває (3…120, типово 10)
    // зображення
    int8_t brightness, contrast, saturation, sharpness, ae_level, denoise;
    bool awb, awb_gain, aec, aec2, agc, hmirror, vflip, lenc, bpc, wpc, raw_gma, dcw;
    uint8_t wb_mode, special;
    uint16_t aec_value;
    uint8_t agc_gain;
    uint16_t gainceiling;
    uint8_t led_mode;   // 0 вимк., 1 увімк., 2 авто (вмикається в темряві) — light.h
    uint8_t led_level;  // 0..100 %
    uint8_t led_thr;    // поріг темряви: освітленість 0..100, увімкнути при ≤ порогу
    uint8_t led_delay;  // скільки секунд має бути темно, перш ніж увімкнути
    uint8_t led_type;   // що на GPIO4: 0 білий світлодіод плати, 1 ІЧ-підсвітка (через транзистор) — light.h
    uint8_t night;      // нічний режим (чорно-біле): 0 вимк., 1 авто (у темряві), 2 завжди
    // звук
    bool audio_on;
    uint8_t acodec;
    int8_t again;       // підсилення, дБ
    bool hpf;           // зріз низьких (гул, постійна складова)
    bool agc_audio;     // автопідсилення
    uint8_t mic_ch;     // 0 лівий (L/R на GND), 1 правий
    uint8_t mic_shift;  // зсув вибірки: 8 — INMP441/ICS-43434, 14 — SPH0645
    int8_t pin_sck, pin_ws, pin_sd;
    uint8_t upd_mode;    // оновлення з GitHub: 0 вимк., 1 лише повідомляти, 2 ставити вночі (update.h)
    char upd_tried[16];  // версія, яку вже ставили за розкладом: не прижилась — сама вдруге не ставиться
} cfg_t;

enum {
    G_SYS = 1 << 0,
    G_NET = 1 << 1,
    G_VIDEO = 1 << 2,
    G_IMAGE = 1 << 3,
    G_AUDIO = 1 << 4,
    G_LED = 1 << 5,
    G_TIME = 1 << 6,
    G_STREAMS = 1 << 7,  // зміни, після яких RTSP-клієнти мають переп'єднатися
    G_RADIO = 1 << 9,    // потужність і ширина каналу Wi-Fi: застосовуються наживо, без перепід'єднання
};

extern cfg_t g_cfg;
int video_fsize(const cfg_t *c);  // роздільність, яку дає камера з цими налаштуваннями
void cfg_defaults(cfg_t *c);
// JSON-рядок → налаштування (лише наявні ключі). Повертає маску змінених груп.
unsigned cfg_from_json(cfg_t *c, const char *json, char *err, size_t errcap);
// Налаштування → JSON. with_secrets: паролі відкрито (для збереження), інакше — лише ознаки «задано».
char *cfg_to_json(const cfg_t *c, bool with_secrets);  // malloc, звільняє викликач
void cfg_load(void);   // з пам'яті пристрою (або типові)
int cfg_save(void);    // явне збереження — лише за командою користувача
void cfg_lock(void);
void cfg_unlock(void);
void cfg_apply(unsigned groups);  // застосувати зміни до заліза/служб
bool cfg_setup_needed(void);      // пароль адміністратора ще не задано

// ---------- ідентичність пристрою ----------
void dev_uuid(char out[40]);    // urn:uuid з MAC
void dev_serial(char out[20]);
