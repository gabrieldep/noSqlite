#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* flock() in <sys/file.h> */
#define _FILE_OFFSET_BITS 64
#endif

#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../errors/storage_error.h"

#ifdef _WIN32
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

struct PlatFile {
    FILE *fp;
#ifdef _WIN32
    HANDLE handle;
#endif
};

#ifdef _WIN32
/* Windows byte-range locks are mandatory: other handles cannot read or write
 * a locked range. Locking one byte far beyond any real data turns it into an
 * advisory "whole file" lock that does not get in the way of normal I/O. */
#define LOCK_OFFSET_HIGH 0x7FFFFFFFu

static int win_lock(HANDLE h) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.Offset = 0;
    ov.OffsetHigh = LOCK_OFFSET_HIGH;
    if (LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &ov)) {
        return NOSQLITE_OK;
    }
    DWORD e = GetLastError();
    return (e == ERROR_LOCK_VIOLATION || e == ERROR_IO_PENDING) ? NOSQLITE_ERR_LOCKED : NOSQLITE_ERR_IO;
}

static void win_unlock(HANDLE h) {
    OVERLAPPED ov;
    memset(&ov, 0, sizeof(ov));
    ov.OffsetHigh = LOCK_OFFSET_HIGH;
    UnlockFileEx(h, 0, 1, 0, &ov);
}
#endif

static int seek_to(FILE *fp, uint64_t offset) {
#ifdef _WIN32
    if (offset > (uint64_t)INT64_MAX) {
        return -1;
    }
    return _fseeki64(fp, (__int64)offset, SEEK_SET);
#else
    if (offset > (uint64_t)INT64_MAX) {
        return -1;
    }
    return fseeko(fp, (off_t)offset, SEEK_SET);
#endif
}

int plat_file_open(const char *path, PlatFile **out) {
    if (path == NULL || out == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    PlatFile *f = calloc(1, sizeof(PlatFile));
    if (f == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }

    /* open(O_CREAT) without O_TRUNC: creating the file can never truncate a
     * file that another process created a moment earlier. */
#ifdef _WIN32
    int fd = _open(path, _O_RDWR | _O_CREAT | _O_BINARY, _S_IREAD | _S_IWRITE);
#else
    int fd = open(path, O_RDWR | O_CREAT, 0644);
#endif
    if (fd < 0) {
        int e = errno;
        free(f);
        return (e == EACCES || e == EPERM) ? NOSQLITE_ERR_PERMISSION_DENIED : NOSQLITE_ERR_IO;
    }

#ifdef _WIN32
    f->handle = (HANDLE)_get_osfhandle(fd);
    int rc = win_lock(f->handle);
    if (rc != NOSQLITE_OK) {
        _close(fd);
        free(f);
        return rc;
    }
    f->fp = _fdopen(fd, "r+b");
#else
    /* flock() locks belong to the open file description, so a second open of
     * the same file in the same process conflicts too (fcntl locks do not). */
    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        int e = errno;
        close(fd);
        free(f);
        return e == EWOULDBLOCK ? NOSQLITE_ERR_LOCKED : NOSQLITE_ERR_IO;
    }
    f->fp = fdopen(fd, "r+b");
#endif
    if (f->fp == NULL) {
#ifdef _WIN32
        win_unlock(f->handle);
        _close(fd);
#else
        close(fd);
#endif
        free(f);
        return NOSQLITE_ERR_IO;
    }
    /* Pages are always read and written whole; stdio buffering only adds
     * copies and delays writes. */
    setvbuf(f->fp, NULL, _IONBF, 0);
    *out = f;
    return NOSQLITE_OK;
}

int plat_file_read_at(PlatFile *f, uint64_t offset, void *buf, size_t len, size_t *out_read) {
    if (f == NULL || (buf == NULL && len > 0)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (seek_to(f->fp, offset) != 0) {
        return NOSQLITE_ERR_DISK_READ_FAILURE;
    }
    size_t n = fread(buf, 1, len, f->fp);
    if (n < len && ferror(f->fp)) {
        clearerr(f->fp);
        return NOSQLITE_ERR_DISK_READ_FAILURE;
    }
    clearerr(f->fp); /* EOF flag */
    if (out_read != NULL) {
        *out_read = n;
    }
    return NOSQLITE_OK;
}

int plat_file_write_at(PlatFile *f, uint64_t offset, const void *buf, size_t len) {
    if (f == NULL || (buf == NULL && len > 0)) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (seek_to(f->fp, offset) != 0) {
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
    if (fwrite(buf, 1, len, f->fp) != len) {
        clearerr(f->fp);
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
    return NOSQLITE_OK;
}

int plat_file_sync(PlatFile *f) {
    if (f == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (fflush(f->fp) != 0) {
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
#ifdef _WIN32
    if (!FlushFileBuffers(f->handle)) {
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
#else
    if (fsync(fileno(f->fp)) != 0) {
        return NOSQLITE_ERR_DISK_WRITE_FAILURE;
    }
#endif
    return NOSQLITE_OK;
}

int plat_file_size(PlatFile *f, uint64_t *out_size) {
    if (f == NULL || out_size == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
#ifdef _WIN32
    if (_fseeki64(f->fp, 0, SEEK_END) != 0) {
        return NOSQLITE_ERR_IO;
    }
    __int64 pos = _ftelli64(f->fp);
#else
    if (fseeko(f->fp, 0, SEEK_END) != 0) {
        return NOSQLITE_ERR_IO;
    }
    off_t pos = ftello(f->fp);
#endif
    if (pos < 0) {
        return NOSQLITE_ERR_IO;
    }
    *out_size = (uint64_t)pos;
    return NOSQLITE_OK;
}

void plat_file_close(PlatFile *f) {
    if (f == NULL) {
        return;
    }
    if (f->fp != NULL) {
        fflush(f->fp);
#ifdef _WIN32
        win_unlock(f->handle);
#else
        flock(fileno(f->fp), LOCK_UN);
#endif
        fclose(f->fp);
    }
    free(f);
}

/* ---- paths and directories -------------------------------------------- */

int plat_remove_file(const char *path) {
    if (path == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
    if (remove(path) != 0) {
        return errno == ENOENT ? NOSQLITE_ERR_NOT_FOUND : NOSQLITE_ERR_IO;
    }
    return NOSQLITE_OK;
}

bool plat_file_exists(const char *path) {
#ifdef _WIN32
    struct _stat64 st;
    return path != NULL && _stat64(path, &st) == 0 && (st.st_mode & _S_IFREG);
#else
    struct stat st;
    return path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool plat_is_directory(const char *path) {
#ifdef _WIN32
    struct _stat64 st;
    return path != NULL && _stat64(path, &st) == 0 && (st.st_mode & _S_IFDIR);
#else
    struct stat st;
    return path != NULL && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

int plat_mkdir(const char *path) {
    if (path == NULL || path[0] == '\0') {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
#ifdef _WIN32
    int rc = _mkdir(path);
#else
    int rc = mkdir(path, 0755);
#endif
    if (rc == 0) {
        return NOSQLITE_OK;
    }
    if (errno == EEXIST && plat_is_directory(path)) {
        return NOSQLITE_OK;
    }
    return errno == EACCES ? NOSQLITE_ERR_PERMISSION_DENIED : NOSQLITE_ERR_IO;
}

int plat_path_size(const char *path, uint64_t *out_size) {
    if (path == NULL || out_size == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path, &st) != 0) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
#else
    struct stat st;
    if (stat(path, &st) != 0) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
#endif
    *out_size = (uint64_t)st.st_size;
    return NOSQLITE_OK;
}

int plat_list_dir(const char *dir, PlatDirVisitor fn, void *ctx) {
    if (dir == NULL || fn == NULL) {
        return NOSQLITE_ERR_INVALID_ARGUMENT;
    }
#ifdef _WIN32
    size_t n = strlen(dir);
    char *pattern = malloc(n + 3);
    if (pattern == NULL) {
        return NOSQLITE_ERR_OUT_OF_MEMORY;
    }
    memcpy(pattern, dir, n);
    memcpy(pattern + n, "\\*", 3);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    free(pattern);
    if (h == INVALID_HANDLE_VALUE) {
        return GetLastError() == ERROR_FILE_NOT_FOUND ? NOSQLITE_OK : NOSQLITE_ERR_NOT_FOUND;
    }
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            if (fn(fd.cFileName, ctx) != 0) {
                break;
            }
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return NOSQLITE_OK;
#else
    DIR *d = opendir(dir);
    if (d == NULL) {
        return NOSQLITE_ERR_NOT_FOUND;
    }
    size_t dlen = strlen(dir);
    struct dirent *e;
    int rc = NOSQLITE_OK;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' && (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) {
            continue;
        }
        size_t nlen = strlen(e->d_name);
        char *full = malloc(dlen + nlen + 2);
        if (full == NULL) {
            rc = NOSQLITE_ERR_OUT_OF_MEMORY;
            break;
        }
        memcpy(full, dir, dlen);
        full[dlen] = '/';
        memcpy(full + dlen + 1, e->d_name, nlen + 1);
        int regular = plat_file_exists(full);
        free(full);
        if (regular && fn(e->d_name, ctx) != 0) {
            break;
        }
    }
    closedir(d);
    return rc;
#endif
}
