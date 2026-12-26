/*
 * hxq_storage_file.c - the file storage adapter, POSIX and Win32. The only
 * source besides tests that includes OS headers.
 *
 * The file is locked while open (see hxq_storage_file in hxql.h): POSIX
 * open file description locks where the system has them, else fcntl
 * record locks (or always, built with -DHXQ_NO_OFD_LOCKS: how the tests
 * reach that path on Linux); Windows LockFileEx on one byte far past any data, so the
 * lock never blocks a read.
 *
 * A file the adapter creates has its directory synced too (POSIX), so its
 * name survives a crash. Appends go at the size this adapter tracks (single
 * writer), written in a loop until complete; if an append fails part-way
 * the file is truncated back to where it was, so a failed append adds
 * nothing that a later append could land behind.
 *
 * Compaction (hxq_db.c) writes a temp file, <path>.compact, and renames it
 * over the database. The names it needs (and, POSIX, the directory's, to
 * sync it) are made once at open, in the OS's form, so nothing after open
 * allocates.
 *
 * Public domain (CC0). No warranty.
 */
#ifndef _WIN32
#  if defined(__linux__) && !defined(_GNU_SOURCE)
#    define _GNU_SOURCE /* glibc declares F_OFD_SETLK only with it */
#  endif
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
#  define _CRT_RAND_S /* rand_s: the system's random numbers */
#  include <stdlib.h>
#  include <windows.h>
typedef HANDLE fd_t;
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <stdio.h> /* rename */
#  include <sys/stat.h>
#  include <unistd.h>
typedef int fd_t;
#endif

#ifdef _WIN32
typedef wchar_t name_t;
#else
typedef char name_t;
#endif

typedef struct file
{
    hxq_mem mem;
    fd_t fd;
    uint64_t size;
    int readonly;
    int locked;
    /* one block: the path, the temp's path, (POSIX) the directory; NULL in
     * a compaction temp, which uses its database's */
    name_t *names, *path, *tmp, *dir;
    size_t names_bytes;
} file;

#define TMP_SUFFIX ".compact"
#define TMP_SUFFIX_LEN 8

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

/* The locked byte: far past any real data, so mandatory Windows locks
 * never block a read or write of the file itself. */
#define LOCK_LOW  0xFFFFFFFEu
#define LOCK_HIGH 0x7FFFFFFFu

static hxq_status os_lock(fd_t fd, int exclusive)
{
    OVERLAPPED ov;
    DWORD err;
    memset(&ov, 0, sizeof ov);
    ov.Offset = LOCK_LOW;
    ov.OffsetHigh = LOCK_HIGH;
    if (LockFileEx(fd, LOCKFILE_FAIL_IMMEDIATELY |
                           (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0),
                   0, 1, 0, &ov))
        return HXQ_OK;
    err = GetLastError();
    return (err == ERROR_LOCK_VIOLATION || err == ERROR_IO_PENDING)
               ? HXQ_E_LOCKED : HXQ_E_IO;
}

static void os_unlock(fd_t fd)
{
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset = LOCK_LOW;
    ov.OffsetHigh = LOCK_HIGH;
    UnlockFileEx(fd, 0, 1, 0, &ov); /* closing would too, but later */
}

static void os_close(fd_t fd)
{
    CloseHandle(fd);
}

/* The names, from a UTF-8 path: UTF-16, through the allocator. */
static hxq_status names_make(hxq_mem *mem, const char *path, file *f)
{
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1,
                                 NULL, 0);
    size_t n, i;
    if (wn <= 0)
        return HXQ_E_INVALID;
    n = (size_t)wn; /* with its NUL */
    f->names_bytes = (2 * n + TMP_SUFFIX_LEN) * sizeof(wchar_t);
    f->names = (wchar_t *)hxq__alloc(mem, f->names_bytes);
    if (!f->names)
        return HXQ_E_NOMEM;
    f->path = f->names;
    f->tmp = f->names + n;
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, f->path, wn);
    memcpy(f->tmp, f->path, (n - 1) * sizeof(wchar_t));
    for (i = 0; i <= TMP_SUFFIX_LEN; i++)
        f->tmp[n - 1 + i] = (wchar_t)TMP_SUFFIX[i];
    f->dir = NULL;
    return HXQ_OK;
}

static hxq_status os_error(DWORD err)
{
    return (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
               ? HXQ_NOT_FOUND
               : err == ERROR_SHARING_VIOLATION ? HXQ_E_LOCKED : HXQ_E_IO;
}

static hxq_status os_create(const wchar_t *name, DWORD disposition, int readonly,
                            fd_t *out)
{
    HANDLE h = CreateFileW(name, readonly ? GENERIC_READ
                                          : GENERIC_READ | GENERIC_WRITE,
                           /* sharing is for the lock to decide; DELETE lets
                              a compaction rename over the file */
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, disposition, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return os_error(GetLastError());
    *out = h;
    return HXQ_OK;
}

static hxq_status os_open(file *f, uint32_t flags, fd_t *out)
{
    return os_create(f->path, (flags & HXQ_OPEN_CREATE) ? OPEN_ALWAYS
                                                        : OPEN_EXISTING,
                     (flags & HXQ_OPEN_READONLY) != 0, out);
}

static hxq_status os_open_tmp(const file *f, fd_t *out)
{
    return os_create(f->tmp, CREATE_ALWAYS, 0, out);
}

/* The file the path names now, read-only. */
static hxq_status os_create_ro(const file *f, fd_t *out)
{
    return os_create(f->path, OPEN_EXISTING, 1, out);
}

/* Are a and b the same file? -1 if that cannot be told. */
static int os_same(fd_t a, fd_t b)
{
    BY_HANDLE_FILE_INFORMATION x, y;
    if (!GetFileInformationByHandle(a, &x) || !GetFileInformationByHandle(b, &y))
        return -1;
    return x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
}

static int os_move(const file *f)
{
    return MoveFileExW(f->tmp, f->path,
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}

/*
 * Rename the temp over the database. Windows may refuse to replace a file
 * that is open (without POSIX rename semantics), so if the first try fails
 * the old handle is closed (*closed_old) and the rename tried again; if
 * that fails too, the old file is reopened and relocked. Another handle
 * on the file (a shared reader) makes Windows refuse the rename (seen under
 * wine): -4 then, so that the compaction is HXQ_E_BUSY.
 * 0: renamed; -1: not renamed, f->fd the old file; -4: the same, refused
 * because the file is in use; -3: not renamed, and the old file could not
 * be reopened: the storage is lost.
 */
static int os_replace(file *f, int *closed_old)
{
    DWORD err;
    *closed_old = 0;
    if (os_move(f))
        return 0;
    if (f->locked)
        os_unlock(f->fd);
    os_close(f->fd);
    *closed_old = 1;
    if (os_move(f))
        return 0;
    err = GetLastError();
    if (os_create(f->path, OPEN_EXISTING, 0, &f->fd) == HXQ_OK) {
        if (!f->locked || os_lock(f->fd, 1) == HXQ_OK) {
            *closed_old = 0;
            return (err == ERROR_ACCESS_DENIED || err == ERROR_SHARING_VIOLATION)
                       ? -4
                       : -1;
        }
        os_close(f->fd);
    }
    return -3;
}

static void os_remove_tmp(const file *f)
{
    DeleteFileW(f->tmp);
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

/* The whole file, shared or exclusive. Open file description locks
 * (Linux) belong to this open, so a second open in the same process
 * conflicts; where they are missing (or the kernel says EINVAL), fcntl
 * record locks, which belong to the process. */
static int os_fcntl_lock(fd_t fd, int cmd, struct flock *fl)
{
    int r;
    do
        r = fcntl(fd, cmd, fl);
    while (r != 0 && errno == EINTR);
    return r;
}

static hxq_status os_lock(fd_t fd, int exclusive)
{
    struct flock fl;
    int r;
    memset(&fl, 0, sizeof fl); /* l_pid 0, as OFD locks require */
    fl.l_type = exclusive ? F_WRLCK : F_RDLCK;
    fl.l_whence = SEEK_SET; /* l_start 0, l_len 0: the whole file */
#if defined(F_OFD_SETLK) && !defined(HXQ_NO_OFD_LOCKS)
    r = os_fcntl_lock(fd, F_OFD_SETLK, &fl);
    if (r != 0 && errno == EINVAL) /* a kernel without them */
        r = os_fcntl_lock(fd, F_SETLK, &fl);
#else
    r = os_fcntl_lock(fd, F_SETLK, &fl);
#endif
    if (r == 0)
        return HXQ_OK;
    return (errno == EACCES || errno == EAGAIN) ? HXQ_E_LOCKED : HXQ_E_IO;
}

static void os_unlock(fd_t fd)
{
    (void)fd; /* closing the descriptor lets the lock go */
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
static int os_sync_dir(const char *dir)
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

/* The names: the path, the temp's path, the directory ("." for a bare
 * name, "/" at the root). */
static hxq_status names_make(hxq_mem *mem, const char *path, file *f)
{
    size_t n = strlen(path), dlen;
    const char *slash = strrchr(path, '/');
    dlen = !slash ? 1 : slash == path ? 1 : (size_t)(slash - path);
    f->names_bytes = (n + 1) + (n + TMP_SUFFIX_LEN + 1) + (dlen + 1);
    f->names = (char *)hxq__alloc(mem, f->names_bytes);
    if (!f->names)
        return HXQ_E_NOMEM;
    f->path = f->names;
    f->tmp = f->path + n + 1;
    f->dir = f->tmp + n + TMP_SUFFIX_LEN + 1;
    memcpy(f->path, path, n + 1);
    memcpy(f->tmp, path, n);
    memcpy(f->tmp + n, TMP_SUFFIX, TMP_SUFFIX_LEN + 1);
    memcpy(f->dir, slash ? path : ".", dlen);
    f->dir[dlen] = 0;
    return HXQ_OK;
}

static hxq_status os_open(file *f, uint32_t flags, fd_t *out)
{
    int oflags = (flags & HXQ_OPEN_READONLY) ? O_RDONLY : O_RDWR;
    int fd = os_open_raw(f->path, oflags);

    if (fd < 0 && errno == ENOENT && (flags & HXQ_OPEN_CREATE)) {
        fd = os_open_raw(f->path, oflags | O_CREAT | O_EXCL);
        if (fd < 0 && errno == EEXIST)
            fd = os_open_raw(f->path, oflags); /* created meanwhile: not ours */
        else if (fd >= 0 && os_sync_dir(f->dir) != 0) {
            close(fd);
            fd = -1;
            errno = EIO;
        }
    }
    if (fd < 0)
        return errno == ENOENT ? HXQ_NOT_FOUND : HXQ_E_IO;
    *out = fd;
    return HXQ_OK;
}

static hxq_status os_create_ro(const file *f, fd_t *out)
{
    int fd = os_open_raw(f->path, O_RDONLY);
    if (fd < 0)
        return errno == ENOENT ? HXQ_NOT_FOUND : HXQ_E_IO;
    *out = fd;
    return HXQ_OK;
}

static hxq_status os_open_tmp(const file *f, fd_t *out)
{
    int fd = os_open_raw(f->tmp, O_RDWR | O_CREAT | O_TRUNC);
    if (fd < 0)
        return HXQ_E_IO;
    *out = fd;
    return HXQ_OK;
}

/* Rename the temp over the database, then sync the directory so the new
 * name is what survives a crash. -1: not renamed; -2: renamed, unsynced.
 * The old descriptor stays open (rename replaces an open file). */
static int os_replace(file *f, int *closed_old)
{
    *closed_old = 0;
    if (rename(f->tmp, f->path) != 0)
        return -1;
    return os_sync_dir(f->dir) == 0 ? 0 : -2;
}

static void os_remove_tmp(const file *f)
{
    unlink(f->tmp);
}

static int os_same(fd_t a, fd_t b)
{
    struct stat x, y;
    if (fstat(a, &x) != 0 || fstat(b, &y) != 0)
        return -1;
    return x.st_dev == y.st_dev && x.st_ino == y.st_ino;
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

/* A writable file's size is what this adapter wrote; a read-only one may
 * grow under it (a shared reader's writer), so it is asked again. */
static int file_size(void *ctx, uint64_t *size)
{
    file *f = (file *)ctx;
    if (f->readonly && os_size(f->fd, &f->size) != 0)
        return -1;
    *size = f->size;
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
    if (f->locked)
        os_unlock(f->fd);
    os_close(f->fd);
    hxq__free(&mem, f->names, f->names_bytes);
    hxq__free(&mem, f, sizeof *f);
}

static void file_fill(hxq_storage *out, file *f)
{
    out->read = file_read;
    out->append = file_append;
    out->size = file_size;
    out->sync = file_sync;
    out->truncate = file_truncate;
    out->close = file_close;
    out->ctx = f;
}

hxq_status hxq_storage_file(const char *path, uint32_t flags,
                            const hxq_allocator *alloc, hxq_storage *out)
{
    hxq_mem mem;
    file *f;
    hxq_status s;

    if (!path || !*path || !out ||
        (flags & ~(HXQ_OPEN_CREATE | HXQ_OPEN_READONLY | HXQ_OPEN_NOLOCK)) ||
        ((flags & HXQ_OPEN_CREATE) && (flags & HXQ_OPEN_READONLY)))
        return HXQ_E_INVALID;
    s = hxq__mem_init(&mem, alloc);
    if (s != HXQ_OK)
        return s;
    f = (file *)hxq__alloc(&mem, sizeof *f);
    if (!f)
        return HXQ_E_NOMEM;
    memset(f, 0, sizeof *f);
    f->mem = mem;
    f->readonly = (flags & HXQ_OPEN_READONLY) != 0;
    f->locked = !(flags & HXQ_OPEN_NOLOCK);

    s = names_make(&mem, path, f);
    if (s == HXQ_OK)
        s = os_open(f, flags, &f->fd);
    if (s == HXQ_OK) {
        if (f->locked)
            s = os_lock(f->fd, !f->readonly);
        if (s == HXQ_OK && os_size(f->fd, &f->size) != 0) {
            if (f->locked)
                os_unlock(f->fd);
            s = HXQ_E_IO;
        }
        if (s != HXQ_OK)
            os_close(f->fd);
    }
    if (s != HXQ_OK) {
        hxq__free(&mem, f->names, f->names_bytes);
        hxq__free(&mem, f, sizeof *f);
        return s;
    }
    file_fill(out, f);
    return HXQ_OK;
}

/* ---- compaction's temp file (hxq_internal.h) ------------------------------ */

hxq_status hxq__file_compact_begin(const hxq_storage *st, hxq_storage *tmp)
{
    const file *f = (const file *)st->ctx;
    file *t;
    hxq_mem mem = f->mem;
    hxq_status s;

    if (f->readonly)
        return HXQ_E_READONLY;
    t = (file *)hxq__alloc(&mem, sizeof *t);
    if (!t)
        return HXQ_E_NOMEM;
    memset(t, 0, sizeof *t);
    t->mem = mem;
    t->locked = f->locked;
    s = os_open_tmp(f, &t->fd); /* truncated: a leftover is overwritten */
    if (s == HXQ_OK && t->locked) {
        s = os_lock(t->fd, 1);
        if (s != HXQ_OK)
            os_close(t->fd);
    }
    if (s != HXQ_OK) {
        hxq__free(&mem, t, sizeof *t);
        return s;
    }
    file_fill(tmp, t);
    return HXQ_OK;
}

void hxq__file_compact_abort(const hxq_storage *st, hxq_storage *tmp)
{
    tmp->close(tmp->ctx);
    os_remove_tmp((const file *)st->ctx);
}

hxq_status hxq__file_compact_commit(hxq_storage *st, hxq_storage *tmp,
                                    int *switched)
{
    file *f = (file *)st->ctx, *t = (file *)tmp->ctx;
    hxq_mem mem = f->mem;
    int closed_old, r = os_replace(f, &closed_old);

    *switched = 0;
    if (r == -1 || r == -4) /* nothing changed: the caller aborts */
        return r == -4 ? HXQ_E_BUSY : HXQ_E_IO;
    if (r == -3) {
        *switched = -1; /* the old file is lost: the caller fails the handle */
        f->fd = t->fd;  /* the temp's descriptor, so close has one to close */
        f->size = t->size;
        hxq__free(&mem, t, sizeof *t);
        return HXQ_E_IO;
    }
    /* The name is the new file's now: take over its descriptor (and lock),
     * and let the old file go. */
    if (!closed_old) {
        if (f->locked)
            os_unlock(f->fd);
        os_close(f->fd);
    }
    f->fd = t->fd;
    f->size = t->size;
    hxq__free(&mem, t, sizeof *t);
    *switched = 1;
    return r == 0 ? HXQ_OK : HXQ_E_IO;
}

hxq_status hxq__file_reopen_if_replaced(const hxq_storage *st, hxq_storage *out,
                                        int *replaced)
{
    const file *f = (const file *)st->ctx;
    hxq_mem mem = f->mem;
    file *n;
    fd_t fd;
    int same;
    hxq_status s;

    *replaced = 0;
    s = os_create_ro(f, &fd);
    if (s == HXQ_NOT_FOUND)
        return HXQ_OK; /* no file there now: keep reading this one */
    if (s != HXQ_OK)
        return s;
    same = os_same(f->fd, fd);
    if (same != 0) {
        os_close(fd);
        return same < 0 ? HXQ_E_IO : HXQ_OK;
    }
    n = (file *)hxq__alloc(&mem, sizeof *n);
    if (n) {
        memset(n, 0, sizeof *n);
        n->names = (name_t *)hxq__alloc(&mem, f->names_bytes);
    }
    if (!n || !n->names) {
        if (n)
            hxq__free(&mem, n, sizeof *n);
        os_close(fd);
        return HXQ_E_NOMEM;
    }
    memcpy(n->names, f->names, f->names_bytes);
    n->names_bytes = f->names_bytes;
    n->path = n->names + (f->path - f->names);
    n->tmp = n->names + (f->tmp - f->names);
    n->dir = f->dir ? n->names + (f->dir - f->names) : NULL;
    n->mem = mem;
    n->fd = fd;
    n->readonly = 1;
    n->locked = 0;
    if (os_size(fd, &n->size) != 0) {
        file_close(n);
        return HXQ_E_IO;
    }
    file_fill(out, n);
    *replaced = 1;
    return HXQ_OK;
}

void hxq__file_remove_leftover(const hxq_storage *st)
{
    const file *f = (const file *)st->ctx;
    if (!f->readonly && f->locked)
        os_remove_tmp(f);
}

/* ---- random bytes, for encrypted databases (Phase 25) ---------------------------- */

int hxq_random_os(void *ctx, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    (void)ctx;
    if (!buf && n)
        return -1;
#ifdef _WIN32
    while (n) {
        unsigned int v;
        size_t k = n < sizeof v ? n : sizeof v;
        if (rand_s(&v) != 0)
            return -1;
        memcpy(p, &v, k);
        p += k;
        n -= k;
    }
    return 0;
#else
    {
        int fd = open("/dev/urandom", O_RDONLY);
        if (fd < 0)
            return -1;
        while (n) {
            ssize_t got = read(fd, p, n);
            if (got < 0 && errno == EINTR)
                continue;
            if (got <= 0) {
                close(fd);
                return -1;
            }
            p += got;
            n -= (size_t)got;
        }
        close(fd);
        return 0;
    }
#endif
}
