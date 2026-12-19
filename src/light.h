// Ліхтарик — білий світлодіод плати (GPIO4): вимкнено / увімкнено / авто (вмикається в темряві).
#pragma once
#include <stdbool.h>

#include "util.h"

enum { LED_OFF = 0, LED_ON = 1, LED_AUTO = 2 };
enum { LED_WHITE = 0, LED_IR = 1 };               // що підключено до GPIO4
enum { NIGHT_OFF = 0, NIGHT_AUTO = 1, NIGHT_ON = 2 };  // нічний режим — чорно-біле

// Освітленість 0..100 з експозиції сенсора: частка кадру, яку відкритий затвор (0..1), і підсилення (×1..×64).
// 100 — яскраве сонце, 30–40 — звичайне кімнатне світло, нижче 15 — темно. Шкала логарифмічна (як у експонометра).
int light_index(double exposure_frac, double gain_x);

void light_start(void);   // потік керування ліхтариком (крок 100 мс)
void light_apply(void);   // змінилися налаштування ліхтарика
void light_status_json(sbuf_t *b);  // "light":{…} для /api/status
