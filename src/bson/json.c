#include "json.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"

/* ======================================================================== */
/* dates                                                                    */
/* ======================================================================== */

/* Howard Hinnant's civil calendar algorithms (proleptic Gregorian). */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = yy + (*m <= 2);
}

static int64_t floor_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0))) {
        q--;
    }
    return q;
}

void json_format_date(int64_t ms, char out[40]) {
    int64_t secs = floor_div(ms, 1000);
    int ms_part = (int)(ms - secs * 1000);
    int64_t days = floor_div(secs, 86400);
    int sod = (int)(secs - days * 86400);
    int64_t y;
    unsigned mo, d;
    civil_from_days(days, &y, &mo, &d);
    int n = snprintf(out, 40, "%04lld-%02u-%02uT%02d:%02d:%02d", (long long)y, mo, d, sod / 3600,
                     (sod / 60) % 60, sod % 60);
    if (ms_part != 0 && n > 0 && n < 30) {
        snprintf(out + n, (size_t)(40 - n), ".%03d", ms_part);
        n += 4;
    }
    if (n > 0 && n < 39) {
        out[n] = 'Z';
        out[n + 1] = '\0';
    }
}

static bool read_digits(const char *s, size_t len, size_t *pos, int count, int *out) {
    int v = 0;
    for (int i = 0; i < count; i++) {
        if (*pos >= len || s[*pos] < '0' || s[*pos] > '9') {
            return false;
        }
        v = v * 10 + (s[*pos] - '0');
        (*pos)++;
    }
    *out = v;
    return true;
}

bool json_parse_date(const char *s, size_t len, int64_t *out_ms) {
    size_t p = 0;
    int year, mon, day, hh = 0, mm = 0, ss = 0;
    if (!read_digits(s, len, &p, 4, &year) || p >= len || s[p++] != '-' ||
        !read_digits(s, len, &p, 2, &mon) || p >= len || s[p++] != '-' ||
        !read_digits(s, len, &p, 2, &day)) {
        return false;
    }
    if (mon < 1 || mon > 12 || day < 1 || day > 31) {
        return false;
    }
    int64_t ms = 0;
    int offset_min = 0;
    if (p < len) {
        if (s[p] != 'T' && s[p] != 't' && s[p] != ' ') {
            return false;
        }
        p++;
        if (!read_digits(s, len, &p, 2, &hh) || p >= len || s[p++] != ':' ||
            !read_digits(s, len, &p, 2, &mm)) {
            return false;
        }
        if (p < len && s[p] == ':') {
            p++;
            if (!read_digits(s, len, &p, 2, &ss)) {
                return false;
            }
            if (p < len && (s[p] == '.' || s[p] == ',')) {
                p++;
                int scale = 100, digits = 0;
                while (p < len && s[p] >= '0' && s[p] <= '9') {
                    ms += (s[p] - '0') * scale;
                    scale /= 10;
                    p++;
                    digits++;
                }
                if (digits == 0) {
                    return false;
                }
            }
        }
        if (hh > 23 || mm > 59 || ss > 60) {
            return false;
        }
        if (p < len) {
            char c = s[p];
            if (c == 'Z' || c == 'z') {
                p++;
            } else if (c == '+' || c == '-') {
                p++;
                int oh, om = 0;
                if (!read_digits(s, len, &p, 2, &oh)) {
                    return false;
                }
                if (p < len && s[p] == ':') {
                    p++;
                }
                if (p < len && !read_digits(s, len, &p, 2, &om)) {
                    return false;
                }
                offset_min = (oh * 60 + om) * (c == '-' ? -1 : 1);
            } else {
                return false;
            }
        }
    }
    if (p != len) {
        return false;
    }
    int64_t days = days_from_civil(year, (unsigned)mon, (unsigned)day);
    int64_t secs = days * 86400 + hh * 3600 + mm * 60 + ss - (int64_t)offset_min * 60;
    *out_ms = secs * 1000 + ms;
    return true;
}

/* ======================================================================== */
/* base64                                                                   */
/* ======================================================================== */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static bool base64_encode(Buf *o, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i += 3) {
        uint32_t n = (uint32_t)data[i] << 16;
        if (i + 1 < len) n |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < len) n |= data[i + 2];
        char q[4] = {B64[(n >> 18) & 63], B64[(n >> 12) & 63], i + 1 < len ? B64[(n >> 6) & 63] : '=',
                     i + 2 < len ? B64[n & 63] : '='};
        buf_append(o, q, 4);
    }
    return !o->oom;
}

static int b64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

static bool base64_decode(const char *s, size_t len, Buf *out) {
    uint32_t acc = 0;
    int bits = 0;
    size_t i = 0;
    for (; i < len && s[i] != '='; i++) {
        int v = b64_value(s[i]);
        if (v < 0) {
            return false;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            buf_putc(out, (char)((acc >> bits) & 0xFF));
        }
    }
    for (; i < len; i++) {
        if (s[i] != '=') {
            return false;
        }
    }
    return !out->oom;
}

/* ======================================================================== */
/* parser                                                                   */
/* ======================================================================== */

typedef struct Parser {
    const char *s;
    size_t len;
    size_t pos;
    BsonBuilder *b;
    JsonError *err;
    int depth;
    bool failed;
} Parser;

NS_FORMAT_PRINTF(2, 3)
static bool fail(Parser *p, const char *fmt, ...) {
    if (p->failed) {
        return false;
    }
    p->failed = true;
    if (p->err != NULL) {
        int line = 1, col = 1;
        for (size_t i = 0; i < p->pos && i < p->len; i++) {
            if (p->s[i] == '\n') {
                line++;
                col = 1;
            } else {
                col++;
            }
        }
        p->err->line = line;
        p->err->column = col;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(p->err->message, sizeof(p->err->message), fmt, ap);
        va_end(ap);
    }
    return false;
}

static bool builder_failed(Parser *p) {
    switch (bson_builder_error(p->b)) {
        case NOSQLITE_ERR_DOC_TOO_LARGE: return fail(p, "document too large");
        case NOSQLITE_ERR_OUT_OF_MEMORY: return fail(p, "out of memory");
        case NOSQLITE_ERR_DOC_INVALID: return fail(p, "nesting too deep (limit is %d levels)", BSON_MAX_DEPTH);
        default: return fail(p, "cannot build document");
    }
}

static void skip_ws(Parser *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
            break;
        }
        p->pos++;
    }
}

static int hex4(const char *s) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return -1;
        v = v * 16 + d;
    }
    return v;
}

static void put_utf8(Buf *o, uint32_t cp) {
    if (cp < 0x80) {
        buf_putc(o, (char)cp);
    } else if (cp < 0x800) {
        buf_putc(o, (char)(0xC0 | (cp >> 6)));
        buf_putc(o, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        buf_putc(o, (char)(0xE0 | (cp >> 12)));
        buf_putc(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(o, (char)(0x80 | (cp & 0x3F)));
    } else {
        buf_putc(o, (char)(0xF0 | (cp >> 18)));
        buf_putc(o, (char)(0x80 | ((cp >> 12) & 0x3F)));
        buf_putc(o, (char)(0x80 | ((cp >> 6) & 0x3F)));
        buf_putc(o, (char)(0x80 | (cp & 0x3F)));
    }
}

/* Decodes the string at p->pos (which must be '"') into out. */
static bool parse_string(Parser *p, Buf *out) {
    p->pos++; /* opening quote */
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == '"') {
            p->pos++;
            if (out->oom) {
                return fail(p, "out of memory");
            }
            return true;
        }
        if (c < 0x20) {
            return fail(p, "control character in string (use an escape such as \\n)");
        }
        if (c != '\\') {
            buf_putc(out, (char)c);
            p->pos++;
            continue;
        }
        if (p->pos + 1 >= p->len) {
            break;
        }
        char e = p->s[p->pos + 1];
        p->pos += 2;
        switch (e) {
            case '"': buf_putc(out, '"'); break;
            case '\\': buf_putc(out, '\\'); break;
            case '/': buf_putc(out, '/'); break;
            case 'b': buf_putc(out, '\b'); break;
            case 'f': buf_putc(out, '\f'); break;
            case 'n': buf_putc(out, '\n'); break;
            case 'r': buf_putc(out, '\r'); break;
            case 't': buf_putc(out, '\t'); break;
            case 'u': {
                p->pos -= 2;
                if (p->pos + 6 > p->len) {
                    return fail(p, "truncated \\u escape");
                }
                int cp = hex4(p->s + p->pos + 2);
                if (cp < 0) {
                    return fail(p, "invalid \\u escape");
                }
                size_t esc_start = p->pos;
                p->pos += 6;
                uint32_t code = (uint32_t)cp;
                if (code >= 0xD800 && code <= 0xDBFF) {
                    int lo = -1;
                    if (p->pos + 6 <= p->len && p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                        lo = hex4(p->s + p->pos + 2);
                    }
                    if (lo < 0xDC00 || lo > 0xDFFF) {
                        p->pos = esc_start;
                        return fail(p, "unpaired UTF-16 surrogate in \\u escape");
                    }
                    p->pos += 6;
                    code = 0x10000 + ((code - 0xD800) << 10) + ((uint32_t)lo - 0xDC00);
                } else if (code >= 0xDC00 && code <= 0xDFFF) {
                    p->pos = esc_start;
                    return fail(p, "unpaired UTF-16 surrogate in \\u escape");
                }
                put_utf8(out, code);
                break;
            }
            default:
                p->pos -= 2;
                return fail(p, "invalid escape '\\%c'", e);
        }
    }
    return fail(p, "unterminated string");
}

static bool parse_value(Parser *p, const char *key, size_t key_len);

static bool append_value(Parser *p, const char *key, size_t key_len, const BsonValue *v) {
    if (!bson_append_value_n(p->b, key, key_len, v)) {
        return builder_failed(p);
    }
    return true;
}

static bool parse_number(Parser *p, const char *key, size_t key_len) {
    const char *s = p->s;
    size_t start = p->pos, i = p->pos;
    bool is_float = false;
    if (i < p->len && s[i] == '-') i++;
    if (i >= p->len || s[i] < '0' || s[i] > '9') return fail(p, "invalid number");
    if (s[i] == '0') {
        i++;
    } else {
        while (i < p->len && s[i] >= '0' && s[i] <= '9') i++;
    }
    if (i < p->len && s[i] == '.') {
        is_float = true;
        i++;
        if (i >= p->len || s[i] < '0' || s[i] > '9') {
            p->pos = i;
            return fail(p, "invalid number: digits expected after '.'");
        }
        while (i < p->len && s[i] >= '0' && s[i] <= '9') i++;
    }
    if (i < p->len && (s[i] == 'e' || s[i] == 'E')) {
        is_float = true;
        i++;
        if (i < p->len && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= p->len || s[i] < '0' || s[i] > '9') {
            p->pos = i;
            return fail(p, "invalid number: digits expected in the exponent");
        }
        while (i < p->len && s[i] >= '0' && s[i] <= '9') i++;
    }
    size_t n = i - start;
    char small[64];
    char *text = n < sizeof(small) ? small : malloc(n + 1);
    if (text == NULL) return fail(p, "out of memory");
    memcpy(text, s + start, n);
    text[n] = '\0';
    p->pos = i;

    BsonValue v;
    if (!is_float) {
        errno = 0;
        long long x = strtoll(text, NULL, 10);
        if (errno == 0) {
            v = (x >= INT32_MIN && x <= INT32_MAX) ? bson_int32((int32_t)x) : bson_int64((int64_t)x);
        } else {
            v = bson_double(strtod(text, NULL));
        }
    } else {
        v = bson_double(strtod(text, NULL));
    }
    if (text != small) free(text);
    return append_value(p, key, key_len, &v);
}

static bool match_word(Parser *p, const char *word) {
    size_t n = strlen(word);
    if (p->pos + n > p->len || memcmp(p->s + p->pos, word, n) != 0) {
        return false;
    }
    size_t after = p->pos + n;
    if (after < p->len) {
        char c = p->s[after];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_') {
            return false;
        }
    }
    p->pos = after;
    return true;
}

/* --- Extended JSON wrappers ------------------------------------------------ */

static bool key_is(const BsonIter *it, const char *name) {
    return it->key_len == strlen(name) && memcmp(it->key, name, it->key_len) == 0;
}

static bool is_str(const BsonValue *v) {
    return v->type == BSON_TYPE_STRING;
}

/* Strict integer parse of a whole string. */
static bool parse_int_text(const BsonValue *v, long long lo, long long hi, long long *out) {
    if (!is_str(v) || v->v.str.len == 0 || v->v.str.len > 24) return false;
    char text[32];
    memcpy(text, v->v.str.data, v->v.str.len);
    text[v->v.str.len] = '\0';
    const char *t = text;
    if (*t == '-' || *t == '+') t++;
    if (*t < '0' || *t > '9') return false;
    char *end;
    errno = 0;
    long long x = strtoll(text, &end, 10);
    if (errno != 0 || *end != '\0' || x < lo || x > hi) return false;
    *out = x;
    return true;
}

static bool parse_double_text(const BsonValue *v, double *out) {
    if (!is_str(v) || v->v.str.len == 0 || v->v.str.len > 400) return false;
    char text[408];
    memcpy(text, v->v.str.data, v->v.str.len);
    text[v->v.str.len] = '\0';
    if (strcmp(text, "Infinity") == 0) { *out = INFINITY; return true; }
    if (strcmp(text, "-Infinity") == 0) { *out = -INFINITY; return true; }
    if (strcmp(text, "NaN") == 0) { *out = NAN; return true; }
    char *end;
    double d = strtod(text, &end);
    if (*end != '\0' || end == text) return false;
    if (isinf(d) || isnan(d)) return false; /* only the spelled-out forms above */
    *out = d;
    return true;
}

static bool parse_hex_subtype(const BsonValue *v, uint8_t *out) {
    if (!is_str(v) || v->v.str.len < 1 || v->v.str.len > 2) return false;
    unsigned x = 0;
    for (uint32_t i = 0; i < v->v.str.len; i++) {
        char c = v->v.str.data[i];
        int d = (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10
              : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
        if (d < 0) return false;
        x = x * 16 + (unsigned)d;
    }
    *out = (uint8_t)x;
    return true;
}

static bool parse_uuid_text(const char *s, size_t len, uint8_t out[16]) {
    if (len != 36) return false;
    size_t pos = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            if (s[pos++] != '-') return false;
        }
        char pair[5] = {'0', '0', s[pos], s[pos + 1], 0};
        int v = hex4(pair);
        if (v < 0) return false;
        out[i] = (uint8_t)v;
        pos += 2;
    }
    return true;
}

static bool to_uint32(const BsonValue *v, uint32_t *out) {
    int64_t x;
    if (!bson_as_int64(v, &x) || x < 0 || x > (int64_t)UINT32_MAX) return false;
    *out = (uint32_t)x;
    return true;
}

typedef enum { SPECIAL_NONE, SPECIAL_OK, SPECIAL_ERROR } SpecialResult;

/* Recognizes a wrapper object and builds its value. `tmp` receives owned
 * storage the value may point into. */
static SpecialResult recognize(Parser *p, const uint8_t *sub, uint32_t sublen, BsonValue *out, Buf *tmp) {
    BsonIter a;
    if (!bson_iter_init(&a, sub, sublen) || !bson_iter_next(&a) || a.key_len < 2 || a.key[0] != '$') {
        return SPECIAL_NONE;
    }
    BsonIter b = a;
    bool two = bson_iter_next(&b);
    if (two) {
        BsonIter c = b;
        if (bson_iter_next(&c)) {
            return SPECIAL_NONE;
        }
    }
    const BsonValue *va = &a.value;

    if (!two) {
        if (key_is(&a, "$oid")) {
            if (!is_str(va) || !bson_oid_from_hex(va->v.str.data, va->v.str.len, out->v.oid)) {
                fail(p, "$oid must be a string of 24 hexadecimal digits");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_OID;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$numberInt") || key_is(&a, "$numberLong")) {
            bool is_int = key_is(&a, "$numberInt");
            long long x;
            if (!parse_int_text(va, is_int ? INT32_MIN : INT64_MIN, is_int ? INT32_MAX : INT64_MAX, &x)) {
                fail(p, "%s must be a string holding an integer in range", is_int ? "$numberInt" : "$numberLong");
                return SPECIAL_ERROR;
            }
            *out = is_int ? bson_int32((int32_t)x) : bson_int64((int64_t)x);
            return SPECIAL_OK;
        }
        if (key_is(&a, "$numberDouble")) {
            double d;
            if (!parse_double_text(va, &d)) {
                fail(p, "$numberDouble must be a string holding a number, Infinity, -Infinity or NaN");
                return SPECIAL_ERROR;
            }
            *out = bson_double(d);
            return SPECIAL_OK;
        }
        if (key_is(&a, "$numberDecimal")) {
            if (!is_str(va) || !bson_dec128_from_string(va->v.str.data, va->v.str.len, out->v.dec128)) {
                fail(p, "$numberDecimal must be a string holding an exact decimal number");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_DECIMAL128;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$symbol") || key_is(&a, "$code")) {
            if (!is_str(va)) {
                fail(p, "%.*s must be a string", (int)a.key_len, a.key);
                return SPECIAL_ERROR;
            }
            *out = *va;
            out->type = key_is(&a, "$symbol") ? BSON_TYPE_SYMBOL : BSON_TYPE_CODE;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$uuid")) {
            uint8_t u[16];
            if (!is_str(va) || !parse_uuid_text(va->v.str.data, va->v.str.len, u)) {
                fail(p, "$uuid must be a string like 00112233-4455-6677-8899-aabbccddeeff");
                return SPECIAL_ERROR;
            }
            buf_append(tmp, u, 16);
            out->type = BSON_TYPE_BINARY;
            out->v.bin.subtype = BSON_SUBTYPE_UUID;
            out->v.bin.data = tmp->data;
            out->v.bin.len = 16;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$binary") && va->type == BSON_TYPE_DOCUMENT) {
            BsonValue b64, st;
            if (bson_count_keys(va->v.doc.data, va->v.doc.len) != 2 ||
                !bson_find(va->v.doc.data, va->v.doc.len, "base64", &b64) || !is_str(&b64) ||
                !bson_find(va->v.doc.data, va->v.doc.len, "subType", &st) ||
                !parse_hex_subtype(&st, &out->v.bin.subtype)) {
                fail(p, "$binary must be {\"base64\": <string>, \"subType\": <hex string>}");
                return SPECIAL_ERROR;
            }
            if (!base64_decode(b64.v.str.data, b64.v.str.len, tmp)) {
                fail(p, "invalid base64 in $binary");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_BINARY;
            out->v.bin.data = tmp->data;
            out->v.bin.len = (uint32_t)tmp->len;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$timestamp")) {
            BsonValue t, i;
            if (va->type != BSON_TYPE_DOCUMENT || bson_count_keys(va->v.doc.data, va->v.doc.len) != 2 ||
                !bson_find(va->v.doc.data, va->v.doc.len, "t", &t) ||
                !bson_find(va->v.doc.data, va->v.doc.len, "i", &i) || !to_uint32(&t, &out->v.ts.seconds) ||
                !to_uint32(&i, &out->v.ts.increment)) {
                fail(p, "$timestamp must be {\"t\": <uint32>, \"i\": <uint32>}");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_TIMESTAMP;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$regularExpression")) {
            BsonValue pat, opt;
            if (va->type != BSON_TYPE_DOCUMENT || bson_count_keys(va->v.doc.data, va->v.doc.len) != 2 ||
                !bson_find(va->v.doc.data, va->v.doc.len, "pattern", &pat) || !is_str(&pat) ||
                !bson_find(va->v.doc.data, va->v.doc.len, "options", &opt) || !is_str(&opt) ||
                memchr(pat.v.str.data, 0, pat.v.str.len) || memchr(opt.v.str.data, 0, opt.v.str.len)) {
                fail(p, "$regularExpression must be {\"pattern\": <string>, \"options\": <string>}");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_REGEX;
            out->v.regex.pattern = pat.v.str.data;
            out->v.regex.options = opt.v.str.data;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$dbPointer")) {
            BsonValue ref, id;
            if (va->type != BSON_TYPE_DOCUMENT || bson_count_keys(va->v.doc.data, va->v.doc.len) != 2 ||
                !bson_find(va->v.doc.data, va->v.doc.len, "$ref", &ref) || !is_str(&ref) ||
                !bson_find(va->v.doc.data, va->v.doc.len, "$id", &id) || id.type != BSON_TYPE_OID) {
                fail(p, "$dbPointer must be {\"$ref\": <string>, \"$id\": {\"$oid\": ...}}");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_DBPOINTER;
            out->v.dbptr.ns = ref.v.str.data;
            out->v.dbptr.ns_len = ref.v.str.len;
            memcpy(out->v.dbptr.oid, id.v.oid, BSON_OID_SIZE);
            return SPECIAL_OK;
        }
        if (key_is(&a, "$date")) {
            int64_t ms;
            if (is_str(va)) {
                if (!json_parse_date(va->v.str.data, va->v.str.len, &ms)) {
                    fail(p, "$date string must be ISO-8601, e.g. 2024-01-31T12:00:00Z");
                    return SPECIAL_ERROR;
                }
            } else if (va->type == BSON_TYPE_INT32 || va->type == BSON_TYPE_INT64) {
                ms = va->type == BSON_TYPE_INT32 ? va->v.i32 : va->v.i64;
            } else if (va->type == BSON_TYPE_DOUBLE && isfinite(va->v.dbl) && fabs(va->v.dbl) < 9e18) {
                ms = (int64_t)va->v.dbl;
            } else {
                fail(p, "$date must be an ISO-8601 string, a number or {\"$numberLong\": ...}");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_DATETIME;
            out->v.datetime = ms;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$minKey") || key_is(&a, "$maxKey")) {
            int64_t one;
            if (!bson_as_int64(va, &one) || one != 1) {
                fail(p, "%.*s must be 1", (int)a.key_len, a.key);
                return SPECIAL_ERROR;
            }
            out->type = key_is(&a, "$minKey") ? BSON_TYPE_MINKEY : BSON_TYPE_MAXKEY;
            return SPECIAL_OK;
        }
        if (key_is(&a, "$undefined")) {
            if (va->type != BSON_TYPE_BOOL || !va->v.boolean) {
                fail(p, "$undefined must be true");
                return SPECIAL_ERROR;
            }
            out->type = BSON_TYPE_UNDEFINED;
            return SPECIAL_OK;
        }
        return SPECIAL_NONE;
    }

    const BsonValue *vb = &b.value;
    if (key_is(&a, "$binary") && key_is(&b, "$type") && is_str(va)) {
        if (!parse_hex_subtype(vb, &out->v.bin.subtype) || !base64_decode(va->v.str.data, va->v.str.len, tmp)) {
            fail(p, "invalid legacy $binary/$type");
            return SPECIAL_ERROR;
        }
        out->type = BSON_TYPE_BINARY;
        out->v.bin.data = tmp->data;
        out->v.bin.len = (uint32_t)tmp->len;
        return SPECIAL_OK;
    }
    if (key_is(&a, "$regex") && key_is(&b, "$options") && is_str(va) && is_str(vb) &&
        !memchr(va->v.str.data, 0, va->v.str.len) && !memchr(vb->v.str.data, 0, vb->v.str.len)) {
        out->type = BSON_TYPE_REGEX;
        out->v.regex.pattern = va->v.str.data;
        out->v.regex.options = vb->v.str.data;
        return SPECIAL_OK;
    }
    if (key_is(&a, "$code") && key_is(&b, "$scope") && is_str(va) && vb->type == BSON_TYPE_DOCUMENT) {
        out->type = BSON_TYPE_CODEWSCOPE;
        out->v.codews.code = va->v.str.data;
        out->v.codews.code_len = va->v.str.len;
        out->v.codews.scope = vb->v.doc.data;
        out->v.codews.scope_len = vb->v.doc.len;
        return SPECIAL_OK;
    }
    return SPECIAL_NONE;
}

/* Called right after a nested object was closed: replaces it with the value
 * it stands for when it is an Extended JSON wrapper. */
static bool convert_special(Parser *p, uint32_t mark, const char *key, size_t key_len) {
    BsonBuilder *b = p->b;
    const uint8_t *elem = b->buf.data + mark;
    size_t klen = strlen((const char *)elem + 1);
    uint32_t sub_off = mark + 2 + (uint32_t)klen;
    uint32_t sublen = (uint32_t)(b->buf.len - sub_off);
    const uint8_t *sub = b->buf.data + sub_off;
    if (sublen <= 5 || sub[4] == 0 || sub[5] != '$') {
        return true; /* empty, or first key does not start with '$' */
    }
    uint8_t *copy = malloc(sublen);
    if (copy == NULL) {
        return fail(p, "out of memory");
    }
    memcpy(copy, sub, sublen);
    Buf tmp;
    buf_init(&tmp);
    BsonValue v;
    memset(&v, 0, sizeof(v));
    SpecialResult r = recognize(p, copy, sublen, &v, &tmp);
    bool ok = r != SPECIAL_ERROR;
    if (r == SPECIAL_OK) {
        if (tmp.oom) {
            ok = fail(p, "out of memory");
        } else {
            bson_builder_rollback(b, mark);
            ok = append_value(p, key, key_len, &v);
        }
    }
    buf_free(&tmp);
    free(copy);
    return ok;
}

static bool parse_container(Parser *p, const char *key, size_t key_len, bool is_array, bool is_root) {
    if (++p->depth > BSON_MAX_DEPTH) {
        return fail(p, "nesting too deep (limit is %d levels)", BSON_MAX_DEPTH);
    }
    char close = is_array ? ']' : '}';
    p->pos++; /* '{' or '[' */
    uint32_t mark = 0;
    if (!is_root) {
        mark = bson_builder_mark(p->b);
        bool begun = is_array ? bson_begin_array_n(p->b, key, key_len) : bson_begin_document_n(p->b, key, key_len);
        if (!begun) {
            p->depth--;
            return builder_failed(p);
        }
    }
    Buf k;
    buf_init(&k);
    bool ok = true;
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == close) {
        p->pos++;
    } else {
        for (;;) {
            skip_ws(p);
            if (is_array) {
                ok = parse_value(p, NULL, 0);
            } else {
                if (p->pos >= p->len || p->s[p->pos] != '"') {
                    ok = fail(p, p->pos >= p->len ? "unexpected end of input" : "expected a string key");
                    break;
                }
                buf_clear(&k);
                if (!parse_string(p, &k)) {
                    ok = false;
                    break;
                }
                if (k.len > 0 && memchr(k.data, 0, k.len) != NULL) {
                    ok = fail(p, "keys cannot contain a NUL character");
                    break;
                }
                skip_ws(p);
                if (p->pos >= p->len || p->s[p->pos] != ':') {
                    ok = fail(p, "expected ':' after the key");
                    break;
                }
                p->pos++;
                ok = parse_value(p, k.len > 0 ? (const char *)k.data : "", k.len);
            }
            if (!ok) {
                break;
            }
            skip_ws(p);
            if (p->pos < p->len && p->s[p->pos] == ',') {
                p->pos++;
                continue;
            }
            if (p->pos < p->len && p->s[p->pos] == close) {
                p->pos++;
                break;
            }
            ok = fail(p, p->pos >= p->len ? "unexpected end of input" : "expected ',' or '%c'", close);
            break;
        }
    }
    if (ok && !is_root) {
        if (!bson_end(p->b)) {
            ok = builder_failed(p);
        } else if (!is_array) {
            ok = convert_special(p, mark, key, key_len);
        }
    }
    buf_free(&k);
    p->depth--;
    return ok;
}

static bool parse_value(Parser *p, const char *key, size_t key_len) {
    skip_ws(p);
    if (p->pos >= p->len) {
        return fail(p, "unexpected end of input");
    }
    char c = p->s[p->pos];
    if (c == '{' || c == '[') {
        return parse_container(p, key, key_len, c == '[', false);
    }
    if (c == '"') {
        Buf str;
        buf_init(&str);
        bool ok = parse_string(p, &str);
        if (ok) {
            BsonValue v = bson_string_n(str.len > 0 ? (const char *)str.data : "", str.len);
            ok = append_value(p, key, key_len, &v);
        }
        buf_free(&str);
        return ok;
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        return parse_number(p, key, key_len);
    }
    BsonValue v;
    if (match_word(p, "true")) {
        v = bson_bool(true);
    } else if (match_word(p, "false")) {
        v = bson_bool(false);
    } else if (match_word(p, "null")) {
        v = bson_null();
    } else {
        return fail(p, "unexpected character '%c'", c);
    }
    return append_value(p, key, key_len, &v);
}

int json_to_bson_any(const char *text, size_t len, BsonDoc *out, bool *is_array, JsonError *err) {
    if (err != NULL) {
        memset(err, 0, sizeof(*err));
    }
    BsonBuilder b;
    bson_builder_init(&b);
    Parser p = {.s = text, .len = len, .pos = 0, .b = &b, .err = err, .depth = 0, .failed = false};
    if (text == NULL) {
        p.len = 0;
    }
    skip_ws(&p);
    bool ok;
    bool arr = false;
    if (p.pos < p.len && (p.s[p.pos] == '{' || (is_array != NULL && p.s[p.pos] == '['))) {
        arr = p.s[p.pos] == '[';
        /* A root array has the same layout as a document with keys "0",
         * "1", ...: let the builder generate them. */
        b.is_array[0] = arr;
        ok = parse_container(&p, NULL, 0, arr, true);
    } else {
        ok = fail(&p, p.pos >= p.len ? "empty input: expected a JSON object"
                                     : (is_array != NULL ? "expected a JSON object or array"
                                                         : "expected a JSON object"));
    }
    if (ok) {
        skip_ws(&p);
        if (p.pos < p.len) {
            ok = fail(&p, "unexpected text after the end of the document");
        }
    }
    int rc = NOSQLITE_OK;
    if (ok) {
        rc = bson_builder_finish(&b, out);
        if (rc != NOSQLITE_OK) {
            builder_failed(&p);
        }
    } else {
        rc = NOSQLITE_ERR_DOC_INVALID;
    }
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return NOSQLITE_ERR_DOC_INVALID;
    }
    if (is_array != NULL) {
        *is_array = arr;
    }
    return NOSQLITE_OK;
}

int json_to_bson(const char *text, size_t len, BsonDoc *out, JsonError *err) {
    return json_to_bson_any(text, len, out, NULL, err);
}

size_t json_value_length(const char *s, size_t len) {
    if (len == 0) {
        return 0;
    }
    if (s[0] != '{' && s[0] != '[' && s[0] != '"') {
        size_t i = 0;
        while (i < len && s[i] != ' ' && s[i] != '\t' && s[i] != '\n' && s[i] != '\r' && s[i] != ',' &&
               s[i] != ']' && s[i] != '}') {
            i++;
        }
        return i;
    }
    int depth = 0;
    bool in_str = false;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (in_str) {
            if (c == '\\') {
                i++;
            } else if (c == '"') {
                in_str = false;
                if (depth == 0) {
                    return i + 1;
                }
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            if (--depth == 0) {
                return i + 1;
            }
            if (depth < 0) {
                return 0;
            }
        }
    }
    return 0;
}

/* ======================================================================== */
/* printer                                                                  */
/* ======================================================================== */

/* Length of a valid UTF-8 sequence at s, or 0. */
static int utf8_len(const unsigned char *s, size_t n) {
    unsigned char c = s[0];
    if (c >= 0xC2 && c <= 0xDF) {
        return n >= 2 && (s[1] & 0xC0) == 0x80 ? 2 : 0;
    }
    if (c >= 0xE0 && c <= 0xEF) {
        if (n < 3 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80) return 0;
        if (c == 0xE0 && s[1] < 0xA0) return 0;
        if (c == 0xED && s[1] > 0x9F) return 0;
        return 3;
    }
    if (c >= 0xF0 && c <= 0xF4) {
        if (n < 4 || (s[1] & 0xC0) != 0x80 || (s[2] & 0xC0) != 0x80 || (s[3] & 0xC0) != 0x80) return 0;
        if (c == 0xF0 && s[1] < 0x90) return 0;
        if (c == 0xF4 && s[1] > 0x8F) return 0;
        return 4;
    }
    return 0;
}

static void put_string(Buf *o, const char *str, size_t n) {
    const unsigned char *s = (const unsigned char *)str;
    buf_putc(o, '"');
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c == '"') {
            buf_puts(o, "\\\"");
            i++;
        } else if (c == '\\') {
            buf_puts(o, "\\\\");
            i++;
        } else if (c < 0x20) {
            switch (c) {
                case '\b': buf_puts(o, "\\b"); break;
                case '\f': buf_puts(o, "\\f"); break;
                case '\n': buf_puts(o, "\\n"); break;
                case '\r': buf_puts(o, "\\r"); break;
                case '\t': buf_puts(o, "\\t"); break;
                default: buf_printf(o, "\\u%04x", c); break;
            }
            i++;
        } else if (c < 0x80) {
            buf_putc(o, (char)c);
            i++;
        } else {
            int l = utf8_len(s + i, n - i);
            if (l > 0) {
                buf_append(o, s + i, (size_t)l);
                i += (size_t)l;
            } else {
                buf_puts(o, "\\ufffd"); /* invalid UTF-8 byte */
                i++;
            }
        }
    }
    buf_putc(o, '"');
}

/* Shortest text that reads back as the same double. Like JavaScript, fixed
 * notation is used between 1e-6 and 1e21; a ".0" keeps integral values
 * recognizable as doubles. */
static void format_double(double d, char out[40]) {
    char e[40];
    for (int prec = 1; prec <= 17; prec++) {
        snprintf(e, sizeof(e), "%.*e", prec - 1, d);
        if (strtod(e, NULL) == d) {
            break;
        }
    }
    const char *p = e;
    bool neg = false;
    if (*p == '-') {
        neg = true;
        p++;
    }
    char digits[24];
    int nd = 0;
    while (*p != '\0' && *p != 'e' && nd < 20) {
        if (*p != '.') {
            digits[nd++] = *p;
        }
        p++;
    }
    int exp = *p == 'e' ? atoi(p + 1) : 0;
    while (nd > 1 && digits[nd - 1] == '0') {
        nd--;
    }
    char *o = out;
    if (neg) {
        *o++ = '-';
    }
    if (exp >= -6 && exp < 21) {
        if (exp < 0) {
            *o++ = '0';
            *o++ = '.';
            for (int i = 0; i < -exp - 1; i++) {
                *o++ = '0';
            }
            for (int i = 0; i < nd; i++) {
                *o++ = digits[i];
            }
        } else {
            for (int i = 0; i <= exp; i++) {
                *o++ = i < nd ? digits[i] : '0';
            }
            *o++ = '.';
            if (nd > exp + 1) {
                for (int i = exp + 1; i < nd; i++) {
                    *o++ = digits[i];
                }
            } else {
                *o++ = '0';
            }
        }
        *o = '\0';
    } else {
        *o++ = digits[0];
        if (nd > 1) {
            *o++ = '.';
            for (int i = 1; i < nd; i++) {
                *o++ = digits[i];
            }
        }
        snprintf(o, 8, "e%+d", exp);
    }
}

static void open_obj(Buf *o, int flags) {
    buf_puts(o, (flags & JSON_SPACED) ? "{ " : "{");
}
static void close_obj(Buf *o, int flags) {
    buf_puts(o, (flags & JSON_SPACED) ? " }" : "}");
}
static void put_key(Buf *o, const char *key, int flags) {
    put_string(o, key, strlen(key));
    buf_puts(o, (flags & JSON_SPACED) ? ": " : ":");
}
static void put_sep(Buf *o, int flags) {
    buf_puts(o, (flags & JSON_SPACED) ? ", " : ",");
}

/* {"$name": "text"} */
static void wrap_text(Buf *o, const char *name, const char *text, size_t n, int flags) {
    open_obj(o, flags);
    put_key(o, name, flags);
    put_string(o, text, n);
    close_obj(o, flags);
}

static bool write_value(Buf *o, const BsonValue *v, int flags, int depth);

static bool write_container(Buf *o, const uint8_t *data, uint32_t len, bool is_array, int flags, int depth) {
    BsonIter it;
    if (depth > BSON_MAX_DEPTH + 8 || !bson_iter_init(&it, data, len)) {
        buf_puts(o, is_array ? "[]" : "{}");
        return !o->oom;
    }
    bool spaced = (flags & JSON_SPACED) != 0;
    bool first = true;
    buf_putc(o, is_array ? '[' : '{');
    while (bson_iter_next(&it)) {
        if (!first) {
            put_sep(o, flags);
        } else if (spaced && !is_array) {
            buf_putc(o, ' ');
        }
        first = false;
        if (!is_array) {
            put_string(o, it.key, it.key_len);
            buf_puts(o, spaced ? ": " : ":");
        }
        write_value(o, &it.value, flags, depth + 1);
    }
    if (!first && spaced && !is_array) {
        buf_putc(o, ' ');
    }
    buf_putc(o, is_array ? ']' : '}');
    return !o->oom;
}

static bool write_value(Buf *o, const BsonValue *v, int flags, int depth) {
    bool canonical = (flags & JSON_CANONICAL) != 0;
    char text[64];
    switch (v->type) {
        case BSON_TYPE_DOUBLE: {
            double d = v->v.dbl;
            if (isnan(d)) {
                wrap_text(o, "$numberDouble", "NaN", 3, flags);
            } else if (isinf(d)) {
                wrap_text(o, "$numberDouble", d > 0 ? "Infinity" : "-Infinity", d > 0 ? 8 : 9, flags);
            } else {
                format_double(d, text);
                if (canonical) {
                    wrap_text(o, "$numberDouble", text, strlen(text), flags);
                } else {
                    buf_puts(o, text);
                }
            }
            break;
        }
        case BSON_TYPE_STRING:
            put_string(o, v->v.str.data, v->v.str.len);
            break;
        case BSON_TYPE_DOCUMENT:
        case BSON_TYPE_ARRAY:
            write_container(o, v->v.doc.data, v->v.doc.len, v->type == BSON_TYPE_ARRAY, flags, depth);
            break;
        case BSON_TYPE_BINARY:
            open_obj(o, flags);
            put_key(o, "$binary", flags);
            open_obj(o, flags);
            put_key(o, "base64", flags);
            buf_putc(o, '"');
            base64_encode(o, v->v.bin.data, v->v.bin.len);
            buf_putc(o, '"');
            put_sep(o, flags);
            put_key(o, "subType", flags);
            snprintf(text, sizeof(text), "%02x", v->v.bin.subtype);
            put_string(o, text, strlen(text));
            close_obj(o, flags);
            close_obj(o, flags);
            break;
        case BSON_TYPE_UNDEFINED:
            open_obj(o, flags);
            put_key(o, "$undefined", flags);
            buf_puts(o, "true");
            close_obj(o, flags);
            break;
        case BSON_TYPE_OID: {
            char hex[25];
            bson_oid_to_hex(v->v.oid, hex);
            wrap_text(o, "$oid", hex, 24, flags);
            break;
        }
        case BSON_TYPE_BOOL:
            buf_puts(o, v->v.boolean ? "true" : "false");
            break;
        case BSON_TYPE_DATETIME: {
            int64_t ms = v->v.datetime;
            /* Relaxed form uses ISO-8601 for years 1970..9999. */
            if (!canonical && ms >= 0 && ms <= 253402300799999LL) {
                char iso[40];
                json_format_date(ms, iso);
                wrap_text(o, "$date", iso, strlen(iso), flags);
            } else {
                open_obj(o, flags);
                put_key(o, "$date", flags);
                snprintf(text, sizeof(text), "%lld", (long long)ms);
                wrap_text(o, "$numberLong", text, strlen(text), flags);
                close_obj(o, flags);
            }
            break;
        }
        case BSON_TYPE_NULL:
            buf_puts(o, "null");
            break;
        case BSON_TYPE_REGEX: {
            /* Options are printed sorted, as the spec requires. */
            size_t n = strlen(v->v.regex.options);
            char opts[32];
            if (n >= sizeof(opts)) n = sizeof(opts) - 1;
            memcpy(opts, v->v.regex.options, n);
            opts[n] = '\0';
            for (size_t i = 1; i < n; i++) {
                for (size_t j = i; j > 0 && opts[j - 1] > opts[j]; j--) {
                    char t = opts[j];
                    opts[j] = opts[j - 1];
                    opts[j - 1] = t;
                }
            }
            open_obj(o, flags);
            put_key(o, "$regularExpression", flags);
            open_obj(o, flags);
            put_key(o, "pattern", flags);
            put_string(o, v->v.regex.pattern, strlen(v->v.regex.pattern));
            put_sep(o, flags);
            put_key(o, "options", flags);
            put_string(o, opts, n);
            close_obj(o, flags);
            close_obj(o, flags);
            break;
        }
        case BSON_TYPE_DBPOINTER: {
            char hex[25];
            bson_oid_to_hex(v->v.dbptr.oid, hex);
            open_obj(o, flags);
            put_key(o, "$dbPointer", flags);
            open_obj(o, flags);
            put_key(o, "$ref", flags);
            put_string(o, v->v.dbptr.ns, v->v.dbptr.ns_len);
            put_sep(o, flags);
            put_key(o, "$id", flags);
            wrap_text(o, "$oid", hex, 24, flags);
            close_obj(o, flags);
            close_obj(o, flags);
            break;
        }
        case BSON_TYPE_CODE:
            wrap_text(o, "$code", v->v.str.data, v->v.str.len, flags);
            break;
        case BSON_TYPE_SYMBOL:
            wrap_text(o, "$symbol", v->v.str.data, v->v.str.len, flags);
            break;
        case BSON_TYPE_CODEWSCOPE:
            open_obj(o, flags);
            put_key(o, "$code", flags);
            put_string(o, v->v.codews.code, v->v.codews.code_len);
            put_sep(o, flags);
            put_key(o, "$scope", flags);
            write_container(o, v->v.codews.scope, v->v.codews.scope_len, false, flags, depth + 1);
            close_obj(o, flags);
            break;
        case BSON_TYPE_INT32:
            snprintf(text, sizeof(text), "%d", (int)v->v.i32);
            if (canonical) {
                wrap_text(o, "$numberInt", text, strlen(text), flags);
            } else {
                buf_puts(o, text);
            }
            break;
        case BSON_TYPE_TIMESTAMP:
            open_obj(o, flags);
            put_key(o, "$timestamp", flags);
            open_obj(o, flags);
            put_key(o, "t", flags);
            buf_printf(o, "%u", (unsigned)v->v.ts.seconds);
            put_sep(o, flags);
            put_key(o, "i", flags);
            buf_printf(o, "%u", (unsigned)v->v.ts.increment);
            close_obj(o, flags);
            close_obj(o, flags);
            break;
        case BSON_TYPE_INT64:
            snprintf(text, sizeof(text), "%lld", (long long)v->v.i64);
            if (canonical) {
                wrap_text(o, "$numberLong", text, strlen(text), flags);
            } else {
                buf_puts(o, text);
            }
            break;
        case BSON_TYPE_DECIMAL128: {
            char dec[BSON_DEC128_STRING];
            bson_dec128_to_string(v->v.dec128, dec);
            wrap_text(o, "$numberDecimal", dec, strlen(dec), flags);
            break;
        }
        case BSON_TYPE_MINKEY:
        case BSON_TYPE_MAXKEY:
            open_obj(o, flags);
            put_key(o, v->type == BSON_TYPE_MINKEY ? "$minKey" : "$maxKey", flags);
            buf_putc(o, '1');
            close_obj(o, flags);
            break;
        default:
            buf_puts(o, "null");
            break;
    }
    return !o->oom;
}

bool bson_value_to_json(Buf *out, const BsonValue *v, int flags) {
    return write_value(out, v, flags, 0);
}

bool bson_to_json(Buf *out, const uint8_t *doc, size_t len, int flags) {
    return write_container(out, doc, (uint32_t)len, false, flags, 0);
}

bool bson_array_to_json(Buf *out, const uint8_t *arr, size_t len, int flags) {
    return write_container(out, arr, (uint32_t)len, true, flags, 0);
}

char *bson_to_json_string(const uint8_t *doc, size_t len, int flags) {
    Buf b;
    buf_init(&b);
    if (!bson_to_json(&b, doc, len, flags)) {
        buf_free(&b);
        return NULL;
    }
    return (char *)buf_detach(&b, NULL);
}
