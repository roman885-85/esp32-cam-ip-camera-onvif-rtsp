// Мікрофон I2S (INMP441, ICS-43434, SPH0645) на периферії I2S1 (I2S0 зайнята камерою) і кодер AAC.
#include <string.h>

#include "audio.h"
#include "driver/i2s_std.h"
#include "esp_aac_enc.h"
#include "esp_heap_caps.h"
#include "plat.h"
#include "plat_esp.h"

#define TAG "mic"

static volatile bool s_restart = true;
static volatile bool s_hold;  // запис прошивки: мікрофон закрито (plat_audio_hold)
static i2s_chan_handle_t s_rx;
static int s_rate;

void plat_audio_apply(const cfg_t *c) {
    (void)c;
    s_restart = true;  // потік захоплення перечитає налаштування
}

static void close_rx(void) {
    if (!s_rx) return;
    i2s_channel_disable(s_rx);
    i2s_del_channel(s_rx);
    s_rx = NULL;
}

static bool pin_ok(int p) { return p == 2 || p == 4 || p == 12 || p == 13 || p == 14 || p == 15; }

static bool open_rx(const cfg_t *c, int rate) {
    if (!pin_ok(c->pin_sck) || !pin_ok(c->pin_ws) || !pin_ok(c->pin_sd)) {
        LOGE(TAG, "недопустимі виводи мікрофона %d/%d/%d", c->pin_sck, c->pin_ws, c->pin_sd);
        return false;
    }
    if (c->pin_sck == 4 || c->pin_ws == 4 || c->pin_sd == 4) plat_led_release();  // GPIO4 — ліхтарик
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
    cc.dma_desc_num = 6;
    cc.dma_frame_num = 320;
    if (i2s_new_channel(&cc, NULL, &s_rx) != ESP_OK) {
        LOGE(TAG, "I2S1 зайнятий");
        s_rx = NULL;
        return false;
    }
    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG((uint32_t)rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg =
            {
                .mclk = I2S_GPIO_UNUSED,
                .bclk = (gpio_num_t)c->pin_sck,
                .ws = (gpio_num_t)c->pin_ws,
                .dout = I2S_GPIO_UNUSED,
                .din = (gpio_num_t)c->pin_sd,
            },
    };
    esp_err_t e = i2s_channel_init_std_mode(s_rx, &sc);
    if (e == ESP_OK) e = i2s_channel_enable(s_rx);
    if (e != ESP_OK) {
        LOGE(TAG, "I2S: %s", esp_err_to_name(e));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return false;
    }
    LOGI(TAG, "мікрофон: SCK=%d WS=%d SD=%d, %d Гц", c->pin_sck, c->pin_ws, c->pin_sd, rate);
    return true;
}

void plat_audio_hold(bool on) {
    s_hold = on;
    s_restart = true;
    // дочекатися, поки потік захоплення закриє I2S1 (читання — щонайбільше 200 мс)
    for (int i = 0; on && s_rx && i < 30; i++) plat_sleep_ms(20);
}

static void capture_task(void *arg) {
    (void)arg;
    // 20 мс стерео 32-біт при найбільшій частоті 32 кГц: 640 кадрів × 8 байт
    const int max_frames = 640;
    int32_t *buf = heap_caps_malloc((size_t)max_frames * 8, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) {
        LOGE(TAG, "бракує пам'яті для звуку");
        return;
    }
    bool on = false;
    int silent_blocks = 0, fails = 0;
    for (;;) {
        if (s_restart) {
            s_restart = false;
            close_rx();
            cfg_lock();
            cfg_t c = g_cfg;
            cfg_unlock();
            on = c.audio_on && !s_hold;
            s_rate = audio_capture_rate();
            if (!on) {
                fails = 0;
            } else if (!open_rx(&c, s_rate)) {
                // Мить без внутрішньої пам'яті (перезапуск камери під кількома потоками) не має лишати камеру без звуку:
                // пробуємо знову через 1, 2, 4 … 32 с. До 1.3.15 друга спроба була лише після зміни налаштувань.
                on = false;
                int wait = 1 << (fails < 5 ? fails : 5);
                fails++;
                for (int i = 0; i < wait * 10 && !s_restart; i++) plat_sleep_ms(100);
                s_restart = true;
            } else {
                fails = 0;
            }
            silent_blocks = 0;
        }
        if (!on || !s_rx) {
            plat_sleep_ms(100);
            continue;
        }
        int frames = s_rate / 50;
        size_t got = 0;
        esp_err_t e = i2s_channel_read(s_rx, buf, (size_t)frames * 8, &got, 200);
        if (e != ESP_OK || got == 0) continue;
        int n = (int)(got / 8);
        // мить першої вибірки: зараз мінус тривалість прочитаного
        int64_t ts = plat_mono_us() - (int64_t)n * 1000000 / s_rate;
        // підказка в журнал, якщо обраний канал мовчить, а інший — ні
        if (silent_blocks >= 0) {
            int64_t e0 = 0, e1 = 0;
            for (int i = 0; i < n; i++) {
                int32_t l = buf[2 * i] >> 8, r = buf[2 * i + 1] >> 8;
                e0 += l < 0 ? -l : l;
                e1 += r < 0 ? -r : r;
            }
            cfg_lock();
            int ch = g_cfg.mic_ch;
            cfg_unlock();
            int64_t mine = ch ? e1 : e0, other = ch ? e0 : e1;
            if (mine == 0 && other > 0) {
                if (++silent_blocks == 100) {
                    LOGW(TAG, "обраний канал %s мовчить, а %s — ні: перемкніть «Канал мікрофона»",
                         ch ? "правий" : "лівий", ch ? "лівий" : "правий");
                    silent_blocks = -1;
                }
            } else if (mine == 0 && other == 0) {
                if (++silent_blocks == 250) {
                    LOGW(TAG, "з мікрофона самі нулі: перевірте підключення SD/SCK/WS і живлення");
                    silent_blocks = -1;
                }
            } else {
                silent_blocks = -1;  // сигнал є — більше не перевіряємо
            }
        }
        audio_feed(buf, n, ts);
    }
}

void audio_esp_init(void) { plat_thread("mic", capture_task, NULL, 4096, 8, 1); }

// ---------- AAC ----------
void *plat_aac_open(int rate, int bitrate) {
    esp_aac_enc_config_t c = ESP_AAC_ENC_CONFIG_DEFAULT();
    c.sample_rate = rate;
    c.channel = 1;
    c.bits_per_sample = 16;
    c.bitrate = bitrate;
    c.adts_used = false;
    void *h = NULL;
    if (esp_aac_enc_open(&c, sizeof c, &h) != ESP_AUDIO_ERR_OK) return NULL;
    return h;
}

int plat_aac_encode(void *h, const int16_t *pcm1024, uint8_t *out, int cap) {
    esp_audio_enc_in_frame_t in = {.buffer = (uint8_t *)pcm1024, .len = 1024 * 2};
    esp_audio_enc_out_frame_t o = {.buffer = out, .len = (uint32_t)cap};
    if (esp_aac_enc_process(h, &in, &o) != ESP_AUDIO_ERR_OK) return -1;
    return (int)o.encoded_bytes;
}

void plat_aac_close(void *h) { esp_aac_enc_close(h); }
