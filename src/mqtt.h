// MQTT-клієнт (3.1.1, лише публікація, QoS 0): стан руху, доступність, сигнал Wi-Fi й «автовиявлення» для Home Assistant.
#pragma once
#include <stdbool.h>

void mqtt_start(void);
// 0 — вимкнено, 1 — з'єднуюсь, 2 — підключено, 3 — помилка (текст — у mqtt_last_error)
int mqtt_state(void);
const char *mqtt_last_error(void);
unsigned mqtt_sent(void);  // скільки повідомлень відправлено за цей запуск
void mqtt_poke(void);      // налаштування змінились — перепідключитись зараз
