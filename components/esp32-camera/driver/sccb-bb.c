/*
 * [esp23cam 1.3.14] Програмна шина датчика (SCCB, майстер I2C на двох виводах) замість контролера I2C з ESP-IDF.
 *
 * Чому: після повторного запуску датчика контролер I2C зависав («I2C bus is still busy but software timeout detected»), обидва ядра
 * завмирали, час FreeRTOS стояв (а саме ним драйвер міряє свій таймаут) — плата німіла назавжди, до кнопки RST (записано з порту
 * 19.12.2026). Найімовірніше, контролер засипав ядро 1 перериваннями (про таке пише й коментар у самому i2c_master.c: «the ACK_ERR
 * interrupt will occur endlessly»), а ядро 0 чекало ядро 1, щоб працювати з флешем, із зупиненим планувальником.
 * Тут переривань немає, кожне очікування обмежене, а «зайняту» шину звільняють 18 тактів SCL і STOP.
 * Частота ≈100 кГц; повний запуск OV3660 — близько 0,1 с.
 */
#include <stdbool.h>
#include <stdint.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sccb.h"

static const char *TAG = "sccb";

#define HALF_US 4          // півперіод; з викликами GPIO виходить ≈100 кГц
#define STRETCH_US 500     // скільки чекати, поки датчик відпустить SCL
#define TRIES 5

static int s_sda = -1, s_scl = -1;
static int s_retries;
static SemaphoreHandle_t s_lock;
static StaticSemaphore_t s_lock_mem;

int SCCB_Retries(void) { return s_retries; }

static inline void dly(void) { esp_rom_delay_us(HALF_US); }
static inline void sda(int v) { gpio_set_level((gpio_num_t)s_sda, v); }
static inline int sda_in(void) { return gpio_get_level((gpio_num_t)s_sda); }
static inline void scl_lo(void) { gpio_set_level((gpio_num_t)s_scl, 0); }
static bool scl_hi(void)
{
    gpio_set_level((gpio_num_t)s_scl, 1);
    for (int i = 0; i < STRETCH_US; i++) {
        if (gpio_get_level((gpio_num_t)s_scl)) return true;
        esp_rom_delay_us(1);
    }
    return false;
}

static void bus_stop(void)
{
    scl_lo();
    sda(0);
    dly();
    scl_hi();
    dly();
    sda(1);
    dly();
}

// Датчик, якого перервали посеред байта, тримає SDA: тактуємо, доки відпустить, і ставимо STOP
static bool bus_recover(void)
{
    sda(1);
    for (int i = 0; i < 18; i++) {
        scl_lo();
        dly();
        scl_hi();
        dly();
        if (sda_in() && i >= 8) break;
    }
    bus_stop();
    return sda_in() && gpio_get_level((gpio_num_t)s_scl);
}

static bool bus_start(void)
{
    sda(1);
    if (!scl_hi()) return false;
    dly();
    if (!sda_in()) return false;  // шину хтось тримає
    sda(0);
    dly();
    scl_lo();
    return true;
}

static bool wr_byte(uint8_t b)
{
    for (int i = 0; i < 8; i++, b <<= 1) {
        sda(b >> 7);
        dly();
        if (!scl_hi()) return false;
        dly();
        scl_lo();
    }
    sda(1);
    dly();
    if (!scl_hi()) return false;
    dly();
    bool ack = !sda_in();
    scl_lo();
    return ack;
}

static bool rd_byte(uint8_t *out, bool ack)
{
    uint8_t v = 0;
    sda(1);
    for (int i = 0; i < 8; i++) {
        dly();
        if (!scl_hi()) return false;
        dly();
        v = (uint8_t)(v << 1 | (sda_in() ? 1 : 0));
        scl_lo();
    }
    sda(ack ? 0 : 1);
    dly();
    if (!scl_hi()) return false;
    dly();
    scl_lo();
    sda(1);
    *out = v;
    return true;
}

static int s_stage;  // де перервалась передача: 0 — старт, 1 — адреса датчика, 2… — байти даних, 90 — читання

static bool xfer_once(uint8_t addr, const uint8_t *tx, int ntx, uint8_t *rx, int nrx)
{
    s_stage = 0;
    bool ok = bus_start();
    if (ok) s_stage = 1, ok = wr_byte((uint8_t)(addr << 1));
    for (int i = 0; ok && i < ntx; i++) s_stage = 2 + i, ok = wr_byte(tx[i]);
    bus_stop();  // SCCB: читання — дві окремі фази (запис адреси регістра, STOP, читання)
    if (ok && nrx) {
        s_stage = 90;
        ok = bus_start() && wr_byte((uint8_t)(addr << 1 | 1));
        for (int i = 0; ok && i < nrx; i++) ok = rd_byte(&rx[i], i < nrx - 1);
        bus_stop();
    }
    return ok;
}

static bool xfer(uint8_t addr, const uint8_t *tx, int ntx, uint8_t *rx, int nrx, int tries)
{
    if (s_sda < 0 || !s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = false;
    for (int k = 0; k < tries && !ok; k++) {
        if (k) {
            if (ntx) s_retries++;  // опитування адрес інших датчиків (ntx == 0) без відповіді — норма, не збій
            ESP_LOGD(TAG, "повтор %d: регістр %02x%02x, етап %d, SDA=%d", k, ntx ? tx[0] : 0, ntx > 1 ? tx[1] : 0, s_stage, sda_in());
            bus_recover();
            vTaskDelay(pdMS_TO_TICKS(k < 3 ? 2 : 10));
        }
        ok = xfer_once(addr, tx, ntx, rx, nrx);
    }
    xSemaphoreGive(s_lock);
    return ok;
}

int SCCB_Init(int pin_sda, int pin_scl)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutexStatic(&s_lock_mem);
    // SCL веде лише процесор (у SCCB датчик такт не притримує), тож вихід активний в обидва боки. Поодинокі збої біта лишаються,
    // коли працює Wi-Fi: близько 2 на ~600 записів повного запуску, без Wi-Fi — 0; перший же повтор їх виправляє (19.12.2026).
    gpio_config_t c = {
        .pin_bit_mask = 1ULL << pin_scl,
        .mode = GPIO_MODE_INPUT_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_set_level((gpio_num_t)pin_sda, 1);
    gpio_set_level((gpio_num_t)pin_scl, 1);
    esp_err_t e = gpio_config(&c);
    if (e != ESP_OK) return e;
    c.pin_bit_mask = 1ULL << pin_sda;
    c.mode = GPIO_MODE_INPUT_OUTPUT_OD;
    e = gpio_config(&c);
    if (e != ESP_OK) return e;
    s_sda = pin_sda, s_scl = pin_scl;
    esp_rom_delay_us(50);
    if (!bus_recover())
        ESP_LOGW(TAG, "шина датчика не вільна: SDA=%d SCL=%d", sda_in(), gpio_get_level((gpio_num_t)s_scl));
    return ESP_OK;
}

int SCCB_Use_Port(int i2c_num)
{
    (void)i2c_num;
    return ESP_ERR_NOT_SUPPORTED;  // чужого контролера I2C на цій платі немає
}

int SCCB_Deinit(void)
{
    if (s_sda < 0) return ESP_OK;
    gpio_set_direction((gpio_num_t)s_sda, GPIO_MODE_INPUT);
    gpio_set_direction((gpio_num_t)s_scl, GPIO_MODE_INPUT);
    s_sda = s_scl = -1;
    return ESP_OK;
}

int SCCB_Probe(uint8_t slv_addr) { return xfer(slv_addr, NULL, 0, NULL, 0, 2) ? ESP_OK : ESP_ERR_NOT_FOUND; }

uint8_t SCCB_Read(uint8_t slv_addr, uint8_t reg)
{
    uint8_t v = 0;
    if (!xfer(slv_addr, &reg, 1, &v, 1, TRIES)) ESP_LOGE(TAG, "R [%02x] fail", reg);
    return v;
}

int SCCB_Write(uint8_t slv_addr, uint8_t reg, uint8_t data)
{
    uint8_t b[2] = {reg, data};
    if (xfer(slv_addr, b, 2, NULL, 0, TRIES)) return 0;
    ESP_LOGE(TAG, "W [%02x]=%02x fail", reg, data);
    return -1;
}

uint8_t SCCB_Read16(uint8_t slv_addr, uint16_t reg)
{
    uint8_t b[2] = {(uint8_t)(reg >> 8), (uint8_t)reg}, v = 0;
    if (!xfer(slv_addr, b, 2, &v, 1, TRIES)) ESP_LOGE(TAG, "R [%04x] fail", reg);
    return v;
}

int SCCB_Write16(uint8_t slv_addr, uint16_t reg, uint8_t data)
{
    uint8_t b[3] = {(uint8_t)(reg >> 8), (uint8_t)reg, data};
    if (xfer(slv_addr, b, 3, NULL, 0, TRIES)) return 0;
    ESP_LOGE(TAG, "W [%04x]=%02x fail", reg, data);
    return -1;
}

uint16_t SCCB_Read_Addr16_Val16(uint8_t slv_addr, uint16_t reg)
{
    uint8_t b[2] = {(uint8_t)(reg >> 8), (uint8_t)reg}, v[2] = {0, 0};
    if (!xfer(slv_addr, b, 2, v, 2, TRIES)) ESP_LOGE(TAG, "R [%04x] fail", reg);
    return (uint16_t)(v[0] << 8 | v[1]);
}

int SCCB_Write_Addr16_Val16(uint8_t slv_addr, uint16_t reg, uint16_t data)
{
    uint8_t b[4] = {(uint8_t)(reg >> 8), (uint8_t)reg, (uint8_t)(data >> 8), (uint8_t)data};
    if (xfer(slv_addr, b, 4, NULL, 0, TRIES)) return 0;
    ESP_LOGE(TAG, "W [%04x]=%04x fail", reg, data);
    return -1;
}
