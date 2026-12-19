// WS-Discovery: камеру знаходить пошук ONVIF регістратора (UDP 3702, 239.255.255.250).
#pragma once
void wsd_start(void);
void wsd_announce(void);  // Hello (після отримання адреси або зміни назви)
void wsd_bye(void);
