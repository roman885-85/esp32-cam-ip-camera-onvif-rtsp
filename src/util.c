#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sb_init(sbuf_t *b, size_t cap) {
    b->p = malloc(cap ? cap : 256);
    b->cap = b->p ? (cap ? cap : 256) : 0;
    b->len = 0;
    b->oom = !b->p;
    if (b->p) b->p[0] = 0;
}

void sb_free(sbuf_t *b) {
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
}

static bool sb_grow(sbuf_t *b, size_t need) {
    if (b->oom) return false;
    if (b->len + need + 1 <= b->cap) return true;
    size_t nc = b->cap ? b->cap : 256;
    while (nc < b->len + need + 1) nc *= 2;
    char *np = realloc(b->p, nc);
    if (!np) {
        b->oom = true;
        return false;
    }
    b->p = np;
    b->cap = nc;
    return true;
}

void sb_addn(sbuf_t *b, const char *s, size_t n) {
    if (!sb_grow(b, n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

void sb_add(sbuf_t *b, const char *s) { sb_addn(b, s, strlen(s)); }

void sb_printf(sbuf_t *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char tmp[256];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) {
        sb_addn(b, tmp, (size_t)n);
        return;
    }
    if (!sb_grow(b, (size_t)n)) return;
    va_start(ap, fmt);
    vsnprintf(b->p + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void sb_xml(sbuf_t *b, const char *s) {
    for (; s && *s; s++) {
        switch (*s) {
            case '<': sb_add(b, "&lt;"); break;
            case '>': sb_add(b, "&gt;"); break;
            case '&': sb_add(b, "&amp;"); break;
            case '"': sb_add(b, "&quot;"); break;
            case '\'': sb_add(b, "&apos;"); break;
            default: sb_addn(b, s, 1);
        }
    }
}

void sb_json_str(sbuf_t *b, const char *s) {
    sb_addn(b, "\"", 1);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            char e[2] = {'\\', (char)c};
            sb_addn(b, e, 2);
        } else if (c < 0x20) {
            char e[8];
            snprintf(e, sizeof e, "\\u%04x", c);
            sb_add(b, e);
        } else {
            sb_addn(b, (const char *)&c, 1);
        }
    }
    sb_addn(b, "\"", 1);
}

void str_copy(char *dst, size_t cap, const char *src) {
    if (!cap) return;
    if (!src) src = "";
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

void str_copyn(char *dst, size_t cap, const char *src, size_t n) {
    if (!cap) return;
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = 0;
}

const char *stristr(const char *hay, const char *needle) {
    if (!hay || !needle) return NULL;
    size_t n = strlen(needle);
    if (!n) return hay;
    for (; *hay; hay++) {
        if (tolower((unsigned char)*hay) == tolower((unsigned char)*needle) && strncasecmp(hay, needle, n) == 0)
            return hay;
    }
    return NULL;
}

bool str_ieq(const char *a, const char *b) { return a && b && strcasecmp(a, b) == 0; }

bool ct_equal(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char d = (unsigned char)(la != lb);
    size_t n = la < lb ? la : lb;
    for (size_t i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) {
            *o++ = (char)(hexv(s[1]) * 16 + hexv(s[2]));
            s += 2;
        } else if (*s == '+') {
            *o++ = ' ';
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

void url_encode(const char *src, char *dst, size_t cap) {
    static const char hx[] = "0123456789ABCDEF";
    size_t o = 0;
    for (; src && *src && o + 4 < cap; src++) {
        unsigned char c = (unsigned char)*src;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hx[c >> 4];
            dst[o++] = hx[c & 15];
        }
    }
    dst[o] = 0;
}

void hex_str(const uint8_t *d, size_t n, char *out) {
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[d[i] >> 4];
        out[2 * i + 1] = hx[d[i] & 15];
    }
    out[2 * n] = 0;
}

// ---------------- XML ----------------

static bool name_end(char c) { return c == ' ' || c == '>' || c == '/' || c == '\t' || c == '\r' || c == '\n'; }

// чи відкриваючий тег у p ('<' вже тут) має локальну назву local
static bool tag_is(const char *p, const char *local, size_t ll, bool closing) {
    p++;
    if (closing) {
        if (*p != '/') return false;
        p++;
    } else if (*p == '/' || *p == '?' || *p == '!') {
        return false;
    }
    const char *q = p;
    while (*q && !name_end(*q) && *q != ':') q++;
    if (*q == ':') p = q + 1;
    return strncmp(p, local, ll) == 0 && name_end(p[ll]);
}

const char *xml_find(const char *xml, const char *local, const char **content) {
    size_t ll = strlen(local);
    for (const char *p = xml; p && (p = strchr(p, '<')); p++) {
        if (tag_is(p, local, ll, false)) {
            const char *gt = strchr(p, '>');
            if (!gt) return NULL;
            if (content) *content = (gt > p && gt[-1] == '/') ? NULL : gt + 1;
            return p;
        }
    }
    return NULL;
}

const char *xml_section(const char *xml, const char *local, size_t *len) {
    const char *content;
    const char *t = xml_find(xml, local, &content);
    if (!t) return NULL;
    if (!content) {
        if (len) *len = 0;
        return t;  // порожній елемент
    }
    size_t ll = strlen(local);
    int depth = 0;
    for (const char *p = content; (p = strchr(p, '<')); p++) {
        if (tag_is(p, local, ll, false)) {
            const char *gt = strchr(p, '>');
            if (gt && gt[-1] != '/') depth++;
        } else if (tag_is(p, local, ll, true)) {
            if (depth == 0) {
                if (len) *len = (size_t)(p - content);
                return content;
            }
            depth--;
        }
    }
    return NULL;
}

bool xml_get(const char *xml, const char *local, char *out, size_t cap) {
    size_t n;
    const char *s = xml_section(xml, local, &n);
    if (!s) return false;
    if (!cap) return true;
    // якщо вміст — вкладені елементи, беремо лише текст до першого '<'
    while (n && isspace((unsigned char)*s)) s++, n--;
    while (n && isspace((unsigned char)s[n - 1])) n--;
    size_t o = 0;
    for (size_t i = 0; i < n && o + 1 < cap; i++) {
        if (s[i] == '<') break;
        if (s[i] == '&') {
            const char *e = s + i;
            if (!strncmp(e, "&lt;", 4)) out[o++] = '<', i += 3;
            else if (!strncmp(e, "&gt;", 4)) out[o++] = '>', i += 3;
            else if (!strncmp(e, "&amp;", 5)) out[o++] = '&', i += 4;
            else if (!strncmp(e, "&quot;", 6)) out[o++] = '"', i += 5;
            else if (!strncmp(e, "&apos;", 6)) out[o++] = '\'', i += 5;
            else out[o++] = '&';
        } else {
            out[o++] = s[i];
        }
    }
    out[o] = 0;
    return true;
}

bool xml_attr(const char *tag, const char *attr, char *out, size_t cap) {
    const char *gt = strchr(tag, '>');
    size_t al = strlen(attr);
    for (const char *p = tag + 1; gt && p < gt; p++) {
        if ((p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n' || p[-1] == ':') && !strncmp(p, attr, al) &&
            p[al] == '=') {
            char q = p[al + 1];
            if (q != '"' && q != '\'') return false;
            const char *v = p + al + 2;
            const char *e = strchr(v, q);
            if (!e) return false;
            str_copyn(out, cap, v, (size_t)(e - v));
            return true;
        }
    }
    return false;
}

bool xml_body_action(const char *xml, char *name, size_t cap) {
    const char *content;
    if (!xml_find(xml, "Body", &content) || !content) return false;
    for (const char *p = content; (p = strchr(p, '<')); p++) {
        if (p[1] == '/' || p[1] == '?' || p[1] == '!') continue;
        const char *s = p + 1, *q = s;
        while (*q && !name_end(*q)) {
            if (*q == ':') s = q + 1;
            q++;
        }
        str_copyn(name, cap, s, (size_t)(q - s));
        return true;
    }
    return false;
}

bool ip_listed(const char *list, const char *ip) {
    size_t n = strlen(ip);
    const char *p = list;
    while (n && (p = strstr(p, ip))) {
        if ((p == list || strchr(",; ", p[-1])) && (!p[n] || strchr(",; ", p[n]))) return true;
        p += n;
    }
    return false;
}
