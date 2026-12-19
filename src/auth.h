// Перевірка доступу: HTTP Basic/Digest, RTSP Digest, WS-Security UsernameToken (ONVIF), сеанси веб-меню.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUTH_REALM "IPCamera"

void md5_digest(const void *data, size_t len, uint8_t out[16]);
void sha1_digest(const void *data, size_t len, uint8_t out[20]);
typedef struct {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    unsigned n;
} sha256_t;
void sha256_init(sha256_t *s);
void sha256_update(sha256_t *s, const void *data, size_t len);
void sha256_final(sha256_t *s, uint8_t out[32]);
size_t b64_encode(const uint8_t *in, size_t n, char *out, size_t cap);
int b64_decode(const char *in, uint8_t *out, size_t cap);  // байти або -1

void auth_init(void);
// Новий nonce для заголовка WWW-Authenticate (діє 10 хв).
void auth_nonce(char out[48]);
// Заголовок(ки) виклику: "WWW-Authenticate: Digest ...\r\nWWW-Authenticate: Basic ...\r\n"
void auth_challenge(char *out, size_t cap, bool stale);
// Перевірити Authorization (Basic або Digest) для методу. stale=true — nonce застарів (повторити без діалогу).
bool auth_check_header(const char *authz, const char *method, bool *stale);
// WS-Security: вміст заголовка SOAP. present=false, якщо токена немає.
bool auth_check_wsse(const char *soap, bool *present);
// Сеанси веб-меню (кукі sid=...)
bool auth_session_new(char out[33]);
bool auth_session_check(const char *cookie_hdr);
void auth_session_drop(const char *cookie_hdr);
void auth_session_clear(void);
// Пауза після невдалої спроби (захист від підбору)
void auth_fail_delay(void);
