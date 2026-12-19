// ONVIF Profile S: служби Device, Media (ver10), Imaging (ver20) — для регістраторів (Synology Surveillance Station тощо).
#pragma once
#include "http.h"

void onvif_handle(http_req_t *r);
int onvif_trace_json(char *out, size_t cap);  // які дії ONVIF і скільки разів просив регістратор (діагностика)
