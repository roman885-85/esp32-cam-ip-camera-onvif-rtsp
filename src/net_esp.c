// Мережа ESP32: клієнт Wi-Fi з повторними спробами, запасна точка доступу для налаштування,
// перехоплення DNS (сторінка налаштування відкривається сама), mDNS, сканування мереж.
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_private/wifi.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "dhcpserver/dhcpserver.h"
#include "plat.h"
#include "plat_esp.h"
#include "util.h"
#include "wsd.h"

#define TAG "net"
#define AP_IP "192.168.4.1"
#define FALLBACK_AFTER_US (20LL * 1000000)   // без з'єднання 20 с — піднімаємо точку доступу
#define NO_AP_FALLBACK 1                       // мережу не знайдено (камеру перенесли) — точка доступу одразу
#define TRY_WITH_CLIENT_US (90LL * 1000000)    // до точки хтось під'єднаний: спроби лише раз на 90 с (див. supervisor)
#define AP_LINGER_US (120LL * 1000000)       // після з'єднання точка ще 2 хв, якщо до неї ніхто не під'єднаний

static esp_netif_t *s_sta, *s_ap;
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static volatile bool s_sta_ip, s_ap_on, s_scanning;
static bool s_sta_cfg;  // мережу для під'єднання задано
static int64_t s_lost_since, s_connected_since, s_next_try;
static int s_fails;
static volatile bool s_connecting;
static char s_ap_ssid[33];
static uint8_t s_last_reason;
static int s_no_ap;
static bool s_kick;  // налаштування мережі щойно змінено — спробувати під'єднатися негайно
static bool s_postponed;  // наступну спробу вже відкладено через клієнта на точці доступу
static bool s_mdns_ok;
static volatile bool s_dns_run;  // потік DNS живе (див. captive_dns)
static void captive_dns(void *arg);
static char s_ssid[33];  // задана мережа — для повідомлень

bool net_sta_connected(void) { return s_sta_ip; }
bool net_ap_active(void) { return s_ap_on; }

static const char *reason_str(uint8_t r) {
    switch (r) {
        case WIFI_REASON_NO_AP_FOUND: return "мережу не знайдено";
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return "невірний пароль або збій автентифікації";
        case WIFI_REASON_ASSOC_LEAVE: return "відключено";
        case WIFI_REASON_BEACON_TIMEOUT: return "втрачено сигнал";
        case WIFI_REASON_AUTH_EXPIRE: return "час автентифікації вийшов";
        case WIFI_REASON_CONNECTION_FAIL: return "збій з'єднання";
        default: return "інша причина";
    }
}

// ---------- точка доступу ----------
static void ap_config(void) {
    cfg_lock();
    char pass[65];
    str_copy(pass, sizeof pass, g_cfg.ap_pass);
    cfg_unlock();
    wifi_config_t ap = {0};
    str_copy((char *)ap.ap.ssid, sizeof ap.ap.ssid, s_ap_ssid);
    ap.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    if (strlen(pass) >= 8) {
        str_copy((char *)ap.ap.password, sizeof ap.ap.password, pass);
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }
    ap.ap.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_AP, &ap);
}

static void ap_start(void) {
    if (s_ap_on) return;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    ap_config();
    s_ap_on = true;
    LOGW(TAG, "точка доступу «%s» увімкнена: http://%s", s_ap_ssid, AP_IP);
}

static void ap_stop(void) {
    if (!s_ap_on) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    s_ap_on = false;
    LOGI(TAG, "точку доступу вимкнено (камера в мережі)");
}

// ---------- події ----------
static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *d = data;
        bool was = s_sta_ip;
        s_sta_ip = false;
        s_connecting = false;
        if (was) {
            s_lost_since = plat_mono_us();
            LOGW(TAG, "з'єднання з Wi-Fi втрачено (%s, код %d)", reason_str(d->reason), d->reason);
        } else if (d->reason != s_last_reason || s_fails % 20 == 0) {
            LOGW(TAG, "під'єднання не вдалося: %s (код %d)", reason_str(d->reason), d->reason);
        }
        s_last_reason = d->reason;
        s_fails++;
        s_no_ap = d->reason == WIFI_REASON_NO_AP_FOUND ? s_no_ap + 1 : 0;
        int backoff = s_fails < 3 ? 1000 : s_fails < 10 ? 3000 : 10000;
        s_next_try = plat_mono_us() + (int64_t)backoff * 1000;
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        s_sta_ip = true;
        s_connecting = false;
        s_fails = 0;
        s_no_ap = 0;
        s_last_reason = 0;
        s_connected_since = plat_mono_us();
        wifi_ap_record_t ap;
        int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
        LOGI(TAG, "у мережі: " IPSTR ", сигнал %d дБм, канал %d, точка %02X:%02X:%02X:%02X:%02X:%02X, режими %s%s%s", IP2STR(&e->ip_info.ip), rssi,
             ap.primary, ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5],
             ap.phy_11b ? "b" : "", ap.phy_11g ? "g" : "", ap.phy_11n ? "n" : "");
        wsd_announce();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        LOGI(TAG, "до точки доступу під'єднався " MACSTR, MAC2STR(e->mac));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        LOGI(TAG, "від точки доступу від'єднався " MACSTR, MAC2STR(e->mac));
    }
}

// Ширина каналу й потужність передавача — наживо. 20 МГц: у забитому діапазоні 2,4 ГГц (багато роутерів і камер)
// 40 МГц частіше дає повтори пакетів; потужність нижча за 20 дБм рятує, коли живлення плати слабке (піки передавача
// просаджують 3,3 В і радіо «заїдає»: швидкість 0,3–3 Мбіт/с замість 10+, 16.12.2026).
void plat_radio_apply(void) {
    cfg_lock();
    int txp = g_cfg.wifi_txp;
    bool ht40 = g_cfg.wifi_ht40;
    cfg_unlock();
    if (txp < 2) txp = 2;
    if (txp > 20) txp = 20;
    esp_wifi_set_bandwidth(WIFI_IF_STA, ht40 ? WIFI_BW_HT40 : WIFI_BW_HT20);
    esp_wifi_set_max_tx_power((int8_t)(txp * 4));
    int8_t got = 0;
    esp_wifi_get_max_tx_power(&got);
    wifi_ps_type_t ps = WIFI_PS_MAX_MODEM;
    esp_wifi_get_ps(&ps);
    LOGI(TAG, "радіо Wi-Fi: канал %d МГц, потужність %d дБм (драйвер: %.2f дБм), енергозбереження %s", ht40 ? 40 : 20, txp,
         got * 0.25, ps == WIFI_PS_NONE ? "вимкнено" : "УВІМКНЕНО");
}

// ---------- IP: DHCP або статична ----------
static void apply_ip(const cfg_t *c) {
    if (c->dhcp) {
        esp_err_t e = esp_netif_dhcpc_start(s_sta);
        if (e != ESP_OK && e != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) LOGE(TAG, "DHCP: %s", esp_err_to_name(e));
        return;
    }
    esp_netif_dhcpc_stop(s_sta);
    esp_netif_ip_info_t ip = {0};
    ip.ip.addr = ipaddr_addr(c->ip);
    ip.netmask.addr = ipaddr_addr(c->mask);
    ip.gw.addr = c->gw[0] ? ipaddr_addr(c->gw) : 0;
    if (esp_netif_set_ip_info(s_sta, &ip) != ESP_OK) LOGE(TAG, "не вдалося задати адресу %s", c->ip);
    const char *dns = c->dns[0] ? c->dns : c->gw;
    if (dns[0]) {
        esp_netif_dns_info_t d = {0};
        d.ip.type = ESP_IPADDR_TYPE_V4;
        d.ip.u_addr.ip4.addr = ipaddr_addr(dns);
        esp_netif_set_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &d);
    }
}

static void sta_config(const cfg_t *c) {
    wifi_config_t w = {0};
    str_copy((char *)w.sta.ssid, sizeof w.sta.ssid, c->wifi_ssid);
    str_copy((char *)w.sta.password, sizeof w.sta.password, c->wifi_pass);
    w.sta.threshold.authmode = WIFI_AUTH_OPEN;
    w.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    w.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    w.sta.pmf_cfg.capable = true;
    w.sta.pmf_cfg.required = false;
    esp_wifi_set_config(WIFI_IF_STA, &w);
}

void plat_net_apply(void) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    pthread_mutex_lock(&s_mx);
    s_sta_cfg = c.wifi_ssid[0] != 0;
    str_copy(s_ssid, sizeof s_ssid, c.wifi_ssid);
    s_no_ap = 0;
    if (s_sta_ip || s_connecting) esp_wifi_disconnect();
    s_sta_ip = false;
    s_connecting = false;
    sta_config(&c);
    apply_ip(&c);
    esp_netif_set_hostname(s_sta, c.hostname);
    if (s_ap_on) ap_config();
    s_fails = 0;
    s_next_try = 0;
    s_kick = true;
    s_lost_since = plat_mono_us();
    if (!s_sta_cfg) ap_start();
    pthread_mutex_unlock(&s_mx);
    if (s_mdns_ok) {
        mdns_service_port_set("_http", "_tcp", c.http_port);
        mdns_service_port_set("_rtsp", "_tcp", c.rtsp_port);
    }
    LOGI(TAG, "налаштування мережі застосовано: %s, %s", s_sta_cfg ? c.wifi_ssid : "(мережу не задано)",
         c.dhcp ? "DHCP" : c.ip);
}

void plat_names_apply(const cfg_t *c) {
    if (s_sta) esp_netif_set_hostname(s_sta, c->hostname);
    if (s_mdns_ok) {
        mdns_hostname_set(c->hostname);
        mdns_instance_name_set(c->devname);
    }
}

// ---------- нагляд: повторні спроби, запасна точка доступу ----------
static void supervisor(void *arg) {
    (void)arg;
    for (;;) {
        plat_sleep_ms(500);
        int64_t now = plat_mono_us();
        cfg_lock();
        bool fallback = g_cfg.ap_fallback;
        cfg_unlock();
        pthread_mutex_lock(&s_mx);
        if (s_ap_on && !s_dns_run) {
            s_dns_run = true;
            if (plat_thread("dns", captive_dns, NULL, 3072, 3, 0)) s_dns_run = false;
        }
        if (!s_sta_cfg) {
            ap_start();
        } else if (!s_sta_ip) {
            // Кожна спроба під'єднання — пошук мережі на всіх каналах: точка доступу на цей час перескакує каналами,
            // і телефон, з якого налаштовують камеру, втрачає з'єднання (сторінка не відповідає, пошук мереж
            // не вдається). Тому, поки до точки доступу хтось під'єднаний, пробуємо рідко.
            int clients = 0;
            if (s_ap_on) {
                wifi_sta_list_t l;
                if (esp_wifi_ap_get_sta_list(&l) == ESP_OK) clients = l.num;
            }
            // нові налаштування мережі (s_kick) пробуємо одразу, навіть коли телефон на точці доступу
            if (!s_connecting && !s_kick && clients > 0 && !s_postponed) {  // один раз після кожної спроби
                if (s_next_try < now + TRY_WITH_CLIENT_US) s_next_try = now + TRY_WITH_CLIENT_US;
                s_postponed = true;
            }
            if (!s_connecting && !s_scanning && now >= s_next_try) {
                s_connecting = true;
                s_kick = false;
                s_postponed = false;
                s_next_try = now + 15000000;  // якщо відповіді немає 15 с — пробуємо знову
                esp_wifi_connect();
            } else if (s_connecting && now >= s_next_try) {
                s_connecting = false;
            }
            if (fallback && !s_ap_on && (now - s_lost_since > FALLBACK_AFTER_US || s_no_ap >= NO_AP_FALLBACK)) {
                if (s_no_ap >= NO_AP_FALLBACK) LOGW(TAG, "мережу «%s» не знайдено — вмикаю точку доступу", s_ssid);
                ap_start();
            }
        } else if (s_ap_on) {
            wifi_sta_list_t l;
            int n = esp_wifi_ap_get_sta_list(&l) == ESP_OK ? l.num : 0;
            if (n == 0 && now - s_connected_since > AP_LINGER_US) ap_stop();
        }
        pthread_mutex_unlock(&s_mx);
    }
}

// ---------- DNS: на точці доступу будь-яке ім'я веде на камеру ----------
// Потік DNS живе лише поки ввімкнена точка доступу: його створює наглядач (supervisor), а сам він виходить, коли точку вимкнено
static void captive_dns(void *arg) {
    (void)arg;
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) {
        LOGE(TAG, "DNS для точки доступу не запустився");
        if (s >= 0) close(s);
        s_dns_run = false;
        return;
    }
    struct timeval tv = {.tv_sec = 1};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint32_t ap_ip = ipaddr_addr(AP_IP);
    uint8_t buf[512];
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int n = recvfrom(s, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (!s_ap_on) {  // точку доступу вимкнено — потік зайвий (3 КБ внутрішньої пам'яті): виходимо, наглядач створить знову, коли вона знадобиться
            close(s);
            s_dns_run = false;
            return;
        }
        if (n < 12) continue;
        // лише клієнти нашої точки доступу (192.168.4.x)
        if ((from.sin_addr.s_addr & htonl(0xFFFFFF00)) != (ap_ip & htonl(0xFFFFFF00))) continue;
        if (buf[2] & 0x80) continue;  // це відповідь, не запит
        int qd = (buf[4] << 8) | buf[5];
        if (qd != 1) continue;
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        if (p + 5 > n) continue;
        int qtype = (buf[p + 1] << 8) | buf[p + 2];
        int end = p + 5;
        buf[2] = 0x81, buf[3] = 0x80;          // відповідь, рекурсія доступна, без помилки
        buf[6] = 0, buf[7] = qtype == 1 ? 1 : 0;  // відповідей
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = end;
        if (qtype == 1) {
            uint8_t ans[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4};
            memcpy(ans + 12, &ap_ip, 4);
            memcpy(buf + end, ans, 16);
            len += 16;
        }
        sendto(s, buf, len, 0, (struct sockaddr *)&from, fl);
    }
}

// ---------- сканування ----------
int plat_wifi_scan(char *json, size_t cap) {
    pthread_mutex_lock(&s_mx);
    s_scanning = true;
    if (!s_sta_ip && s_connecting) {
        esp_wifi_disconnect();
        s_connecting = false;
    }
    pthread_mutex_unlock(&s_mx);
    wifi_scan_config_t sc = {.show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE};
    sc.scan_time.active.min = 60;
    sc.scan_time.active.max = 120;  // ~1,6 с на всі канали: телефон на точці доступу не встигає «відпасти»
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < 6 && e != ESP_OK; i++) {
        e = esp_wifi_scan_start(&sc, true);
        if (e == ESP_ERR_WIFI_STATE) esp_wifi_disconnect();  // ще триває спроба під'єднання — перериваємо
        if (e != ESP_OK) plat_sleep_ms(700);
    }
    uint16_t n = 0;
    wifi_ap_record_t *rec = NULL;
    if (e == ESP_OK) {
        esp_wifi_scan_get_ap_num(&n);
        if (n > 30) n = 30;
        rec = calloc(n ? n : 1, sizeof *rec);
        if (rec) esp_wifi_scan_get_ap_records(&n, rec);
        else n = 0;
    } else {
        LOGW(TAG, "сканування: %s", esp_err_to_name(e));
    }
    pthread_mutex_lock(&s_mx);
    s_scanning = false;
    s_next_try = s_ap_on ? plat_mono_us() + TRY_WITH_CLIENT_US : 0;  // не збивати телефон одразу після пошуку
    pthread_mutex_unlock(&s_mx);
    sbuf_t b;
    sb_init(&b, 1024);
    sb_add(&b, "[");
    int out = 0;
    for (int i = 0; i < n; i++) {
        if (!rec[i].ssid[0]) continue;
        bool dup = false;  // записи впорядковані за сигналом — лишаємо найсильніший
        for (int j = 0; j < i; j++)
            if (!strcmp((char *)rec[j].ssid, (char *)rec[i].ssid)) dup = true;
        if (dup) continue;
        if (out++) sb_add(&b, ",");
        sb_add(&b, "{\"ssid\":");
        sb_json_str(&b, (char *)rec[i].ssid);
        sb_printf(&b, ",\"rssi\":%d,\"ch\":%d,\"open\":%s}", rec[i].rssi, rec[i].primary,
                  rec[i].authmode == WIFI_AUTH_OPEN ? "true" : "false");
    }
    sb_add(&b, "]");
    free(rec);
    size_t l = b.len < cap - 1 ? b.len : cap - 1;
    memcpy(json, b.p, l);
    json[l] = 0;
    sb_free(&b);
    return (int)l;
}

// ---------- стан ----------
static void ip4str(uint32_t a, char out[16]) {
    esp_ip4_addr_t x = {.addr = a};
    snprintf(out, 16, IPSTR, IP2STR(&x));
}

void plat_net_info(plat_net_t *n) {
    memset(n, 0, sizeof *n);
    n->connected = s_sta_ip;
    n->ap_active = s_ap_on;
    if (s_sta_ip) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(s_sta, &ip) == ESP_OK) {
            ip4str(ip.ip.addr, n->ip);
            ip4str(ip.netmask.addr, n->mask);
            ip4str(ip.gw.addr, n->gw);
        }
        esp_netif_dns_info_t d;
        if (esp_netif_get_dns_info(s_sta, ESP_NETIF_DNS_MAIN, &d) == ESP_OK) ip4str(d.ip.u_addr.ip4.addr, n->dns);
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            str_copy(n->ssid, sizeof n->ssid, (char *)ap.ssid);
            n->rssi = ap.rssi;
            n->channel = ap.primary;
        }
    }
    if (s_ap_on) {
        str_copy(n->ap_ip, sizeof n->ap_ip, AP_IP);
        str_copy(n->ap_ssid, sizeof n->ap_ssid, s_ap_ssid);
    }
    uint8_t m[6];
    plat_mac(m);
    snprintf(n->mac, sizeof n->mac, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

// ---------- запуск ----------
void net_init(void) {
    cfg_lock();
    cfg_t c = g_cfg;
    cfg_unlock();
    uint8_t m[6];
    plat_mac(m);
    snprintf(s_ap_ssid, sizeof s_ap_ssid, "IPCam-%02X%02X", m[4], m[5]);

    ESP_ERROR_CHECK(esp_netif_init());
    plat_tcp_start();
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_sta = esp_netif_create_default_wifi_sta();
    s_ap = esp_netif_create_default_wifi_ap();
    esp_netif_set_hostname(s_sta, c.hostname);

    // DHCP точки доступу роздає камеру як DNS — телефон сам відкриє сторінку налаштування
    esp_netif_dhcps_stop(s_ap);
    esp_netif_dns_info_t d = {0};
    d.ip.type = ESP_IPADDR_TYPE_V4;
    d.ip.u_addr.ip4.addr = ipaddr_addr(AP_IP);
    esp_netif_set_dns_info(s_ap, ESP_NETIF_DNS_MAIN, &d);
    dhcps_offer_t offer = OFFER_DNS;
    esp_netif_dhcps_option(s_ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof offer);
    esp_netif_dhcps_start(s_ap);

    wifi_init_config_t wc = WIFI_INIT_CONFIG_DEFAULT();
    wc.ampdu_tx_enable = c.wifi_ampdu ? 1 : 0;  // агрегація при передачі (камера переважно передає); змінюється з перезапуском
    ESP_ERROR_CHECK(esp_wifi_init(&wc));
    esp_wifi_set_storage(WIFI_STORAGE_RAM);  // налаштування Wi-Fi не пишемо у флеш — лише наші, за командою
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);

    s_sta_cfg = c.wifi_ssid[0] != 0;
    str_copy(s_ssid, sizeof s_ssid, c.wifi_ssid);  // для повідомлень «мережу «…» не знайдено» з першого запуску
    esp_wifi_set_mode(s_sta_cfg ? WIFI_MODE_STA : WIFI_MODE_APSTA);
    if (!s_sta_cfg) {
        ap_config();
        s_ap_on = true;
        LOGW(TAG, "мережу не задано — точка доступу «%s», http://%s", s_ap_ssid, AP_IP);
    }
    sta_config(&c);
    apply_ip(&c);
    ESP_ERROR_CHECK(esp_wifi_start());
    esp_wifi_set_ps(WIFI_PS_NONE);  // без енергозбереження: рівний потік відео
    plat_radio_apply();  // ширина каналу (типово 20 МГц) і потужність передавача з налаштувань
    s_lost_since = plat_mono_us();

    if (mdns_init() == ESP_OK) {
        s_mdns_ok = true;
        mdns_hostname_set(c.hostname);
        mdns_instance_name_set(c.devname);
        mdns_service_add(NULL, "_http", "_tcp", c.http_port, NULL, 0);
        mdns_service_add(NULL, "_rtsp", "_tcp", c.rtsp_port, NULL, 0);
    }
    plat_thread("net", supervisor, NULL, 3584, 5, 0);
}

int plat_wifi_diag(char *buf, int cap) {
    wifi_phy_mode_t pm = 0;
    const char *phy = "?";
    if (esp_wifi_sta_get_negotiated_phymode(&pm) == ESP_OK) {
        switch (pm) {
        case WIFI_PHY_MODE_11B: phy = "11b"; break;
        case WIFI_PHY_MODE_11G: phy = "11g"; break;
        case WIFI_PHY_MODE_HT20: phy = "11n HT20"; break;
        case WIFI_PHY_MODE_HT40: phy = "11n HT40"; break;
        case WIFI_PHY_MODE_LR: phy = "LR"; break;
        default: phy = "інший"; break;
        }
    }
    int8_t txp = 0;
    esp_wifi_get_max_tx_power(&txp);
    wifi_ps_type_t ps = 0;
    esp_wifi_get_ps(&ps);
    wifi_second_chan_t sc = 0;
    uint8_t ch = 0;
    esp_wifi_get_channel(&ch, &sc);
    return snprintf(buf, (size_t)cap, "{\"phy\":\"%s\",\"txp_q\":%d,\"ps\":%d,\"ch\":%u,\"sec\":%d}", phy, (int)txp, (int)ps, (unsigned)ch,
                    (int)sc);
}

void plat_wifi_stat(void) { esp_wifi_statis_dump(WIFI_STATIS_ALL); }

int plat_wifi_rate(int rate) {
    esp_err_t e = esp_wifi_internal_set_fix_rate(WIFI_IF_STA, rate >= 0, rate >= 0 ? (wifi_phy_rate_t)rate : WIFI_PHY_RATE_MCS7_SGI);
    LOGI("net", "швидкість Wi-Fi: %s%s", rate >= 0 ? "фіксована" : "автоматична", e == ESP_OK ? "" : " (не вдалося)");
    return e == ESP_OK ? 0 : -1;
}
