#ifndef NOSQLITE_PLATFORM_H
#define NOSQLITE_PLATFORM_H

/*
 * Portability layer: everything that differs between POSIX (Linux, macOS)
 * and Windows lives behind these functions. The rest of the code base only
 * uses ISO C plus this header.
 *
 * Functions return NOSQLITE_OK or a NOSQLITE_ERR_* code from
 * errors/storage_error.h unless documented otherwise.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---- files ------------------------------------------------------------ */

typedef struct PlatFile PlatFile;

/* Opens a file for reading and writing, creating it when it does not exist,
 * and takes an exclusive lock on it. A file that is already locked (by this
 * or another process) fails with NOSQLITE_ERR_LOCKED. The lock is released by
 * plat_file_close (and by the OS if the process dies). */
int plat_file_open(const char *path, PlatFile **out);

/* Reads up to len bytes at a 64-bit offset. *out_read receives the number of
 * bytes actually read (less than len at the end of the file). */
int plat_file_read_at(PlatFile *f, uint64_t offset, void *buf, size_t len, size_t *out_read);

/* Writes len bytes at a 64-bit offset (the file grows as needed). */
int plat_file_write_at(PlatFile *f, uint64_t offset, const void *buf, size_t len);

/* Forces written data to stable storage (fsync / FlushFileBuffers). */
int plat_file_sync(PlatFile *f);

int plat_file_size(PlatFile *f, uint64_t *out_size);

/* Releases the lock and closes the file. NULL is ignored. */
void plat_file_close(PlatFile *f);

/* ---- paths and directories -------------------------------------------- */

#ifdef _WIN32
#define PLAT_PATH_SEP '\\'
#else
#define PLAT_PATH_SEP '/'
#endif

int plat_remove_file(const char *path);
bool plat_file_exists(const char *path);
bool plat_is_directory(const char *path);
/* Creates one directory level; succeeds when it already exists. */
int plat_mkdir(const char *path);
/* Size in bytes of a file given by name (no lock taken). */
int plat_path_size(const char *path, uint64_t *out_size);

/* Calls fn(name, ctx) for every regular file in dir (names only, no path).
 * Stops early when fn returns non-zero. */
typedef int (*PlatDirVisitor)(const char *name, void *ctx);
int plat_list_dir(const char *dir, PlatDirVisitor fn, void *ctx);

/* ---- mutex and threads -------------------------------------------------- */

typedef struct PlatMutex PlatMutex;

PlatMutex *plat_mutex_create(void);
void plat_mutex_destroy(PlatMutex *m);
void plat_mutex_lock(PlatMutex *m);
void plat_mutex_unlock(PlatMutex *m);

typedef void (*PlatThreadFn)(void *arg);

/* Starts a detached thread. */
int plat_thread_start(PlatThreadFn fn, void *arg);

/* ---- time, sleep, randomness ------------------------------------------ */

/* Milliseconds since the Unix epoch (wall clock). */
int64_t plat_time_now_ms(void);
/* Monotonic milliseconds, for timeouts. */
int64_t plat_monotonic_ms(void);
void plat_sleep_ms(int ms);

/* Cryptographically strong random bytes from the OS. */
int plat_random_bytes(void *buf, size_t len);

/* Current process id. */
long plat_getpid(void);

/* Host information for hostInfo/serverStatus (best effort, 0 if unknown). */
uint64_t plat_memory_mb(void);
int plat_cpu_count(void);
const char *plat_os_type(void); /* "Linux", "Windows", "Darwin", ... */

#endif /* NOSQLITE_PLATFORM_H */
