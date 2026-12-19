#include "auth.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app.h"
#include "plat.h"
#include "util.h"

// ---------------- MD5 (RFC 1321) ----------------
typedef struct {
    uint32_t a, b, c, d;
    uint64_t len;
    uint8_t buf[64];
    size_t n;
} md5_t;

#define ROTL(x, c) (((x) << (c)) | ((x) >> (32 - (c))))

static void md5_block(md5_t *m, const uint8_t *p) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const uint8_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9,  14, 20, 5, 9,
                                  14, 20, 5, 9,  14, 20, 5, 9,  14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                                  4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    uint32_t w[16];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] | ((uint32_t)p[i * 4 + 1] << 8) | ((uint32_t)p[i * 4 + 2] << 16) |
               ((uint32_t)p[i * 4 + 3] << 24);
    uint32_t a = m->a, b = m->b, c = m->c, d = m->d;
    for (int i = 0; i < 64; i++) {
        uint32_t f;
        int g;
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
        else f = c ^ (b | ~d), g = (7 * i) % 16;
        uint32_t t = d;
        d = c;
        c = b;
        b = b + ROTL(a + f + K[i] + w[g], R[i]);
        a = t;
    }
    m->a += a, m->b += b, m->c += c, m->d += d;
}

static void md5_init(md5_t *m) {
    m->a = 0x67452301, m->b = 0xefcdab89, m->c = 0x98badcfe, m->d = 0x10325476;
    m->len = 0, m->n = 0;
}

static void md5_update(md5_t *m, const void *data, size_t len) {
    const uint8_t *p = data;
    m->len += len;
    while (len) {
        size_t k = 64 - m->n;
        if (k > len) k = len;
        memcpy(m->buf + m->n, p, k);
        m->n += k, p += k, len -= k;
        if (m->n == 64) md5_block(m, m->buf), m->n = 0;
    }
}

static void md5_final(md5_t *m, uint8_t out[16]) {
    uint64_t bits = m->len * 8;
    uint8_t pad = 0x80, z = 0;
    md5_update(m, &pad, 1);
    while (m->n != 56) md5_update(m, &z, 1);
    uint8_t L[8];
    for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (8 * i));
    md5_update(m, L, 8);
    uint32_t v[4] = {m->a, m->b, m->c, m->d};
    for (int i = 0; i < 16; i++) out[i] = (uint8_t)(v[i / 4] >> (8 * (i % 4)));
}

void md5_digest(const void *data, size_t len, uint8_t out[16]) {
    md5_t m;
    md5_init(&m);
    md5_update(&m, data, len);
    md5_final(&m, out);
}

static void md5_hex(const char *s, char out[33]) {
    uint8_t d[16];
    md5_digest(s, strlen(s), d);
    hex_str(d, 16, out);
}

// ---------------- SHA-256 (FIPS 180-4) ----------------
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static inline uint32_t rr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(sha256_t *s, const uint8_t *p) {
    uint32_t w[64], v[8];
    for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (rr(w[i - 15], 7) ^ rr(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] +
               (rr(w[i - 2], 17) ^ rr(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(v, s->h, sizeof v);
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = v[7] + (rr(v[4], 6) ^ rr(v[4], 11) ^ rr(v[4], 25)) + ((v[4] & v[5]) ^ (~v[4] & v[6])) + K256[i] + w[i];
        uint32_t t2 = (rr(v[0], 2) ^ rr(v[0], 13) ^ rr(v[0], 22)) + ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
        memmove(v + 1, v, 7 * sizeof v[0]);
        v[4] += t1;
        v[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) s->h[i] += v[i];
}

void sha256_init(sha256_t *s) {
    static const uint32_t H[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    memset(s, 0, sizeof *s);
    memcpy(s->h, H, sizeof H);
}

void sha256_update(sha256_t *s, const void *data, size_t len) {
    const uint8_t *p = data;
    s->len += len;
    while (len) {
        size_t k = 64 - s->n;
        if (k > len) k = len;
        memcpy(s->buf + s->n, p, k);
        s->n += (unsigned)k, p += k, len -= k;
        if (s->n == 64) sha256_block(s, s->buf), s->n = 0;
    }
}

void sha256_final(sha256_t *s, uint8_t out[32]) {
    uint64_t bits = s->len * 8;
    uint8_t pad = 0x80, z = 0, L[8];
    sha256_update(s, &pad, 1);
    while (s->n != 56) sha256_update(s, &z, 1);
    for (int i = 0; i < 8; i++) L[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha256_update(s, L, 8);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(s->h[i / 4] >> (24 - 8 * (i % 4)));
}

// ---------------- SHA-1 ----------------
void sha1_digest(const void *data, size_t len, uint8_t out[20]) {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    const uint8_t *p = data;
    uint64_t bits = (uint64_t)len * 8;
    size_t total = ((len + 8) / 64 + 1) * 64;
    for (size_t off = 0; off < total; off += 64) {
        uint8_t blk[64];
        for (int i = 0; i < 64; i++) {
            size_t k = off + (size_t)i;
            if (k < len) blk[i] = p[k];
            else if (k == len) blk[i] = 0x80;
            else if (k >= total - 8) blk[i] = (uint8_t)(bits >> (8 * (total - 1 - k)));
            else blk[i] = 0;
        }
        uint32_t w[80];
        for (int i = 0; i < 16; i++)
            w[i] = ((uint32_t)blk[i * 4] << 24) | ((uint32_t)blk[i * 4 + 1] << 16) | ((uint32_t)blk[i * 4 + 2] << 8) |
                   blk[i * 4 + 3];
        for (int i = 16; i < 80; i++) w[i] = ROTL(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else f = b ^ c ^ d, k = 0xCA62C1D6;
            uint32_t t = ROTL(a, 5) + f + e + k + w[i];
            e = d, d = c, c = ROTL(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    for (int i = 0; i < 20; i++) out[i] = (uint8_t)(h[i / 4] >> (24 - 8 * (i % 4)));
}

// ---------------- Base64 ----------------
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t cap) {
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)in[i] << 16;
        if (i + 1 < n) v |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < n) v |= in[i + 2];
        if (o + 5 > cap) break;
        out[o++] = B64[(v >> 18) & 63];
        out[o++] = B64[(v >> 12) & 63];
        out[o++] = i + 1 < n ? B64[(v >> 6) & 63] : '=';
        out[o++] = i + 2 < n ? B64[v & 63] : '=';
    }
    if (o < cap) out[o] = 0;
    return o;
}

int b64_decode(const char *in, uint8_t *out, size_t cap) {
    uint32_t v = 0;
    int bits = 0;
    size_t o = 0;
    for (; *in && *in != '='; in++) {
        const char *p = strchr(B64, *in);
        if (!p || !*in) {
            if (*in == ' ' || *in == '\r' || *in == '\n' || *in == '\t') continue;
            return -1;
        }
        v = (v << 6) | (uint32_t)(p - B64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;
            out[o++] = (uint8_t)(v >> bits);
        }
    }
    return (int)o;
}

// ---------------- nonce і облікові дані ----------------
static uint8_t s_secret[16];
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;

static void sess_init(void);

void auth_init(void) {
    plat_random(s_secret, sizeof s_secret);
    sess_init();
}

static void nonce_sig(uint32_t t, char out[17]) {
    uint8_t buf[20], d[16];
    memcpy(buf, s_secret, 16);
    memcpy(buf + 16, &t, 4);
    md5_digest(buf, sizeof buf, d);
    hex_str(d, 8, out);
}

void auth_nonce(char out[48]) {
    uint32_t t = (uint32_t)(plat_mono_us() / 1000000);
    char sig[17];
    nonce_sig(t, sig);
    snprintf(out, 48, "%08x%s", (unsigned)t, sig);
}

// 1 — дійсний, 0 — підробка, -1 — застарів
static int nonce_check(const char *n) {
    if (strlen(n) != 24) return 0;
    char ts[9];
    memcpy(ts, n, 8);
    ts[8] = 0;
    uint32_t t = (uint32_t)strtoul(ts, NULL, 16);
    char sig[17];
    nonce_sig(t, sig);
    if (!ct_equal(sig, n + 8)) return 0;
    uint32_t now = (uint32_t)(plat_mono_us() / 1000000);
    if (now - t > 600) return -1;
    return 1;
}

void auth_challenge(char *out, size_t cap, bool stale) {
    char n[48];
    auth_nonce(n);
    // Порядок полів — як у Hikvision/Dahua: realm, nonce, [stale], далі algorithm і qop. Клієнти на LIVE555 (Synology
    // Surveillance Station, VLC) розбирають заголовок як «Digest realm="…", nonce="…"» і з qop між ними не розпізнають
    // виклик: після 401 закривають з'єднання, не надіславши пароль (16.12.2026: регістратор щосекунди робив DESCRIBE → 401 → розрив).
    snprintf(out, cap,
             "WWW-Authenticate: Digest realm=\"" AUTH_REALM "\", nonce=\"%s\"%s, algorithm=MD5, qop=\"auth\"\r\n"
             "WWW-Authenticate: Basic realm=\"" AUTH_REALM "\"\r\n",
             n, stale ? ", stale=TRUE" : "");
}

static void cred_copy(char *user, size_t ucap, char *pass, size_t pcap) {
    cfg_lock();
    str_copy(user, ucap, g_cfg.admin_user);
    str_copy(pass, pcap, g_cfg.admin_pass);
    cfg_unlock();
}

// параметр key="value" або key=value з рядка Digest
static bool dparam(const char *s, const char *key, char *out, size_t cap) {
    size_t kl = strlen(key);
    for (const char *p = s; (p = stristr(p, key)); p += kl) {
        if (p > s && !(p[-1] == ' ' || p[-1] == ',' || p[-1] == '\t')) continue;
        const char *q = p + kl;
        while (*q == ' ') q++;
        if (*q != '=') continue;
        q++;
        while (*q == ' ') q++;
        if (*q == '"') {
            const char *e = strchr(q + 1, '"');
            if (!e) return false;
            str_copyn(out, cap, q + 1, (size_t)(e - q - 1));
        } else {
            size_t n = strcspn(q, ", \r\n");
            str_copyn(out, cap, q, n);
        }
        return true;
    }
    return false;
}

bool auth_check_header(const char *authz, const char *method, bool *stale) {
    if (stale) *stale = false;
    if (!authz || !*authz) return false;
    char user[32], pass[64];
    cred_copy(user, sizeof user, pass, sizeof pass);
    if (!pass[0]) return false;
    while (*authz == ' ') authz++;
    if (!strncasecmp(authz, "Basic ", 6)) {
        uint8_t dec[128];
        int n = b64_decode(authz + 6, dec, sizeof dec - 1);
        if (n <= 0) return false;
        dec[n] = 0;
        char *colon = strchr((char *)dec, ':');
        if (!colon) return false;
        *colon = 0;
        bool ok = ((int)ct_equal((char *)dec, user) & (int)ct_equal(colon + 1, pass));
        memset(dec, 0, sizeof dec);
        return ok;
    }
    if (strncasecmp(authz, "Digest ", 7)) return false;
    const char *d = authz + 7;
    char du[48], nonce[64], uri[300], resp[40], qop[16] = "", nc[16] = "", cnonce[80] = "", realm[48] = "";
    if (!dparam(d, "username", du, sizeof du) || !dparam(d, "nonce", nonce, sizeof nonce) ||
        !dparam(d, "uri", uri, sizeof uri) || !dparam(d, "response", resp, sizeof resp))
        return false;
    dparam(d, "realm", realm, sizeof realm);
    dparam(d, "qop", qop, sizeof qop);
    dparam(d, "nc", nc, sizeof nc);
    dparam(d, "cnonce", cnonce, sizeof cnonce);
    if (!ct_equal(du, user)) return false;
    int nv = nonce_check(nonce);
    if (nv == 0) return false;
    char ha1[33], ha2[33], exp[33], tmp[600];
    snprintf(tmp, sizeof tmp, "%s:%s:%s", user, realm[0] ? realm : AUTH_REALM, pass);
    md5_hex(tmp, ha1);
    snprintf(tmp, sizeof tmp, "%s:%s", method, uri);
    md5_hex(tmp, ha2);
    if (qop[0]) snprintf(tmp, sizeof tmp, "%s:%s:%s:%s:%s:%s", ha1, nonce, nc, cnonce, qop, ha2);
    else snprintf(tmp, sizeof tmp, "%s:%s:%s", ha1, nonce, ha2);
    md5_hex(tmp, exp);
    for (char *c = resp; *c; c++)
        if (*c >= 'A' && *c <= 'F') *c = (char)(*c - 'A' + 'a');
    if (!ct_equal(exp, resp)) return false;
    if (nv < 0) {
        if (stale) *stale = true;
        return false;
    }
    return true;
}

bool auth_check_wsse(const char *soap, bool *present) {
    *present = false;
    size_t n;
    const char *sec = xml_section(soap, "UsernameToken", &n);
    if (!sec) return false;
    *present = true;
    char *tok = malloc(n + 1);
    if (!tok) return false;
    memcpy(tok, sec, n);
    tok[n] = 0;
    char u[48] = "", pw[96] = "", nonce[96] = "", created[64] = "", type[160] = "";
    xml_get(tok, "Username", u, sizeof u);
    xml_get(tok, "Password", pw, sizeof pw);
    xml_get(tok, "Nonce", nonce, sizeof nonce);
    xml_get(tok, "Created", created, sizeof created);
    const char *pt = xml_find(tok, "Password", NULL);
    if (pt) xml_attr(pt, "Type", type, sizeof type);
    free(tok);
    char user[32], pass[64];
    cred_copy(user, sizeof user, pass, sizeof pass);
    if (!pass[0] || !ct_equal(u, user)) return false;
    if (strstr(type, "PasswordText")) return ct_equal(pw, pass);
    uint8_t buf[256];
    int nl = b64_decode(nonce, buf, 64);
    if (nl < 0) return false;
    size_t cl = strlen(created), pl = strlen(pass);
    if ((size_t)nl + cl + pl > sizeof buf) return false;
    memcpy(buf + nl, created, cl);
    memcpy(buf + nl + cl, pass, pl);
    uint8_t dg[20];
    sha1_digest(buf, (size_t)nl + cl + pl, dg);
    char exp[40];
    b64_encode(dg, 20, exp, sizeof exp);
    return ct_equal(exp, pw);
}

// ---------------- сеанси веб-меню ----------------
#define NSESS 8
// Сеанси — у пам'яті, що переживає програмний перезапуск (оновлення прошивки, «Перезавантажити»), і ще в флеш (ключ «sess»):
// після пропадання живлення браузер теж лишається в меню, доки не вийшов термін (12 год від запуску) або не змінено пароль.
// У флеш пишемо лише при вході, виході й зміні пароля — не при кожному запиті.
typedef struct {
    char tok[33];
    int64_t last;
} sess_t;
static sess_t *s_sess;

static void sess_persist(void) {
    char buf[NSESS * 33 + 1];
    size_t o = 0;
    buf[0] = 0;
    pthread_mutex_lock(&s_mx);
    for (int i = 0; i < NSESS; i++) {
        if (!s_sess[i].tok[0]) continue;
        memcpy(buf + o, s_sess[i].tok, 32);
        buf[o + 32] = ',';
        o += 33;
    }
    buf[o] = 0;
    pthread_mutex_unlock(&s_mx);
    plat_kv_set("sess", buf);
}

static void sess_init(void) {
    bool restored = false;
    s_sess = plat_keep_mem(sizeof(sess_t) * NSESS, &restored);
    if (!restored) {  // живлення пропадало — оперативна пам'ять порожня, беремо збережене у флеш
        char *v = plat_kv_get("sess");
        if (v) {
            int k = 0;
            for (const char *q = v; k < NSESS && strlen(q) >= 32; q += 33) {
                if (strspn(q, "0123456789abcdef") != 32 || (q[32] != ',' && q[32] != 0)) break;
                memcpy(s_sess[k].tok, q, 32);
                s_sess[k].tok[32] = 0;
                k++;
                if (!q[32]) break;
            }
            free(v);
            restored = k > 0;
        }
    }
    int n = 0;
    for (int i = 0; i < NSESS; i++) {
        sess_t *e = &s_sess[i];
        bool ok = restored && e->tok[32] == 0 && strlen(e->tok) == 32 && strspn(e->tok, "0123456789abcdef") == 32;
        if (!ok) memset(e, 0, sizeof *e);
        else {
            e->last = 0;  // годинник після перезапуску почався з нуля — відлік 12 год від запуску
            n++;
        }
    }
    if (n) LOGI("auth", "сеансів входу збережено після перезапуску: %d", n);
}

bool auth_session_new(char out[33]) {
    uint8_t r[16];
    plat_random(r, sizeof r);
    hex_str(r, 16, out);
    pthread_mutex_lock(&s_mx);
    int slot = 0;
    for (int i = 0; i < NSESS; i++) {
        if (!s_sess[i].tok[0]) {
            slot = i;
            break;
        }
        if (s_sess[i].last < s_sess[slot].last) slot = i;
    }
    str_copy(s_sess[slot].tok, sizeof s_sess[slot].tok, out);
    s_sess[slot].last = plat_mono_us();
    pthread_mutex_unlock(&s_mx);
    sess_persist();
    return true;
}

// Наступний sid із рядка «sid=…;sid=…;» (http.c лишає тільки їх): однойменну куку могла поставити й інша служба цієї адреси
static bool cookie_sid(const char **cookie, char out[33]) {
    const char *p = *cookie ? strstr(*cookie, "sid=") : NULL;
    if (!p) return false;
    p += 4;
    size_t n = strcspn(p, "; ");
    *cookie = p + n;
    if (n != 32) return cookie_sid(cookie, out);
    str_copyn(out, 33, p, n);
    return true;
}

bool auth_session_check(const char *cookie) {
    char sid[33];
    int64_t now = plat_mono_us();
    bool ok = false, expired = false;
    pthread_mutex_lock(&s_mx);
    while (!ok && cookie_sid(&cookie, sid)) {
        for (int i = 0; i < NSESS; i++) {
            if (s_sess[i].tok[0] && ct_equal(s_sess[i].tok, sid)) {
                if (now - s_sess[i].last > 12LL * 3600 * 1000000) {
                    s_sess[i].tok[0] = 0;
                    expired = true;
                } else {
                    s_sess[i].last = now;
                    ok = true;
                }
                break;
            }
        }
    }
    pthread_mutex_unlock(&s_mx);
    if (expired) sess_persist();  // прострочений сеанс не має воскреснути після пропадання живлення
    return ok;
}

void auth_session_drop(const char *cookie) {
    char sid[33];
    pthread_mutex_lock(&s_mx);
    while (cookie_sid(&cookie, sid))
        for (int i = 0; i < NSESS; i++)
            if (ct_equal(s_sess[i].tok, sid)) s_sess[i].tok[0] = 0;
    pthread_mutex_unlock(&s_mx);
    sess_persist();
}

void auth_session_clear(void) {
    pthread_mutex_lock(&s_mx);
    memset(s_sess, 0, sizeof(sess_t) * NSESS);
    pthread_mutex_unlock(&s_mx);
    sess_persist();
}

static int s_fails;
static int64_t s_fail_last;

void auth_fail_delay(void) {
    int64_t now = plat_mono_us();
    pthread_mutex_lock(&s_mx);
    if (now - s_fail_last > 60LL * 1000000) s_fails = 0;
    s_fails++;
    s_fail_last = now;
    int f = s_fails;
    pthread_mutex_unlock(&s_mx);
    if (f > 3) plat_sleep_ms(f > 10 ? 3000 : 300 * f);
}
