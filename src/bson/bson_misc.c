#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/util/bytes.h"
#include "../platform/platform.h"
#include "bson.h"

/* ---- ObjectId ------------------------------------------------------------ */

static atomic_int oid_state;  /* 0 = not ready, 1 = initializing, 2 = ready */
static uint8_t oid_random[5]; /* per process */
static atomic_uint oid_counter;

static void oid_init(void) {
    int expected = 0;
    if (atomic_compare_exchange_strong(&oid_state, &expected, 1)) {
        uint8_t seed[8];
        if (plat_random_bytes(seed, sizeof(seed)) != 0) {
            /* Extremely unlikely; fall back to time and pid. */
            int64_t t = plat_monotonic_ms() ^ plat_time_now_ms();
            long pid = plat_getpid();
            memcpy(seed, &t, 4);
            memcpy(seed + 4, &pid, 4);
        }
        memcpy(oid_random, seed, 5);
        atomic_store(&oid_counter, (unsigned)(seed[5] | (seed[6] << 8) | (seed[7] << 16)));
        atomic_store(&oid_state, 2);
        return;
    }
    while (atomic_load(&oid_state) != 2) {
        /* another thread is initializing */
    }
}

void bson_oid_generate(uint8_t out[BSON_OID_SIZE]) {
    if (atomic_load(&oid_state) != 2) {
        oid_init();
    }
    uint32_t seconds = (uint32_t)(plat_time_now_ms() / 1000);
    uint32_t count = atomic_fetch_add(&oid_counter, 1u) & 0xFFFFFFu;
    out[0] = (uint8_t)(seconds >> 24);
    out[1] = (uint8_t)(seconds >> 16);
    out[2] = (uint8_t)(seconds >> 8);
    out[3] = (uint8_t)seconds;
    memcpy(out + 4, oid_random, 5);
    out[9] = (uint8_t)(count >> 16);
    out[10] = (uint8_t)(count >> 8);
    out[11] = (uint8_t)count;
}

void bson_oid_to_hex(const uint8_t oid[BSON_OID_SIZE], char out[25]) {
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < BSON_OID_SIZE; i++) {
        out[2 * i] = hex[oid[i] >> 4];
        out[2 * i + 1] = hex[oid[i] & 0x0F];
    }
    out[24] = '\0';
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool bson_oid_from_hex(const char *hex, size_t len, uint8_t out[BSON_OID_SIZE]) {
    if (hex == NULL || len != 24) {
        return false;
    }
    uint8_t tmp[BSON_OID_SIZE];
    for (int i = 0; i < BSON_OID_SIZE; i++) {
        int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        tmp[i] = (uint8_t)((hi << 4) | lo);
    }
    memcpy(out, tmp, BSON_OID_SIZE);
    return true;
}

uint32_t bson_oid_seconds(const uint8_t oid[BSON_OID_SIZE]) {
    return ((uint32_t)oid[0] << 24) | ((uint32_t)oid[1] << 16) | ((uint32_t)oid[2] << 8) | oid[3];
}

/* ---- Decimal128 ----------------------------------------------------------- */

#define DEC_EXPONENT_BIAS 6176
#define DEC_EXPONENT_MAX 6111
#define DEC_EXPONENT_MIN (-6176)
#define DEC_MAX_DIGITS 34
/* 10^34 - 1, the largest canonical coefficient */
#define DEC_MAX_COEF_HIGH 0x1ED09BEAD87C0ULL
#define DEC_MAX_COEF_LOW 0x378D8E63FFFFFFFFULL

typedef struct DecParts {
    bool negative;
    int kind; /* 0 finite, 1 infinity, 2 NaN */
    int32_t exponent;
    uint64_t coef_high, coef_low;
} DecParts;

static void dec_unpack(const uint8_t d[BSON_DEC128_SIZE], DecParts *p) {
    uint64_t low = get_u64(d), high = get_u64(d + 8);
    p->negative = (high >> 63) != 0;
    uint32_t combination = (uint32_t)(high >> 58) & 0x1F;
    p->kind = 0;
    if ((combination >> 3) == 3) {
        if (combination == 30) {
            p->kind = 1;
        } else if (combination == 31) {
            p->kind = 2;
        }
        /* Otherwise the coefficient would be >= 2^113: non-canonical, so 0. */
        p->exponent = (int32_t)((high >> 47) & 0x3FFF) - DEC_EXPONENT_BIAS;
        p->coef_high = 0;
        p->coef_low = 0;
        return;
    }
    p->exponent = (int32_t)((high >> 49) & 0x3FFF) - DEC_EXPONENT_BIAS;
    p->coef_high = high & 0x1FFFFFFFFFFFFULL;
    p->coef_low = low;
    if (p->coef_high > DEC_MAX_COEF_HIGH || (p->coef_high == DEC_MAX_COEF_HIGH && p->coef_low > DEC_MAX_COEF_LOW)) {
        p->coef_high = 0;
        p->coef_low = 0;
    }
}

bool bson_dec128_is_nan(const uint8_t d[BSON_DEC128_SIZE]) {
    DecParts p;
    dec_unpack(d, &p);
    return p.kind == 2;
}

void bson_dec128_to_string(const uint8_t d[BSON_DEC128_SIZE], char out[BSON_DEC128_STRING]) {
    DecParts p;
    dec_unpack(d, &p);
    char *o = out;
    if (p.kind == 2) {
        strcpy(out, "NaN");
        return;
    }
    if (p.negative) {
        *o++ = '-';
    }
    if (p.kind == 1) {
        strcpy(o, "Infinity");
        return;
    }

    /* Decimal digits of the coefficient, most significant first. */
    uint8_t digits[40];
    int nd = 0;
    uint64_t hi = p.coef_high, lo = p.coef_low;
    if (hi == 0 && lo == 0) {
        digits[nd++] = 0;
    } else {
        uint8_t rev[40];
        while (hi != 0 || lo != 0) {
            uint32_t limb[4] = {(uint32_t)(hi >> 32), (uint32_t)hi, (uint32_t)(lo >> 32), (uint32_t)lo};
            uint64_t rem = 0;
            for (int i = 0; i < 4; i++) {
                uint64_t cur = (rem << 32) | limb[i];
                limb[i] = (uint32_t)(cur / 10);
                rem = cur % 10;
            }
            hi = ((uint64_t)limb[0] << 32) | limb[1];
            lo = ((uint64_t)limb[2] << 32) | limb[3];
            rev[nd++] = (uint8_t)rem;
        }
        for (int i = 0; i < nd; i++) {
            digits[i] = rev[nd - 1 - i];
        }
    }

    int32_t exponent = p.exponent;
    int32_t sci = nd - 1 + exponent;
    if (sci < -6 || exponent > 0) {
        *o++ = (char)('0' + digits[0]);
        if (nd > 1) {
            *o++ = '.';
            for (int i = 1; i < nd; i++) {
                *o++ = (char)('0' + digits[i]);
            }
        }
        snprintf(o, 8, "E%+d", (int)sci);
        return;
    }
    if (exponent == 0) {
        for (int i = 0; i < nd; i++) {
            *o++ = (char)('0' + digits[i]);
        }
        *o = '\0';
        return;
    }
    int32_t radix = nd + exponent; /* digits before the point */
    int i = 0;
    if (radix > 0) {
        for (; i < radix; i++) {
            *o++ = (char)('0' + digits[i]);
        }
    } else {
        *o++ = '0';
    }
    *o++ = '.';
    for (int32_t z = radix; z < 0; z++) {
        *o++ = '0';
    }
    for (; i < nd; i++) {
        *o++ = (char)('0' + digits[i]);
    }
    *o = '\0';
}

static bool ieq(const char *s, size_t len, const char *word) {
    size_t n = strlen(word);
    if (len != n) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (tolower((unsigned char)s[i]) != word[i]) {
            return false;
        }
    }
    return true;
}

bool bson_dec128_from_string(const char *s, size_t len, uint8_t out[BSON_DEC128_SIZE]) {
    size_t i = 0;
    bool negative = false;
    if (i < len && (s[i] == '+' || s[i] == '-')) {
        negative = s[i] == '-';
        i++;
    }
    uint64_t sign = negative ? (1ULL << 63) : 0;
    if (ieq(s + i, len - i, "inf") || ieq(s + i, len - i, "infinity")) {
        put_u64(out, 0);
        put_u64(out + 8, sign | 0x7800000000000000ULL);
        return true;
    }
    if (ieq(s + i, len - i, "nan")) {
        put_u64(out, 0);
        put_u64(out + 8, 0x7C00000000000000ULL);
        return true;
    }

    uint8_t digits[DEC_MAX_DIGITS];
    int nd = 0;
    int64_t frac = 0, dropped = 0;
    bool seen_digit = false, seen_point = false;
    for (; i < len; i++) {
        char c = s[i];
        if (c == '.') {
            if (seen_point) return false;
            seen_point = true;
        } else if (c >= '0' && c <= '9') {
            seen_digit = true;
            if (seen_point) frac++;
            if (nd == 0 && c == '0') continue; /* leading zero */
            if (nd < DEC_MAX_DIGITS) {
                digits[nd++] = (uint8_t)(c - '0');
            } else if (c != '0') {
                return false; /* would need rounding */
            } else {
                dropped++;
            }
        } else if (c == 'e' || c == 'E') {
            break;
        } else {
            return false;
        }
    }
    if (!seen_digit) {
        return false;
    }
    int64_t exp = 0;
    if (i < len) {
        i++;
        bool eneg = false;
        if (i < len && (s[i] == '+' || s[i] == '-')) {
            eneg = s[i] == '-';
            i++;
        }
        if (i >= len) return false;
        for (; i < len; i++) {
            if (s[i] < '0' || s[i] > '9') return false;
            if (exp < 1000000) exp = exp * 10 + (s[i] - '0');
        }
        if (eneg) exp = -exp;
    }
    int64_t e = exp - frac + dropped;

    if (nd == 0) {
        if (e > DEC_EXPONENT_MAX) e = DEC_EXPONENT_MAX;
        if (e < DEC_EXPONENT_MIN) e = DEC_EXPONENT_MIN;
    } else {
        while (e > DEC_EXPONENT_MAX && nd < DEC_MAX_DIGITS) {
            digits[nd++] = 0; /* clamp: move exponent into trailing zeros */
            e--;
        }
        while (e < DEC_EXPONENT_MIN && nd > 0 && digits[nd - 1] == 0) {
            nd--;
            e++;
        }
        if (e > DEC_EXPONENT_MAX || e < DEC_EXPONENT_MIN) {
            return false;
        }
    }

    uint64_t hi = 0, lo = 0;
    for (int k = 0; k < nd; k++) {
        uint64_t lo8 = lo << 3, hi8 = (hi << 3) | (lo >> 61);
        uint64_t lo2 = lo << 1, hi2 = (hi << 1) | (lo >> 63);
        uint64_t nlo = lo8 + lo2;
        uint64_t nhi = hi8 + hi2 + (nlo < lo8 ? 1 : 0);
        uint64_t with_digit = nlo + digits[k];
        if (with_digit < nlo) nhi++;
        lo = with_digit;
        hi = nhi;
    }
    uint64_t high = sign | ((uint64_t)(e + DEC_EXPONENT_BIAS) << 49) | (hi & 0x1FFFFFFFFFFFFULL);
    put_u64(out, lo);
    put_u64(out + 8, high);
    return true;
}

double bson_dec128_to_double(const uint8_t d[BSON_DEC128_SIZE]) {
    char text[BSON_DEC128_STRING];
    bson_dec128_to_string(d, text);
    return strtod(text, NULL); /* correctly rounded, handles Infinity and NaN */
}

/* ---- type names ----------------------------------------------------------- */

typedef struct TypeName {
    int type;
    const char *name;
} TypeName;

static const TypeName TYPE_NAMES[] = {
    {BSON_TYPE_DOUBLE, "double"},
    {BSON_TYPE_STRING, "string"},
    {BSON_TYPE_DOCUMENT, "object"},
    {BSON_TYPE_ARRAY, "array"},
    {BSON_TYPE_BINARY, "binData"},
    {BSON_TYPE_UNDEFINED, "undefined"},
    {BSON_TYPE_OID, "objectId"},
    {BSON_TYPE_BOOL, "bool"},
    {BSON_TYPE_DATETIME, "date"},
    {BSON_TYPE_NULL, "null"},
    {BSON_TYPE_REGEX, "regex"},
    {BSON_TYPE_DBPOINTER, "dbPointer"},
    {BSON_TYPE_CODE, "javascript"},
    {BSON_TYPE_SYMBOL, "symbol"},
    {BSON_TYPE_CODEWSCOPE, "javascriptWithScope"},
    {BSON_TYPE_INT32, "int"},
    {BSON_TYPE_TIMESTAMP, "timestamp"},
    {BSON_TYPE_INT64, "long"},
    {BSON_TYPE_DECIMAL128, "decimal"},
    {BSON_TYPE_MINKEY, "minKey"},
    {BSON_TYPE_MAXKEY, "maxKey"},
};

const char *bson_type_name(uint8_t type) {
    for (size_t i = 0; i < sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0]); i++) {
        if (TYPE_NAMES[i].type == type) {
            return TYPE_NAMES[i].name;
        }
    }
    return "unknown";
}

int bson_type_from_name(const char *name, size_t len) {
    for (size_t i = 0; i < sizeof(TYPE_NAMES) / sizeof(TYPE_NAMES[0]); i++) {
        if (strlen(TYPE_NAMES[i].name) == len && memcmp(TYPE_NAMES[i].name, name, len) == 0) {
            return TYPE_NAMES[i].type;
        }
    }
    return -1;
}
