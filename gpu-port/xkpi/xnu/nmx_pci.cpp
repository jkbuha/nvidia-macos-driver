/*
 * PCI services for the port on IOPCIDevice. Compiled with Apple's headers only.
 *
 * Interrupts: each vector is an IOInterruptEventSource on a work loop of its own, so the driver's handler runs on a
 * kernel thread (Linux "hard irq" handlers in amdgpu only read the interrupt ring and schedule work, which is safe
 * there, and the port's locks may be taken). Message-signalled vectors are preferred, as on Linux.
 */
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include "nmx_xnu.h"
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <sys/kpi_socket.h>   /* lnl-0052 live UDP telemetry */
#include <netinet/in.h>

extern "C" int nmx_trace_get_level(void);                         /* bsdcompat/src/nmx_trace.c */
extern "C" void nmx_xnu_nvram_note(const char *key, const char *text);  /* xnu/nmx_kext.cpp */
extern "C" void nmx_xnu_nvram_copy(const char *from, const char *to);  /* xnu/nmx_kext.cpp, lnl-0013 */
extern "C" void nmx_file_line(const char *path, const char *text, int fresh);  /* xnu/nmx_flight.cpp, lnl-0014 */
extern "C" int nmx_fb_diag(char *buf, int len);
extern "C" int nmx_fb_sys_state(char *buf, int len);   /* lnl-0057 */
extern "C" int nmx_fb_flp_state(char *buf, int len);   /* lnl-0060 */
extern "C" void nmx_file_job_stats(unsigned *queued, unsigned *dropped);   /* xnu/nmx_flight.cpp, lnl-0036 */
extern "C" int nmx_file_job_state(char *buf, unsigned len);   /* xnu/nmx_flight.cpp, lnl-0037 */
extern "C" int nmx_preempt_enter(void);   /* lnl-0038, bsdcompat/src/nmx_task.c */
extern "C" void nmx_preempt_exit(int before, uint32_t site, uintptr_t what, uintptr_t work);
extern "C" int nmx_preempt_state(char *buf, unsigned len);
extern "C" int nmx_preempt_next_line(char *buf, unsigned len);
extern "C" int nmx_mmio_state(char *buf, unsigned len);   /* lnl-0040, bsdcompat/src/nmx_task.c */
extern "C" int nmx_mmio_state_all(char *buf, unsigned len);   /* lnl-0052 */
/* lnl-0041: set by xe_lrc.c (fork_xe.py); xe symbols are not visible here, so it is a hook like nmx_disp_hook */
extern "C" { int (*nmx_lrc_state_hook)(char *buf, unsigned len) = nullptr; }
extern "C" { int (*nmx_ptscan_hook)(char *buf, unsigned len) = nullptr; }   /* lnl-0042, xe_pt.c via fork_xe.py */
extern "C" { int (*nmx_tlb_state_hook)(char *buf, unsigned len) = nullptr; int nmx_last_bind_pid = 0; }   /* lnl-0045 */
extern "C" int nmx_gup_state(char *buf, unsigned len);   /* lnl-0073: bsdcompat/src/nmx_page.c */
extern "C" int nmx_unwire_state(char *buf, unsigned len);   /* lnl-0074: xnu/nmx_mm.cpp */
extern "C" int nmx_vm_state(char *buf, unsigned len);   /* lnl-0094: xnu/nmx_mm.cpp */
extern "C" { extern int (*nmx_dq_state_hook)(char *buf, unsigned int len); }   /* lnl-0055, defined in nmx_page.c */
extern "C" { int (*nmx_bcs_state_hook)(char *buf, unsigned int len) = nullptr; }   /* lnl-0061, set by xe_migrate_init */
extern "C" void nmx_file_line(const char *path, const char *text, int fresh);  /* override/src/nmx_fb_bridge.c, lnl-0030 */
/* set by xe (override/xe/nmx_xe_debug.c) once it is probed: formats its interrupt registers for the heartbeat */
extern "C" { int (*nmx_irq_state_hook)(char *buf, unsigned len) = nullptr; }

/*
 * lnl-0053: Linux cpu_latency_qos for real (override/include/linux/pm_qos.h). Each Linux request owns a registry slot;
 * the minimum active value is applied system-wide on the GPU's IOPCIDevice with requireMaxBusStall and
 * requireMaxInterruptDelay (XNU: ns, 0 = remove this service's requirement; x86 ml_set_maxbusdelay/ml_set_maxintdelay,
 * honoured by XCPM's C-state choice). Linux 0 ("tightest") -> kQosZeroNs; n us -> n*1000 ns; PM_QOS_DEFAULT_VALUE (-1)
 * -> no constraint. XNU's path takes a recursive mutex (sCpuDelayLock), so it is called directly only with interrupts
 * enabled and preemption level 0 (the i915 display callers are process context: intel_dp_aux_xfer under the AUX mutex,
 * intel_crtc_vblank_work_init before local_irq_disable); otherwise a thread call applies it. Boot-arg nmxqos=0: requests
 * are tracked/counted but never applied (old behaviour).
 */
struct pm_qos_request;
#define NMX_QOS_SLOTS 32
static const uint32_t kQosZeroNs = 1000;
static void *volatile gQosReq[NMX_QOS_SLOTS];
static volatile int32_t gQosVal[NMX_QOS_SLOTS];
static volatile uint32_t gQosAdds, gQosUpds, gQosRems, gQosApplies, gQosDefers, gQosFull, gQosMaxNs;
static volatile uint32_t gQosApplied;          /* ns currently required, 0 = none */
static int gQosMode = -1;                      /* -1 unread, 0 off (nmxqos=0), 1 on */
static IOService *gQosSvc;
static IOLock *gQosLock;
static thread_call_t gQosCall;

static inline bool qos_can_block(void)
{
    unsigned long fl; int pl;
    __asm__ volatile("pushfq; popq %0" : "=r"(fl));
    __asm__ volatile("movl %%gs:0x58, %0" : "=r"(pl));
    return (fl & 0x200) != 0 && pl == 0;
}
static uint32_t qos_target_ns(void)
{
    int32_t best = -1;
    for (int i = 0; i < NMX_QOS_SLOTS; i++) {
        if (gQosReq[i] == nullptr) continue;
        int32_t v = gQosVal[i];
        if (v >= 0 && (best < 0 || v < best)) best = v;
    }
    if (best < 0) return 0;
    if (best == 0) return kQosZeroNs;
    uint64_t ns = (uint64_t)best * 1000ull;
    return ns > 0xFFFFFFF0ull ? 0xFFFFFFF0u : (uint32_t)ns;
}
static void qos_apply_now(void)
{
    if (gQosSvc == nullptr || gQosLock == nullptr) return;
    IOLockLock(gQosLock);
    uint32_t ns = qos_target_ns();
    if (ns != gQosApplied) {
        gQosSvc->requireMaxBusStall(ns);
        gQosSvc->requireMaxInterruptDelay(ns);
        gQosApplied = ns;
        gQosApplies++;
        if (ns && (gQosMaxNs == 0 || ns < gQosMaxNs)) gQosMaxNs = ns;   /* tightest ever applied */
    }
    IOLockUnlock(gQosLock);
}
static void qos_fire(thread_call_param_t, thread_call_param_t) { qos_apply_now(); }
static void qos_kick(void)
{
    if (gQosMode < 0) {
        int v = 1;
        gQosMode = PE_parse_boot_argn("nmxqos", &v, sizeof(v)) && v == 0 ? 0 : 1;
    }
    if (gQosMode == 0 || gQosSvc == nullptr) return;
    if (qos_target_ns() == gQosApplied) return;
    if (qos_can_block()) qos_apply_now();
    else if (gQosCall) { gQosDefers++; thread_call_enter(gQosCall); }
}
extern "C" void nmx_qos_set_service(void *svc)
{
    if (gQosLock == nullptr) gQosLock = IOLockAlloc();
    if (gQosCall == nullptr) gQosCall = thread_call_allocate(qos_fire, nullptr);
    gQosSvc = (IOService *)svc;
}
extern "C" void nmx_qos_add(struct pm_qos_request *q, int value)
{
    if (q == nullptr) return;
    int *f = (int *)q;   /* {nmx_slot, nmx_value, nmx_active}, override/include/linux/pm_qos.h */
    __atomic_fetch_add(&gQosAdds, 1, __ATOMIC_RELAXED);
    if (f[0] <= 0 || f[0] > NMX_QOS_SLOTS || gQosReq[f[0] - 1] != (void *)q) {
        f[0] = 0;
        for (int i = 0; i < NMX_QOS_SLOTS; i++) {
            void *expect = nullptr;
            if (__atomic_compare_exchange_n(&gQosReq[i], &expect, (void *)q, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                f[0] = i + 1;
                break;
            }
        }
        if (f[0] == 0) { __atomic_fetch_add(&gQosFull, 1, __ATOMIC_RELAXED); f[1] = value; f[2] = 1; return; }
    }
    f[1] = value; f[2] = 1;
    gQosVal[f[0] - 1] = value;
    qos_kick();
}
extern "C" void nmx_qos_update(struct pm_qos_request *q, int value)
{
    if (q == nullptr) return;
    int *f = (int *)q;
    __atomic_fetch_add(&gQosUpds, 1, __ATOMIC_RELAXED);
    if (!f[2]) return;   /* Linux: update of an inactive request is ignored (WARN) */
    f[1] = value;
    if (f[0] > 0 && f[0] <= NMX_QOS_SLOTS && gQosReq[f[0] - 1] == (void *)q) {
        gQosVal[f[0] - 1] = value;
        qos_kick();
    }
}
extern "C" void nmx_qos_remove(struct pm_qos_request *q)
{
    if (q == nullptr) return;
    int *f = (int *)q;
    __atomic_fetch_add(&gQosRems, 1, __ATOMIC_RELAXED);
    if (!f[2]) return;
    f[2] = 0; f[1] = -1;
    if (f[0] > 0 && f[0] <= NMX_QOS_SLOTS && gQosReq[f[0] - 1] == (void *)q) {
        gQosVal[f[0] - 1] = -1;
        __atomic_store_n(&gQosReq[f[0] - 1], nullptr, __ATOMIC_RELEASE);
    }
    f[0] = 0;
    qos_kick();
}
/* " qos=<on>/<active requests>/<applied ns>/<tightest ns>/a<adds>/u<updates>/r<removes>/A<applies>/D<deferred>[/F<full>]" */
static int nmx_qos_state(char *buf, unsigned len)
{
    unsigned act = 0;
    for (int i = 0; i < NMX_QOS_SLOTS; i++) if (gQosReq[i]) act++;
    int n = snprintf(buf, len, " qos=%d/%u/%u/%u/a%u/u%u/r%u/A%u/D%u", gQosMode, act, (unsigned)gQosApplied,
                     (unsigned)gQosMaxNs, (unsigned)gQosAdds, (unsigned)gQosUpds, (unsigned)gQosRems,
                     (unsigned)gQosApplies, (unsigned)gQosDefers);
    if (n > 0 && (unsigned)n < len && gQosFull) n += snprintf(buf + n, len - (unsigned)n, "/F%u", (unsigned)gQosFull);
    return n < 0 ? 0 : ((unsigned)n >= len ? (int)len - 1 : n);
}
extern "C" { int (*nmx_gt_state_hook)(char *buf, unsigned len) = nullptr; }
extern "C" { int (*nmx_irq_src_hook)(char *buf, unsigned len) = nullptr; }
/* lnl-0027: the event log (override/xe/nmx_xe_debug.c) formats its newest entries into buf */
extern "C" { int (*nmx_ev_dump_hook)(char *buf, unsigned len) = nullptr; }
extern "C" { int (*nmx_ev_peek_hook)(char *buf, unsigned len, uint64_t *cursor, unsigned max) = nullptr; }   /* lnl-0052 */
/* lnl-0095: burst writes of the event ring (override/xe/nmx_xe_debug.c), kicked from nmx_ev every 1024 pending events */
extern "C" { void (*nmx_ev_kick_hook)(void) = nullptr; void (*nmx_ev_burst_hook)(void) = nullptr; }   /* burst hook set by nmx_xe_debug.c */
static thread_call_t gEvBurstCall;
static void ev_burst_fn(thread_call_param_t, thread_call_param_t) { if (nmx_ev_burst_hook) nmx_ev_burst_hook(); }
static void ev_kick(void) { if (gEvBurstCall != nullptr) thread_call_enter(gEvBurstCall); }
extern "C" { int (*nmx_pwr_hook)(char *buf, unsigned len) = nullptr; }   /* lnl-0054 */
/* lnl-0054: CPU-side power/thermal for the UDP line, read with rdmsr_carefully (returns non-zero instead of #GP for an
 * MSR this CPU lacks; that MSR is then skipped for the rest of the boot). RAPL energy status counters (32-bit, wrap
 * handled) PKG 0x611, PP0/cores 0x639, PP1/graphics 0x641 in units of 1/2^ESU J (MSR_RAPL_POWER_UNIT 0x606 bits 12:8);
 * mW = delta energy / delta time from mach_absolute_time. Temperature: IA32_PACKAGE_THERM_STATUS 0x1B1 bits 22:16 =
 * degrees below TjMax (MSR_TEMPERATURE_TARGET 0x1A2 bits 23:16). Field: " pw=<pkg>/<cores>/<gfx>mW t=<C>" (-1 = n/a).
 * Called only from udp_fire (one thread call at a time), so the static state needs no lock. RAPL counters are
 * package-wide, so the CPU the thread call lands on doesn't matter. */
extern "C" int rdmsr_carefully(uint32_t msr, uint32_t *lo, uint32_t *hi);
static int gPwrInit, gPwrBad[3], gPwrTbad;
static uint32_t gPwrEsu, gPwrTj, gPwrPrev[3];
static uint64_t gPwrPrevAbs;
static int pwr_state(char *b, unsigned cap)
{
    static const uint32_t msrs[3] = { 0x611, 0x639, 0x641 };
    uint32_t lo, hi;
    if (!gPwrInit) {
        gPwrInit = 1;
        gPwrEsu = rdmsr_carefully(0x606, &lo, &hi) == 0 ? ((lo >> 8) & 0x1f) : 0xff;
        gPwrTj = rdmsr_carefully(0x1A2, &lo, &hi) == 0 ? ((lo >> 16) & 0xff) : 0;
        if (gPwrTj == 0) gPwrTbad = 1;
    }
    long mw[3] = { -1, -1, -1 };
    uint64_t now = mach_absolute_time(), dns = 0;
    if (gPwrPrevAbs) absolutetime_to_nanoseconds(now - gPwrPrevAbs, &dns);
    for (int i = 0; i < 3; i++) {
        if (gPwrBad[i] || gPwrEsu == 0xff) continue;
        if (rdmsr_carefully(msrs[i], &lo, &hi) != 0) { gPwrBad[i] = 1; continue; }
        if (gPwrPrevAbs && dns > 0) {
            uint64_t d = (uint64_t)(uint32_t)(lo - gPwrPrev[i]);          /* 32-bit wrap */
            /* energy J = d / 2^esu; mW = J * 1e3 / (dns * 1e-9) = d * 1e12 / (2^esu * dns) */
            mw[i] = (long)((d * 1000000000000ull >> gPwrEsu) / dns);
        }
        gPwrPrev[i] = lo;
    }
    gPwrPrevAbs = now;
    long tc = -1;
    if (!gPwrTbad) {
        if (rdmsr_carefully(0x1B1, &lo, &hi) == 0) tc = (long)gPwrTj - (long)((lo >> 16) & 0x7f);
        else gPwrTbad = 1;
    }
    int n = snprintf(b, cap, " pw=%ld/%ld/%ldmW t=%ld", mw[0], mw[1], mw[2], tc);
    if (n > 0 && (unsigned)n < cap && nmx_pwr_hook) n += nmx_pwr_hook(b + n, cap - (unsigned)n);
    return n;
}
extern "C" { int (*nmx_disp_hook)(char *buf, unsigned len) = nullptr; }   /* lnl-0033 */
extern "C" void nmx_file_write_at(const char *path, long long off, const char *buf, size_t len);   /* lnl-0015 */   /* lnl-0011, override/xe/nmx_xe_debug.c */

extern "C" uint32_t nmx_xnu_pci_read(void *pci, int reg, int width)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (d == nullptr)   /* reads like a device that is not there */
        return width == 1 ? 0xff : width == 2 ? 0xffff : 0xffffffff;
    switch (width) {
    case 1: return d->extendedConfigRead8((IOByteCount)reg);
    case 2: return d->extendedConfigRead16((IOByteCount)reg);
    default: return d->extendedConfigRead32((IOByteCount)reg);
    }
}

extern "C" void nmx_xnu_pci_write(void *pci, int reg, uint32_t val, int width)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (d == nullptr)
        return;
    switch (width) {
    case 1: d->extendedConfigWrite8((IOByteCount)reg, (UInt8)val); break;
    case 2: d->extendedConfigWrite16((IOByteCount)reg, (UInt16)val); break;
    default: d->extendedConfigWrite32((IOByteCount)reg, val); break;
    }
}

extern "C" void nmx_xnu_pci_location(void *pci, uint32_t *domain, uint8_t *bus, uint8_t *dev, uint8_t *func)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *domain = 0;
    if (d == nullptr) {
        *bus = *dev = *func = 0xff;
        return;
    }
    *bus = d->getBusNumber();
    *dev = d->getDeviceNumber();
    *func = d->getFunctionNumber();
}

/* a BAR's kernel mapping and whether nmx_xnu_pci_map_bar wired it (so it is unwired before it goes) */
struct NMXBarMap {
    IOMemoryMap *map;
    bool wired;
};

static IOOptionBits cache_option(int cache)
{
    switch (cache) {
    case NMX_CACHE_UC: return kIOMapInhibitCache;
    case NMX_CACHE_WC: return kIOMapWriteCombineCache;
    case NMX_CACHE_WT: return kIOMapWriteThruCache;
    default: return kIOMapDefaultCache;
    }
}

extern "C" {
extern void *kernel_pmap;
extern ppnum_t pmap_find_phys(void *pmap, addr64_t va);
}

/* pages of [va, va+len) with no page-table entry yet; pmap_find_phys only reads the page tables, never the device */
static uint64_t bar_missing_pages(IOMemoryMap *map)
{
    uint64_t va = map->getVirtualAddress(), len = map->getLength(), missing = 0;
    for (uint64_t off = 0; off < len; off += PAGE_SIZE)
        if (pmap_find_phys(kernel_pmap, (addr64_t)(va + off)) == 0)
            missing++;
    return missing;
}

/*
 * xnu can enter a kernel mapping of device memory into the page tables lazily, on the first touch of each page. A
 * first touch with interrupts off cannot be resolved and panics (Wildcat Lake: xe_force_wake_get writes FORCEWAKE_GT
 * under spin_lock_irqsave, on a page of BAR0 not touched before). So a BAR is handed out only once every page of its
 * mapping is in the page tables: first as mapped, then wired (IOMemoryMap::wireRange), then mapped with kIOMapStatic.
 * If none gets there the BAR is refused: the driver fails to probe instead of panicking later. Nothing here reads
 * the device.
 */
extern "C" void *nmx_xnu_pci_map_bar(void *pci, int bar_reg, int cache, uint64_t *phys, uint64_t *size, void **handle)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *handle = nullptr;
    if (d == nullptr)
        return nullptr;
    IODeviceMemory *mem = d->getDeviceMemoryWithRegister((UInt8)bar_reg);
    if (mem == nullptr)
        return nullptr;
    NMXBarMap *bm = IONew(NMXBarMap, 1);
    if (bm == nullptr)
        return nullptr;
    bm->map = nullptr;
    bm->wired = false;
    uint64_t miss_plain = ~0ULL, miss_wired = ~0ULL, miss_static = ~0ULL;
    IOReturn wr = kIOReturnSuccess;    /* wireRange result, logged when it was tried */

    IOMemoryMap *map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | cache_option(cache));
    if (map != nullptr) {
        miss_plain = bar_missing_pages(map);
        if (miss_plain != 0) {
            wr = map->wireRange(kIODirectionInOut, 0, map->getLength());
            bm->wired = wr == kIOReturnSuccess;
            miss_wired = bar_missing_pages(map);
        }
        if (miss_plain == 0 || miss_wired == 0) {
            bm->map = map;
        } else {
            if (bm->wired)
                map->wireRange(kIODirectionNone, 0, map->getLength());
            bm->wired = false;
            map->release();
        }
    }
    if (bm->map == nullptr) {
        map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapStatic | cache_option(cache));
        if (map != nullptr) {
            miss_static = bar_missing_pages(map);
            if (miss_static == 0)
                bm->map = map;
            else
                map->release();
        }
    }
    IOLog("NullMoth: BAR 0x%x (%llu KiB): pages missing as mapped %lld, wired %lld (0x%x), static %lld -> %s\n",
          bar_reg, (unsigned long long)(mem->getLength() >> 10), (long long)miss_plain, (long long)miss_wired, wr,
          (long long)miss_static, bm->map == nullptr ? "refused" : bm->wired ? "wired" : miss_plain == 0 ? "as mapped" : "static");
    if (bm->map == nullptr) {
        IODelete(bm, NMXBarMap, 1);
        return nullptr;
    }
    *phys = bm->map->getPhysicalAddress();
    *size = bm->map->getLength();
    *handle = bm;
    return (void *)(uintptr_t)bm->map->getVirtualAddress();
}

extern "C" void nmx_xnu_pci_unmap_bar(void *handle)
{
    NMXBarMap *bm = (NMXBarMap *)handle;
    if (bm == nullptr)
        return;
    if (bm->wired)
        bm->map->wireRange(kIODirectionNone, 0, bm->map->getLength());
    bm->map->release();
    IODelete(bm, NMXBarMap, 1);
}

extern "C" int nmx_xnu_pci_bar_info(void *pci, int bar_reg, uint64_t *phys, uint64_t *size, int *is_io)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (d == nullptr)
        return 0;
    IODeviceMemory *mem = d->getDeviceMemoryWithRegister((UInt8)bar_reg);
    if (mem == nullptr)
        return 0;
    *phys = mem->getPhysicalAddress();
    *size = mem->getLength();
    *is_io = (d->configRead32((UInt8)bar_reg) & 1) != 0;
    return 1;
}

/* ---- interrupts --------------------------------------------------------------------------------------------------- */

/* the owner of an interrupt event source must be an OSObject; this one carries the driver's handler */
class NMXIrq : public OSObject {
    OSDeclareDefaultStructors(NMXIrq)
public:
    IOWorkLoop *wl;
    IOInterruptEventSource *es;
    void (*handler)(void *);
    void *arg;
    volatile SInt32 delivered;
    volatile SInt32 done;      /* handler returns: fewer than delivered while one runs (or hangs) */
    /* nmxtrace: interrupts per second, a heartbeat in NVRAM, and a guard against an interrupt storm */
    uint64_t winStart;
    uint32_t winCount, lastRate;
    bool stormed;
    thread_call_t hb;
    thread_call_t gthb;     /* lnl-0011 nmxgthb */
    /* lnl-0039: heartbeat progress, read by the event-log writer: stage reached and when the current run began */
    volatile uint32_t hbStage;
    volatile uint64_t hbEnterAbs, hbArmAbs;
    thread_call_t evw;      /* lnl-0027 event-log writer, every 250 ms */
    uint32_t evwSlot;
    uint64_t evwLastNs;     /* lnl-0028 */
    uint32_t gthbTicks, gthbMax, gthbElapsed;
    volatile uint64_t lastIrqAbs;   /* lnl-0019 */
    IOPCIDevice *pci;       /* for the heartbeat's config-space line */
    uint32_t hbTicks;
    bool initIrq() { delivered = 0; done = 0; winStart = 0; winCount = lastRate = 0; stormed = false; hb = nullptr; hbTicks = 0; gthb = nullptr; evw = nullptr; evwSlot = 0; evwLastNs = 0; gthbTicks = gthbMax = gthbElapsed = 0; lastIrqAbs = 0; return init(); }
};
OSDefineMetaClassAndStructors(NMXIrq, OSObject)

/*
 * nmxtrace heartbeat (Wildcat Lake: after the first panel modeset the whole Mac froze a few seconds later, at a
 * different step each start, with nothing saved to the log). Every 2 s for 60 s from the first GPU interrupt it writes
 * "t=<s> irqs=<total> rate=<last second>" to NVRAM (nullmoth-gpu-hb), so the next start shows how long the Mac lived
 * and whether the GPU's interrupt rate ran away.
 */
static void irq_heartbeat(thread_call_param_t p0, thread_call_param_t)
{
    NMXIrq *irq = (NMXIrq *)p0;
    char note[96];
    irq->hbTicks++;
    snprintf(note, sizeof(note), "t=%u irqs=%d done=%d rate=%u%s", irq->hbTicks * 2, irq->delivered, irq->done,
             irq->lastRate, irq->stormed ? " storm-guard-tripped" : "");
    IOLog("NullMoth GPU: heartbeat %s\n", note);
    if (irq->pci)
        IOLog("NullMoth GPU: pci command 0x%04x status 0x%04x\n", irq->pci->configRead16(kIOPCIConfigCommand),
              irq->pci->configRead16(kIOPCIConfigStatus));
    if (nmx_irq_state_hook) {
        char regs[256];
        if (nmx_irq_state_hook(regs, sizeof(regs)) > 0)
            IOLog("NullMoth GPU: irq registers %s\n", regs);
    }
    nmx_xnu_nvram_note("nullmoth-gpu-hb", note);
    if (irq->hbTicks < 30) {
        uint64_t d;
        clock_interval_to_deadline(2000, kMillisecondScale, &d);
        thread_call_enter_delayed(irq->hb, d);
    }
}

/*
 * lnl-0011 GT power heartbeat, independent of nmxtrace (whose flight log adds enough load to disturb the GPU): with the
 * boot argument nmxgthb=<seconds> (capped at 7200), every 2 s for the first minute after the first GPU interrupt and every 30 s after that, it writes
 * "t=<s> i=<interrupts>|<gt>:<RCn> <rc6 residency> <forcewake ack>..." to NVRAM (nullmoth-gpu-gthb). Lunar Lake froze
 * 2-8 s after attach when the render GT was allowed into RC6; the last line kept across the freeze shows the GT state.
 */
static void gt_heartbeat(thread_call_param_t p0, thread_call_param_t)
{
    /* lnl-0014: lines appended to /Users/Shared/nmx-gthb.log (synced per line) instead of NVRAM, which kept nothing
     * written from the kernel across a restart. Every 2 s for the first minute, then every 10 s; each start begins
     * with a "start" line, so the lines before the next "start" are the last ones a frozen start wrote. */
    NMXIrq *irq = (NMXIrq *)p0;
    irq->hbEnterAbs = mach_absolute_time();
    irq->hbStage = 1;
    char note[600], gts[480];   /* lnl-0026: room for the engine and display fields */
    clock_sec_t cs = 0;
    clock_usec_t cu = 0;
    clock_get_calendar_microtime(&cs, &cu);
    uint64_t up_ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &up_ns);
    if (irq->gthbTicks == 0) {
        snprintf(note, sizeof(note), "=== start cal=%lu up=%llu\n", (unsigned long)cs, up_ns / 1000000000ull);
        nmx_file_line("/Users/Shared/nmx-gthb.log", note, 1);
    }
    irq->gthbTicks++;
    irq->gthbElapsed += 2;   /* seconds since the first interrupt; lnl-0026: every 2 s for the whole run */
    {   /* lnl-0019: written before any GPU register is read: if a start's lines end on "pre", that read never returned
         * (a CPU stalled on GPU MMIO). irq done < delivered = a handler still running; lastirq = ms since the last one */
        uint64_t li = irq->lastIrqAbs, now = mach_absolute_time(), ms = 0;
        if (li && now > li) {
            absolutetime_to_nanoseconds(now - li, &ms);
            ms /= 1000000;
        }
        snprintf(note, sizeof(note), "pre up=%llu del=%d done=%d lastirq=%llums\n", up_ns / 1000000000ull,
                 irq->delivered, irq->done, ms);
        irq->hbStage = 2;
        nmx_file_line("/Users/Shared/nmx-gthb.log", note, 0);
    }
    irq->hbStage = 3;
    gts[0] = 0;
    if (nmx_gt_state_hook)
        nmx_gt_state_hook(gts, sizeof(gts));
    irq->hbStage = 4;
    snprintf(note, sizeof(note), "cal=%lu up=%llu t=%u i=%d%s\n", (unsigned long)cs, up_ns / 1000000000ull,
             irq->gthbElapsed, irq->delivered, gts);
    nmx_file_line("/Users/Shared/nmx-gthb.log", note, 0);
    irq->hbStage = 5;
    if (nmx_irq_src_hook) {   /* lnl-0015: which interrupt sources, cumulative */
        char src[900];
        int l = nmx_irq_src_hook(src, sizeof(src) - 2);
        if (l > 0) {
            src[l] = '\n';
            src[l + 1] = 0;
            nmx_file_line("/Users/Shared/nmx-gthb.log", src, 0);
        }
    }
    irq->hbStage = 6;
    {   /* lnl-0030: frame path counters (override/src/nmx_fb_bridge.c) */
        char fbl[320];
        int l = nmx_fb_diag(fbl, (int)sizeof(fbl) - 2);
        irq->hbStage = 7;
        unsigned jq = 0, jd = 0;
        nmx_file_job_stats(&jq, &jd);   /* lnl-0036 */
        if (l > 0 && l < (int)sizeof(fbl) - 40)
            l += snprintf(fbl + l, sizeof(fbl) - 2 - l, " | logq=%u drop=%u", jq, jd);
        if (l > 0) {
            fbl[l] = '\n';
            fbl[l + 1] = 0;
            nmx_file_line("/Users/Shared/nmx-gthb.log", fbl, 0);
        }
    }
    if (irq->gthbElapsed < irq->gthbMax) {
        uint64_t d;
        clock_interval_to_deadline(2000, kMillisecondScale, &d);
        irq->hbArmAbs = d;
        thread_call_enter_delayed(irq->gthb, d);
    }
    irq->hbStage = 8;
}

/* lnl-0039: " hb=<stage>/<ms>": stage 8 = idle, ms = how late its next run is (0 = not due yet); stage 1-7 = running
   that long (1 entered, 2 before the "pre" line, 3 after it, 4 after GT registers, 5 after the cal line, 6 after IRQ
   sources, 7 after fb counters). 2026-11-21 13:03, 2026-11-22 13:37 and 20:37: the heartbeat went silent 8-17 s before
   the total freeze while this event log kept running. */
static int hb_state(NMXIrq *irq, char *buf, unsigned len)
{
    uint64_t now = mach_absolute_time(), ns = 0;
    uint32_t st = irq->hbStage;
    if (st == 8) {
        uint64_t a = irq->hbArmAbs;
        if (a && now > a)
            absolutetime_to_nanoseconds(now - a, &ns);
    } else if (irq->hbEnterAbs && now > irq->hbEnterAbs) {
        absolutetime_to_nanoseconds(now - irq->hbEnterAbs, &ns);
    }
    return snprintf(buf, len, " hb=%u/%llu", st, ns / 1000000ull);
}

/*
 * lnl-0027: every 250 ms the newest GPU events (exec, bind, submit, BO free) go into one 8 KiB slot of the fixed
 * 32 MiB file /Users/Shared/nmx-evlog.txt, slot = write count mod 4096 (lnl-0028), so it holds the last ~17 min and
 * a freeze loses at most 250 ms. Each slot starts "#w=<count> up=<ms> late=<ms>" (late = how much later than
 * 250 ms after the previous slot this one ran: a stalled system shows up as a large late); read slots in w order.
 */
#define NMX_EVW_SLOT 8192u
#define NMX_EVW_SLOTS 4096u   /* lnl-0028: 32 MiB, ~17 min, so a stall the user reports later is still there */
static void udp_watchdog(void);   /* lnl-0071 */
static void ev_writer(thread_call_param_t p0, thread_call_param_t)
{
    NMXIrq *irq = (NMXIrq *)p0;
    udp_watchdog();
    char *buf = (char *)IOMallocData(NMX_EVW_SLOT);
    if (buf != nullptr) {
        uint64_t up_ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &up_ns);
        uint64_t late = irq->evwLastNs && up_ns > irq->evwLastNs + 250000000ull ? (up_ns - irq->evwLastNs - 250000000ull) / 1000000ull : 0;
        irq->evwLastNs = up_ns;
        clock_sec_t hcs; clock_usec_t hcus;
        clock_get_calendar_microtime(&hcs, &hcus);
        char qs[900];   /* lnl-0061: was 700 */
        int qn = nmx_file_job_state(qs, sizeof(qs));   /* lnl-0037: writer queues (line = heartbeat appends, ev = this log) */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            qn += nmx_preempt_state(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0038: " pv=<imbalances>/<repaired>" */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            qn += nmx_qos_state(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0053 */
        if (qn > 0 && (unsigned)qn < sizeof(qs) && nmx_dq_state_hook)
            qn += nmx_dq_state_hook(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0055 */
        if (qn > 0 && (unsigned)qn < sizeof(qs) && nmx_bcs_state_hook)
            qn += nmx_bcs_state_hook(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0061 */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            qn += nmx_fb_flp_state(qs + qn, (int)(sizeof(qs) - (unsigned)qn));   /* lnl-0060 */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            qn += hb_state(irq, qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0039 */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            qn += nmx_mmio_state(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0040 */
        if (qn > 0 && (unsigned)qn < sizeof(qs))
            if (nmx_lrc_state_hook) qn += nmx_lrc_state_hook(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0041 */
        if (qn > 0 && (unsigned)qn < sizeof(qs) && nmx_ptscan_hook)
            qn += nmx_ptscan_hook(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0042: scans 16 live page tables per slot */
        if (qn > 0 && (unsigned)qn < sizeof(qs)) {   /* lnl-0043: non-write-back pages zeroed/copied through the WB view */
            extern volatile uint64_t nmx_zw_nonwb;
            extern volatile uint64_t nmx_pool_young, nmx_pool_reused;   /* lnl-0044 */
            qn += snprintf(qs + qn, sizeof(qs) - (unsigned)qn, " zw=%llu pq=%llu/%llu", (unsigned long long)nmx_zw_nonwb,
                     (unsigned long long)nmx_pool_young, (unsigned long long)nmx_pool_reused);
            if (qn > 0 && (unsigned)qn < sizeof(qs) && nmx_tlb_state_hook)
                nmx_tlb_state_hook(qs + qn, sizeof(qs) - (unsigned)qn);   /* lnl-0045 */
        }
        {   /* lnl-0094: memory state at the end of the header (the tlb hook's length is not in qn) */
            size_t ql = strnlen(qs, sizeof(qs));
            if (qn > 0 && ql < sizeof(qs) - 1)
                (void)nmx_vm_state(qs + ql, (unsigned)(sizeof(qs) - ql));
        }
        {
            char pl[224];
            for (int k = 0; k < 4 && nmx_preempt_next_line(pl, sizeof(pl)) > 0; k++) {
                IOLog("NullMoth: %s", pl);
                char ln[288];
                snprintf(ln, sizeof(ln), "cal=%lu up=%llu %s", (unsigned long)hcs, up_ns / 1000000000ull, pl);
                nmx_file_line("/Users/Shared/nmx-preempt.log", ln, 0);
            }
        }
        int n = snprintf(buf, NMX_EVW_SLOT, "#w=%u up=%llu late=%llu cal=%lu.%03u%s\n", irq->evwSlot, up_ns / 1000000ull, late,
                         (unsigned long)hcs, (unsigned)(hcus / 1000u), qs);
        if (nmx_disp_hook && n > 0 && (unsigned)n < NMX_EVW_SLOT - 2)
            n += nmx_disp_hook(buf + n, NMX_EVW_SLOT - 2 - (unsigned)n);
        if (nmx_ev_dump_hook && n > 0 && (unsigned)n < NMX_EVW_SLOT - 2)
            n += nmx_ev_dump_hook(buf + n, NMX_EVW_SLOT - 2 - (unsigned)n);
        for (unsigned i = (unsigned)n; i < NMX_EVW_SLOT - 1; i++)
            buf[i] = ' ';
        buf[NMX_EVW_SLOT - 1] = '\n';
        /* lnl-0034: the slot follows wall-clock time (250 ms each), not this boot's count: a new boot overwrites the
           oldest slots instead of the previous boot's last ones (the 2026-11-21 07:57 freeze lost its final slots) */
        clock_sec_t cs; clock_usec_t cus;
        clock_get_calendar_microtime(&cs, &cus);
        uint64_t q = ((uint64_t)cs * 1000ull + cus / 1000u) / 250ull;
        nmx_file_write_at("/Users/Shared/nmx-evlog.txt", (long long)(q % NMX_EVW_SLOTS) * NMX_EVW_SLOT, buf,
                          NMX_EVW_SLOT);
        IOFreeData(buf, NMX_EVW_SLOT);
    }
    irq->evwSlot++;
    uint64_t d;
    clock_interval_to_deadline(250, kMillisecondScale, &d);
    thread_call_enter_delayed(irq->evw, d);
}

/*
 * lnl-0052: LIVE UDP TELEMETRY. Every 20 ms one plain-ASCII datagram (<= 1400 bytes) goes to the 9320
 * (192.168.0.232:47350; boot-arg nmxudp=<n> = 192.168.0.<n>, nmxudp=0xAABBCCDD = any IPv4, nmxudp=0 off), so a hard freeze shows its last
 * ~20 ms instead of the evlog's last 250 ms disk slot. Line 1: "U seq up_us irq= done= evs=" + writer queues, preempt
 * balance, heartbeat stage, max MMIO, EVERY in-flight MMIO per CPU with its age in us (M<cpu>=reg/kind/age/caller),
 * LRC/TLB counters. Then the newest events (at most 10) since the previous datagram, from a private cursor (the evlog's
 * own cursor is untouched). Sent from a thread call with MSG_DONTWAIT: never blocks; errors only counted.
 */
static socket_t gUdpSo;
static struct sockaddr_in gUdpDst, gUdpDst2;   /* lnl-0060: gUdpDst2 = the Pi (192.168.0.20) unless nmxudp overrides */
static bool gUdpTwo;
static thread_call_t gUdpCall;
static uint32_t gUdpSeq, gUdpErr, gUdpLastErr;
/* lnl-0071: the sender blocked for good inside sock_send (Wi-Fi output path) about 11 min after a boot
 * (spindump: 'thread call high #2' in udp_fire, last ran ~50 min earlier), so telemetry stopped and a
 * high-priority thread-call thread was lost. The sender records (thread_call_allocate_with_priority is
 * not exported to kexts, so it keeps the default thread call)
 * when each pass starts, and ev_writer (every 250 ms) restarts it on a fresh socket and thread call if a
 * pass has been running for over 3 s. The stuck thread is abandoned (a blocked send cannot be cancelled). */
static volatile uint64_t gUdpFireStart;
static uint32_t gUdpRestarts;
static NMXIrq *gUdpIrq;
static uint64_t gUdpCursor;
static char gUdpBuf[1400];
static void udp_fire(thread_call_param_t p0, thread_call_param_t)
{
    NMXIrq *irq = (NMXIrq *)p0;
    gUdpFireStart = mach_absolute_time();
    if (gUdpSo == nullptr) {
        if (sock_socket(PF_INET, SOCK_DGRAM, IPPROTO_UDP, nullptr, nullptr, &gUdpSo) != 0) gUdpSo = nullptr;
    }
    if (gUdpSo != nullptr) {
        uint64_t up_ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &up_ns);
        char *b = gUdpBuf; const unsigned cap = sizeof(gUdpBuf);
        int n = snprintf(b, cap, "U %u %llu irq=%d done=%d err=%u/%u/r%u", gUdpSeq, up_ns / 1000ull, (int)irq->delivered,
                         (int)irq->done, gUdpErr, gUdpLastErr, gUdpRestarts);
        if (n > 0 && (unsigned)n < cap) n += nmx_file_job_state(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap) n += nmx_preempt_state(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap) n += nmx_qos_state(b + n, cap - (unsigned)n);   /* lnl-0053 */
        if (n > 0 && (unsigned)n < cap && nmx_dq_state_hook) n += nmx_dq_state_hook(b + n, cap - (unsigned)n);   /* lnl-0055 */
        if (n > 0 && (unsigned)n < cap && nmx_bcs_state_hook) n += nmx_bcs_state_hook(b + n, cap - (unsigned)n);   /* lnl-0061 */
        if (n > 0 && (unsigned)n < cap) n += pwr_state(b + n, cap - (unsigned)n);       /* lnl-0054 */
        if (n > 0 && (unsigned)n < cap) n += nmx_fb_sys_state(b + n, (int)(cap - (unsigned)n));   /* lnl-0057 */
        if (n > 0 && (unsigned)n < cap) n += nmx_fb_flp_state(b + n, (int)(cap - (unsigned)n));   /* lnl-0060 */
        if (n > 0 && (unsigned)n < cap) n += hb_state(irq, b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap) n += nmx_mmio_state(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap) n += nmx_mmio_state_all(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap && nmx_lrc_state_hook) n += nmx_lrc_state_hook(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap && nmx_tlb_state_hook) n += nmx_tlb_state_hook(b + n, cap - (unsigned)n);
        if (n > 0 && (unsigned)n < cap) n += nmx_gup_state(b + n, cap - (unsigned)n);   /* lnl-0073 */
        if (n > 0 && (unsigned)n < cap) n += nmx_unwire_state(b + n, cap - (unsigned)n);   /* lnl-0074 */
        if (n > 0 && (unsigned)n < cap) n += nmx_vm_state(b + n, cap - (unsigned)n);   /* lnl-0094 */
        if (n > 0 && (unsigned)n < cap - 1) b[n++] = '\n';
        if (n > 0 && (unsigned)n < cap - 8 && nmx_ev_peek_hook) n += nmx_ev_peek_hook(b + n, cap - (unsigned)n, &gUdpCursor, 10);
        if (n > (int)cap) n = (int)cap;
        if (n > 0) {
            struct iovec iov = { b, (size_t)n };
            struct msghdr m = {};
            m.msg_name = &gUdpDst; m.msg_namelen = sizeof(gUdpDst);
            m.msg_iov = &iov; m.msg_iovlen = 1;
            size_t sent = 0;
            errno_t e = sock_send(gUdpSo, &m, MSG_DONTWAIT, &sent);
            if (e) { gUdpErr++; gUdpLastErr = (uint32_t)e; }
            if (gUdpTwo) {   /* lnl-0060: same datagram to the Pi, which stays on the home LAN */
                struct iovec iov2 = { b, (size_t)n };
                struct msghdr m2 = {};
                m2.msg_name = &gUdpDst2; m2.msg_namelen = sizeof(gUdpDst2);
                m2.msg_iov = &iov2; m2.msg_iovlen = 1;
                size_t sent2 = 0;
                errno_t e2 = sock_send(gUdpSo, &m2, MSG_DONTWAIT, &sent2);
                if (e2) { gUdpErr++; gUdpLastErr = (uint32_t)e2; }
            }
        }
        gUdpSeq++;
    }
    gUdpFireStart = 0;
    uint64_t d;
    clock_interval_to_deadline(20, kMillisecondScale, &d);
    thread_call_enter_delayed(gUdpCall, d);
}
static void udp_start(NMXIrq *irq)
{
    /* nmxudp=0 off; nmxudp=1..255 = 192.168.0.<n>; nmxudp=0xAABBCCDD = that IPv4 (numeric boot-arg only) */
    uint32_t ip = (192u << 24) | (168u << 16) | (0u << 8) | 232u;   /* the 9320 */
    uint32_t v = 0;
    gUdpTwo = true;   /* lnl-0060: default = the 9320 AND the Pi */
    if (PE_parse_boot_argn("nmxudp", &v, sizeof(v))) {
        if (v == 0) { IOLog("NullMoth: UDP telemetry off (nmxudp=0)\n"); return; }
        ip = v <= 255 ? ((192u << 24) | (168u << 16) | v) : v;
        gUdpTwo = false;   /* an explicit nmxudp names the one destination */
    }
    gUdpDst.sin_len = sizeof(gUdpDst);
    gUdpDst.sin_family = AF_INET;
    gUdpDst.sin_port = htons(47350);
    gUdpDst.sin_addr.s_addr = htonl(ip);
    gUdpDst2 = gUdpDst;
    gUdpDst2.sin_addr.s_addr = htonl((192u << 24) | (168u << 16) | (0u << 8) | 20u);   /* the Pi */
    if (gUdpTwo) IOLog("NullMoth: UDP telemetry also to 192.168.0.20:47350 (lnl-0060)\n");
    gUdpIrq = irq;
    if ((gUdpCall = thread_call_allocate(udp_fire, irq)) == nullptr) return;
    IOLog("NullMoth: UDP telemetry every 20 ms to %u.%u.%u.%u:47350 (lnl-0052)\n", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
    uint64_t d;
    clock_interval_to_deadline(1000, kMillisecondScale, &d);
    thread_call_enter_delayed(gUdpCall, d);
}

static void udp_watchdog(void)   /* lnl-0071: called from ev_writer every 250 ms */
{
    uint64_t t0 = gUdpFireStart, now = mach_absolute_time(), ns;
    if (t0 == 0 || gUdpCall == nullptr || now < t0) return;
    absolutetime_to_nanoseconds(now - t0, &ns);
    if (ns < 3000000000ull) return;
    thread_call_t fresh = thread_call_allocate(udp_fire, gUdpIrq);
    if (fresh == nullptr) return;
    gUdpRestarts++;
    IOLog("NullMoth: lnl-0071 UDP send blocked %llu ms; restarting telemetry on a new socket (restart %u)\n",
          ns / 1000000ull, gUdpRestarts);
    gUdpSo = nullptr;          /* the old socket stays with the blocked thread */
    gUdpFireStart = 0;
    gUdpCall = fresh;
    uint64_t d;
    clock_interval_to_deadline(100, kMillisecondScale, &d);
    thread_call_enter_delayed(gUdpCall, d);
}

static void irq_action(OSObject *owner, IOInterruptEventSource *src, int count)
{
    NMXIrq *irq = OSDynamicCast(NMXIrq, owner);
    if (irq) {
        irq->lastIrqAbs = mach_absolute_time();
        if (OSIncrementAtomic(&irq->delivered) == 0) {
            IOLog("NullMoth GPU: first interrupt delivered\n");
            udp_start(irq);   /* lnl-0052 */
            uint32_t secs = 0;
            if (PE_parse_boot_argn("nmxgthb", &secs, sizeof(secs)) && secs > 0 &&
                (irq->gthb = thread_call_allocate(gt_heartbeat, irq)) != nullptr) {
                irq->gthbMax = 7 * 86400;   /* lnl-0026: nmxgthb=<any> now just switches it on; runs a week */
                uint64_t d;
                clock_interval_to_deadline(2000, kMillisecondScale, &d);
                thread_call_enter_delayed(irq->gthb, d);
                if (gEvBurstCall == nullptr && (gEvBurstCall = thread_call_allocate(ev_burst_fn, nullptr)) != nullptr)
                    nmx_ev_kick_hook = ev_kick;   /* lnl-0095 */
                if ((irq->evw = thread_call_allocate(ev_writer, irq)) != nullptr) {   /* lnl-0027 */
                    clock_interval_to_deadline(250, kMillisecondScale, &d);
                    thread_call_enter_delayed(irq->evw, d);
                }
            }
            if (nmx_trace_get_level() > 0 && (irq->hb = thread_call_allocate(irq_heartbeat, irq)) != nullptr) {
                uint64_t d;
                clock_interval_to_deadline(2000, kMillisecondScale, &d);
                thread_call_enter_delayed(irq->hb, d);
            }
        }
        if (nmx_trace_get_level() > 0) {
            uint64_t now = mach_absolute_time(), sec;
            nanoseconds_to_absolutetime(1000000000ull, &sec);
            if (now - irq->winStart >= sec) {
                irq->lastRate = irq->winCount;
                irq->winStart = now;
                irq->winCount = 0;
            }
            /* more than 50000 a second: a source nobody acknowledges. Stop it before it takes the Mac down. */
            if (++irq->winCount > 50000 && !irq->stormed) {
                irq->stormed = true;
                IOLog("NullMoth GPU: interrupt storm (%u in under a second, %d in all): GPU interrupts disabled\n",
                      irq->winCount, irq->delivered);
                char note[96];
                snprintf(note, sizeof(note), "storm: %u/s after %d interrupts, GPU interrupts disabled",
                         irq->winCount, irq->delivered);
                nmx_xnu_nvram_note("nullmoth-gpu-hb", note);
                src->disable();
                return;
            }
        }
        int pl = nmx_preempt_enter();
        irq->handler(irq->arg);
        nmx_preempt_exit(pl, 4, (uintptr_t)irq->handler, 0);
        OSIncrementAtomic(&irq->done);
    }
}

/* the IOKit interrupt index of the n-th message-signalled vector (vector >= 0) or of the legacy line (vector < 0) */
static int interrupt_index(IOPCIDevice *d, int vector)
{
    int n = 0, legacy = -1;
    for (int index = 0; ; index++) {
        int type = 0;
        if (d->getInterruptType(index, &type) != kIOReturnSuccess)
            break;
        if (type & kIOInterruptTypePCIMessaged) {
            if (n == vector)
                return index;
            n++;
        } else if (legacy < 0) {
            legacy = index;
        }
    }
    return vector < 0 ? legacy : -1;
}

static int count_messaged(IOPCIDevice *d)
{
    int n = 0;
    for (int index = 0; ; index++) {
        int type = 0;
        if (d->getInterruptType(index, &type) != kIOReturnSuccess)
            break;
        if (type & kIOInterruptTypePCIMessaged)
            n++;
    }
    return n;
}

/*
 * IOPCIFamily publishes only the legacy line until a driver asks for message-signalled vectors. An SR-IOV virtual
 * function has no legacy line at all (its INTx pin is hard-wired to 0), so without this a VF never interrupts: GuC
 * replies were polled and no fence ever signalled. One MSI vector is asked for, which is what Linux's xe uses.
 */
extern "C" int nmx_xnu_pci_msi_count(void *pci)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (d == nullptr)
        return 0;
    int n = count_messaged(d);
    if (n == 0 && d->findPCICapability(kIOPCIMSICapability) != 0) {
        IOReturn r = d->configureInterrupts(kIOInterruptTypePCIMessaged, 1, 1);
        n = count_messaged(d);
        IOLog("NullMoth GPU: MSI requested (configureInterrupts 0x%x): %d message-signalled vector(s)\n", r, n);
    }
    return n;
}

extern "C" int nmx_xnu_pci_irq_setup(void *pci, int vector, void (*handler)(void *), void *arg, void **cookie)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    *cookie = nullptr;
    if (d == nullptr)
        return kIOReturnNotFound;
    int index = interrupt_index(d, vector);
    if (index < 0)
        return kIOReturnNotFound;
    NMXIrq *irq = OSTypeAlloc(NMXIrq);
    if (irq == nullptr || !irq->initIrq()) {
        if (irq)
            irq->release();
        return kIOReturnNoMemory;
    }
    irq->handler = handler;
    irq->arg = arg;
    irq->pci = d;
    irq->wl = IOWorkLoop::workLoop();
    if (irq->wl == nullptr) {
        irq->release();
        return kIOReturnNoMemory;
    }
    irq->es = IOInterruptEventSource::interruptEventSource(irq, irq_action, d, index);
    if (irq->es == nullptr || irq->wl->addEventSource(irq->es) != kIOReturnSuccess) {
        if (irq->es)
            irq->es->release();
        irq->wl->release();
        irq->release();
        return kIOReturnError;
    }
    irq->es->enable();
    *cookie = irq;
    return 0;
}

static IOReturn drain_action(OSObject *, void *, void *, void *, void *)
{
    return kIOReturnSuccess;
}

/* the work loop gate is held while a handler runs, so taking it once waits for that handler */
extern "C" void nmx_xnu_pci_irq_drain(void *cookie)
{
    NMXIrq *irq = (NMXIrq *)cookie;
    if (irq != nullptr && irq->wl != nullptr)
        irq->wl->runAction(drain_action, irq);
}

extern "C" void nmx_xnu_pci_irq_enable(void *cookie, int on)
{
    NMXIrq *irq = (NMXIrq *)cookie;
    if (irq == nullptr)
        return;
    if (on)
        irq->es->enable();
    else
        irq->es->disable();
}

extern "C" void nmx_xnu_pci_irq_teardown(void *cookie)
{
    NMXIrq *irq = (NMXIrq *)cookie;
    if (irq == nullptr)
        return;
    irq->es->disable();
    irq->wl->removeEventSource(irq->es);
    irq->es->release();
    irq->wl->release();
    irq->release();
}

/* ---- lookup and ROM ----------------------------------------------------------------------------------------------- */

extern "C" void *nmx_xnu_pci_find(uint32_t domain, uint8_t bus, uint8_t dev, uint8_t func)
{
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (match == nullptr)
        return nullptr;
    IOPCIDevice *found = nullptr;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (it == nullptr)
        return nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
        if (d && d->getBusNumber() == bus && d->getDeviceNumber() == dev && d->getFunctionNumber() == func) {
            found = d;
            break;
        }
    }
    it->release();
    return found;
}

/*
 * The expansion ROM: the platform firmware (and OpenCore) publish the image of a GPU's option ROM as the
 * "vbios" / "ATY,bin_image" properties on some systems; otherwise the ROM BAR is read with decoding enabled briefly.
 */
extern "C" size_t nmx_xnu_pci_rom(void *pci, void *buf, size_t max)
{
    IOPCIDevice *d = (IOPCIDevice *)pci;
    if (d == nullptr || buf == nullptr)
        return 0;
    static const char *const props[] = { "vbios", "ATY,bin_image", "rom", nullptr };
    for (int i = 0; props[i]; i++) {
        OSData *data = OSDynamicCast(OSData, d->getProperty(props[i]));
        if (data && data->getLength() > 0) {
            size_t n = data->getLength() < max ? data->getLength() : max;
            memcpy(buf, data->getBytesNoCopy(), n);
            return n;
        }
    }
    uint32_t rombar = d->configRead32(kIOPCIConfigExpansionROMBase);
    uint64_t base = rombar & ~0x7ffULL;
    if (base == 0)
        return 0;
    d->configWrite32(kIOPCIConfigExpansionROMBase, rombar | 1);
    void *h = nullptr;
    void *va = nmx_xnu_map_phys(base, max, NMX_CACHE_UC, &h);
    size_t n = 0;
    if (va) {
        const uint8_t *p = (const uint8_t *)va;
        if (p[0] == 0x55 && p[1] == 0xaa) {
            n = (size_t)p[2] * 512;
            if (n == 0 || n > max)
                n = max;
            memcpy(buf, va, n);
        }
        nmx_xnu_unmap(h);
    }
    d->configWrite32(kIOPCIConfigExpansionROMBase, rombar);
    return n;
}
