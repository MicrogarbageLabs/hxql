/*
 * hxq_storage_file.c - the file storage adapter, POSIX and Win32. The only
 * source besides tests that includes OS headers.
 *
 * A file the adapter creates has its directory synced too (POSIX), so its
 * name survives a crash. Appends go at the size this adapter tracks (single
 * writer), written in a loop until complete; if an append fails part-way the file is truncated
 * back to where it was, so a failed append adds nothing that a later
 * append could land behind.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  ifndef _FILE_OFFSET_BITS
#    define _FILE_OFFSET_BITS 64
#  endif
#endif

#include "hxq_internal.h"

#include <string.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
typedef HANDLE fd_t;
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
typedef int fd_t;
#endif

typedef struct file
{
    hxq_mem mem;
    fd_t fd;
    uint64_t size;
    int readonly;
} file;

/* Bytes per OS call: below every platform's per-call limit (Win32 DWORD,
 * Linux 0x7ffff000, ssize_t on 32-bit). */
#define IO_CHUNK ((size_t)1 << 30)

/* ---- the platform layer: whole reads and writes at an offset ------------ */

#ifdef _WIN32

static int os_pread(fd_t fd, void *buf, size_t n, uint64_t at)
{
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        DWORD want = (DWORD)(n < IO_CHUNK ? n : IO_CHUNK), got = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.Offset = (DWORD)at;
        ov.OffsetHigh = (DWORD)(at >> 32);
        if (!ReadFile(fd, p, want, &got, &ov) || got == 0)
            return -1;
        p += got;
        n -= got;
        at += got;
    }
    return 0;
}

static int os_pwrite(fd_t fd, const void *buf, size_t n, uint64_t at)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        DWORD want = (DWORD)(n < IO_CHUNK ? n : IO_CHUNK), put = 0;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.Offset = (DWORD)at;
        ov.OffsetHigh = (DWORD)(at >> 32);
        if (!WriteFile(fd, p, want, &put, &ov) || put == 0)
            return -1;
        p += put;
        n -= put;
        at += put;
    }
    return 0;
}

static int os_size(fd_t fd, uint64_t *size)
{
    LARGE_INTEGER li;
    if (!GetFileSizeEx(fd, &li) || li.QuadPart < 0)
        return -1;
    *size = (uint64_t)li.QuadPart;
    return 0;
}

static int os_sync(fd_t fd)
{
    return FlushFileBuffers(fd) ? 0 : -1;
}

static int os_truncate(fd_t fd, uint64_t size)
{
    LARGE_INTEGER li;
    if (size > (uint64_t)INT64_MAX)
        return -1;
    li.QuadPart = (LONGLONG)size;
    if (!SetFilePointerEx(fd, li, NULL, FILE_BEGIN) || !SetEndOfFile(fd))
        return -1;
    return 0;
}

static void os_close(fd_t fd)
{
    CloseHandle(fd);
}

/* UTF-8 path -> UTF-16, through the handle's allocator. */
static hxq_status os_open(hxq_mem *mem, const char *path, uint32_t flags,
                          fd_t *out)
{
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                 NULL, 0);
    wchar_t *wpath;
    HANDLE h;
    DWORD err;

    if (wn <= 0)
        return HXQ_E_INVALID;
    wpath = (wchar_t *)hxq__alloc_array(mem, (size_t)wn, sizeof *wpath);
    if (!wpath)
        return HXQ_E_NOMEM;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, wpath, wn);
    h = CreateFileW(wpath,
                    (flags & HXQ_OPEN_READONLY) ? GENERIC_READ
                                                : GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ, NULL,
                    (flags & HXQ_OPEN_CREATE) ? OPEN_ALWAYS : OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, NULL);
    err = GetLastError();
    hxq__free(mem, wpath, (size_t)wn * sizeof *wpath);
    if (h == INVALID_HANDLE_VALUE)
        return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
                   ? HXQ_NOT_FOUND : HXQ_E_IO;
    *out = h;
    return HXQ_OK;
}

#else /* POSIX */

static int os_pread(fd_t fd, void *buf, size_t n, uint64_t at)
{
    uint8_t *p = (uint8_t *)buf;
    while (n) {
        size_t want = n < IO_CHUNK ? n : IO_CHUNK;
        ssize_t got;
        if (at > (uint64_t)INT64_MAX)
            return -1;
        got = pread(fd, p, want, (off_t)at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return -1;
        p += got;
        n -= (size_t)got;
        at += (uint64_t)got;
    }
    return 0;
}

static int os_pwrite(fd_t fd, const void *buf, size_t n, uint64_t at)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (n) {
        size_t want = n < IO_CHUNK ? n : IO_CHUNK;
        ssize_t put;
        if (at > (uint64_t)INT64_MAX)
            return -1;
        put = pwrite(fd, p, want, (off_t)at);
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return -1;
        p += put;
        n -= (size_t)put;
        at += (uint64_t)put;
    }
    return 0;
}

static int os_size(fd_t fd, uint64_t *size)
{
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0)
        return -1;
    *size = (uint64_t)st.st_size;
    return 0;
}

static int os_sync(fd_t fd)
{
    int r;
    do
        r = fsync(fd);
    while (r != 0 && errno == EINTR);
    return r == 0 ? 0 : -1;
}

static int os_truncate(fd_t fd, uint64_t size)
{
    int r;
    if (size > (uint64_t)INT64_MAX)
        return -1;
    do
        r = ftruncate(fd, (off_t)size);
    while (r != 0 && errno == EINTR);
    return r == 0 ? 0 : -1;
}

static void os_close(fd_t fd)
{
    close(fd);
}

static int os_open_raw(const char *path, int oflags)
{
    int fd;
#ifdef O_CLOEXEC
    oflags |= O_CLOEXEC;
#endif
    do
        fd = open(path, oflags, 0666);
    while (fd < 0 && errno == EINTR);
    return fd;
}

/* fsync the directory `dir`, so a file just created in it keeps its name
 * after a crash. A file system that cannot sync directories (EINVAL) is
 * let be. */
static int os_sync_dir(char *dir)
{
    int fd = os_open_raw(dir, O_RDONLY), r;
    if (fd < 0)
        return -1;
    do
        r = fsync(fd);
    while (r != 0 && errno == EINTR);
    if (r != 0 && errno == EINVAL)
        r = 0;
    close(fd);
    return r;
}

static hxq_status os_open(hxq_mem *mem, const char *path, uint32_t flags,
                          fd_t *out)
{
    int oflags = (flags & HXQ_OPEN_READONLY) ? O_RDONLY : O_RDWR;
    const char *slash;
    char *dir;
    size_t dlen;
    int fd;

    fd = os_open_raw(path, oflags);
    if (fd >= 0 || errno != ENOENT || !(flags & HXQ_OPEN_CREATE)) {
        if (fd < 0)
            return errno == ENOENT ? HXQ_NOT_FOUND : HXQ_E_IO;
        *out = fd;
        return HXQ_OK;
    }

    /* Create it. The directory's name, before anything exists that a
     * failure would leave behind: "." for a bare name, "/" at the root. */
    slash = strrchr(path, '/');
    dlen = !slash ? 1 : slash == path ? 1 : (size_t)(slash - path);
    dir = (char *)hxq__alloc(mem, dlen + 1);
    if (!dir)
        return HXQ_E_NOMEM;
    memcpy(dir, slash ? path : ".", dlen);
    dir[dlen] = 0;

    fd = os_open_raw(path, oflags | O_CREAT | O_EXCL);
    if (fd < 0 && errno == EEXIST)
        fd = os_open_raw(path, oflags); /* created meanwhile: not ours */
    else if (fd >= 0 && os_sync_dir(dir) != 0) {
        close(fd);
        fd = -1;
        errno = EIO;
    }
    hxq__free(mem, dir, dlen + 1);
    if (fd < 0)
        return errno == ENOENT ? HXQ_NOT_FOUND : HXQ_E_IO;
    *out = fd;
    return HXQ_OK;
}

#endif

/* ---- the adapter -------------------------------------------------------- */

static int file_read(void *ctx, uint64_t at, void *buf, size_t n)
{
    file *f = (file *)ctx;
    if (at > f->size || n > f->size - at)
        return -1;
    return n ? os_pread(f->fd, buf, n, at) : 0;
}

static int file_append(void *ctx, const void *buf, size_t n, uint64_t *offset)
{
    file *f = (file *)ctx;
    if (f->readonly || n > UINT64_MAX - f->size)
        return -1;
    if (n && os_pwrite(f->fd, buf, n, f->size) != 0) {
        os_truncate(f->fd, f->size); /* drop a partial write, best effort */
        return -1;
    }
    if (offset)
        *offset = f->size;
    f->size += n;
    return 0;
}

static int file_size(void *ctx, uint64_t *size)
{
    *size = ((file *)ctx)->size;
    return 0;
}

static int file_sync(void *ctx)
{
    file *f = (file *)ctx;
    return f->readonly ? 0 : os_sync(f->fd);
}

static int file_truncate(void *ctx, uint64_t size)
{
    file *f = (file *)ctx;
    if (f->readonly || size > f->size)
        return -1;
    if (os_truncate(f->fd, size) != 0)
        return -1;
    f->size = size;
    return 0;
}

static void file_close(void *ctx)
{
    file *f = (file *)ctx;
    hxq_mem mem = f->mem;
    os_close(f->fd);
    hxq__free(&mem, f, sizeof *f);
}

hxq_status hxq_storage_file(const char *path, uint32_t flags,
                            const hxq_allocator *alloc, hxq_storage *out)
{
    hxq_mem mem;
    file *f;
    fd_t fd;
    hxq_status s;

    if (!path || !*path || !out ||
        (flags & ~(HXQ_OPEN_CREATE | HXQ_OPEN_READONLY)) ||
        ((flags & HXQ_OPEN_CREATE) && (flags & HXQ_OPEN_READONLY)))
        return HXQ_E_INVALID;
    s = hxq__mem_init(&mem, alloc);
    if (s != HXQ_OK)
        return s;
    f = (file *)hxq__alloc(&mem, sizeof *f);
    if (!f)
        return HXQ_E_NOMEM;
    s = os_open(&mem, path, flags, &fd);
    if (s != HXQ_OK) {
        hxq__free(&mem, f, sizeof *f);
        return s;
    }
    memset(f, 0, sizeof *f);
    f->mem = mem;
    f->fd = fd;
    f->readonly = (flags & HXQ_OPEN_READONLY) != 0;
    if (os_size(fd, &f->size) != 0) {
        os_close(fd);
        hxq__free(&mem, f, sizeof *f);
        return HXQ_E_IO;
    }

    out->read = file_read;
    out->append = file_append;
    out->size = file_size;
    out->sync = file_sync;
    out->truncate = file_truncate;
    out->close = file_close;
    out->ctx = f;
    return HXQ_OK;
}
