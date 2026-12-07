/*
 * The display bridge, IOKit side: an IOFramebuffer whose VRAM is the scan-out buffer the DRM side lit
 * (override/src/nmx_fb_bridge.c). WindowServer draws into it and the GPU's display engine scans it out; there is no
 * copy. One mode (the largest connected output's), XRGB8888.
 *
 * The IOFramebuffer behaviour (one fixed mode, timing, power acknowledged at once, the colour answers WindowServer
 * asks, a 60 Hz timer as the VBL until the display interrupt is wired) is the same as NMIntelFB's, which met the
 * same WindowServer.
 */
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <pexpert/pexpert.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/graphics/IODisplay.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <kern/thread_call.h>
#include <sys/proc.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSString.h>
#include "nmx_port.h"

/* IOLog (FBLOG) also goes to the flight recorder (xnu/nmx_flight.cpp) */
extern "C" void nmx_flight_iolog(const char *fmt, ...) __printflike(1, 2);
#define IOLog nmx_flight_iolog

extern "C" void nmx_trace(const char *what, long val);    /* bsdcompat/src/nmx_trace.c: off unless nmxtrace is set */
extern "C" int nmx_xnu_nvram_int(const char *key);    /* xnu/nmx_kext.cpp */
/*
 * Bring-up bisection of the freeze that follows IOFramebuffer::start on Wildcat Lake (the display itself runs fine:
 * nullmoth-fbstop=1 kept the Mac alive with the pipe running). NVRAM nullmoth-fbflags, read when the framebuffer
 * is created: 0x1 = not the console device, 0x2 = no software vblank timer, 0x4 = no power driver for the framebuffer,
 * 0x8 = keep the firmware's boot framebuffer (as -nmxkeepndrv), 0x10 = retire it before the GPU is offered to the
 * drivers instead of after the publish (xnu/nmx_kext.cpp), 0x20 = IOFramebuffer's own power handling (below),
 * 0x40 = retire it after the modeset but before NMXGPU's framebuffer starts: retired after the start, with 0x20,
 * IOFramebuffer::terminate's group notification reached AppleUpstreamUserClient on the new framebuffer, which
 * panicked on NULL in fbNotificationOccurred (test 29).
 */
enum { kFbNoConsole = 0x1, kFbNoVblank = 0x2, kFbNoPower = 0x4, kFbKeepBootFb = 0x8, kFbRetireEarly = 0x10,
       kFbIOGraphicsPower = 0x20, kFbRetireBeforeStart = 0x40, kFbAccelHead = 0x200 };

#define FBLOG(fmt, ...) IOLog("NullMoth display: " fmt "\n", ##__VA_ARGS__)

/*
 * nullmoth-fbflags 0x200 (bring-up): the panel framebuffer is NMXAccel's head 0, so WindowServer composites on the GPU
 * (ericek111's NMXVGAFB contract, vibe-nullmoth-xe3-qemu part 4, on a real Intel display engine): class NMXIntelGPUFB
 * (CoreDisplay's IOPresentment wants the vendor in the class name; NMXAccel watches for it), head-0 properties, the
 * VRAM grants of nvrm_vram_abi.h (contiguous system memory for WindowServer's display surfaces), the live scan-out in
 * stolen memory, NMXVGAFBOpen + nmxHeadOpened when WindowServer opens it, and NMXGPU's display hold released by the
 * accelerator's nmxDisplayReady (xnu/nmx_kext.cpp) instead of at the publish.
 */
#define NVRM_VRAM_ABI_VERSION 2u
struct NVRMVramRequest {
    unsigned int version, flags;
    unsigned long long size, actualSize, phys;
    void *kva, *handle;
    unsigned long long mappedTotal;
    unsigned int width, height, pitch;
    unsigned long long allocationCookie;
};
extern "C++" void nmx_gpu_accel_armed(IOService *gpu);   /* xnu/nmx_kext.cpp: releases the display hold */
/* lnl-0031: set by NMXGPU::setPowerState after a system resume; the head then signals a connect change (kickFire) */
extern "C" { volatile int nmx_fb_resume_kick = 0; }

static constexpr unsigned kVramSlots = 4;                   /* WindowServer's three display surfaces and a spare */
static constexpr unsigned long long kVramBudget = 512ull << 20;
static IOBufferMemoryDescriptor *gVramSlot[kVramSlots];
static volatile UInt32 gVramSlotBusy = 0;
static unsigned long long gVramSlotBytes = 0;
static IOLock *gVramLock = nullptr;
static volatile SInt64 gVramUsed = 0, gVramCookie = 0;

/* reserved at start, while memory is unfragmented (ericek111's 0046: a late 20 MB contiguous run was not found) */
static void nmxVramReserve(unsigned long long slotBytes)
{
    if (!gVramLock && !(gVramLock = IOLockAlloc())) return;
    IOLockLock(gVramLock);
    if (!gVramSlotBytes) {
        unsigned n = 0;
        for (; n < kVramSlots; n++)
            if (!(gVramSlot[n] = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                      kIODirectionInOut | kIOMemoryPhysicallyContiguous, slotBytes, 0x000000FFFFFFF000ull))) break;
        if (n) gVramSlotBytes = slotBytes;
        for (unsigned i = n; i < kVramSlots; i++) gVramSlotBusy |= 1u << i;
        FBLOG("VRAM: %u of %u slots of %llu bytes reserved", n, kVramSlots, slotBytes);
    }
    IOLockUnlock(gVramLock);
}

static IOReturn nmxVramAlloc(NVRMVramRequest *r)
{
    const unsigned long long want = (r->size + PAGE_SIZE - 1) & ~(unsigned long long)(PAGE_SIZE - 1);
    if (!want) return kIOReturnBadArgument;
    if ((unsigned long long)OSAddAtomic64((SInt64)want, &gVramUsed) + want > kVramBudget) {
        OSAddAtomic64(-(SInt64)want, &gVramUsed);
        FBLOG("nvAllocVram(%llu): refused, budget spent", want);
        return kIOReturnNoSpace;
    }
    IOBufferMemoryDescriptor *b = nullptr;
    if (gVramLock && want <= gVramSlotBytes) {
        IOLockLock(gVramLock);
        for (unsigned i = 0; i < kVramSlots && !b; i++)
            if (!(gVramSlotBusy & (1u << i))) { gVramSlotBusy |= 1u << i; b = gVramSlot[i]; b->retain(); }
        IOLockUnlock(gVramLock);
    }
    if (!b) b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous, want, 0x000000FFFFFFF000ull);
    if (!b) {
        OSAddAtomic64(-(SInt64)want, &gVramUsed);
        FBLOG("nvAllocVram(%llu): no contiguous system memory", want);
        return kIOReturnNoMemory;
    }
    bzero(b->getBytesNoCopy(), want);
    r->handle = b; r->kva = b->getBytesNoCopy();
    r->phys = b->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
    r->actualSize = want;
    r->mappedTotal = (unsigned long long)gVramUsed;
    r->allocationCookie = (unsigned long long)OSAddAtomic64(1, &gVramCookie) + 1;
    nmx_trace("publish: accel: nvAllocVram (KB)", (long)(want >> 10));
    return kIOReturnSuccess;
}

static IOReturn nmxVramFree(NVRMVramRequest *r)
{
    IOBufferMemoryDescriptor *b = OSDynamicCast(IOBufferMemoryDescriptor, (OSObject *)r->handle);
    if (!b) return kIOReturnBadArgument;
    OSAddAtomic64(-(SInt64)(r->actualSize ? r->actualSize : b->getLength()), &gVramUsed);
    if (gVramLock) {
        IOLockLock(gVramLock);
        for (unsigned i = 0; i < kVramSlots; i++) if (gVramSlot[i] == b) gVramSlotBusy &= ~(1u << i);
        IOLockUnlock(gVramLock);
    }
    b->release();
    r->handle = nullptr; r->kva = nullptr; r->phys = 0; r->actualSize = 0; r->allocationCookie = 0;
    return kIOReturnSuccess;
}



static IOPMPowerState kFbPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
};
/*
 * nullmoth-fbflags 0x20 (bring-up): IOFramebuffer::setPowerState runs instead of the immediate acknowledgement. It is
 * what starts IOGraphics' controller thread, which opens the framebuffer (IOFBController::checkPowerWork ->
 * startAsync -> open -> enableController ...): with the immediate acknowledgement the Mac ran on but IOGraphics never
 * opened NMXGPU's framebuffer (test 26, not one enableController/getApertureRange). IOFramebuffer counts power in
 * IONDRVFramebuffer's three states (off, doze, on), passed to setAttribute(kIOPowerAttribute).
 */
static IOPMPowerState kFbPowerStates3[3] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, 0, 0, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMDeviceUsable | kIOPMMaxPerformance, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0,
      0, 0 },
};

/*
 * MeowXE3: laptop panel brightness (after NullMoth's NVRMBacklightHandler, NVRMFB). macOS gives the brightness keys and
 * slider to its built-in display, an AppleBacklightDisplay, which IOGraphics creates for a connection that reports
 * kIOConnectionBuiltIn and an LCD from getAppleSense(), provided a service named "backlight" existed when the first
 * framebuffer was opened (IOFramebuffer::open). This handler is that service, published below the framebuffer before
 * IOFramebuffer::start; IODisplay finds it (searchParameterHandlers) and offers "brightness" and "linear-brightness",
 * both percent of the panel's range. Levels are applied from a thread call: IODisplay calls doIntegerSet() with the
 * framebuffer lock held, and the display driver takes its modeset lock.
 */
static const SInt32 kNmxMinBacklight = 5;      /* never 0: some panels switch the backlight off completely */

class NMXBacklightHandler : public IODisplayParameterHandler {
    OSDeclareDefaultStructors(NMXBacklightHandler)
    void *fDev = nullptr;
    thread_call_t fApply = nullptr;
    volatile SInt32 fPending = -1;
    SInt32 fLevel = 100;
    /* NullMoth lnl-0050: keep the panel at the level macOS shows. A level set while the display driver is between
     * modeset steps (backlight off / no CRTC on the connector) is dropped by intel_backlight_set_acpi, and the boot
     * modeset can re-enable the backlight at another level (seen: 9% while macOS showed ~100%). fVerify compares the
     * panel level with IODisplay's "brightness" value and re-applies it: every second for 120 s after the display
     * appears and for 5 s after each change. */
    thread_call_t fVerify = nullptr;
    IODisplay *fDisplay = nullptr;
    volatile SInt32 fChecks = 0;
    UInt32 fFixes = 0;
    /* lnl-0056: the level macOS asked for. IODisplay's parameter dictionary is NOT updated when the user changes
     * brightness (it stays at its initial value, seen 0), so verifying against it fought every key press. */
    volatile SInt32 fWant = -1;
    SInt32 macValue() {
        if (!fDisplay) return -1;
        OSObject *o = fDisplay->copyProperty(gIODisplayParametersKey);
        OSDictionary *d = OSDynamicCast(OSDictionary, o);
        SInt32 v = -1;
        if (d) {
            OSDictionary *b = OSDynamicCast(OSDictionary, d->getObject(gIODisplayBrightnessKey));
            OSNumber *n = b ? OSDynamicCast(OSNumber, b->getObject(gIODisplayValueKey)) : nullptr;
            if (n) v = (SInt32)n->unsigned32BitValue();
        }
        OSSafeReleaseNULL(o);
        return v > 100 ? 100 : v;
    }
    void armVerify(SInt32 checks) {
        if (!fVerify) return;
        if (checks > fChecks) fChecks = checks;
        uint64_t dl; clock_interval_to_deadline(1, kSecondScale, &dl);
        thread_call_enter_delayed(fVerify, dl);
    }
    static void verifyFire(thread_call_param_t p, thread_call_param_t) {
        NMXBacklightHandler *me = (NMXBacklightHandler *)p;
        if (me->fPending < 0) {
            SInt32 want = me->fWant;
            int cur = -1;
            if (want >= 0 && nmx_fb_backlight(me->fDev, -1, &cur) == 0) {
                SInt32 eff = want < kNmxMinBacklight ? kNmxMinBacklight : want;
                if ((cur < eff - 2 || cur > eff + 2) && !(eff <= kNmxMinBacklight + 2 && cur <= kNmxMinBacklight + 2)) {
                    int err = nmx_fb_backlight(me->fDev, eff, nullptr);
                    me->fFixes++;
                    IOLog("NullMoth: backlight: panel at %d%% but macOS shows %d%% -> re-applied (%d), fix %u\n",
                          cur, (int)want, err, me->fFixes);
                    if (err == 0) me->fLevel = want;
                }
            }
        }
        if (OSDecrementAtomic(&me->fChecks) > 1) me->armVerify(0);
    }
    static void applyFire(thread_call_param_t p, thread_call_param_t) {
        NMXBacklightHandler *me = (NMXBacklightHandler *)p;
        SInt32 v;
        do { v = me->fPending; } while (!OSCompareAndSwap((UInt32)v, (UInt32)-1, (volatile UInt32 *)&me->fPending));
        if (v < 0) return;
        int err = nmx_fb_backlight(me->fDev, v < kNmxMinBacklight ? kNmxMinBacklight : v, nullptr);
        if (err == 0) me->fLevel = v;
        else IOLog("MeowXE3: backlight: setting %d%% failed (%d)\n", (int)v, err);
    }
public:
    static NMXBacklightHandler *withDev(void *dev, int level) {
        NMXBacklightHandler *h = OSTypeAlloc(NMXBacklightHandler);
        if (!h || !h->init()) { OSSafeReleaseNULL(h); return nullptr; }
        h->fDev = dev;
        h->fLevel = level >= 0 && level <= 100 ? level : 100;
        h->fApply = thread_call_allocate(applyFire, h);
        h->fVerify = thread_call_allocate(verifyFire, h);
        if (!h->fApply || !h->fVerify) { h->release(); return nullptr; }
        return h;
    }
    void free() override {
        if (fApply) { thread_call_cancel(fApply); while (!thread_call_free(fApply)) { thread_call_cancel(fApply); IOSleep(1); } fApply = nullptr; }
        if (fVerify) { fChecks = 0; thread_call_cancel(fVerify); while (!thread_call_free(fVerify)) { thread_call_cancel(fVerify); IOSleep(1); } fVerify = nullptr; }
        OSSafeReleaseNULL(fDisplay);
        IODisplayParameterHandler::free();
    }
    /* the display may have no IODisplayParameters yet; IODisplay::setProperties only accepts parameters listed there */
    bool setDisplay(IODisplay *display) override {
        if (!display) return false;
        OSObject *old = display->copyProperty(gIODisplayParametersKey);
        OSDictionary *cur = OSDynamicCast(OSDictionary, old);
        OSDictionary *params = cur ? OSDictionary::withDictionary(cur) : OSDictionary::withCapacity(2);
        OSSafeReleaseNULL(old);
        if (!params) return false;
        IODisplay::addParameter(params, gIODisplayBrightnessKey, 0, 100);
        IODisplay::setParameter(params, gIODisplayBrightnessKey, fLevel);
        IODisplay::addParameter(params, gIODisplayLinearBrightnessKey, 0, 100);
        IODisplay::setParameter(params, gIODisplayLinearBrightnessKey, fLevel);
        display->setProperty(gIODisplayParametersKey, params);
        params->release();
        IOLog("MeowXE3: backlight: brightness parameters on %s, panel at %d%%\n", display->getName(), (int)fLevel);
        if (fDisplay != display) { display->retain(); OSSafeReleaseNULL(fDisplay); fDisplay = display; }
        if (fWant < 0) fWant = fLevel;
        armVerify(120);
        return true;
    }
    bool doIntegerSet(OSDictionary *, const OSSymbol *paramName, UInt32 value) override {
        if (paramName != gIODisplayBrightnessKey && paramName != gIODisplayLinearBrightnessKey) return false;
        fPending = value > 100 ? 100 : (SInt32)value;
        fWant = fPending;
        thread_call_enter(fApply);
        armVerify(5);
        return true;
    }
    bool doDataSet(const OSSymbol *, OSData *) override { return false; }
    bool doUpdate() override { return true; }
};
OSDefineMetaClassAndStructors(NMXBacklightHandler, IODisplayParameterHandler)

class NMXGPUFB : public IOFramebuffer {
    OSDeclareDefaultStructors(NMXGPUFB)
    void *fDev = nullptr;
    nmx_fb_info fInfo = {};
    uint32_t fRefresh16 = 60 << 16;
    uint64_t fFrameNs = 16666667ull;
    struct Irq { IOFBInterruptProc proc = nullptr; OSObject *target = nullptr; void *ref = nullptr; };
    Irq fVbl, fConnect;
    thread_call_t fVblTimer = nullptr;
    uint64_t fVblNext = 0;
    thread_call_t fMemTimer = nullptr;      /* MeowXE3: per-app GPU memory report, every 5 s (memFire) */
    thread_call_t fKickCall = nullptr;      /* lnl-0031: connect change 2 s after a system resume (kickFire) */
    NMXBacklightHandler *fBacklight = nullptr;  /* MeowXE3: the panel's brightness control (NMXBacklightHandler) */
    volatile bool fStopping = false;
    int fFlags = 0;
    IOService *fAccel = nullptr;            /* 0x200: the accelerator that armed this head (retained) */
    int fHead = 0;                          /* lnl-0065: 0 = the panel, 1 = the external output (nmxext=1) */
    volatile bool fLit = true;              /* lnl-0065: the external output is connected and lit */
    volatile UInt32 fOpenedOnce = 0;
    bool fFlipFailLogged = false;

    /*
     * MeowXE3: publishes which processes hold GPU memory (ioreg -r -c NMXIntelGPUFB -k MeowXE3GPUMemory). On an
     * integrated GPU that memory is RAM, and the 4 GB heap filled up with Minecraft running (MeowXE3 1.0.3).
     */
    static void memFire(thread_call_param_t p0, thread_call_param_t) {
        NMXGPUFB *me = (NMXGPUFB *)p0;
        if (me->fStopping) return;
        enum { kMax = 96 };
        nmx_gpu_client *c = (nmx_gpu_client *)IOMalloc(sizeof(nmx_gpu_client) * kMax);
        if (c != nullptr) {
            uint64_t ttUsed = 0, ttSize = 0;
            int n = nmx_gpu_clients(me->fDev, c, kMax, &ttUsed, &ttSize);
            if (n >= 0) {
                /* one line per process: a process can open the GPU more than once */
                int files[kMax] = {};
                int m = 0;
                for (int i = 0; i < n; i++) {
                    int j = 0;
                    while (j < m && c[j].pid != c[i].pid) j++;
                    if (j == m) { c[m] = c[i]; files[m] = 1; m++; }
                    else if (j != i) { c[j].objects += c[i].objects; c[j].bytes += c[i].bytes; c[j].shared_bytes += c[i].shared_bytes; files[j]++; }
                }
                for (int i = 1; i < m; i++)        /* largest first */
                    for (int j = i; j > 0 && c[j].bytes > c[j - 1].bytes; j--) {
                        nmx_gpu_client x = c[j]; c[j] = c[j - 1]; c[j - 1] = x;
                        int f = files[j]; files[j] = files[j - 1]; files[j - 1] = f;
                    }
                uint64_t sum = 0;
                OSArray *lines = OSArray::withCapacity((unsigned)m);
                for (int i = 0; i < m; i++) {
                    char name[64] = "?", line[192];
                    proc_name(c[i].pid, name, sizeof(name));
                    sum += c[i].bytes;
                    snprintf(line, sizeof(line), "%6llu MB  %s (pid %d): %u objects, %llu MB shared, %d file%s",
                             (unsigned long long)(c[i].bytes >> 20), name, c[i].pid, c[i].objects,
                             (unsigned long long)(c[i].shared_bytes >> 20), files[i], files[i] == 1 ? "" : "s");
                    if (lines) if (OSString *s = OSString::withCString(line)) { lines->setObject(s); s->release(); }
                }
                char summary[256];
                snprintf(summary, sizeof(summary),
                         "xe system-memory heap: %llu MB in use of %llu MB; %d processes hold %llu MB through their handles "
                         "(shared objects counted once per process); the rest (%lld MB) is held without a handle",
                         (unsigned long long)(ttUsed >> 20), (unsigned long long)(ttSize >> 20), m,
                         (unsigned long long)(sum >> 20), (long long)((int64_t)ttUsed - (int64_t)sum) / (1 << 20));
                me->setProperty("MeowXE3GPUMemory", summary);
                uint32_t f[7];
                if (nmx_fb_gpufreq(me->fDev, f) == 0) {
                    char fs[160];
                    snprintf(fs, sizeof(fs), "actual %u MHz, requested %u MHz; hardware RP0 %u, RPe %u, RPn %u MHz",
                             f[0], f[1], f[4], f[5], f[6]);
                    me->setProperty("MeowXE3GPUFreq", fs);
                }
                if (lines) { me->setProperty("MeowXE3GPUClients", lines); lines->release(); }
            }
            IOFree(c, sizeof(nmx_gpu_client) * kMax);
        }
        uint64_t d;
        clock_interval_to_deadline(5, kSecondScale, &d);
        thread_call_enter_delayed(me->fMemTimer, d);
    }

    /*
     * lnl-0031: after a hibernation resume NMXAccel (MeowXE3) stops handing frames to the head (nmxScanoutBack/Flip
     * calls stop, the panel keeps a scan-out buffer whose stolen memory lost its contents: white noise). A connect
     * change makes IOFramebuffer/WindowServer probe and set the display up again, as on a hotplug.
     */
    static void kickFire(thread_call_param_t p0, thread_call_param_t) {
        NMXGPUFB *me = (NMXGPUFB *)p0;
        if (me->fStopping) return;
        FBLOG("resume: signalling a connect change so the accelerator sets the display up again (%s)",
              me->fConnect.proc ? "connect interrupt registered" : "no connect interrupt registered");
        if (me->fConnect.proc) me->fConnect.proc(me->fConnect.target, me->fConnect.ref);
    }

    static void vblFire(thread_call_param_t p0, thread_call_param_t) {
        NMXGPUFB *me = (NMXGPUFB *)p0;
        if (me->fStopping) return;
        if (nmx_fb_resume_kick && me->fKickCall && OSCompareAndSwap(1, 0, (volatile UInt32 *)&nmx_fb_resume_kick)) {
            uint64_t d;
            clock_interval_to_deadline(2, kSecondScale, &d);
            thread_call_enter_delayed(me->fKickCall, d);
        }
        if (me->fVbl.proc) me->fVbl.proc(me->fVbl.target, me->fVbl.ref);
        uint64_t period;
        nanoseconds_to_absolutetime(me->fFrameNs, &period);
        uint64_t now = mach_absolute_time();
        me->fVblNext = (me->fVblNext && me->fVblNext + period > now) ? me->fVblNext + period : now + period;
        thread_call_enter_delayed(me->fVblTimer, me->fVblNext);
    }

public:
    /* lnl-0065: the external output changed: new state (same buffer), then a connect change so WindowServer re-probes */
    void extUpdate(const nmx_fb_info &info) {
        bool lit = info.ok != 0;
        if (lit && info.width == fInfo.width && info.height == fInfo.height && info.phys == fInfo.phys) {
            fInfo = info;
            if (info.pclk_khz && info.htotal && info.vtotal) {
                uint64_t mhz = (uint64_t)info.pclk_khz * 1000000ull / ((uint64_t)info.htotal * info.vtotal);
                if (mhz >= 20000 && mhz <= 500000) { fRefresh16 = (uint32_t)((mhz << 16) / 1000); fFrameNs = 1000000000000ull / mhz; }
            }
        }
        fLit = lit;
        FBLOG("lnl-0065 external head: %s %ux%u, connect change to WindowServer", lit ? "connected" : "disconnected",
              fInfo.width, fInfo.height);
        if (fConnect.proc && !fStopping) fConnect.proc(fConnect.target, fConnect.ref);
    }
    void setLit(bool lit) { fLit = lit; }   /* lnl-0088: published offline (nothing connected at boot) */
    void adoptAccel(IOService *a) { if (a && !fAccel) { a->retain(); fAccel = a; } }
    IOService *accel() const { return fAccel; }
    bool initWith(void *dev, const nmx_fb_info &info, int head = 0) {
        if (!init()) return false;
        fDev = dev;
        fHead = head;
        fFlags = nmx_xnu_nvram_int("nullmoth-fbflags");
        if (fFlags)
            FBLOG("nullmoth-fbflags 0x%x:%s%s", fFlags, (fFlags & kFbNoConsole) ? " not the console" : "",
                  (fFlags & kFbNoVblank) ? " no vblank timer" : "");
        if (fFlags & kFbNoPower)
            FBLOG("nullmoth-fbflags: no power driver for the framebuffer");
        fInfo = info;
        if (info.pclk_khz && info.htotal && info.vtotal) {
            uint64_t mhz = (uint64_t)info.pclk_khz * 1000000ull / ((uint64_t)info.htotal * info.vtotal);   /* milli-Hz */
            if (mhz >= 20000 && mhz <= 500000) {
                fRefresh16 = (uint32_t)((mhz << 16) / 1000);
                fFrameNs = 1000000000000ull / mhz;
            }
        }
        return true;
    }

    bool start(IOService *provider) override {
        /*
         * IOFramebuffer::start finds this framebuffer's IOFBController by the IOFBDependentID property (one controller
         * per GPU; IOFBController::copyController returns NULL without it). With no controller every later IOGraphics
         * call that takes the controller's gate dereferences NULL+0x120: the first power change after
         * registerPowerDriver panicked in IOFramebuffer::powerStateWillChangeTo (test 25). Set it as the GPU drivers
         * do, to the PCI device's registry ID, with this framebuffer's index on it.
         */
        IOService *pci = provider->getProvider() ? provider->getProvider() : provider;
        if (fFlags & kFbAccelHead) {
            /* head 0 of NMXAccel, as ericek111's NMXVGAFB: the accelerator's controller ID, and what WindowServer may
               place its flip surfaces in (system memory backs them, nvAllocVram) */
            setProperty("IOFBDependentID", 0x4E4D58560000001ull, 64);
            setProperty("IOFBDependentIndex", (unsigned long long)fHead, 32);    /* lnl-0065: head 1 = external */
            setProperty("IOFBMemorySize", (unsigned long long)(1ull << 30), 64);
            if (fHead == 0) {
                setProperty("built-in", kOSBooleanTrue);
                nmxVramReserve(((unsigned long long)fInfo.pitch * fInfo.height * 65 / 64 + PAGE_SIZE - 1) &
                               ~(unsigned long long)(PAGE_SIZE - 1));
            }
            /* NVRMTiming: the record NMXAGDC's link-configuration answers (AGDC K5) read, as NMXVGAFB and NVRMFB
               publish it: magic, pixel clock (Hz), h active/sync start/sync end/total, the same four vertically,
               refresh (mHz), sync polarities */
            if (fInfo.pclk_khz && fInfo.htotal && fInfo.vtotal) {
                uint32_t mhz = (uint32_t)((uint64_t)fInfo.pclk_khz * 1000000ull / ((uint64_t)fInfo.htotal * fInfo.vtotal));
                UInt32 k5[13] = { 0x4b350001u, fInfo.pclk_khz * 1000u, fInfo.width, fInfo.hsync_start, fInfo.hsync_end,
                                  fInfo.htotal, fInfo.height, fInfo.vsync_start, fInfo.vsync_end, fInfo.vtotal, mhz, 1u, 1u };
                if (OSData *k5d = OSData::withBytes(k5, sizeof k5)) { setProperty("NVRMTiming", k5d); k5d->release(); }
                nmx_trace("publish: accel: NVRMTiming refresh (mHz)", (long)mhz);
            }
        } else {
            setProperty("IOFBDependentID", pci->getRegistryEntryID(), 64);
            setProperty("IOFBDependentIndex", 0ULL, 32);
        }
        /* MeowXE3: before IOFramebuffer::start - IOFramebuffer::open looks for a "backlight" service */
        if (fHead == 0) {
            int level = -1;
            if (nmx_fb_backlight(fDev, -1, &level) == 0 && (fBacklight = NMXBacklightHandler::withDev(fDev, level)) != nullptr) {
                fBacklight->setName("backlight");
                if (fBacklight->attach(this)) {
                    fBacklight->registerService(kIOServiceSynchronous);
                    FBLOG("panel backlight at %d%%: brightness keys and slider through AppleBacklightDisplay", level);
                } else {
                    OSSafeReleaseNULL(fBacklight);
                }
            } else {
                FBLOG("no panel backlight the display driver controls: no brightness control");
            }
        }
        nmx_trace("publish: start: IOFramebuffer::start", 0);
        if (!IOFramebuffer::start(provider)) return false;
        nmx_trace("publish: start: vblank timer (flags)", fFlags);
        fVblTimer = (fFlags & kFbNoVblank) ? nullptr : thread_call_allocate(vblFire, this);
        if (fVblTimer) {
            uint64_t d;
            clock_interval_to_deadline((uint32_t)(fFrameNs / 1000), kMicrosecondScale, &d);
            fVblNext = d;
            thread_call_enter_delayed(fVblTimer, d);
        }
        fKickCall = thread_call_allocate(kickFire, this);
        if ((fMemTimer = thread_call_allocate(memFire, this)) != nullptr) {
            uint64_t d;
            clock_interval_to_deadline(5, kSecondScale, &d);
            thread_call_enter_delayed(fMemTimer, d);
        }
        nmx_trace("publish: start: registerPowerDriver (skipped)", fFlags & kFbNoPower);
        if (!(fFlags & kFbNoPower))
            registerPowerDriver(this, (fFlags & kFbIOGraphicsPower) ? kFbPowerStates3 : kFbPowerStates,
                                (fFlags & kFbIOGraphicsPower) ? 3 : 2);
        nmx_trace("publish: start: done", 0);
        FBLOG("framebuffer %ux%u at %u.%02u Hz", fInfo.width, fInfo.height, fRefresh16 >> 16,
              ((fRefresh16 & 0xFFFF) * 100) >> 16);
        return true;
    }

    /* MeowXE3: AppleBacklightDisplay::probe takes only an LCD connection; without a backlight the identity is the EDID's */
    IOReturn getAppleSense(IOIndex connectIndex, UInt32 *senseType, UInt32 *primary, UInt32 *extended, UInt32 *displayType) override {
        if (connectIndex != 0 || !fBacklight) return kIOReturnUnsupported;
        if (senseType) *senseType = 0;
        if (primary) *primary = 0;
        if (extended) *extended = 0;
        if (displayType) *displayType = 20;   /* kGenericLCD (IOKit/ndrvsupport/IOMacOSVideo.h) */
        return kIOReturnSuccess;
    }

    void stop(IOService *provider) override {
        fStopping = true;
        if (fBacklight) { fBacklight->detach(this); OSSafeReleaseNULL(fBacklight); }
        /* thread_call_cancel_wait is not exported to kexts: cancel and retry the free until the callback is out */
        if (fVblTimer) {
            thread_call_cancel(fVblTimer);
            while (!thread_call_free(fVblTimer)) { thread_call_cancel(fVblTimer); IOSleep(5); }
            fVblTimer = nullptr;
        }
        if (fKickCall) {
            thread_call_cancel(fKickCall);
            while (!thread_call_free(fKickCall)) { thread_call_cancel(fKickCall); IOSleep(5); }
            fKickCall = nullptr;
        }
        if (fMemTimer) {
            thread_call_cancel(fMemTimer);
            while (!thread_call_free(fMemTimer)) { thread_call_cancel(fMemTimer); IOSleep(5); }
            fMemTimer = nullptr;
        }
        OSSafeReleaseNULL(fAccel);
        IOFramebuffer::stop(provider);
    }

    IOReturn enableController() override { nmx_trace("publish: cb enableController", 0); return kIOReturnSuccess; }
    IOReturn open() override {
        nmx_trace("publish: cb open", 0);
        IOReturn r = IOFramebuffer::open();
        nmx_trace("publish: cb open done (ret)", (long)r);
        /* 0x200: only an opened framebuffer may be registered with the accelerator's display machine (registering
           before open panicked in IOFramebuffer::getAttributeExt); NMXAccel registers this head here, on WindowServer's
           thread, before open returns, so WindowServer finds its display pipe (ericek111's NMXVGAFB::open) */
        if ((fFlags & kFbAccelHead) && r == kIOReturnSuccess && opened && OSCompareAndSwap(0, 1, &fOpenedOnce)) {
            setProperty("NMXVGAFBOpen", kOSBooleanTrue);
            if (IOService *a = fAccel) {
                const OSSymbol *fn = OSSymbol::withCStringNoCopy("nmxHeadOpened");
                IOReturn ar = fn ? a->callPlatformFunction(fn, true, this, nullptr, nullptr, nullptr) : kIOReturnNoMemory;
                OSSafeReleaseNULL(fn);
                FBLOG("opened; the accelerator registered this head (0x%x)", ar);
                nmx_trace("publish: accel: nmxHeadOpened (ret)", (long)ar);
            } else {
                FBLOG("opened before an accelerator armed this head: it registers the head when it does");
                nmx_trace("publish: accel: opened before the accelerator armed it", 0);
            }
        }
        return r;
    }
    IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) override {
        if (!(fFlags & kFbAccelHead) || fn == nullptr)
            return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
        if (fn->isEqualTo("nmxDisplayReady")) {             /* NMXAccel armed this head (its phase 1) */
            IOService *a = OSDynamicCast(IOService, (OSObject *)p1);
            if (!a) return kIOReturnBadArgument;
            if (!fAccel) { a->retain(); if (!OSCompareAndSwapPtr(nullptr, a, (void *volatile *)&fAccel)) a->release(); }
            nmx_trace("publish: accel: nmxDisplayReady", 0);
            if (fHead == 0) nmx_gpu_accel_armed(getProvider());
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo("nvAllocVram") || fn->isEqualTo("nvFreeVram")) {
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            return fn->isEqualTo("nvAllocVram") ? nmxVramAlloc(r) : nmxVramFree(r);
        }
        /* double-buffered frames (NMXAccel 0052): the buffer to copy the next frame into, and its flip onto the panel */
        if (fn->isEqualTo("nmxScanoutBack")) {
            if (fHead != 0) return kIOReturnUnsupported;    /* lnl-0065: the external head is single-buffered (copy) */
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            uint64_t kva = 0; uint32_t pitch = 0;
            if (!fDev || nmx_fb_back(fDev, &kva, &pitch) != 0) return kIOReturnUnsupported;
            r->kva = (void *)(uintptr_t)kva; r->phys = 0;
            r->actualSize = (unsigned long long)pitch * fInfo.height;
            r->width = fInfo.width; r->height = fInfo.height; r->pitch = pitch;
            return kIOReturnSuccess;
        }
        if (fn->isEqualTo("nmxScanoutFlip")) {
            if (fHead != 0) return kIOReturnUnsupported;
            if (!fDev) return kIOReturnNotReady;
            int err = nmx_fb_flip(fDev);
            if (err && !fFlipFailLogged) { fFlipFailLogged = true; nmx_trace("publish: accel: flips off (err)", err); }
            return err ? kIOReturnError : kIOReturnSuccess;
        }
        if (fn->isEqualTo("nvScanoutInfo")) {
            /* the real physical address of the live scan-out (stolen memory): with phys 0 CoreDisplay failed
               MPAccessSurfaceForDisplayDevice and WindowServer stayed on the CPU (ericek111) */
            NVRMVramRequest *r = (NVRMVramRequest *)p1;
            if (!r || r->version != NVRM_VRAM_ABI_VERSION) return kIOReturnBadArgument;
            /* the CPU view of the buffer on the panel now (flips swap the two); the physical address stays the first
               buffer's, which the display machine's live-scan-out resource was made over */
            uint64_t front = fInfo.kva;
            if (fDev && fHead == 0) nmx_fb_front(fDev, &front);
            r->kva = (void *)(uintptr_t)front;
            r->phys = fInfo.phys;
            r->actualSize = (unsigned long long)fInfo.pitch * fInfo.height;
            r->width = fInfo.width; r->height = fInfo.height; r->pitch = fInfo.pitch;
            return kIOReturnSuccess;
        }
        return IOFramebuffer::callPlatformFunction(fn, wait, p1, p2, p3, p4);
    }
    bool isConsoleDevice() override { nmx_trace("publish: cb isConsoleDevice", fFlags); return fHead == 0 && !(fFlags & kFbNoConsole); }
    IODeviceMemory *getApertureRange(IOPixelAperture aperture) override {
        nmx_trace("publish: cb getApertureRange", (long)aperture);
        if (aperture != kIOFBSystemAperture) return nullptr;
        return IODeviceMemory::withRange(fInfo.phys, (IOPhysicalLength)fInfo.pitch * fInfo.height);
    }
    IODeviceMemory *getVRAMRange() override { nmx_trace("publish: cb getVRAMRange", 0); return IODeviceMemory::withRange(fInfo.phys, fInfo.size); }
    const char *getPixelFormats() override { return IO32BitDirectPixels "\0"; }
    IOItemCount getDisplayModeCount() override { return 1; }
    IOReturn getDisplayModes(IODisplayModeID *modes) override { modes[0] = 1; return kIOReturnSuccess; }
    IOReturn getInformationForDisplayMode(IODisplayModeID mode, IODisplayModeInformation *info) override {
        if (mode != 1 || !info) return kIOReturnBadArgument;
        bzero(info, sizeof(*info));
        info->nominalWidth = fInfo.width;
        info->nominalHeight = fInfo.height;
        info->refreshRate = fRefresh16;
        info->flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    UInt64 getPixelFormatsForDisplayMode(IODisplayModeID, IOIndex) override { return 0; }
    IOReturn getPixelInformation(IODisplayModeID mode, IOIndex depth, IOPixelAperture aperture,
                                 IOPixelInformation *pi) override {
        if (mode != 1 || depth != 0 || aperture != kIOFBSystemAperture || !pi) return kIOReturnUnsupportedMode;
        bzero(pi, sizeof(*pi));
        pi->bytesPerRow = fInfo.pitch;
        pi->bitsPerPixel = 32;
        pi->pixelType = kIORGBDirectPixels;
        pi->componentCount = 3;
        pi->bitsPerComponent = 8;
        pi->componentMasks[0] = 0x00FF0000;
        pi->componentMasks[1] = 0x0000FF00;
        pi->componentMasks[2] = 0x000000FF;
        strlcpy(pi->pixelFormat, IO32BitDirectPixels, sizeof(pi->pixelFormat));
        pi->activeWidth = fInfo.width;
        pi->activeHeight = fInfo.height;
        return kIOReturnSuccess;
    }
    IOReturn getCurrentDisplayMode(IODisplayModeID *mode, IOIndex *depth) override {
        *mode = 1; *depth = 0; return kIOReturnSuccess;
    }
    IOReturn getStartupDisplayMode(IODisplayModeID *mode, IOIndex *depth) override { return getCurrentDisplayMode(mode, depth); }
    /* without a timing, WindowServer shows the display at 0.00 Hz (seen with NMIntelFB) */
    IOReturn getTimingInfoForDisplayMode(IODisplayModeID mode, IOTimingInformation *info) override {
        if (mode != 1 || !info) return kIOReturnUnsupportedMode;
        bzero(info, sizeof(*info));
        info->appleTimingID = kIOTimingIDInvalid;
        const nmx_fb_info &t = fInfo;
        if (!t.pclk_khz || t.htotal <= t.width || t.vtotal <= t.height) return kIOReturnSuccess;
        IODetailedTimingInformationV2 &d = info->detailedInfo.v2;
        d.pixelClock = d.minPixelClock = d.maxPixelClock = (uint64_t)t.pclk_khz * 1000;
        d.horizontalActive = t.width;
        d.horizontalBlanking = t.htotal - t.width;
        d.horizontalSyncOffset = t.hsync_start > t.width ? t.hsync_start - t.width : 0;
        d.horizontalSyncPulseWidth = t.hsync_end > t.hsync_start ? t.hsync_end - t.hsync_start : 0;
        d.verticalActive = t.height;
        d.verticalBlanking = t.vtotal - t.height;
        d.verticalSyncOffset = t.vsync_start > t.height ? t.vsync_start - t.height : 0;
        d.verticalSyncPulseWidth = t.vsync_end > t.vsync_start ? t.vsync_end - t.vsync_start : 0;
        info->flags = kIODetailedTimingValid;
        return kIOReturnSuccess;
    }
    IOReturn setDisplayMode(IODisplayModeID mode, IOIndex depth) override {
        nmx_trace("publish: cb setDisplayMode", (long)mode);
        return (mode == 1 && depth == 0) ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    IOItemCount getConnectionCount() override { return 1; }
    IOReturn registerForInterruptType(IOSelect type, IOFBInterruptProc proc, OSObject *target, void *ref,
                                      void **iref) override {
        nmx_trace("publish: cb registerForInterruptType", (long)type);
        if (type == kIOFBVBLInterruptType) { fVbl = { proc, target, ref }; if (iref) *iref = &fVbl; return kIOReturnSuccess; }
        if (type == kIOFBConnectInterruptType) { fConnect = { proc, target, ref }; if (iref) *iref = &fConnect; return kIOReturnSuccess; }
        return kIOReturnUnsupported;
    }
    IOReturn unregisterInterrupt(void *) override { return kIOReturnSuccess; }
    IOReturn setInterruptState(void *, UInt32) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *) override { return kIOReturnSuccess; }
    IOReturn setGammaTable(UInt32, UInt32, UInt32, void *, bool) override { return kIOReturnSuccess; }
    IOReturn setCLUTWithEntries(IOColorEntry *, UInt32, UInt32, IOOptionBits) override { return kIOReturnSuccess; }
    IOReturn setApertureEnable(IOPixelAperture, IOOptionBits e) override { nmx_trace("publish: cb setApertureEnable", (long)e); return kIOReturnSuccess; }
    IOReturn setStartupDisplayMode(IODisplayModeID, IOIndex) override { return kIOReturnSuccess; }
    /* power acknowledged at once; left to IOFramebuffer it waits on a shared thread (seen with NVRMFB) */
    IOReturn setPowerState(unsigned long ordinal, IOService *whatDevice) override {
        nmx_trace("publish: cb setPowerState", (long)ordinal);
        if (fFlags & kFbIOGraphicsPower)
            return IOFramebuffer::setPowerState(ordinal, whatDevice);
        handleEvent(ordinal ? kIOFBNotifyDidPowerOn : kIOFBNotifyWillPowerOff);
        return kIOPMAckImplied;
    }
    IOReturn setAttribute(IOSelect attribute, uintptr_t value) override {
        nmx_trace("publish: cb setAttribute", (long)attribute);
        if (attribute == kIOWindowServerActiveAttribute) return kIOReturnSuccess;
        if (attribute == kIOPowerAttribute) {
            /* display sleep turns the outputs off; wake lights them again with the same buffer */
            if (fDev) nmx_fb_power(fDev, value != 0);
            if (value) {
                IOReturn r = IOFramebuffer::setAttribute(attribute, value);
                handleEvent(kIOFBNotifyDidPowerOn);
                return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
            }
            handleEvent(kIOFBNotifyWillPowerOff);
            IOReturn r = IOFramebuffer::setAttribute(attribute, value);
            return r == kIOReturnUnsupported ? kIOReturnSuccess : r;
        }
        return IOFramebuffer::setAttribute(attribute, value);
    }
    IOReturn setAttributeForConnection(IOIndex idx, IOSelect attribute, uintptr_t value) override {
        nmx_trace("publish: cb setAttributeForConnection", (long)attribute);
        switch (attribute) {
        case kConnectionPower: case kConnectionColorModesSupported: case kConnectionColorDepthsSupported:
        case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported: case kConnectionColorMode:
        case kConnectionDisplayFlags: case kConnectionFlags:
            return kIOReturnSuccess;
        default:
            return IOFramebuffer::setAttributeForConnection(idx, attribute, value);
        }
    }
    IOReturn connectFlags(IOIndex, IODisplayModeID, IOOptionBits *flags) override {
        if (flags) *flags = kDisplayModeValidFlag | kDisplayModeSafeFlag | kDisplayModeDefaultFlag;
        return kIOReturnSuccess;
    }
    IOReturn getAttribute(IOSelect attribute, uintptr_t *value) override {
        if (attribute == kIOWindowServerActiveAttribute) { if (value) *value = 1; return kIOReturnSuccess; }
        return IOFramebuffer::getAttribute(attribute, value);
    }
    IOReturn getAttributeForConnection(IOIndex idx, IOSelect attr, uintptr_t *value) override {
        if (idx != 0 || !value) return kIOReturnBadArgument;
        switch (attr) {
        case kConnectionEnable: case kConnectionCheckEnable: *value = fHead == 0 ? 1 : (fLit ? 1 : 0); return kIOReturnSuccess;
        case kConnectionFlags: *value = fBacklight ? kIOConnectionBuiltIn : 0; return kIOReturnSuccess;   /* MeowXE3 */
        case kConnectionColorModesSupported: case kConnectionColorMode: *value = 0x00000001; return kIOReturnSuccess;
        case kConnectionColorDepthsSupported: case kConnectionControllerColorDepth: case kConnectionControllerDepthsSupported:
            *value = 0x00000002; return kIOReturnSuccess;
        default: return IOFramebuffer::getAttributeForConnection(idx, attr, value);
        }
    }
};
OSDefineMetaClassAndStructors(NMXGPUFB, IOFramebuffer)

/* the vendor-named class of the accelerated-head mode (0x200): what NMXAccel watches for and CoreDisplay accepts */
class NMXIntelGPUFB : public NMXGPUFB {
    OSDeclareDefaultStructors(NMXIntelGPUFB)
};
OSDefineMetaClassAndStructors(NMXIntelGPUFB, NMXGPUFB)

/*
 * The firmware's boot display on the same GPU: on a hackintosh with no graphics kext macOS drives it with
 * IONDRVFramebuffer, drawing into the GOP buffer. Once this driver has relit the outputs with its own buffer that
 * framebuffer shows nothing, and WindowServer would keep it as a phantom display drawing into memory the GPU driver
 * has freed (an integrated GPU's stolen memory). Retire it the way a removed display goes away. Boot argument
 * -nmxkeepndrv keeps it.
 */
void nmx_gpu_pause_display_hold(IOService *gpu, bool pause);   /* xnu/nmx_kext.cpp: the display hold */

static void retire_boot_framebuffer(IOService *gpu, IOService *mine, bool early = false)
{
    int dummy = 0;
    if (PE_parse_boot_argn("-nmxkeepndrv", &dummy, sizeof(dummy)))
        return;
    if (!early && (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbRetireEarly)) {
        nmx_trace("publish: retire: already done before the attach (nullmoth-fbflags 0x10)", 0);
        return;
    }
    if (!early && (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbRetireBeforeStart)) {
        nmx_trace("publish: retire: already done before the framebuffer start (nullmoth-fbflags 0x40)", 0);
        return;
    }
    if (!early && (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbKeepBootFb)) {
        FBLOG("nullmoth-fbflags 0x8: keeping the boot framebuffer");
        nmx_trace("publish: retire: kept (nullmoth-fbflags 0x8)", 0);
        return;
    }
    IOService *pci = gpu->getProvider();
    if (pci == nullptr)
        return;
    OSArray *victims = OSArray::withCapacity(2);
    IORegistryIterator *it = IORegistryIterator::iterateOver(pci, gIOServicePlane, kIORegistryIterateRecursively);
    if (it == nullptr || victims == nullptr) {
        OSSafeReleaseNULL(it);
        OSSafeReleaseNULL(victims);
        return;
    }
    for (IORegistryEntry *e; (e = it->getNextObject()) != nullptr; ) {
        IOFramebuffer *f = OSDynamicCast(IOFramebuffer, e);
        if (f != nullptr && f != mine && f->metaCast("IONDRVFramebuffer") != nullptr)
            victims->setObject(f);
    }
    it->release();
    nmx_trace("publish: retire: boot framebuffers found", (long)victims->getCount());
    for (unsigned i = 0; i < victims->getCount(); i++) {
        IOService *f = (IOService *)victims->getObject(i);
        FBLOG("retiring the boot framebuffer %s", f->getMetaClass()->getClassName());
        /*
         * Wait until the boot framebuffer and its clients have finished starting: AppleUpstreamUserClientDriver
         * takes IOGraphics notifications before its start has filled the field fbNotificationOccurred reads, and
         * terminate's notification arriving in that window panicked on NULL (tests 29 and 30, at ~10 s; test 28
         * retired at 15 s without it).
         */
        uint64_t quiet_ns = 15000000000ULL;
        nmx_trace("publish: retire: boot framebuffer quiet (ret)", (long)f->waitQuiet(quiet_ns));
        /*
         * Synchronously and required, as ericek111's NMXVGAFB does (kIOServiceRequired | kIOServiceSynchronous): the
         * boot framebuffer and its clients are stopped when this returns, before NMXGPU's framebuffer starts and,
         * with the display hold (xnu/nmx_kext.cpp), before WindowServer has opened either.
         */
        nmx_gpu_pause_display_hold(gpu, true);
        nmx_trace("publish: retire: terminate requested", (long)i);
        bool done = f->terminate(kIOServiceRequired | kIOServiceSynchronous);
        nmx_trace("publish: retire: terminate returned (done)", (long)done);
        /*
         * IONDRVFramebuffer's stop may turn the device's memory decode and bus mastering off; xe is already driving
         * the GPU here, and its next register access to a BAR with decode off can stop the whole Mac. Back on, as
         * NMXVGAFB and the early retirement (xnu/nmx_kext.cpp) do.
         */
        if (IOPCIDevice *pd = OSDynamicCast(IOPCIDevice, pci)) {
            nmx_trace("publish: retire: PCI command after the retirement", pd->configRead16(kIOPCIConfigCommand));
            pd->setMemoryEnable(true);
            pd->setBusMasterEnable(true);
        }
        nmx_gpu_pause_display_hold(gpu, false);
    }
    victims->release();
    /* the synchronous terminate has finished IONDRVFramebuffer's stop; no wait for the PCI device to go quiet, which
       with NMXGPU's display hold (busy below the same device) would always run its full timeout */
    (void)early;
}

/*
 * nullmoth-fbflags 0x10 (bring-up): retire the firmware's boot framebuffer before the GPU goes to xe. On Wildcat Lake
 * retiring it after the publish froze the Mac, and so did the new framebuffer's power registration while it was still
 * there; whatever IONDRVFramebuffer's teardown does to the PCI device then happens before xe depends on it.
 */
void nmx_fb_retire_boot_early(IOService *gpu)
{
    retire_boot_framebuffer(gpu, nullptr, true);
}


/*
 * lnl-0065 (jkbuha, boot-arg nmxext=1): the external output (USB-C DP alt mode / HDMI adapter) as a second display.
 * The bridge lights it from its own buffer on a hotplug (override/src/nmx_fb_bridge.c) and calls nmx_fb_ext_hook; a
 * thread call here publishes a second accelerated head (IOFBDependentIndex 1) the first time, and afterwards only
 * reports connect/disconnect on it (the buffer stays while the framebuffer exists).
 */
static IOService *gExtGpu = nullptr;
static void *gExtDev = nullptr;
static NMXGPUFB *gExtFB = nullptr;
static NMXGPUFB *gPanelFB = nullptr;
static thread_call_t gExtCall = nullptr;
static unsigned gExtGen = ~0u;
static volatile bool gExtStopping = false;

/* lnl-0087: NMXExtPending on NMXGPU tells MeowXE3AGDC an external head is still being published, so its bring-up scan
   (whose 0x980 reply decides how many display pipes WindowServer builds) waits for it instead of reporting one head */
static void extPending(bool on)
{
    if (!gExtGpu) return;
    if (on) gExtGpu->setProperty("NMXExtPending", kOSBooleanTrue);
    else gExtGpu->removeProperty("NMXExtPending");
}

static void extFireBody(void);
static void extFire(thread_call_param_t, thread_call_param_t)
{
    extFireBody();
    extPending(false);
}

static void extFireBody(void)
{
    if (gExtStopping || !gExtDev || !gExtGpu) return;
    nmx_fb_info info;
    unsigned gen = 0;
    int err = nmx_fb_ext_info(gExtDev, &info, &gen);
    if (err == ENODEV) return;
    if (gen == gExtGen && (gExtFB || !info.ok)) return;
    gExtGen = gen;
    if (gExtFB) { gExtFB->extUpdate(info); return; }
    if (err) { FBLOG("lnl-0065 external output: no buffer (%d), no second display", err); return; }
    bool accelHead = (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbAccelHead) != 0;
    NMXGPUFB *fb = accelHead ? OSTypeAlloc(NMXIntelGPUFB) : OSTypeAlloc(NMXGPUFB);
    if (fb == nullptr || !fb->initWith(gExtDev, info, 1) || !fb->attach(gExtGpu)) {
        OSSafeReleaseNULL(fb);
        FBLOG("lnl-0065 external output: framebuffer not created");
        return;
    }
    fb->setLit(info.ok != 0);   /* lnl-0088: before start: WindowServer's first look sees it offline if nothing is plugged in */
    if (gPanelFB) fb->adoptAccel(gPanelFB->accel());   /* so WindowServer's open registers it with the accelerator */
    nmx_fb_ext_published(gExtDev, 1);
    if (!fb->start(gExtGpu)) {
        nmx_fb_ext_published(gExtDev, 0);
        fb->detach(gExtGpu);
        fb->release();
        FBLOG("lnl-0065 external output: framebuffer did not start");
        return;
    }
    fb->registerService();
    gExtFB = fb;
    FBLOG("lnl-0065 external output %ux%u published as a second display (head 1, %s)", info.width, info.height,
          info.ok ? "connected" : "lnl-0088: offline until a monitor is plugged in");
}

static void extHook(void *dev)
{
    if (dev == gExtDev && gExtCall && !gExtStopping) thread_call_enter(gExtCall);
}

static void extArm(IOService *gpu, void *dev, NMXGPUFB *panel)
{
    if (!nmx_fb_ext_mode()) return;
    gExtGpu = gpu; gExtDev = dev; gPanelFB = panel; gExtStopping = false;
    if (!gExtCall) gExtCall = thread_call_allocate(extFire, nullptr);
    if (!gExtCall) return;
    nmx_fb_ext_hook = extHook;
    {
        nmx_fb_info li; unsigned lg = 0;
        if (nmx_fb_ext_info(dev, &li, &lg) == 0) extPending(true);   /* lnl-0088: lit or reserved */
    }
    /* an output connected at boot was lit by the open. lnl-0086: publish it right away (boot-arg nmxextdelay=N seconds,
       default 0; lnl-0065 used 20): published 20 s later WindowServer, already running, never opened head 1 (no
       IODisplayConnect, no user client under it), so it stayed invisible to macOS */
    uint32_t delay = 0;
    if (!PE_parse_boot_argn("nmxextdelay", &delay, sizeof(delay))) delay = 0;
    if (delay > 120) delay = 120;
    if (delay) {
        uint64_t d;
        clock_interval_to_deadline(delay, kSecondScale, &d);
        thread_call_enter_delayed(gExtCall, d);
    } else {
        thread_call_enter(gExtCall);
    }
    FBLOG("lnl-0088 nmxext=1: the external output becomes a second display (publish delay %u s)", delay);
}

static void extDisarm(void *dev)
{
    if (dev != gExtDev) return;
    gExtStopping = true;
    nmx_fb_ext_hook = nullptr;
    if (gExtCall) {
        thread_call_cancel(gExtCall);
        while (!thread_call_free(gExtCall)) { thread_call_cancel(gExtCall); IOSleep(5); }
        gExtCall = nullptr;
    }
    if (gExtFB) {
        gExtFB->terminate(kIOServiceSynchronous);
        gExtFB->release();
        gExtFB = nullptr;
        nmx_fb_ext_published(dev, 0);
    }
    gPanelFB = nullptr; gExtDev = nullptr; gExtGpu = nullptr;
}

/* lights the device's outputs and publishes them under 'gpu'; nullptr when there is nothing to show (reason logged) */
extern "C" int nmx_fb_skip_commit;                     /* override/src/nmx_fb_bridge.c */

/*
 * Bring-up bisection (Wildcat Lake: after the first panel modeset the whole Mac froze a few seconds later, wherever
 * the publish was): NVRAM nullmoth-fbstop=1 does the modeset and stops before any IOFramebuffer exists (the panel stays
 * driven by xe from this buffer); nullmoth-fbstop=2 publishes the IOFramebuffer without the modeset. Unset: normal.
 */
IOService *nmx_fb_publish(IOService *gpu, void *dev)
{
    nmx_fb_info info;
    int fbstop = nmx_xnu_nvram_int("nullmoth-fbstop");
    nmx_fb_skip_commit = fbstop == 2;
    nmx_trace("publish: nmx_fb_open (fbstop)", fbstop);
    int err = nmx_fb_open(dev, &info);
    nmx_trace("publish: nmx_fb_open (err)", err);
    if (fbstop == 1 && !err && info.ok) {
        FBLOG("nullmoth-fbstop=1: modeset done, no IOFramebuffer published");
        nmx_trace("publish: stopped after the modeset (nullmoth-fbstop=1)", 0);
        return nullptr;
    }
    if (err || !info.ok) {
        FBLOG("no framebuffer (%d)", err);
        return nullptr;
    }
    if (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbRetireBeforeStart) {
        nmx_trace("publish: retiring the boot framebuffer before the start (nullmoth-fbflags 0x40)", 0);
        retire_boot_framebuffer(gpu, nullptr, true);
    }
    nmx_trace("publish: IOFramebuffer init and attach", 0);
    NMXGPUFB *fb = (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbAccelHead) ? OSTypeAlloc(NMXIntelGPUFB) : OSTypeAlloc(NMXGPUFB);
    nmx_trace("publish: framebuffer class (accelerated head)", (nmx_xnu_nvram_int("nullmoth-fbflags") & kFbAccelHead) != 0);
    if (fb == nullptr || !fb->initWith(dev, info) || !fb->attach(gpu)) {
        OSSafeReleaseNULL(fb);
        nmx_fb_close(dev);
        return nullptr;
    }
    nmx_trace("publish: IOFramebuffer start", 0);
    if (!fb->start(gpu)) {
        fb->detach(gpu);
        fb->release();
        nmx_fb_close(dev);
        return nullptr;
    }
    nmx_trace("publish: registerService", 0);
    fb->registerService();
    nmx_trace("publish: retiring the boot framebuffer", 0);
    retire_boot_framebuffer(gpu, fb);
    extArm(gpu, dev, fb);   /* lnl-0065: nmxext=1 only */
    nmx_trace("publish: done", 0);
    return fb;
}

void nmx_fb_unpublish(IOService *fbsvc, IOService *gpu, void *dev)
{
    if (fbsvc == nullptr)
        return;
    extDisarm(dev);         /* lnl-0065 */
    fbsvc->terminate(kIOServiceSynchronous);
    fbsvc->release();
    nmx_fb_close(dev);
}
