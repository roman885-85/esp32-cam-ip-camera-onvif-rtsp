// Оновлення прошивки з GitHub: камера сама дізнається про новий випуск, перевіряє контрольну суму й записує його в другий розділ.
#pragma once
#include <stdbool.h>

#include "util.h"

// Звідки брати випуски. У власній копії проєкту — замінити на свій «власник/репозиторій».
#ifndef UPDATE_REPO
#define UPDATE_REPO "roman885-85/esp32-cam-ip-camera-onvif-rtsp"
#endif

enum { UPD_OFF = 0, UPD_NOTIFY, UPD_AUTO };  // cfg_t.upd_mode

void update_start(void);          // фонова перевірка раз на добу (залежно від upd_mode)
int update_check(void);           // перевірити зараз (у фоні); −1 — уже зайнято
int update_install(void);         // встановити знайдену версію (у фоні); −1 — нема чого або зайнято
void update_json(sbuf_t *b);      // стан для веб-меню: {"cur":…,"latest":…,"newer":…,"state":…}
const char *update_available(void);  // номер новішої версії або ""
int version_cmp(const char *a, const char *b);  // «1.4.10» > «1.4.9»
