// Обробка звуку з мікрофона I2S: зріз низьких, підсилення, обмежувач, кодування (G.711 / L16 / AAC).
#pragma once
#include <stddef.h>
#include <stdint.h>

void audio_init(void);
void audio_reconfig(void);  // після зміни налаштувань звуку
// Платформа подає сирі 32-бітні стерео-вибірки (L,R,L,R…) на частоті audio_capture_rate().
void audio_feed(const int32_t *lr, int frames, int64_t ts_first_us);
int audio_capture_rate(void);
int audio_codec(void);  // поточний кодек RTSP (AC_*) або -1, якщо звук вимкнено
// Заголовки для SDP
void audio_sdp(char *out, size_t cap, int pt_dynamic);
uint8_t audio_payload_type(void);
uint8_t g711_ulaw(int16_t s);
uint8_t g711_alaw(int16_t s);
