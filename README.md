# noSqlite

A learning project: an embedded, serverless NoSQL storage engine written in C11.
Inspired by SQLite's single-file, in-process design, but for document data instead of relational tables.

The full design is in [project.md](project.md).

## Status

All five layers of the design are implemented and tested:

| Layer | What | Where |
|---|---|---|
| 1. Storage manager | page I/O, file header (page 0), free list | `src/core/storage/page_manager.*`, `page_allocator.*` |
| 2. Buffer pool | RAM cache, page table, LRU eviction | `src/core/memory/` |
| 3. Slotted pages | variable-size records inside a 4096-byte page | `src/core/storage/slotted_page.*` |
| 4. Documents and index | BSON-style binary documents, UUIDs, in-memory primary index | `src/core/document/`, `src/core/index/` |
| 5. Client API | databases, collections, insert / find / delete / scan | `src/api/database.*` |
| CLI | interactive shell | `apps/cli/` |

Limits of the current version:
- A document must fit in one page (max 4080 bytes, including the `_id`).
- The primary index lives in memory and is rebuilt by scanning the file when the database opens.
- The catalog fits in one page (roughly 100 collections).
- No write-ahead log: a crash in the middle of a write can leave the file inconsistent.
- Single process, single thread.

## Build

Requires a C11 compiler (GCC or Clang) and `make`. On Windows use WSL or MSYS2.

```bash
make              # builds ./build/nosqlite
make run          # builds and starts the shell
```

Debug build:

```bash
make clean
CFLAGS="-std=c11 -Wall -Wextra -Wpedantic -g -O0" make
```

CMake is also supported (`cmake -B build-cmake && cmake --build build-cmake`).

## Tests

Tests use [Criterion](https://criterion.readthedocs.io/). On Debian/Ubuntu: `sudo apt install libcriterion-dev pkg-config`.

```bash
make test         # builds and runs every tests/**/*_test.c
make test-debug   # same, with -g -O0
```

With CMake: `ctest --test-dir build-cmake`.

## CLI

```bash
./build/nosqlite mydata.nosqlite     # open (or create) a database file
./build/nosqlite --version
```

```text
nosqlite> create users
created users
nosqlite> insert users name=ana age=30 admin=true note="hello world"
inserted a349c253-d922-4f08-a506-796342e1ecc7
nosqlite> get users a349c253-d922-4f08-a506-796342e1ecc7
{ "_id": "a349c253-d922-4f08-a506-796342e1ecc7", "name": "ana", "age": 30, "admin": true, "note": "hello world" }
nosqlite> list users
nosqlite> count users
nosqlite> delete users a349c253-d922-4f08-a506-796342e1ecc7
nosqlite> help
```

Commands: `open`, `collections`, `create`, `insert`, `get`, `delete`, `list`, `count`, `help`, `quit`.
Values are typed by their text: `null`, `true`/`false`, integers (int32, or int64 when larger), decimals,
UUIDs, `"quoted text"` (always a string) and plain text.
When stdin is not a terminal the prompt is not printed, so scripts can be piped in.

## Using the library

```c
#include "api/database.h"

Database *db;
db_open("data.nosqlite", &db);

Collection *users;
db_create_collection(db, "users", &users);

DocBuilder b;
doc_builder_init(&b);
doc_builder_add_string(&b, "name", "ana");
doc_builder_add_int32(&b, "age", 30);

uint8_t *doc; size_t len;
doc_builder_finish(&b, &doc, &len);
doc_builder_free(&b);

Uuid id;
collection_insert(users, doc, len, &id);   // _id is generated when missing
free(doc);

uint8_t *found; size_t found_len;
collection_find_by_id(users, &id, &found, &found_len);
free(found);

collection_delete(users, &id);
db_close(db);
```

Every function returns `NOSQLITE_OK` (0) or an error from `src/errors/storage_error.h`;
`nosqlite_strerror()` turns a code into a message.

## Layout

```
src/
├── api/               # Layer 5: Database / Collection
├── core/
│   ├── storage/       # page manager, page allocator + free list, slotted pages
│   ├── memory/        # buffer pool, page table, LRU, frame metadata
│   ├── document/      # binary documents, UUID
│   ├── index/         # in-memory primary index
│   └── util/          # little-endian helpers
└── errors/            # error codes
apps/cli/              # interactive shell (cli.c = commands, main.c = entry point)
tests/                 # Criterion tests, mirroring src/
```

## File format

Pages are 4096 bytes. Page 0 holds the file header (magic `NOSQLITE`, version, page count,
free-list head, catalog page). Freed pages are chained through `PageHeader.next_page_id`.
Data and catalog pages are slotted pages; the pages of a collection form a linked list.
All integers on disk are little-endian.

## License

See [LICENSE](LICENSE).
