/*
 * Flight recorder for bring-up (Wildcat Lake: the Mac froze hard a moment after NMXGPU's framebuffer appeared, and the
 * unified log, which reaches the disk in batches, lost the last seconds every time; an NVRAM breadcrumb held one line).
 *
 * With the boot argument nmxtrace set, everything the port prints - LinuxKPI/drm/xe printf and printk (through the
 * prelude's printf), the port's vprintf, and IOLog in the IOKit glue - also goes into a 4 MiB ring buffer, with a time
 * stamp per line. Once the attach starts (the root file system is up), a kernel thread appends the ring to
 * /Users/Shared/nmx-flight.log every 40 ms and syncs it, so after a hang the next start finds the log up to the last
 * fraction of a second. Without nmxtrace nothing is buffered or written.
 */
#include <IOKit/IOLib.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <sys/types.h>
#include <sys/fcntl.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/mount.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <i386/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>

#undef IOLog

static const char *const kFlightPath = "/Users/Shared/nmx-flight.log";
static const size_t kRing = 4u << 20;           /* bytes kept in memory */
static const size_t kChunk = 256u << 10;        /* bytes written per pass */
static const size_t kPrealloc = 8u << 20;      /* file preallocated at start (see nmx_flight_start) */

static char gRing[kRing];
static uint64_t gHead, gTail, gDropped;         /* bytes ever buffered / ever taken for writing / overwritten unwritten */
static volatile UInt32 gLock;
static int gState = -1;                         /* -1 not decided, 0 off, 1 on */
static bool gLineStart = true;
static bool gStarted;
static vnode_t gVp;             /* open only while a drain writes (flight_drain_locked) */
static bool gFileReady;         /* the file was created and preallocated */
static vfs_context_t gCtx;
static off_t gOff;
static char *gChunkBuf;
static IOLock *gFileLock;     /* one writer at a time: the thread, or nmx_flight_sync on the caller's */

static bool flight_on()
{
    if (gState < 0) {
        int v = 0;
        gState = (PE_parse_boot_argn("nmxtrace", &v, sizeof(v)) && v > 0) ? 1 : 0;
    }
    return gState == 1;
}

/* callable from any context the port prints from, interrupt handlers included: a spin lock with interrupts off */
static boolean_t ring_lock()
{
    boolean_t s = ml_set_interrupts_enabled(FALSE);
    while (!OSCompareAndSwap(0, 1, &gLock))
        ;
    return s;
}

static void ring_unlock(boolean_t s)
{
    OSCompareAndSwap(1, 0, &gLock);
    ml_set_interrupts_enabled(s);
}

static void ring_put(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        gRing[(gHead + i) % kRing] = p[i];
    gHead += n;
    if (gHead - gTail > kRing) {
        gDropped += gHead - gTail - kRing;
        gTail = gHead - kRing;
    }
}

static void flight_append(const char *s, size_t n)
{
    if (!flight_on() || s == nullptr || n == 0)
        return;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    char ts[32];
    int tl = snprintf(ts, sizeof(ts), "[%5llu.%06llu] ", ns / 1000000000ull, (ns / 1000ull) % 1000000ull);
    if (tl < 0)
        tl = 0;
    boolean_t st = ring_lock();
    while (n > 0) {
        if (gLineStart)
            ring_put(ts, (size_t)tl);
        const char *nl = (const char *)memchr(s, '\n', n);
        size_t seg = nl ? (size_t)(nl - s) + 1 : n;
        ring_put(s, seg);
        gLineStart = nl != nullptr;
        s += seg;
        n -= seg;
    }
    ring_unlock(st);
}

/*
 * Linux's %pV (a struct va_format: a nested format and its va_list), which drm_print.c passes to dev_printk/printk for
 * every drm_info/drm_warn/drm_err. xnu's formatter does not know it and printed the pointer and a 'V', so those
 * messages were lost. A format containing %pV is walked here conversion by conversion (each formatted by vsnprintf's
 * engine with its own argument), and %pV is expanded recursively; any other format goes to vsnprintf unchanged.
 */
struct nmx_va_format {
    const char *fmt;
    va_list *va;
};

/* the kernel SDK declares neither strstr nor strchr */
static bool has_pV(const char *f)
{
    for (; *f; f++)
        if (f[0] == '%' && f[1] == 'p' && f[2] == 'V')
            return true;
    return false;
}

static bool in_set(char c, const char *set)
{
    for (; *set; set++)
        if (*set == c)
            return true;
    return false;
}

static int nmx_vformat(char *out, size_t cap, const char *fmt, va_list ap);

static size_t fmt_put(char *out, size_t cap, size_t pos, const char *s, size_t n)
{
    for (size_t i = 0; i < n && pos + 1 < cap; i++)
        out[pos++] = s[i];
    if (cap)
        out[pos < cap ? pos : cap - 1] = '\0';
    return pos;
}

static size_t fmt_one(char *out, size_t cap, size_t pos, const char *spec, ...)
{
    char tmp[256];
    va_list a;
    va_start(a, spec);
    int n = vsnprintf(tmp, sizeof(tmp), spec, a);
    va_end(a);
    if (n < 0)
        return pos;
    return fmt_put(out, cap, pos, tmp, (size_t)n < sizeof(tmp) ? (size_t)n : sizeof(tmp) - 1);
}

static int nmx_vformat(char *out, size_t cap, const char *fmt, va_list ap)
{
    if (!has_pV(fmt))
        return vsnprintf(out, cap, fmt, ap);
    size_t pos = 0;
    if (cap)
        out[0] = '\0';
    for (const char *p = fmt; *p; ) {
        if (*p != '%') {
            pos = fmt_put(out, cap, pos, p, 1);
            p++;
            continue;
        }
        if (p[1] == '%') {
            pos = fmt_put(out, cap, pos, "%", 1);
            p += 2;
            continue;
        }
        /* rebuild the conversion with '*' resolved: %[flags][width][.prec][length]conv */
        char spec[48];
        size_t sl = 0;
        spec[sl++] = *p++;
        while (*p && in_set(*p, "-+ #0'") && sl < 40)
            spec[sl++] = *p++;
        if (*p == '*') {
            sl += (size_t)snprintf(spec + sl, sizeof(spec) - sl, "%d", va_arg(ap, int));
            p++;
        } else
            while (*p >= '0' && *p <= '9' && sl < 40)
                spec[sl++] = *p++;
        if (*p == '.') {
            spec[sl++] = *p++;
            if (*p == '*') {
                sl += (size_t)snprintf(spec + sl, sizeof(spec) - sl, "%d", va_arg(ap, int));
                p++;
            } else
                while (*p >= '0' && *p <= '9' && sl < 40)
                    spec[sl++] = *p++;
        }
        int lng = 0;    /* 0 int, 1 long, 2 long long */
        while (*p && in_set(*p, "hljztqL") && sl < 44) {
            if (*p == 'l' || *p == 'j' || *p == 'z' || *p == 't')
                lng = lng ? 2 : 1;
            if (*p == 'q' || *p == 'L')
                lng = 2;
            spec[sl++] = *p++;
        }
        char conv = *p;
        if (conv == '\0')
            break;
        p++;
        spec[sl++] = conv;
        spec[sl] = '\0';
        switch (conv) {
        case 'p':
            if (*p == 'V') {
                p++;
                struct nmx_va_format *vaf = va_arg(ap, struct nmx_va_format *);
                if (vaf && vaf->fmt && vaf->va) {
                    char nested[512];
                    va_list c;
                    va_copy(c, *vaf->va);
                    int n = nmx_vformat(nested, sizeof(nested), vaf->fmt, c);
                    va_end(c);
                    if (n > 0)
                        pos = fmt_put(out, cap, pos, nested, (size_t)n < sizeof(nested) ? (size_t)n : sizeof(nested) - 1);
                }
            } else
                pos = fmt_one(out, cap, pos, spec, va_arg(ap, void *));
            break;
        case 's':
            pos = fmt_one(out, cap, pos, spec, va_arg(ap, const char *));
            break;
        case 'c':
            pos = fmt_one(out, cap, pos, spec, va_arg(ap, int));
            break;
        case 'd': case 'i':
            if (lng == 2) pos = fmt_one(out, cap, pos, spec, va_arg(ap, long long));
            else if (lng == 1) pos = fmt_one(out, cap, pos, spec, va_arg(ap, long));
            else pos = fmt_one(out, cap, pos, spec, va_arg(ap, int));
            break;
        case 'u': case 'o': case 'x': case 'X':
            if (lng == 2) pos = fmt_one(out, cap, pos, spec, va_arg(ap, unsigned long long));
            else if (lng == 1) pos = fmt_one(out, cap, pos, spec, va_arg(ap, unsigned long));
            else pos = fmt_one(out, cap, pos, spec, va_arg(ap, unsigned int));
            break;
        case 'b': {     /* FreeBSD/xnu %b: a value and a bit-name string */
            int v = va_arg(ap, int);
            const char *bits = va_arg(ap, const char *);
            pos = fmt_one(out, cap, pos, spec, v, bits);
            break;
        }
        default:        /* unknown: show it as written */
            pos = fmt_put(out, cap, pos, spec, sl);
            break;
        }
    }
    return (int)pos;
}

static void flight_vemit(bool viaIOLog, const char *fmt, va_list ap)
{
    char buf[640];
    int n = nmx_vformat(buf, sizeof(buf), fmt, ap);
    if (n < 0)
        return;
    if (viaIOLog)
        IOLog("%s", buf);
    else
        printf("%s", buf);
    flight_append(buf, (size_t)n < sizeof(buf) ? (size_t)n : sizeof(buf) - 1);
}

/* the prelude maps printf here for every C file of the port */
extern "C" int nmx_flight_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    flight_vemit(false, fmt, ap);
    va_end(ap);
    return 0;
}

/* the port's vprintf (bsdcompat/src/nmx_misc.c), which went to IOLogv */
extern "C" void nmx_flight_vlog(const char *fmt, va_list ap)
{
    flight_vemit(true, fmt, ap);
}

/* IOLog in the IOKit glue (nmxxnu/nmx_xnu.h maps it here) */
extern "C" void nmx_flight_iolog(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    flight_vemit(true, fmt, ap);
    va_end(ap);
}

static void flight_write(const char *p, size_t n)
{
    uio_t uio = uio_create(1, gOff, UIO_SYSSPACE, UIO_WRITE);
    if (uio == nullptr)
        return;
    uio_addiov(uio, CAST_USER_ADDR_T(p), n);
    if (VNOP_WRITE(gVp, uio, IO_SYNC, gCtx) == 0)
        gOff += (off_t)(n - (size_t)uio_resid(uio));
    uio_free(uio);
}

/* moves what the ring holds to the file and syncs it; gFileLock held */
static void flight_drain_locked(void);

static void flight_writer(void *, wait_result_t)
{
    /* an "alive" line every 5 s: after a stall, tells a stuck step (lines go on) from a stopped Mac (they end) */
    uint64_t next_alive = 0;
    for (;;) {
        IOSleep(40);
        uint64_t now_ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
        if (now_ns >= next_alive) {
            if (next_alive != 0)
                nmx_flight_iolog("NullMoth flight recorder: alive\n");
            next_alive = now_ns + 5000000000ULL;
        }
        IOLockLock(gFileLock);
        flight_drain_locked();
        IOLockUnlock(gFileLock);
    }
}

/*
 * Called after each NMXGPU step's breadcrumb (bsdcompat/src/nmx_trace.c): the log reaches the disk before the step
 * runs, so a freeze within milliseconds of it (Wildcat Lake, after the framebuffer's power registration) still leaves
 * everything up to that step. Thread context only.
 */
extern "C" void nmx_flight_sync(void)
{
    if (!gStarted || !gFileReady || gFileLock == nullptr)
        return;
    IOLockLock(gFileLock);
    flight_drain_locked();
    IOLockUnlock(gFileLock);
}

static void flight_drain_locked(void)
{
    /*
     * The file is open only while this writes. Kept open for the whole start, its vnode reference held the Data
     * volume, so shutdown waited forever to unmount it: the Mac ran on (the 5 s "alive" lines kept reaching the file)
     * but never reached the drivers' shutdown (Wildcat Lake tests 26-39, every start with the flight recorder).
     */
    if (!gFileReady)
        return;
    boolean_t st0 = ring_lock();
    bool empty = gTail == gHead && gDropped == 0;
    ring_unlock(st0);
    if (empty)
        return;
    /*
     * A context of this thread for each open: the one made at start belonged to the attach thread, long gone, and a
     * reopen with it panicked in namei during shutdown (zone_require_ro on its thread's task, test 40).
     */
    vfs_context_t start_ctx = gCtx;
    gCtx = vfs_context_create(nullptr);
    if (gCtx == nullptr) {
        gCtx = start_ctx;
        return;
    }
    if (vnode_open(kFlightPath, FWRITE | O_NOFOLLOW, 0644, 0, &gVp, gCtx) != 0) {
        gVp = nullptr;
        vfs_context_rele(gCtx);
        gCtx = start_ctx;
        return;     /* e.g. the volume is being unmounted: the ring keeps the lines */
    }
    for (int pass = 0; pass < 32; pass++) {
        boolean_t st = ring_lock();
        uint64_t from = gTail, to = gHead, dropped = gDropped;
        if (to - from > kChunk)
            to = from + kChunk;
        size_t n = (size_t)(to - from);
        for (size_t i = 0; i < n; i++)
            gChunkBuf[i] = gRing[(from + i) % kRing];
        gTail = to;
        gDropped = 0;
        ring_unlock(st);
        if (dropped) {
            char note[96];
            int l = snprintf(note, sizeof(note), "\n[flight recorder: %llu bytes overwritten before they were written]\n",
                             dropped);
            if (l > 0)
                flight_write(note, (size_t)l);
        }
        if (n == 0)
            break;
        flight_write(gChunkBuf, n);
    }
    VNOP_FSYNC(gVp, MNT_WAIT, gCtx);
    vnode_close(gVp, FWRITE, gCtx);
    gVp = nullptr;
    vfs_context_rele(gCtx);
    gCtx = start_ctx;
}

/* called by the attach once the root file system is up; the ring holds everything printed since the kext loaded */
extern "C" void nmx_flight_start(void)
{
    if (!flight_on() || gStarted)
        return;
    gStarted = true;
    gChunkBuf = (char *)IOMalloc(kChunk);
    gFileLock = IOLockAlloc();
    gCtx = vfs_context_create(nullptr);
    if (gChunkBuf == nullptr || gCtx == nullptr || gFileLock == nullptr) {
        IOLog("NullMoth flight recorder: out of memory\n");
        return;
    }
    errno_t err = vnode_open(kFlightPath, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, 0644, 0, &gVp, gCtx);
    if (err) {
        IOLog("NullMoth flight recorder: cannot open %s (%d)\n", kFlightPath, err);
        return;
    }
    /* O_TRUNC alone left the previous start's tail in place (seen on Wildcat Lake): set the size to 0 explicitly */
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_SET(&va, va_data_size, 0);
    err = vnode_setattr(gVp, &va, gCtx);
    if (err)
        IOLog("NullMoth flight recorder: could not empty %s (%d)\n", kFlightPath, err);
    /*
     * Preallocate the file (zeros) so later writes land inside it: a write that grows the file also changes its length,
     * which APFS commits separately, and a panic lost the last second of log that the per-step sync had written
     * (Wildcat Lake tests 30 and 32: log ends ~1 s before the breadcrumb). Read it with  tr -d '\0' < file.
     */
    bzero(gChunkBuf, kChunk);
    gOff = 0;
    for (size_t done = 0; done < kPrealloc; done += kChunk)
        flight_write(gChunkBuf, kChunk);
    VNOP_FSYNC(gVp, MNT_WAIT, gCtx);
    gOff = 0;
    vnode_close(gVp, FWRITE, gCtx);     /* reopened per drain: an open vnode held the volume at shutdown */
    gVp = nullptr;
    gFileReady = true;
    thread_t t;
    if (kernel_thread_start(flight_writer, nullptr, &t) != KERN_SUCCESS) {
        IOLog("NullMoth flight recorder: no writer thread\n");
        return;
    }
    thread_deallocate(t);
    nmx_flight_iolog("NullMoth flight recorder: writing to %s every 40 ms\n", kFlightPath);
}

/*
 * lnl-0014: append one line to a small log file and sync it (the GT heartbeat; NVRAM variables written from the kernel
 * did not survive even a clean restart on the XPS 13 9350, while one set with nvram(8) did). Opened, written and
 * closed per line, so no vnode is held at shutdown. fresh: the first line of a start; a file over 1 MiB is emptied.
 */
/*
 * lnl-0038: copy src to dst (truncating dst) in 1 MiB chunks. Used once per boot, before the first event-log write,
 * so the boot that froze survives: the 2026-11-22 19:29 freeze lost its last 40 s because the next driver boot
 * overwrote the 17-minute ring. Two generations: <log>.prev2 <- <log>.prev <- <log>.
 */
static void nmx_file_copy(const char *src, const char *dst, vfs_context_t ctx)
{
    const size_t chunk = 1u << 20;
    vnode_t sv = nullptr, dv = nullptr;
    if (vnode_open(src, FREAD | O_NOFOLLOW, 0, 0, &sv, ctx) != 0)
        return;
    void *buf = IOMallocData(chunk);
    if (buf != nullptr && vnode_open(dst, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, 0644, 0, &dv, ctx) == 0) {
        for (off_t off = 0;; off += (off_t)chunk) {
            uio_t r = uio_create(1, off, UIO_SYSSPACE, UIO_READ);
            if (r == nullptr)
                break;
            uio_addiov(r, CAST_USER_ADDR_T(buf), chunk);
            int err = VNOP_READ(sv, r, 0, ctx);
            size_t got = chunk - (size_t)uio_resid(r);
            uio_free(r);
            if (err != 0 || got == 0)
                break;
            uio_t w = uio_create(1, off, UIO_SYSSPACE, UIO_WRITE);
            if (w == nullptr)
                break;
            uio_addiov(w, CAST_USER_ADDR_T(buf), got);
            VNOP_WRITE(dv, w, 0, ctx);
            uio_free(w);
            if (got < chunk)
                break;
        }
        VNOP_FSYNC(dv, MNT_WAIT, ctx);
        vnode_close(dv, FWRITE, ctx);
    }
    if (buf != nullptr)
        IOFreeData(buf, chunk);
    vnode_close(sv, FREAD, ctx);
}

/*
 * lnl-0096: rotated once per boot PER PATH. Until 0095 one flag covered every write_at path, so only the first file
 * (the event log) was copied to .prev and the burst file (nmx-evburst.txt, 0095) never was: the boot after a freeze
 * overwrote that freeze's bursts. Only the write_at queue's thread (or the no-thread fallback) gets here.
 */
static char gWriteAtRotated[4][64];

static bool nmx_write_at_first(const char *path)
{
    for (unsigned i = 0; i < 4; i++) {
        if (gWriteAtRotated[i][0] == 0) {
            strlcpy(gWriteAtRotated[i], path, sizeof(gWriteAtRotated[i]));
            return true;
        }
        if (strncmp(gWriteAtRotated[i], path, sizeof(gWriteAtRotated[i])) == 0)
            return false;
    }
    return false;   /* table full: never rotate more paths */
}

/* lnl-0027: write len bytes at off (no truncation, no append) and sync: for the fixed-size event-log file */
static void nmx_file_write_at_sync(const char *path, long long off, const char *buf, size_t len)
{
    if (path == nullptr || buf == nullptr || len == 0)
        return;
    vfs_context_t ctx = vfs_context_create(nullptr);
    if (ctx == nullptr)
        return;
    if (nmx_write_at_first(path)) {
        char p1[256], p2[256];
        snprintf(p1, sizeof(p1), "%s.prev", path);
        snprintf(p2, sizeof(p2), "%s.prev2", path);
        nmx_file_copy(p1, p2, ctx);
        nmx_file_copy(path, p1, ctx);
    }
    vnode_t vp = nullptr;
    if (vnode_open(path, O_CREAT | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx) != 0) {
        vfs_context_rele(ctx);
        return;
    }
    uio_t uio = uio_create(1, (off_t)off, UIO_SYSSPACE, UIO_WRITE);
    if (uio != nullptr) {
        uio_addiov(uio, CAST_USER_ADDR_T(buf), len);
        VNOP_WRITE(vp, uio, IO_SYNC, ctx);
        uio_free(uio);
    }
    VNOP_FSYNC(vp, MNT_WAIT, ctx);
    vnode_close(vp, FWRITE, ctx);
    vfs_context_rele(ctx);
}

static void nmx_file_line_sync(const char *path, const char *text, int fresh)
{
    if (path == nullptr || text == nullptr)
        return;
    vfs_context_t ctx = vfs_context_create(nullptr);
    if (ctx == nullptr)
        return;
    vnode_t vp = nullptr;
    if (vnode_open(path, O_CREAT | FREAD | FWRITE | O_NOFOLLOW, 0644, 0, &vp, ctx) != 0) {
        vfs_context_rele(ctx);
        return;
    }
    off_t off = 0;
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    if (vnode_getattr(vp, &va, ctx) == 0 && VATTR_IS_SUPPORTED(&va, va_data_size))
        off = (off_t)va.va_data_size;
    if (fresh && off > (1 << 20)) {
        /* lnl-0025: keep the last 512 KiB (the end of the previous boot, or the boot that froze) in <path>.prev */
        const size_t keep = 512u << 10;
        char prev[256];
        snprintf(prev, sizeof(prev), "%s.prev", path);
        void *buf = IOMallocData(keep);
        vnode_t pv = nullptr;
        if (buf != nullptr && vnode_open(prev, O_CREAT | O_TRUNC | FWRITE | O_NOFOLLOW, 0644, 0, &pv, ctx) == 0) {
            uio_t r = uio_create(1, off - (off_t)keep, UIO_SYSSPACE, UIO_READ);
            if (r != nullptr) {
                uio_addiov(r, CAST_USER_ADDR_T(buf), keep);
                if (VNOP_READ(vp, r, 0, ctx) == 0) {
                    size_t got = keep - (size_t)uio_resid(r);
                    uio_t w = uio_create(1, 0, UIO_SYSSPACE, UIO_WRITE);
                    if (w != nullptr) {
                        uio_addiov(w, CAST_USER_ADDR_T(buf), got);
                        VNOP_WRITE(pv, w, IO_SYNC, ctx);
                        uio_free(w);
                    }
                }
                uio_free(r);
            }
            VNOP_FSYNC(pv, MNT_WAIT, ctx);
            vnode_close(pv, FWRITE, ctx);
        }
        if (buf != nullptr)
            IOFreeData(buf, keep);
        struct vnode_attr vz;
        VATTR_INIT(&vz);
        VATTR_SET(&vz, va_data_size, 0);
        if (vnode_setattr(vp, &vz, ctx) == 0)
            off = 0;
    }
    size_t n = strlen(text);
    uio_t uio = uio_create(1, off, UIO_SYSSPACE, UIO_WRITE);
    if (uio != nullptr) {
        uio_addiov(uio, CAST_USER_ADDR_T(text), n);
        VNOP_WRITE(vp, uio, IO_SYNC, ctx);
        uio_free(uio);
    }
    VNOP_FSYNC(vp, MNT_WAIT, ctx);
    vnode_close(vp, FREAD | FWRITE, ctx);
    vfs_context_rele(ctx);
}


/*
 * lnl-0036: the diagnostic logs are written by one dedicated kernel thread. The callers (the heartbeat and the
 * 250 ms event-log writer) run as high-priority thread calls; writing and fsync'ing APFS from there blocked the
 * thread-call pool for 100-650 ms whenever the disk was slow (spindump 2026-11-22 13:10: "thread call high #8" in
 * ev_writer -> nmx_file_write_at -> apfs for 60 of 201 samples), delaying every other thread call in the system
 * and showing up as the "kernel stalls" the watcher measured. Callers now copy their data into a queue and
 * return; the writer thread keeps the same order and still syncs every write (the logs must survive a hard freeze).
 */
struct NmxFileJob {
    NmxFileJob *next;
    int kind;               /* 0 line, 1 write_at */
    int fresh;
    long long off;
    uint64_t queued_ns;
    size_t len;
    char path[64];
    char data[];            /* len bytes (a line keeps its NUL) */
};
/*
 * lnl-0037: two writer threads, one per kind. The 2026-11-21 13:03 and 2026-11-22 13:37 freezes both stopped the
 * heartbeat's appends (nmx-gthb.log) 10-17 s before the end while the event log's overwrites of its preallocated
 * file went on: with one queue the event log would wait behind a stuck append. Queue 0: lines (appends), queue 1:
 * write_at (the event log). nmx_file_job_stats reports both, and the event log records them in every slot.
 */
struct NmxJobQ {
    IOLock *lock;
    NmxFileJob *head, *tail;
    volatile UInt32 count, dropped;
    volatile uint64_t busy_since_ns;   /* when the current write started, 0 idle */
};
static NmxJobQ gQ[2];
static volatile UInt32 gJobStarted;
static const UInt32 kJobMax = 256;

static uint64_t nmx_now_ns()
{
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

static void nmx_file_job_thread(void *arg, wait_result_t)
{
    NmxJobQ *q = &gQ[(uintptr_t)arg];
    for (;;) {
        IOLockLock(q->lock);
        while (q->head == nullptr)
            IOLockSleep(q->lock, &q->head, THREAD_UNINT);
        NmxFileJob *j = q->head;
        q->head = j->next;
        if (q->head == nullptr)
            q->tail = nullptr;
        OSDecrementAtomic(&q->count);
        IOLockUnlock(q->lock);
        q->busy_since_ns = nmx_now_ns();
        if (j->kind == 0)
            nmx_file_line_sync(j->path, j->data, j->fresh);
        else
            nmx_file_write_at_sync(j->path, j->off, j->data, j->len);
        q->busy_since_ns = 0;
        IOFreeData(j, sizeof(*j) + j->len);
    }
}

static bool nmx_file_job_start()
{
    if (gJobStarted == 2)
        return true;
    if (!OSCompareAndSwap(0, 1, &gJobStarted)) {
        while (gJobStarted == 1)
            IOSleep(1);
        return gJobStarted == 2;
    }
    for (uintptr_t k = 0; k < 2; k++) {
        thread_t t = nullptr;
        gQ[k].lock = IOLockAlloc();
        if (gQ[k].lock == nullptr || kernel_thread_start(nmx_file_job_thread, (void *)k, &t) != KERN_SUCCESS) {
            gJobStarted = 3;   /* no thread: fall back to writing on the caller's thread */
            return false;
        }
        thread_deallocate(t);
    }
    gJobStarted = 2;
    return true;
}

static void nmx_file_job_queue(int kind, const char *path, long long off, const char *data, size_t len, int fresh)
{
    if (!nmx_file_job_start() || strlen(path) >= sizeof(((NmxFileJob *)nullptr)->path)) {
        if (kind == 0)
            nmx_file_line_sync(path, data, fresh);
        else
            nmx_file_write_at_sync(path, off, data, len);
        return;
    }
    NmxJobQ *q = &gQ[kind ? 1 : 0];
    if (q->count >= kJobMax) {
        OSIncrementAtomic(&q->dropped);
        return;
    }
    NmxFileJob *j = (NmxFileJob *)IOMallocData(sizeof(NmxFileJob) + len);
    if (j == nullptr) {
        OSIncrementAtomic(&q->dropped);
        return;
    }
    j->next = nullptr;
    j->kind = kind;
    j->fresh = fresh;
    j->off = off;
    j->queued_ns = nmx_now_ns();
    j->len = len;
    strlcpy(j->path, path, sizeof(j->path));
    memcpy(j->data, data, len);
    IOLockLock(q->lock);
    if (q->tail != nullptr)
        q->tail->next = j;
    else
        q->head = j;
    q->tail = j;
    OSIncrementAtomic(&q->count);
    IOLockWakeup(q->lock, &q->head, true);
    IOLockUnlock(q->lock);
}

extern "C" void nmx_file_write_at(const char *path, long long off, const char *buf, size_t len)
{
    if (path == nullptr || buf == nullptr || len == 0)
        return;
    nmx_file_job_queue(1, path, off, buf, len, 0);
}

extern "C" void nmx_file_line(const char *path, const char *text, int fresh)
{
    if (path == nullptr || text == nullptr)
        return;
    nmx_file_job_queue(0, path, 0, text, strlen(text) + 1, fresh);
}

/* queue depth and drops (both queues), for the heartbeat */
extern "C" void nmx_file_job_stats(unsigned *queued, unsigned *dropped)
{
    *queued = gQ[0].count + gQ[1].count;
    *dropped = gQ[0].dropped + gQ[1].dropped;
}

/* lnl-0037: per-queue state for the event log: q<depth>/<ms the current write has been running, 0 idle>/<drops> */
extern "C" int nmx_file_job_state(char *buf, unsigned len)
{
    uint64_t now = nmx_now_ns();
    unsigned ms[2];
    for (int k = 0; k < 2; k++) {
        uint64_t b = gQ[k].busy_since_ns;
        ms[k] = b && now > b ? (unsigned)((now - b) / 1000000ull) : 0;
    }
    return snprintf(buf, len, " line=%u/%u/%u ev=%u/%u/%u", (unsigned)gQ[0].count, ms[0], (unsigned)gQ[0].dropped,
                    (unsigned)gQ[1].count, ms[1], (unsigned)gQ[1].dropped);
}
