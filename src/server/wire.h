#ifndef NOSQLITE_WIRE_H
#define NOSQLITE_WIRE_H

/*
 * MongoDB wire protocol (https://www.mongodb.com/docs/manual/reference/mongodb-wire-protocol/).
 *
 * Every message starts with a 16-byte little-endian header:
 *   int32 messageLength | int32 requestID | int32 responseTo | int32 opCode
 * Supported requests:
 *   OP_MSG (2013)   flagBits, one body section (kind 0) and any number of
 *                   document sequences (kind 1), optional CRC-32C checksum
 *   OP_QUERY (2004) only commands on "<db>.$cmd" (the legacy handshake)
 * Replies are OP_MSG, or OP_REPLY (1) for OP_QUERY requests.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../bson/bson.h"
#include "../core/util/buf.h"
#include "../errors/error.h"

#define WIRE_HEADER_SIZE 16
#define WIRE_MAX_MESSAGE 48000000
#define WIRE_OP_REPLY 1
#define WIRE_OP_QUERY 2004
#define WIRE_OP_COMPRESSED 2012
#define WIRE_OP_MSG 2013

#define WIRE_MSG_CHECKSUM_PRESENT (1u << 0)
#define WIRE_MSG_MORE_TO_COME (1u << 1)
#define WIRE_MSG_EXHAUST_ALLOWED (1u << 16)

typedef struct WireHeader {
    int32_t length;
    int32_t request_id;
    int32_t response_to;
    int32_t opcode;
} WireHeader;

void wire_read_header(const uint8_t *p, WireHeader *h);

typedef struct WireRequest {
    WireHeader header;
    uint32_t flags;    /* OP_MSG flagBits or OP_QUERY flags */
    bool more_to_come; /* the client does not wait for a reply */
    BsonDoc command;   /* body with the document sequences merged in as arrays */
    char db[80];       /* $db, or the database of "<db>.$cmd" */
} WireRequest;

/* Parses and validates a whole message (header included). Errors mean the
 * connection must be closed. */
int wire_parse(const uint8_t *msg, size_t len, WireRequest *out, NsError *err);
void wire_request_free(WireRequest *r);

/* Builds the reply to `req` (OP_MSG or OP_REPLY) carrying one document. */
int wire_build_reply(const WireRequest *req, int32_t request_id, const uint8_t *doc, size_t len, Buf *out);

/* Builds an OP_MSG request (used by tests and the fuzzer). Sequences are
 * passed as (identifier, array of documents) pairs. */
int wire_build_msg(int32_t request_id, uint32_t flags, const uint8_t *body, size_t body_len,
                   const char *seq_id, const uint8_t *seq_docs, size_t seq_len, Buf *out);
/* Builds an OP_QUERY command request on "<db>.$cmd". */
int wire_build_query(int32_t request_id, const char *db, const uint8_t *query, size_t len, Buf *out);

uint32_t wire_crc32c(const uint8_t *data, size_t len);

#endif /* NOSQLITE_WIRE_H */
