// micv — відео-«заглушка» для RTSP-потоку /audio (H.264 + звук).
// Навіщо: Surveillance Station (Synology) не приймає звук при відео MJPEG (ні в перегляді, ні в записі — так сказано в їхній
// довідці), а звук вона бере лише разом з H.264. Камера віддає HD у MJPEG, а власний кодер H.264 на ESP32 дає лише 2–6 кадр/с,
// тож справжнє відео зі звуком у регістраторі неможливе. Тому поруч з основним потоком є потік /audio: крихітне H.264-відео
// (значок мікрофона, 2 кадри/с, кілька КБ/с) і живий звук G.711. У регістраторі це друга «камера» — «камера зі звуком».
// Кадри кодуються один раз (двічі: різний idr_pic_id) і далі лише повторюються — процесор не завантажується.
#pragma once
#include <stddef.h>
#include <stdint.h>

#define MICV_FPS 2

typedef struct {
    const uint8_t *idr[2];  // Annex B: SPS + PPS + IDR; два варіанти з різним idr_pic_id (сусідні повні кадри чергуються)
    size_t len[2];
    char fmtp[220];         // для SDP: packetization-mode, profile-level-id, sprop-parameter-sets
    int w, h;
} micv_t;

// Не блокує: перший виклик запускає підготовку кадрів (окрема задача, ~0,3 с), до готовності повертає NULL
const micv_t *micv_get(void);
// Те саме, але чекає до timeout_ms; NULL — не вдалося
const micv_t *micv_wait(int timeout_ms);
