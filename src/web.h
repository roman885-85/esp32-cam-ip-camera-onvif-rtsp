// Маршрути веб-меню та API, потоки MJPEG/знімок/звук.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "http.h"

typedef struct {
    const char *path;
    const char *ctype;
    const uint8_t *data;
    size_t len;
    bool gz;  // стиснуто gzip (браузер розпакує сам); false — архів, віддається файлом
} web_asset_t;
extern const web_asset_t WEB_ASSETS[];
extern const int WEB_ASSET_COUNT;

void web_handle(http_req_t *r);
bool web_ota_prepare(void);  // перед записом прошивки: завершити всі сеанси, зупинити камеру й мікрофон; false — запис уже триває
void web_ota_release(void);  // запис не вдався — повернути все, як було
bool web_ota_active(void);  // іде запис прошивки (нові сеанси RTSP і запити ONVIF не приймаються)
int web_mjpeg_clients(void);
void web_mark_dirty(bool dirty);
