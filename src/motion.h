// Детекція руху за різницею зменшених кадрів і черга подій для регістратора (ONVIF: Events, PullPoint).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

typedef struct {
    uint32_t seq;   // номер події (з 1)
    time_t utc;     // коли (UTC, секунди)
    bool active;    // true — рух почався, false — закінчився
} motion_ev_t;

void motion_start(void);  // потік аналізу (на платі); в імітаторі — лише стан і примусові події

// Чиста логіка (перевіряється й без камери): luma — яскравість w×h пікселів, 8 біт
void motion_feed_luma(const uint8_t *luma, int w, int h, int64_t now_us);

bool motion_active(void);
int motion_level(void);          // відсоток комірок сітки, що змінились під час останнього порівняння
uint32_t motion_event_seq(void);  // номер останньої події (0 — подій не було)
// Події з номером більшим за after, від найстаріших; повертає скільки записано в out
int motion_events(uint32_t after, motion_ev_t *out, int max);
// Налагодження: 1 — рух є, 0 — немає (подія надсилається, якщо стан змінився)
void motion_force(bool on);
