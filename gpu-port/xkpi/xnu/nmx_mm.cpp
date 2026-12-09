/*
 * Reading and writing another process's memory from a driver thread. Compiled with Apple's headers only.
 *
 * Linux drivers do this with kthread_use_mm() followed by copy_to_user(): the worker borrows the process's address
 * space. xnu has no such borrowing for a kext, so the port remembers each mm's Mach task (recorded on the process's
 * own thread when the mm is created) and copies through an IOMemoryDescriptor over the user range in that task,
 * which wires the pages for the duration of the copy. When the caller is already that process, plain copyin/copyout
 * is used.
 *
 * Each record holds a reference on its task. The mm can outlive the process (xe's userptr notifier keeps it), and a
 * worker then wiring through a bare task pointer walked a destroyed vm_map (panic in vm_map_copy_extract: invalid
 * RWLock), or a different process's map once the pointer was reused. With the reference the exited task and its
 * emptied map stay valid, and the wiring fails with EFAULT. Lookups hand out a reference of their own, so a record
 * forgotten meanwhile cannot free the task under the caller.
 */
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include <kern/task_ref.h>
#include <kern/thread_call.h>
#include <kern/clock.h>
#include <libkern/OSAtomic.h>
#include "nmx_xnu.h"

namespace {
struct MmTask {
    void *mm;
    task_t task;
    MmTask *next;
};
MmTask *gList;
IOLock *gLock;

IOLock *lock()
{
    if (gLock == nullptr) {
        IOLock *l = IOLockAlloc();
        if (!OSCompareAndSwapPtr(nullptr, l, (void * volatile *)&gLock))
            IOLockFree(l);
    }
    return gLock;
}

/* mm's task with a reference the caller drops with task_deallocate, or nullptr */
task_t find_ref(void *mm)
{
    task_t task = nullptr;
    IOLockLock(lock());
    for (MmTask *e = gList; e != nullptr; e = e->next)
        if (e->mm == mm) {
            task = e->task;
            task_reference(task);
            break;
        }
    IOLockUnlock(gLock);
    return task;
}
}

extern "C" void nmx_xnu_mm_note_task(void *mm)
{
    MmTask *e = IONew(MmTask, 1);
    if (e == nullptr)
        return;     /* the copy helpers then report EFAULT for this process: nothing is written blindly */
    e->mm = mm;
    e->task = current_task();
    task_reference(e->task);
    IOLockLock(lock());
    e->next = gList;
    gList = e;
    IOLockUnlock(gLock);
}

extern "C" void nmx_xnu_mm_forget(void *mm)
{
    IOLockLock(lock());
    for (MmTask **pp = &gList; *pp != nullptr; pp = &(*pp)->next) {
        if ((*pp)->mm == mm) {
            MmTask *e = *pp;
            *pp = e->next;
            IOLockUnlock(gLock);
            task_deallocate(e->task);
            IODelete(e, MmTask, 1);
            return;
        }
    }
    IOLockUnlock(gLock);
}

extern "C" int nmx_xnu_mm_copy(void *mm, uint64_t uaddr, void *kbuf, size_t len, int to_user)
{
    if (len == 0)
        return 0;
    task_t task = find_ref(mm);
    if (task == nullptr)
        return EFAULT;

    int err = EFAULT;
    if (task == current_task()) {
        err = to_user ? copyout(kbuf, (user_addr_t)uaddr, len) : copyin((user_addr_t)uaddr, kbuf, len);
    } else {
        IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, len,
                                                                      kIODirectionOutIn, task);
        if (md == nullptr) {
            err = ENOMEM;
        } else {
            if (md->prepare() == kIOReturnSuccess) {
                IOByteCount done = to_user ? md->writeBytes(0, kbuf, len) : md->readBytes(0, kbuf, len);
                md->complete();
                err = done == len ? 0 : EFAULT;
            }
            md->release();
        }
    }
    task_deallocate(task);
    return err;
}

namespace {
/* a wired user range: the descriptor and the task reference that keeps its map valid until unwire */
struct UserWire {
    IOMemoryDescriptor *md;
    task_t task;
    int pid;                  /* lnl-0074: the process that wired it (the ioctl caller) */
    size_t npages;
    uint64_t uaddr;
    uint64_t t_unpin;         /* first put of the pin (mach time), 0 = unknown */
    uint64_t deadline;        /* deferred unwire: when it is due */
    UserWire *next;
};
}

/*
 * lnl-0074: the final unwire (md->complete) observed and optionally deferred.
 * evlog W just before complete(): a = pid, b = npages | ms since the pin's first put << 32 | deferred << 63, c = user
 * address; w just after: a = pid, b = complete() duration in us, c = user address. UDP " uw=<unwires>/<in progress>/
 * <deferred pending>/<max complete us>/<slow (>100 ms)>/d<nmxunwiredelay ms>". Boot-arg nmxunwiredelay=<ms> (default 0)
 * defers each final unwire by that long on one thread call, so the pages stay wired after the GPU unbind.
 */
extern "C" { void (*nmx_ev_hook)(char type, uint32_t a, uint64_t b, uint64_t c) = nullptr; }   /* set by nmx_xe_debug.c */
static inline void nmx_ev(char type, uint32_t a, uint64_t b, uint64_t c) { if (nmx_ev_hook) nmx_ev_hook(type, a, b, c); }
extern "C" int proc_selfpid(void);
extern "C" int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
static volatile SInt32 gUwInProgress, gUwPending, gUwSlow;
static volatile SInt64 gUwTotal;
static uint64_t gUwMaxUs;
static int gUwDelayMs = -1;
static UserWire *gUwHead, *gUwTail;
static thread_call_t gUwCall;
static bool gUwArmed;

static int uw_delay_ms(void)
{
    if (gUwDelayMs < 0) {
        int v = 0;
        if (!PE_parse_boot_argn("nmxunwiredelay", &v, sizeof(v)) || v < 0)
            v = 0;
        if (v > 60000)
            v = 60000;
        gUwDelayMs = v;
        IOLog("NullMoth GPU: lnl-0074 nmxunwiredelay=%d ms (%s)\n", v, v ? "final user unwires deferred" : "unwire at once");
    }
    return gUwDelayMs;
}

static uint64_t uw_us(uint64_t abs)
{
    uint64_t ns;
    absolutetime_to_nanoseconds(abs, &ns);
    return ns / 1000;
}

static void uw_complete(UserWire *w, bool deferred)
{
    const uint64_t t0 = mach_absolute_time();
    const uint64_t since_ms = w->t_unpin ? uw_us(t0 - w->t_unpin) / 1000 : 0;
    OSIncrementAtomic(&gUwInProgress);
    nmx_ev('W', (uint32_t)w->pid, (uint64_t)w->npages | ((since_ms & 0x7fffffffULL) << 32) | (deferred ? 1ULL << 63 : 0),
           w->uaddr);
    w->md->complete();
    const uint64_t us = uw_us(mach_absolute_time() - t0);
    nmx_ev('w', (uint32_t)w->pid, us, w->uaddr);
    OSDecrementAtomic(&gUwInProgress);
    OSAddAtomic64(1, &gUwTotal);
    if (us > gUwMaxUs)
        gUwMaxUs = us;
    if (us > 100000) {
        SInt32 n = OSIncrementAtomic(&gUwSlow);
        if (n < 16 || n % 256 == 0)
            IOLog("NullMoth GPU: lnl-0074 slow user unwire: pid %d 0x%llx + %lu pages, complete() took %llu us (%d slow)\n",
                  w->pid, (unsigned long long)w->uaddr, (unsigned long)w->npages, (unsigned long long)us, (int)n + 1);
    }
    w->md->release();
    task_deallocate(w->task);
    IODelete(w, UserWire, 1);
}

/* the thread call: completes every deferred unwire that is due, re-arms for the next */
static void uw_fire(thread_call_param_t, thread_call_param_t)
{
    for (;;) {
        IOLockLock(lock());
        UserWire *w = gUwHead;
        if (w == nullptr || w->deadline > mach_absolute_time()) {
            gUwArmed = w != nullptr;
            if (w != nullptr)
                thread_call_enter_delayed(gUwCall, w->deadline);
            IOLockUnlock(gLock);
            return;
        }
        gUwHead = w->next;
        if (gUwHead == nullptr)
            gUwTail = nullptr;
        IOLockUnlock(gLock);
        OSDecrementAtomic(&gUwPending);
        uw_complete(w, true);
    }
}

extern "C" int nmx_unwire_state(char *buf, unsigned len);
extern "C" int nmx_unwire_state(char *buf, unsigned len)
{
    if (len == 0)
        return 0;
    int n = snprintf(buf, len, " uw=%lld/%d/%d/%llu/%d/d%d", (long long)gUwTotal, (int)gUwInProgress, (int)gUwPending,
                     (unsigned long long)gUwMaxUs, (int)gUwSlow, gUwDelayMs);
    return n < 0 ? 0 : (n >= (int)len ? (int)len - 1 : n);
}

extern "C" int nmx_xnu_user_wire(void *mm, uint64_t uaddr, size_t npages, int write, uint64_t *phys, void **handle,
                                 int *ro_fallback)
{
    *handle = nullptr;
    if (ro_fallback != nullptr)
        *ro_fallback = 0;   /* lnl-0073 */
    if (npages == 0)
        return 0;
    if ((uaddr & PAGE_MASK) != 0)
        return EINVAL;
    task_t task = current_task();
    if (mm != nullptr) {
        task = find_ref(mm);
        if (task == nullptr)
            return EFAULT;
    } else {
        task_reference(task);
    }
    UserWire *w = IONew(UserWire, 1);
    if (w == nullptr) {
        task_deallocate(task);
        return ENOMEM;
    }
    /* the device writes the pages when the mapping is writable (kIODirectionIn), and always reads them */
    IOMemoryDescriptor *md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, npages * PAGE_SIZE,
                                                                  write ? kIODirectionOutIn : kIODirectionOut, task);
    IOReturn pr = md != nullptr ? md->prepare() : kIOReturnNoMemory;
    if (md != nullptr && pr != kIOReturnSuccess && write) {
        /*
         * A range this task may only read (WindowServer's mapping of a full-screen IOSurface another process renders
         * into) cannot be wired for writing; the GPU still needs its pages. Wired for reading, the physical pages are
         * the same ones the surface's owner writes.
         */
        md->release();
        md = IOMemoryDescriptor::withAddressRange((mach_vm_address_t)uaddr, npages * PAGE_SIZE, kIODirectionOut, task);
        IOReturn pr2 = md != nullptr ? md->prepare() : kIOReturnNoMemory;
        IOLog("NullMoth GPU: wiring 0x%llx + %lu pages for writing failed (0x%x); for reading: 0x%x\n",
              (unsigned long long)uaddr, (unsigned long)npages, pr, pr2);
        pr = pr2;
        if (ro_fallback != nullptr)
            *ro_fallback = 1;   /* lnl-0073: wired for reading only; the GPU PTE stays writable */
    }
    int err = md == nullptr ? ENOMEM : pr != kIOReturnSuccess ? EFAULT : 0;
    for (size_t i = 0; err == 0 && i < npages; i++) {
        IOByteCount len = 0;
        addr64_t pa = md->getPhysicalSegment(i * PAGE_SIZE, &len, kIOMemoryMapperNone);
        if (pa == 0) {
            md->complete();
            err = EFAULT;
        }
        phys[i] = pa;
    }
    if (err != 0) {
        if (md != nullptr)
            md->release();
        task_deallocate(task);
        IODelete(w, UserWire, 1);
        return err;
    }
    w->md = md;
    w->task = task;
    w->pid = proc_selfpid();   /* lnl-0074: the wiring runs in the ioctl caller's context */
    w->npages = npages;
    w->uaddr = uaddr;
    w->t_unpin = 0;
    w->deadline = 0;
    w->next = nullptr;
    *handle = w;
    (void)uw_delay_ms();
    return 0;
}

extern "C" void nmx_xnu_user_unwire(void *handle, uint64_t t_unpin)
{
    UserWire *w = (UserWire *)handle;
    if (w == nullptr)
        return;
    w->t_unpin = t_unpin;
    const int ms = uw_delay_ms();
    if (ms > 0) {
        if (gUwCall == nullptr) {
            thread_call_t c = thread_call_allocate(uw_fire, nullptr);
            if (c != nullptr && !OSCompareAndSwapPtr(nullptr, c, (void * volatile *)&gUwCall))
                thread_call_free(c);
        }
        if (gUwCall != nullptr) {
            clock_interval_to_deadline((uint32_t)ms, kMillisecondScale, &w->deadline);
            w->next = nullptr;
            OSIncrementAtomic(&gUwPending);
            IOLockLock(lock());
            if (gUwTail != nullptr)
                gUwTail->next = w;
            else
                gUwHead = w;
            gUwTail = w;   /* same delay for all: the list stays in deadline order */
            if (!gUwArmed) {
                gUwArmed = true;
                thread_call_enter_delayed(gUwCall, gUwHead->deadline);
            }
            IOLockUnlock(gLock);
            return;
        }
    }
    uw_complete(w, false);
}

/*
 * lnl-0094: the system's memory state for the evlog slot header, the heartbeat line and the UDP line, to see whether
 * memory runs out before a freeze (the 2026-12-09 freezes follow diskutil verify, and need the driver):
 * " vm=<free pages>/<speculative>/<pageable internal + external>/c<compressed MB>/p<pressure level 1 normal, 2 warn,
 * 4 critical> fict=-<page records freed> sa=<slow allocations (>100 ms)>/<slowest us>"
 */
extern "C" int sysctlbyname(const char *, void *, size_t *, void *, size_t);
extern "C" { extern int64_t nmx_pinrec_freed; extern uint64_t nmx_slow_alloc_count, nmx_slow_alloc_max_us; }
extern "C" int nmx_vm_state(char *buf, unsigned len);
extern "C" int nmx_vm_state(char *buf, unsigned len)
{
    /* lnl-0095: the vm.* / kern.memorystatus sysctls read 0 from these kernel threads in lnl-0094 (dropped; the
       userspace logger /Users/Shared/vmwatch.py records memory instead) */
    if (len == 0)
        return 0;
    int n = snprintf(buf, len, " fict=-%lld sa=%llu/%llu", (long long)nmx_pinrec_freed,
                     (unsigned long long)nmx_slow_alloc_count, (unsigned long long)nmx_slow_alloc_max_us);
    return n < 0 ? 0 : (n >= (int)len ? (int)len - 1 : n);
}
