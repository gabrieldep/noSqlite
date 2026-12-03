#include "regex.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_PROGRAM 20000
#define MAX_GROUP_DEPTH 200
#define MAX_COUNT 1000
#define INF (-1)

/* ---- character classes --------------------------------------------------- */

typedef struct Range {
    uint32_t lo, hi;
} Range;

typedef struct Class {
    uint8_t ascii[16]; /* bitmap for code points 0..127 */
    Range *ranges;     /* code points >= 128 */
    size_t nranges, cap;
    bool negated;
} Class;

static void class_set(Class *c, uint32_t cp) {
    c->ascii[cp >> 3] |= (uint8_t)(1u << (cp & 7));
}

static bool class_add_range(Class *c, uint32_t lo, uint32_t hi) {
    for (; lo <= hi && lo < 128; lo++) {
        class_set(c, lo);
    }
    if (lo > hi) {
        return true;
    }
    if (c->nranges == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 4;
        Range *grown = realloc(c->ranges, cap * sizeof(Range));
        if (grown == NULL) {
            return false;
        }
        c->ranges = grown;
        c->cap = cap;
    }
    c->ranges[c->nranges].lo = lo;
    c->ranges[c->nranges].hi = hi;
    c->nranges++;
    return true;
}

static bool class_has(const Class *c, uint32_t cp) {
    bool in = false;
    if (cp < 128) {
        in = (c->ascii[cp >> 3] >> (cp & 7)) & 1;
    } else {
        for (size_t i = 0; i < c->nranges && !in; i++) {
            in = cp >= c->ranges[i].lo && cp <= c->ranges[i].hi;
        }
    }
    return in != c->negated;
}

static bool is_word(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static uint8_t to_lower(uint8_t c) {
    return (c >= 'A' && c <= 'Z') ? (uint8_t)(c - 'A' + 'a') : c;
}

/* Adds \d \w \s (or their complements) to a class. */
static bool class_add_predefined(Class *c, char kind) {
    Class tmp;
    memset(&tmp, 0, sizeof(tmp));
    char k = (char)(kind | 0x20);
    for (uint32_t cp = 0; cp < 128; cp++) {
        bool in = k == 'd' ? (cp >= '0' && cp <= '9')
                : k == 'w' ? is_word((uint8_t)cp)
                           : (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v');
        if (kind >= 'A' && kind <= 'Z') {
            in = !in;
        }
        if (in) {
            class_set(c, cp);
        }
    }
    if (kind >= 'A' && kind <= 'Z') {
        return class_add_range(c, 0x80, 0x10FFFF);
    }
    return true;
}

/* Decodes one UTF-8 character; invalid bytes count as one character. */
static size_t decode_char(const uint8_t *s, size_t len, size_t sp, uint32_t *cp) {
    uint8_t c = s[sp];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    int n = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 0;
    if (n == 0 || sp + (size_t)n > len) {
        *cp = 0xFFFD;
        return 1;
    }
    uint32_t v = c & (0xFFu >> (n + 1));
    for (int i = 1; i < n; i++) {
        if ((s[sp + (size_t)i] & 0xC0) != 0x80) {
            *cp = 0xFFFD;
            return 1;
        }
        v = (v << 6) | (s[sp + (size_t)i] & 0x3F);
    }
    *cp = v;
    return (size_t)n;
}

/* ---- syntax tree ---------------------------------------------------------- */

typedef enum {
    N_EMPTY,
    N_CHAR,
    N_ANY,
    N_CLASS,
    N_BOL,
    N_EOL,
    N_BOT,
    N_EOT,
    N_EOTNL,
    N_WORDB,
    N_NWORDB,
    N_CAT,
    N_ALT,
    N_REPEAT
} NodeKind;

typedef struct Node {
    NodeKind kind;
    uint8_t ch;
    int cls;
    struct Node *a, *b;
    int min, max;
    bool greedy;
} Node;

typedef struct Parser {
    const uint8_t *s;
    size_t len, pos;
    bool icase, multiline, dotall, extended;
    Node **nodes;
    size_t nnodes, capnodes;
    Class *classes;
    size_t ncls, capcls;
    char *err;
    size_t errlen;
    bool failed;
    int depth;
} Parser;

static bool perr(Parser *p, const char *msg) {
    if (!p->failed) {
        p->failed = true;
        snprintf(p->err, p->errlen, "%s at position %llu", msg, (unsigned long long)p->pos);
    }
    return false;
}

static Node *new_node(Parser *p, NodeKind kind) {
    if (p->failed) {
        return NULL;
    }
    if (p->nnodes == p->capnodes) {
        size_t cap = p->capnodes ? p->capnodes * 2 : 32;
        Node **grown = realloc(p->nodes, cap * sizeof(Node *));
        if (grown == NULL) {
            perr(p, "out of memory");
            return NULL;
        }
        p->nodes = grown;
        p->capnodes = cap;
    }
    Node *n = calloc(1, sizeof(Node));
    if (n == NULL) {
        perr(p, "out of memory");
        return NULL;
    }
    n->kind = kind;
    p->nodes[p->nnodes++] = n;
    return n;
}

static Node *pair(Parser *p, NodeKind kind, Node *a, Node *b) {
    Node *n = new_node(p, kind);
    if (n != NULL) {
        n->a = a;
        n->b = b;
    }
    return n;
}

static int new_class(Parser *p) {
    if (p->ncls == p->capcls) {
        size_t cap = p->capcls ? p->capcls * 2 : 8;
        Class *grown = realloc(p->classes, cap * sizeof(Class));
        if (grown == NULL) {
            perr(p, "out of memory");
            return -1;
        }
        p->classes = grown;
        p->capcls = cap;
    }
    memset(&p->classes[p->ncls], 0, sizeof(Class));
    return (int)p->ncls++;
}

static Node *class_node(Parser *p, int cls) {
    Node *n = new_node(p, N_CLASS);
    if (n != NULL) {
        n->cls = cls;
    }
    return n;
}

static void skip_extended(Parser *p) {
    if (!p->extended) {
        return;
    }
    for (;;) {
        while (p->pos < p->len && (p->s[p->pos] == ' ' || p->s[p->pos] == '\t' || p->s[p->pos] == '\n' ||
                                   p->s[p->pos] == '\r' || p->s[p->pos] == '\f' || p->s[p->pos] == '\v')) {
            p->pos++;
        }
        if (p->pos < p->len && p->s[p->pos] == '#') {
            while (p->pos < p->len && p->s[p->pos] != '\n') {
                p->pos++;
            }
            continue;
        }
        break;
    }
}

/* Simple escapes shared by atoms and classes; -1 when not one of them. */
static int simple_escape(Parser *p, uint8_t c) {
    switch (c) {
        case 'n': return '\n';
        case 't': return '\t';
        case 'r': return '\r';
        case 'f': return '\f';
        case 'v': return '\v';
        case '0': return 0;
        case 'x': {
            int v = 0;
            for (int i = 0; i < 2; i++) {
                if (p->pos >= p->len) return -2;
                uint8_t h = p->s[p->pos];
                int d = (h >= '0' && h <= '9') ? h - '0' : (h >= 'a' && h <= 'f') ? h - 'a' + 10
                      : (h >= 'A' && h <= 'F') ? h - 'A' + 10 : -1;
                if (d < 0) return -2;
                v = v * 16 + d;
                p->pos++;
            }
            return v;
        }
        default:
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
                return c; /* escaped punctuation is literal */
            }
            return -1;
    }
}

static Node *parse_alt(Parser *p);

static Node *parse_class(Parser *p) {
    int cls = new_class(p);
    if (cls < 0) {
        return NULL;
    }
    Class *c = &p->classes[cls];
    if (p->pos < p->len && p->s[p->pos] == '^') {
        c->negated = true;
        p->pos++;
    }
    bool first = true;
    for (;;) {
        if (p->pos >= p->len) {
            perr(p, "missing terminating ] for character class");
            return NULL;
        }
        uint8_t ch = p->s[p->pos];
        if (ch == ']' && !first) {
            p->pos++;
            break;
        }
        first = false;
        uint32_t lo;
        if (ch == '\\') {
            p->pos++;
            if (p->pos >= p->len) {
                perr(p, "\\ at end of pattern");
                return NULL;
            }
            uint8_t e = p->s[p->pos++];
            if (e == 'd' || e == 'D' || e == 'w' || e == 'W' || e == 's' || e == 'S') {
                c = &p->classes[cls];
                if (!class_add_predefined(c, (char)e)) {
                    perr(p, "out of memory");
                    return NULL;
                }
                continue;
            }
            int v = e == 'b' ? '\b' : simple_escape(p, e);
            if (v < 0) {
                perr(p, "unsupported escape in character class");
                return NULL;
            }
            lo = (uint32_t)v;
        } else {
            p->pos += decode_char(p->s, p->len, p->pos, &lo);
        }
        uint32_t hi = lo;
        if (p->pos + 1 < p->len && p->s[p->pos] == '-' && p->s[p->pos + 1] != ']') {
            p->pos++;
            uint8_t h = p->s[p->pos];
            if (h == '\\') {
                p->pos++;
                if (p->pos >= p->len) {
                    perr(p, "\\ at end of pattern");
                    return NULL;
                }
                int v = simple_escape(p, p->s[p->pos++]);
                if (v < 0) {
                    perr(p, "invalid range in character class");
                    return NULL;
                }
                hi = (uint32_t)v;
            } else {
                p->pos += decode_char(p->s, p->len, p->pos, &hi);
            }
            if (hi < lo) {
                perr(p, "range out of order in character class");
                return NULL;
            }
        }
        c = &p->classes[cls];
        if (!class_add_range(c, lo, hi)) {
            perr(p, "out of memory");
            return NULL;
        }
    }
    if (p->icase) {
        Class *k = &p->classes[cls];
        for (uint32_t ch = 'a'; ch <= 'z'; ch++) {
            uint32_t up = ch - 'a' + 'A';
            bool lower_in = (k->ascii[ch >> 3] >> (ch & 7)) & 1;
            bool upper_in = (k->ascii[up >> 3] >> (up & 7)) & 1;
            if (lower_in || upper_in) {
                class_set(k, ch);
                class_set(k, up);
            }
        }
    }
    return class_node(p, cls);
}

static Node *predefined_node(Parser *p, char kind) {
    int cls = new_class(p);
    if (cls < 0) {
        return NULL;
    }
    char lower_kind = (char)(kind | 0x20);
    if (!class_add_predefined(&p->classes[cls], lower_kind)) {
        perr(p, "out of memory");
        return NULL;
    }
    p->classes[cls].negated = kind >= 'A' && kind <= 'Z';
    return class_node(p, cls);
}

static Node *char_node(Parser *p, uint8_t ch) {
    Node *n = new_node(p, N_CHAR);
    if (n != NULL) {
        n->ch = ch;
    }
    return n;
}

static Node *parse_atom(Parser *p) {
    uint8_t c = p->s[p->pos];
    switch (c) {
        case '(': {
            p->pos++;
            if (p->pos < p->len && p->s[p->pos] == '?') {
                if (p->pos + 1 < p->len && p->s[p->pos + 1] == ':') {
                    p->pos += 2;
                } else {
                    perr(p, "unsupported group syntax (lookaround, named groups and inline options are not supported)");
                    return NULL;
                }
            }
            if (++p->depth > MAX_GROUP_DEPTH) {
                perr(p, "groups nested too deeply");
                return NULL;
            }
            Node *inner = parse_alt(p);
            p->depth--;
            if (p->failed) {
                return NULL;
            }
            if (p->pos >= p->len || p->s[p->pos] != ')') {
                perr(p, "missing )");
                return NULL;
            }
            p->pos++;
            return inner;
        }
        case '[':
            p->pos++;
            return parse_class(p);
        case '.':
            p->pos++;
            return new_node(p, N_ANY);
        case '^':
            p->pos++;
            return new_node(p, N_BOL);
        case '$':
            p->pos++;
            return new_node(p, N_EOL);
        case '*':
        case '+':
        case '?':
            perr(p, "nothing to repeat");
            return NULL;
        case '\\': {
            p->pos++;
            if (p->pos >= p->len) {
                perr(p, "\\ at end of pattern");
                return NULL;
            }
            uint8_t e = p->s[p->pos++];
            switch (e) {
                case 'd': case 'D': case 'w': case 'W': case 's': case 'S':
                    return predefined_node(p, (char)e);
                case 'b': return new_node(p, N_WORDB);
                case 'B': return new_node(p, N_NWORDB);
                case 'A': return new_node(p, N_BOT);
                case 'z': return new_node(p, N_EOT);
                case 'Z': return new_node(p, N_EOTNL);
                default: break;
            }
            if (e >= '1' && e <= '9') {
                perr(p, "backreferences are not supported");
                return NULL;
            }
            int v = simple_escape(p, e);
            if (v == -2) {
                perr(p, "invalid \\x escape");
                return NULL;
            }
            if (v < 0) {
                perr(p, "unrecognized escape sequence");
                return NULL;
            }
            return char_node(p, (uint8_t)v);
        }
        default: {
            /* A literal character; multi-byte UTF-8 becomes a sequence so a
             * quantifier applies to the whole character. */
            uint32_t cp;
            size_t n = decode_char(p->s, p->len, p->pos, &cp);
            Node *result = char_node(p, p->s[p->pos]);
            for (size_t i = 1; i < n; i++) {
                result = pair(p, N_CAT, result, char_node(p, p->s[p->pos + i]));
            }
            p->pos += n;
            return result;
        }
    }
}

/* Parses "{n}", "{n,}" or "{n,m}" at p->pos. False (position unchanged) when
 * the brace is a literal. */
static bool parse_braces(Parser *p, int *min, int *max) {
    size_t i = p->pos + 1;
    long a = 0, b = 0;
    int digits = 0;
    while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9') {
        if (a <= MAX_COUNT) a = a * 10 + (p->s[i] - '0');
        i++;
        digits++;
    }
    if (digits == 0) {
        return false;
    }
    b = a;
    if (i < p->len && p->s[i] == ',') {
        i++;
        int d2 = 0;
        b = 0;
        while (i < p->len && p->s[i] >= '0' && p->s[i] <= '9') {
            if (b <= MAX_COUNT) b = b * 10 + (p->s[i] - '0');
            i++;
            d2++;
        }
        if (d2 == 0) {
            b = INF;
        }
    }
    if (i >= p->len || p->s[i] != '}') {
        return false;
    }
    if (a > MAX_COUNT || b > MAX_COUNT) {
        perr(p, "repetition count too large (limit 1000)");
        return false;
    }
    if (b != INF && b < a) {
        perr(p, "numbers out of order in {} quantifier");
        return false;
    }
    *min = (int)a;
    *max = (int)b;
    p->pos = i + 1;
    return true;
}

static Node *parse_repeat(Parser *p) {
    Node *atom = parse_atom(p);
    if (atom == NULL) {
        return NULL;
    }
    skip_extended(p);
    if (p->pos >= p->len) {
        return atom;
    }
    uint8_t c = p->s[p->pos];
    int min, max;
    if (c == '*') {
        min = 0;
        max = INF;
        p->pos++;
    } else if (c == '+') {
        min = 1;
        max = INF;
        p->pos++;
    } else if (c == '?') {
        min = 0;
        max = 1;
        p->pos++;
    } else if (c == '{' && parse_braces(p, &min, &max)) {
        /* parsed */
    } else {
        return p->failed ? NULL : atom;
    }
    bool greedy = true;
    if (p->pos < p->len && p->s[p->pos] == '?') {
        greedy = false;
        p->pos++;
    } else if (p->pos < p->len && p->s[p->pos] == '+') {
        perr(p, "possessive quantifiers are not supported");
        return NULL;
    }
    skip_extended(p);
    if (p->pos < p->len && (p->s[p->pos] == '*' || p->s[p->pos] == '+' || p->s[p->pos] == '?')) {
        perr(p, "nothing to repeat");
        return NULL;
    }
    Node *r = new_node(p, N_REPEAT);
    if (r != NULL) {
        r->a = atom;
        r->min = min;
        r->max = max;
        r->greedy = greedy;
    }
    return r;
}

static Node *parse_cat(Parser *p) {
    Node *result = new_node(p, N_EMPTY);
    for (;;) {
        skip_extended(p);
        if (p->failed || p->pos >= p->len || p->s[p->pos] == '|' || p->s[p->pos] == ')') {
            break;
        }
        Node *item = parse_repeat(p);
        if (item == NULL) {
            return NULL;
        }
        result = result->kind == N_EMPTY ? item : pair(p, N_CAT, result, item);
        if (result == NULL) {
            return NULL;
        }
    }
    return result;
}

static Node *parse_alt(Parser *p) {
    Node *left = parse_cat(p);
    while (left != NULL && p->pos < p->len && p->s[p->pos] == '|') {
        p->pos++;
        Node *right = parse_cat(p);
        if (right == NULL) {
            return NULL;
        }
        left = pair(p, N_ALT, left, right);
    }
    return left;
}

/* ---- compiler ------------------------------------------------------------- */

typedef enum {
    OP_CHAR,
    OP_CHARI,
    OP_ANY,
    OP_ANYNL,
    OP_CLASS,
    OP_BOL,
    OP_EOL,
    OP_MBOL,
    OP_MEOL,
    OP_BOT,
    OP_EOT,
    OP_EOTNL,
    OP_WORDB,
    OP_NWORDB,
    OP_SPLIT,
    OP_JMP,
    OP_MARK,
    OP_CHECK,
    OP_MATCH
} Op;

typedef struct Inst {
    uint8_t op;
    uint8_t ch;
    int x, y;
} Inst;

struct Regex {
    Inst *prog;
    size_t nprog;
    Class *classes;
    size_t ncls;
    int nregs;
    bool anchored;
};

typedef struct Compiler {
    Inst *prog;
    size_t n, cap;
    int nregs;
    bool icase, multiline, dotall;
    bool failed;
} Compiler;

static int emit(Compiler *c, uint8_t op, int x, int y, uint8_t ch) {
    if (c->failed) {
        return -1;
    }
    if (c->n >= MAX_PROGRAM) {
        c->failed = true;
        return -1;
    }
    if (c->n == c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 64;
        Inst *grown = realloc(c->prog, cap * sizeof(Inst));
        if (grown == NULL) {
            c->failed = true;
            return -1;
        }
        c->prog = grown;
        c->cap = cap;
    }
    c->prog[c->n].op = op;
    c->prog[c->n].ch = ch;
    c->prog[c->n].x = x;
    c->prog[c->n].y = y;
    return (int)c->n++;
}

static bool nullable(const Node *n) {
    switch (n->kind) {
        case N_CHAR:
        case N_ANY:
        case N_CLASS:
            return false;
        case N_CAT:
            return nullable(n->a) && nullable(n->b);
        case N_ALT:
            return nullable(n->a) || nullable(n->b);
        case N_REPEAT:
            return n->min == 0 || nullable(n->a);
        default:
            return true;
    }
}

static void compile_node(Compiler *c, const Node *n);

static void compile_star(Compiler *c, const Node *body, bool greedy) {
    bool guard = nullable(body);
    int reg = guard ? c->nregs++ : 0;
    int split = emit(c, OP_SPLIT, 0, 0, 0);
    int start = (int)c->n;
    if (guard) {
        emit(c, OP_MARK, reg, 0, 0);
    }
    compile_node(c, body);
    if (guard) {
        emit(c, OP_CHECK, reg, 0, 0);
    }
    emit(c, OP_JMP, split, 0, 0);
    if (c->failed) {
        return;
    }
    int end = (int)c->n;
    c->prog[split].x = greedy ? start : end;
    c->prog[split].y = greedy ? end : start;
}

static void compile_node(Compiler *c, const Node *n) {
    if (c->failed) {
        return;
    }
    switch (n->kind) {
        case N_EMPTY:
            break;
        case N_CHAR: {
            uint8_t ch = n->ch;
            bool letter = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
            if (c->icase && letter) {
                emit(c, OP_CHARI, 0, 0, to_lower(ch));
            } else {
                emit(c, OP_CHAR, 0, 0, ch);
            }
            break;
        }
        case N_ANY: emit(c, c->dotall ? OP_ANYNL : OP_ANY, 0, 0, 0); break;
        case N_CLASS: emit(c, OP_CLASS, n->cls, 0, 0); break;
        case N_BOL: emit(c, c->multiline ? OP_MBOL : OP_BOL, 0, 0, 0); break;
        case N_EOL: emit(c, c->multiline ? OP_MEOL : OP_EOL, 0, 0, 0); break;
        case N_BOT: emit(c, OP_BOT, 0, 0, 0); break;
        case N_EOT: emit(c, OP_EOT, 0, 0, 0); break;
        case N_EOTNL: emit(c, OP_EOTNL, 0, 0, 0); break;
        case N_WORDB: emit(c, OP_WORDB, 0, 0, 0); break;
        case N_NWORDB: emit(c, OP_NWORDB, 0, 0, 0); break;
        case N_CAT:
            compile_node(c, n->a);
            compile_node(c, n->b);
            break;
        case N_ALT: {
            int split = emit(c, OP_SPLIT, 0, 0, 0);
            int left = (int)c->n;
            compile_node(c, n->a);
            int jmp = emit(c, OP_JMP, 0, 0, 0);
            int right = (int)c->n;
            compile_node(c, n->b);
            if (c->failed) {
                return;
            }
            c->prog[split].x = left;
            c->prog[split].y = right;
            c->prog[jmp].x = (int)c->n;
            break;
        }
        case N_REPEAT: {
            for (int i = 0; i < n->min && !c->failed; i++) {
                compile_node(c, n->a);
            }
            if (n->max == INF) {
                compile_star(c, n->a, n->greedy);
                break;
            }
            /* Optional copies: SPLIT a, end; a: body; SPLIT b, end; ... end: */
            int optional = n->max - n->min;
            int *splits = optional > 0 ? malloc((size_t)optional * sizeof(int)) : NULL;
            if (optional > 0 && splits == NULL) {
                c->failed = true;
                return;
            }
            for (int i = 0; i < optional && !c->failed; i++) {
                splits[i] = emit(c, OP_SPLIT, 0, 0, 0);
                if (splits[i] >= 0) {
                    c->prog[splits[i]].x = (int)c->n; /* temporarily: body start */
                }
                compile_node(c, n->a);
            }
            if (!c->failed) {
                int end = (int)c->n;
                for (int i = 0; i < optional; i++) {
                    int body = c->prog[splits[i]].x;
                    c->prog[splits[i]].x = n->greedy ? body : end;
                    c->prog[splits[i]].y = n->greedy ? end : body;
                }
            }
            free(splits);
            break;
        }
    }
}

static bool starts_anchored(const Node *n, bool multiline) {
    switch (n->kind) {
        case N_BOT: return true;
        case N_BOL: return !multiline;
        case N_CAT: return starts_anchored(n->a, multiline);
        case N_ALT: return starts_anchored(n->a, multiline) && starts_anchored(n->b, multiline);
        default: return false;
    }
}

int regex_compile(const char *pattern, size_t len, const char *options, Regex **out, char *errbuf,
                  size_t errlen) {
    char dummy[8];
    if (errbuf == NULL || errlen == 0) {
        errbuf = dummy;
        errlen = sizeof(dummy);
    }
    errbuf[0] = '\0';
    *out = NULL;
    Parser p;
    memset(&p, 0, sizeof(p));
    p.s = (const uint8_t *)pattern;
    p.len = len;
    p.err = errbuf;
    p.errlen = errlen;
    for (const char *o = options != NULL ? options : ""; *o; o++) {
        switch (*o) {
            case 'i': p.icase = true; break;
            case 'm': p.multiline = true; break;
            case 's': p.dotall = true; break;
            case 'x': p.extended = true; break;
            case 'u': break;
            default:
                snprintf(errbuf, errlen, "invalid flag in regex options: %c", *o);
                return -1;
        }
    }
    Node *root = parse_alt(&p);
    if (!p.failed && p.pos < p.len) {
        perr(&p, "unmatched )");
    }
    Regex *re = NULL;
    int rc = -1;
    if (!p.failed && root != NULL) {
        Compiler c;
        memset(&c, 0, sizeof(c));
        c.icase = p.icase;
        c.multiline = p.multiline;
        c.dotall = p.dotall;
        compile_node(&c, root);
        emit(&c, OP_MATCH, 0, 0, 0);
        if (c.failed) {
            snprintf(errbuf, errlen, "regular expression is too large");
            free(c.prog);
        } else {
            re = calloc(1, sizeof(Regex));
            if (re == NULL) {
                free(c.prog);
                snprintf(errbuf, errlen, "out of memory");
            } else {
                re->prog = c.prog;
                re->nprog = c.n;
                re->nregs = c.nregs;
                re->classes = p.classes;
                re->ncls = p.ncls;
                re->anchored = starts_anchored(root, p.multiline);
                p.classes = NULL;
                p.ncls = 0;
                rc = 0;
            }
        }
    }
    for (size_t i = 0; i < p.nnodes; i++) {
        free(p.nodes[i]);
    }
    free(p.nodes);
    for (size_t i = 0; i < p.ncls; i++) {
        free(p.classes[i].ranges);
    }
    free(p.classes);
    *out = re;
    return rc;
}

void regex_free(Regex *re) {
    if (re == NULL) {
        return;
    }
    for (size_t i = 0; i < re->ncls; i++) {
        free(re->classes[i].ranges);
    }
    free(re->classes);
    free(re->prog);
    free(re);
}

/* ---- matcher ------------------------------------------------------------- */

typedef struct Frame {
    int pc;   /* thread: program counter; restore: register */
    long val; /* thread: subject position; restore: old register value */
    bool restore;
} Frame;

typedef struct Vm {
    const Regex *re;
    const uint8_t *s;
    size_t len;
    long *regs;
    Frame *stack;
    size_t top, cap;
    long steps, limit;
    bool oom;
} Vm;

static bool push(Vm *vm, int pc, long val, bool restore) {
    if (vm->top == vm->cap) {
        size_t cap = vm->cap ? vm->cap * 2 : 64;
        Frame *grown = realloc(vm->stack, cap * sizeof(Frame));
        if (grown == NULL) {
            vm->oom = true;
            return false;
        }
        vm->stack = grown;
        vm->cap = cap;
    }
    vm->stack[vm->top].pc = pc;
    vm->stack[vm->top].val = val;
    vm->stack[vm->top].restore = restore;
    vm->top++;
    return true;
}

static int run(Vm *vm, size_t start) {
    const Inst *prog = vm->re->prog;
    const uint8_t *s = vm->s;
    size_t len = vm->len;
    vm->top = 0;
    for (int i = 0; i < vm->re->nregs; i++) {
        vm->regs[i] = -1;
    }
    push(vm, 0, (long)start, false);
    while (vm->top > 0) {
        Frame f = vm->stack[--vm->top];
        if (f.restore) {
            vm->regs[f.pc] = f.val;
            continue;
        }
        int pc = f.pc;
        size_t sp = (size_t)f.val;
        for (;;) {
            if (++vm->steps > vm->limit || vm->oom) {
                return REGEX_TOO_COMPLEX;
            }
            const Inst *in = &prog[pc];
            bool ok = true;
            switch (in->op) {
                case OP_CHAR:
                    ok = sp < len && s[sp] == in->ch;
                    sp++;
                    pc++;
                    break;
                case OP_CHARI:
                    ok = sp < len && to_lower(s[sp]) == in->ch;
                    sp++;
                    pc++;
                    break;
                case OP_ANY:
                case OP_ANYNL: {
                    if (sp >= len || (in->op == OP_ANY && s[sp] == '\n')) {
                        ok = false;
                        break;
                    }
                    uint32_t cp;
                    sp += decode_char(s, len, sp, &cp);
                    pc++;
                    break;
                }
                case OP_CLASS: {
                    if (sp >= len) {
                        ok = false;
                        break;
                    }
                    uint32_t cp;
                    size_t n = decode_char(s, len, sp, &cp);
                    if (class_has(&vm->re->classes[in->x], cp)) {
                        sp += n;
                        pc++;
                    } else {
                        ok = false;
                    }
                    break;
                }
                case OP_BOL: ok = sp == 0; pc++; break;
                case OP_MBOL: ok = sp == 0 || s[sp - 1] == '\n'; pc++; break;
                case OP_EOL: ok = sp == len || (sp + 1 == len && s[sp] == '\n'); pc++; break;
                case OP_MEOL: ok = sp == len || s[sp] == '\n'; pc++; break;
                case OP_BOT: ok = sp == 0; pc++; break;
                case OP_EOT: ok = sp == len; pc++; break;
                case OP_EOTNL: ok = sp == len || (sp + 1 == len && s[sp] == '\n'); pc++; break;
                case OP_WORDB:
                case OP_NWORDB: {
                    bool before = sp > 0 && is_word(s[sp - 1]);
                    bool after = sp < len && is_word(s[sp]);
                    ok = (before != after) == (in->op == OP_WORDB);
                    pc++;
                    break;
                }
                case OP_SPLIT:
                    if (!push(vm, in->y, (long)sp, false)) {
                        return REGEX_TOO_COMPLEX;
                    }
                    pc = in->x;
                    break;
                case OP_JMP:
                    pc = in->x;
                    break;
                case OP_MARK:
                    if (!push(vm, in->x, vm->regs[in->x], true)) {
                        return REGEX_TOO_COMPLEX;
                    }
                    vm->regs[in->x] = (long)sp;
                    pc++;
                    break;
                case OP_CHECK:
                    ok = vm->regs[in->x] != (long)sp; /* an empty iteration ends the loop */
                    pc++;
                    break;
                case OP_MATCH:
                    return REGEX_MATCH;
            }
            if (!ok) {
                break;
            }
        }
    }
    return REGEX_NO_MATCH;
}

int regex_search(const Regex *re, const char *subject, size_t len) {
    if (re == NULL || (subject == NULL && len > 0)) {
        return REGEX_NO_MATCH;
    }
    Vm vm;
    memset(&vm, 0, sizeof(vm));
    vm.re = re;
    vm.s = (const uint8_t *)(subject != NULL ? subject : "");
    vm.len = len;
    vm.limit = REGEX_STEP_LIMIT + 64L * (long)(len < 100000000 ? len : 100000000);
    long regs_small[16];
    vm.regs = re->nregs <= 16 ? regs_small : malloc((size_t)re->nregs * sizeof(long));
    if (vm.regs == NULL) {
        return REGEX_TOO_COMPLEX;
    }
    int result = REGEX_NO_MATCH;
    /* A leading literal byte lets us skip impossible start positions. */
    bool literal_start = re->nprog > 0 && re->prog[0].op == OP_CHAR;
    for (size_t start = 0; start <= len; start++) {
        if (start < len && start > 0 && (vm.s[start] & 0xC0) == 0x80) {
            continue; /* inside a UTF-8 character */
        }
        if (literal_start) {
            const uint8_t *next = start < len ? memchr(vm.s + start, re->prog[0].ch, len - start) : NULL;
            if (next == NULL) {
                break;
            }
            start = (size_t)(next - vm.s);
        }
        result = run(&vm, start);
        if (result != REGEX_NO_MATCH || re->anchored) {
            break;
        }
    }
    if (vm.regs != regs_small) {
        free(vm.regs);
    }
    free(vm.stack);
    return result;
}
