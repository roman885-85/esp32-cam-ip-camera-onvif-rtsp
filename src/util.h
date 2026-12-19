// Дрібні помічники: рядковий буфер, XML без розбору всього дерева, рядки.
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *p;
    size_t len, cap;
    bool oom;
} sbuf_t;

void sb_init(sbuf_t *b, size_t cap);
void sb_free(sbuf_t *b);
void sb_addn(sbuf_t *b, const char *s, size_t n);
void sb_add(sbuf_t *b, const char *s);
void sb_printf(sbuf_t *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_xml(sbuf_t *b, const char *s);       // текст з екрануванням XML
void sb_json_str(sbuf_t *b, const char *s);  // "рядок" з екрануванням JSON

void str_copy(char *dst, size_t cap, const char *src);
// Чи є IP у списку «a.b.c.d, e.f.g.h» (роздільники , ; пробіл); порожній список — ні.
bool ip_listed(const char *list, const char *ip);
void str_copyn(char *dst, size_t cap, const char *src, size_t n);
const char *stristr(const char *hay, const char *needle);
bool str_ieq(const char *a, const char *b);
bool ct_equal(const char *a, const char *b);  // порівняння без витоку часу
void url_decode(char *s);
void url_encode(const char *src, char *dst, size_t cap);  // для областей ONVIF
void hex_str(const uint8_t *d, size_t n, char *out);      // out: 2n+1

// ---- мінімальний XML (запити ONVIF/WS-Discovery) ----
// Знайти відкриваючий тег з локальною назвою (будь-який префікс простору імен).
// Повертає вказівник на '<', *content — на вміст після '>' (NULL для <a/>).
const char *xml_find(const char *xml, const char *local, const char **content);
// Вміст першого елемента (обрізаний, з розкодованими &lt; тощо). false — немає.
bool xml_get(const char *xml, const char *local, char *out, size_t cap);
// Ділянка між відкриваючим і закриваючим тегом. NULL — немає.
const char *xml_section(const char *xml, const char *local, size_t *len);
bool xml_attr(const char *tag, const char *attr, char *out, size_t cap);
// Назва першого елемента всередині Body (дія SOAP).
bool xml_body_action(const char *xml, char *name, size_t cap);
