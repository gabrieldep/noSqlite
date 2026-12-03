#include "wire.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/util/bytes.h"
#include "../errors/storage_error.h"

void wire_read_header(const uint8_t *p, WireHeader *h) {
    h->length = (int32_t)get_u32(p);
    h->request_id = (int32_t)get_u32(p + 4);
    h->response_to = (int32_t)get_u32(p + 8);
    h->opcode = (int32_t)get_u32(p + 12);
}

static void put_header(Buf *out, int32_t length, int32_t request_id, int32_t response_to, int32_t opcode) {
    uint8_t h[16];
    put_u32(h, (uint32_t)length);
    put_u32(h + 4, (uint32_t)request_id);
    put_u32(h + 8, (uint32_t)response_to);
    put_u32(h + 12, (uint32_t)opcode);
    buf_append(out, h, sizeof(h));
}

static void put32(Buf *out, uint32_t v) {
    uint8_t b[4];
    put_u32(b, v);
    buf_append(out, b, 4);
}

/* ---- CRC-32C (Castagnoli), as used by OP_MSG checksums ---------------------- */

uint32_t wire_crc32c(const uint8_t *data, size_t len) {
    static uint32_t table[256];
    static int ready = 0;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) {
                c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            }
            table[i] = c;
        }
        ready = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

/* ---- parsing ------------------------------------------------------------------ */

static int bad(NsError *err, const char *msg) {
    return ns_error(err, NOSQLITE_ERR_DOC_INVALID, MONGO_BAD_VALUE, "invalid message: %s", msg);
}

typedef struct Sequence {
    const char *id;
    size_t id_len;
    const uint8_t *docs;
    size_t len;
} Sequence;

#define MAX_SEQUENCES 8

static int doc_at(const uint8_t *msg, size_t pos, size_t end, size_t *doc_len) {
    if (end - pos < 5) {
        return -1;
    }
    int32_t n = (int32_t)get_u32(msg + pos);
    if (n < 5 || (size_t)n > end - pos || bson_validate(msg + pos, (size_t)n, WIRE_MAX_MESSAGE) != NOSQLITE_OK) {
        return -1;
    }
    *doc_len = (size_t)n;
    return 0;
}

static int parse_msg(const uint8_t *msg, size_t len, WireRequest *out, NsError *err) {
    if (len < 21) {
        return bad(err, "OP_MSG too short");
    }
    uint32_t flags = get_u32(msg + 16);
    if (flags & 0xFFFCu) {
        return bad(err, "unknown required OP_MSG flag bits");
    }
    size_t end = len;
    if (flags & WIRE_MSG_CHECKSUM_PRESENT) {
        if (len < 25) {
            return bad(err, "OP_MSG too short for a checksum");
        }
        end = len - 4;
        if (wire_crc32c(msg, end) != get_u32(msg + end)) {
            return bad(err, "OP_MSG checksum mismatch");
        }
    }
    out->flags = flags;
    out->more_to_come = (flags & WIRE_MSG_MORE_TO_COME) != 0;

    const uint8_t *body = NULL;
    size_t body_len = 0;
    Sequence seqs[MAX_SEQUENCES];
    int nseq = 0;
    size_t pos = 20;
    while (pos < end) {
        uint8_t kind = msg[pos++];
        if (kind == 0) {
            if (body != NULL) {
                return bad(err, "more than one body section");
            }
            if (doc_at(msg, pos, end, &body_len) != 0) {
                return bad(err, "malformed body document");
            }
            body = msg + pos;
            pos += body_len;
        } else if (kind == 1) {
            if (end - pos < 4) {
                return bad(err, "truncated document sequence");
            }
            int32_t size = (int32_t)get_u32(msg + pos);
            if (size < 6 || (size_t)size > end - pos) {
                return bad(err, "bad document sequence size");
            }
            size_t sec_end = pos + (size_t)size;
            const uint8_t *nul = memchr(msg + pos + 4, 0, sec_end - pos - 4);
            if (nul == NULL || nul == msg + pos + 4) {
                return bad(err, "bad document sequence identifier");
            }
            if (nseq == MAX_SEQUENCES) {
                return bad(err, "too many document sequences");
            }
            Sequence *s = &seqs[nseq++];
            s->id = (const char *)(msg + pos + 4);
            s->id_len = (size_t)(nul - (msg + pos + 4));
            size_t dpos = (size_t)(nul - msg) + 1;
            s->docs = msg + dpos;
            s->len = sec_end - dpos;
            while (dpos < sec_end) {
                size_t n;
                if (doc_at(msg, dpos, sec_end, &n) != 0) {
                    return bad(err, "malformed document in a document sequence");
                }
                dpos += n;
            }
            pos = sec_end;
        } else {
            return bad(err, "unknown OP_MSG section kind");
        }
    }
    if (body == NULL) {
        return bad(err, "OP_MSG without a body section");
    }

    BsonBuilder b;
    bson_builder_init_max(&b, WIRE_MAX_MESSAGE + 1024);
    BsonIter it;
    bson_iter_init(&it, body, body_len);
    while (bson_iter_next(&it)) {
        for (int i = 0; i < nseq; i++) {
            if (seqs[i].id_len == it.key_len && memcmp(seqs[i].id, it.key, it.key_len) == 0) {
                bson_builder_free(&b);
                return bad(err, "a document sequence has the same name as a body field");
            }
        }
        bson_append_iter(&b, &it);
    }
    for (int i = 0; i < nseq; i++) {
        bson_begin_array_n(&b, seqs[i].id, seqs[i].id_len);
        size_t dpos = 0;
        while (dpos < seqs[i].len) {
            uint32_t n = get_u32(seqs[i].docs + dpos);
            bson_append_document(&b, NULL, seqs[i].docs + dpos, n);
            dpos += n;
        }
        bson_end(&b);
    }
    int rc = bson_builder_finish(&b, &out->command);
    bson_builder_free(&b);
    if (rc != NOSQLITE_OK) {
        return bad(err, "command too large");
    }
    BsonValue db;
    if (!bson_find(out->command.data, out->command.len, "$db", &db) || db.type != BSON_TYPE_STRING ||
        db.v.str.len == 0 || db.v.str.len >= sizeof(out->db)) {
        bson_doc_free(&out->command);
        return bad(err, "OP_MSG commands need a $db string");
    }
    memcpy(out->db, db.v.str.data, db.v.str.len + 1);
    return NOSQLITE_OK;
}

static int parse_query(const uint8_t *msg, size_t len, WireRequest *out, NsError *err) {
    if (len < 16 + 4 + 2 + 8 + 5) {
        return bad(err, "OP_QUERY too short");
    }
    out->flags = get_u32(msg + 16);
    const uint8_t *ns = msg + 20;
    const uint8_t *nul = memchr(ns, 0, len - 20);
    if (nul == NULL) {
        return bad(err, "OP_QUERY namespace is not terminated");
    }
    size_t ns_len = (size_t)(nul - ns);
    size_t pos = 20 + ns_len + 1 + 8; /* numberToSkip, numberToReturn */
    size_t qlen;
    if (pos > len || doc_at(msg, pos, len, &qlen) != 0) {
        return bad(err, "malformed OP_QUERY document");
    }
    const uint8_t *query = msg + pos;
    pos += qlen;
    if (pos < len) {
        size_t flen;
        if (doc_at(msg, pos, len, &flen) != 0 || pos + flen != len) {
            return bad(err, "malformed OP_QUERY field selector");
        }
    }
    const char *suffix = ".$cmd";
    if (ns_len <= 5 || memcmp(ns + ns_len - 5, suffix, 5) != 0 || ns_len - 5 >= sizeof(out->db)) {
        return bad(err, "OP_QUERY is only supported for commands on <db>.$cmd");
    }
    memcpy(out->db, ns, ns_len - 5);
    out->db[ns_len - 5] = '\0';
    /* {$query: {...}, $readPreference: ...} (or a leading "query" key) wraps
     * the command; a command's own "query" field (count) is not a wrapper. */
    BsonValue inner;
    const char *first = bson_first_key(query, qlen);
    if ((bson_find(query, qlen, "$query", &inner) ||
         (first != NULL && strcmp(first, "query") == 0 && bson_find(query, qlen, "query", &inner))) &&
        inner.type == BSON_TYPE_DOCUMENT) {
        return bson_doc_copy(&out->command, inner.v.doc.data, inner.v.doc.len) == NOSQLITE_OK
                   ? NOSQLITE_OK
                   : ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
    }
    return bson_doc_copy(&out->command, query, qlen) == NOSQLITE_OK ? NOSQLITE_OK
                                                                    : ns_error_from_rc(err, NOSQLITE_ERR_OUT_OF_MEMORY);
}

int wire_parse(const uint8_t *msg, size_t len, WireRequest *out, NsError *err) {
    memset(out, 0, sizeof(*out));
    if (msg == NULL || len < WIRE_HEADER_SIZE) {
        return bad(err, "shorter than a header");
    }
    wire_read_header(msg, &out->header);
    if (out->header.length < WIRE_HEADER_SIZE || (size_t)out->header.length != len) {
        return bad(err, "length does not match the header");
    }
    switch (out->header.opcode) {
        case WIRE_OP_MSG:
            return parse_msg(msg, len, out, err);
        case WIRE_OP_QUERY:
            return parse_query(msg, len, out, err);
        case WIRE_OP_COMPRESSED:
            return bad(err, "OP_COMPRESSED is not supported (no compressors are advertised)");
        default: {
            char text[64];
            snprintf(text, sizeof(text), "unsupported opcode %d", (int)out->header.opcode);
            return bad(err, text);
        }
    }
}

void wire_request_free(WireRequest *r) {
    if (r != NULL) {
        bson_doc_free(&r->command);
    }
}

/* ---- building -------------------------------------------------------------------- */

int wire_build_reply(const WireRequest *req, int32_t request_id, const uint8_t *doc, size_t len, Buf *out) {
    buf_clear(out);
    if (req->header.opcode == WIRE_OP_QUERY) {
        int32_t total = (int32_t)(16 + 4 + 8 + 4 + 4 + len);
        put_header(out, total, request_id, req->header.request_id, WIRE_OP_REPLY);
        put32(out, 0); /* responseFlags */
        put32(out, 0); /* cursorID (8 bytes) */
        put32(out, 0);
        put32(out, 0); /* startingFrom */
        put32(out, 1); /* numberReturned */
    } else {
        int32_t total = (int32_t)(16 + 4 + 1 + len);
        put_header(out, total, request_id, req->header.request_id, WIRE_OP_MSG);
        put32(out, 0); /* flagBits */
        buf_putc(out, 0);
    }
    buf_append(out, doc, len);
    return out->oom ? NOSQLITE_ERR_OUT_OF_MEMORY : NOSQLITE_OK;
}

int wire_build_msg(int32_t request_id, uint32_t flags, const uint8_t *body, size_t body_len, const char *seq_id,
                   const uint8_t *seq_docs, size_t seq_len, Buf *out) {
    buf_clear(out);
    size_t seq_size = seq_id != NULL ? 4 + strlen(seq_id) + 1 + seq_len : 0;
    size_t total = 16 + 4 + 1 + body_len + (seq_id != NULL ? 1 + seq_size : 0) +
                   ((flags & WIRE_MSG_CHECKSUM_PRESENT) ? 4 : 0);
    put_header(out, (int32_t)total, request_id, 0, WIRE_OP_MSG);
    put32(out, flags);
    buf_putc(out, 0);
    buf_append(out, body, body_len);
    if (seq_id != NULL) {
        buf_putc(out, 1);
        put32(out, (uint32_t)seq_size);
        buf_append(out, seq_id, strlen(seq_id) + 1);
        buf_append(out, seq_docs, seq_len);
    }
    if (flags & WIRE_MSG_CHECKSUM_PRESENT) {
        put32(out, wire_crc32c(out->data, out->len));
    }
    return out->oom ? NOSQLITE_ERR_OUT_OF_MEMORY : NOSQLITE_OK;
}

int wire_build_query(int32_t request_id, const char *db, const uint8_t *query, size_t len, Buf *out) {
    buf_clear(out);
    size_t ns_len = strlen(db) + 5;
    size_t total = 16 + 4 + ns_len + 1 + 8 + len;
    put_header(out, (int32_t)total, request_id, 0, WIRE_OP_QUERY);
    put32(out, 0);
    buf_puts(out, db);
    buf_append(out, ".$cmd", 6);
    put32(out, 0);
    put32(out, (uint32_t)-1);
    buf_append(out, query, len);
    return out->oom ? NOSQLITE_ERR_OUT_OF_MEMORY : NOSQLITE_OK;
}
