// RTSP-сервер: основний (/stream1) і додатковий (/stream2) потоки, RTP через UDP або TCP.
#pragma once
#include "util.h"

void rtsp_start(void);
void rtsp_kick_all(void);  // розірвати сеанси (після зміни кодека/порту)
int rtsp_clients(void);
int rtsp_stack_free_min(void);  // найменший запас стека потоків сеансів, байт (-1 — не вимірювали)
void rtsp_clients_json(sbuf_t *b);  // JSON-масив клієнтів
bool rtsp_relay_for(const char *peer);
bool rtsp_relay_uri(const char *peer, const char *local_ip, char *uri, size_t cap);  // для регістраторів без MJPEG (h264_alias), поки ретранслятор живий
int rtsp_sessions(void);  // живі сеанси, у т. ч. ті, що саме завершуються  // чи цьому регістратору зараз давати потік через ретранслятор (у списку + міст живий)
int rtsp_relay_code(void);   // остання відповідь моста: 200, 404 — камери на ньому немає, 503 — потоку не має, 0 — мовчить
int rtsp_relay_state(void);  // -2 режим вимкнено, -1 ще не перевірено, 0 міст не відповідає, 1 відповідає
