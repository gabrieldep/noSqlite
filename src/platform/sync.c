#ifdef _WIN32
#define _CRT_RAND_S /* rand_s(); must come before <stdlib.h> */
#else
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* _SC_PHYS_PAGES */
#endif

#include "platform.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../errors/storage_error.h"

#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

/* Server threads run recursive code (BSON nesting up to 100 levels, query
 * trees); give them the same generous stack on every platform. */
#define THREAD_STACK_SIZE (8u * 1024u * 1024u)

/* ---- mutex ------------------------------------------------------------ */

struct PlatMutex {
#ifdef _WIN32
    CRITICAL_SECTION cs;
#else
    pthread_mutex_t mu;
#endif
};

PlatMutex *plat_mutex_create(void) {
    PlatMutex *m = calloc(1, sizeof(PlatMutex));
    if (m == NULL) {
        return NULL;
    }
#ifdef _WIN32
    InitializeCriticalSection(&m->cs);
#else
    if (pthread_mutex_init(&m->mu, NULL) != 0) {
        free(m);
        return NULL;
    }
#endif
    return m;
}

void plat_mutex_destroy(PlatMutex *m) {
    if (m == NULL) {
        return;
    }
#ifdef _WIN32
    DeleteCriticalSection(&m->cs);
#else
    pthread_mutex_destroy(&m->mu);
#endif
    free(m);
}

void plat_mutex_lock(PlatMutex *m) {
#ifdef _WIN32
    EnterCriticalSection(&m->cs);
#else
    pthread_mutex_lock(&m->mu);
#endif
}

void plat_mutex_unlock(PlatMutex *m) {
#ifdef _WIN32
    LeaveCriticalSection(&m->cs);
#else
    pthread_mutex_unlock(&m->mu);
#endif
}

/* ---- threads ---------------------------------------------------------- */

typedef struct ThreadStart {
    PlatThreadFn fn;
    void *arg;
} ThreadStart;

#ifdef _WIN32
static unsigned __stdcall thread_main(void *p) {
    ThreadStart start = *(ThreadStart *)p;
    free(p);
    start.fn(start.arg);
    return 0;
}
#else
static void *thread_main(void *p) {
    ThreadStart start = *(ThreadStart *)p;
    free(p);
    start.fn(start.arg);
    return NULL;
}
#endif

int plat_thread_start(PlatThreadFn fn, void *arg) {
    if (fn == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    ThreadStart *start = malloc(sizeof(ThreadStart));
    if (start == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    start->fn = fn;
    start->arg = arg;
#ifdef _WIN32
    uintptr_t h = _beginthreadex(NULL, THREAD_STACK_SIZE, thread_main, start, 0, NULL);
    if (h == 0) {
        free(start);
        return NOSQLITE_ERR_IO;
    }
    CloseHandle((HANDLE)h);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, THREAD_STACK_SIZE);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_t t;
    int rc = pthread_create(&t, &attr, thread_main, start);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        free(start);
        return NOSQLITE_ERR_IO;
    }
#endif
    return NOSQLITE_OK;
}

/* ---- time ------------------------------------------------------------- */

int64_t plat_time_now_ms(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; /* 100 ns since 1601 */
    return (int64_t)(t / 10000u) - 11644473600000LL;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

int64_t plat_monotonic_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void plat_sleep_ms(int ms) {
    if (ms <= 0) {
        return;
    }
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

/* ---- randomness and process ------------------------------------------ */

int plat_random_bytes(void *buf, size_t len) {
    uint8_t *out = buf;
    if (out == NULL && len > 0) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
#ifdef _WIN32
    for (size_t i = 0; i < len;) {
        unsigned int r;
        if (rand_s(&r) != 0) {
            return NOSQLITE_ERR_IO;
        }
        for (int b = 0; b < 4 && i < len; b++, i++) {
            out[i] = (uint8_t)(r >> (8 * b));
        }
    }
    return NOSQLITE_OK;
#else
    FILE *f = fopen("/dev/urandom", "rb");
    if (f == NULL) {
        return NOSQLITE_ERR_IO;
    }
    size_t n = fread(out, 1, len, f);
    fclose(f);
    return n == len ? NOSQLITE_OK : NOSQLITE_ERR_IO;
#endif
}

long plat_getpid(void) {
#ifdef _WIN32
    return (long)_getpid();
#else
    return (long)getpid();
#endif
}

uint64_t plat_memory_mb(void) {
#ifdef _WIN32
    MEMORYSTATUSEX m;
    m.dwLength = sizeof(m);
    return GlobalMemoryStatusEx(&m) ? (uint64_t)(m.ullTotalPhys / (1024 * 1024)) : 0;
#elif defined(_SC_PHYS_PAGES) && defined(_SC_PAGESIZE)
    long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGESIZE);
    return pages > 0 && size > 0 ? (uint64_t)pages * (uint64_t)size / (1024u * 1024u) : 0;
#else
    return 0;
#endif
}

int plat_cpu_count(void) {
#ifdef _WIN32
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#else
    return 1;
#endif
}

const char *plat_os_type(void) {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "Darwin";
#elif defined(__linux__)
    return "Linux";
#else
    return "Unknown";
#endif
}
