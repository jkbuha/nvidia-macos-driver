/*
 * The kext: one IOService per AMD or Intel GPU it is allowed to drive (amdgpu and i915 share one DRM core and one
 * port layer here). Compiled with Apple's headers only; everything else is reached through nmx_port.h.
 *
 * Opt-in only, per vendor. The service matches every AMD and Intel display-class device but declines in probe()
 * unless the user asked for that vendor: boot argument nmxamd=1 / nmxintel=1, or the device property
 * "nullmoth-gpu" (set through the bootloader's DeviceProperties). Without that, the device keeps whatever driver macOS
 * gives it. Taking a GPU that is lighting the boot display resets its display engine, so the opt-in is per user,
 * never a default.
 *
 * The port (the FreeBSD/Linux layer and the AMD driver) starts with the first device and stops when the kext
 * unloads; unloading is refused while any process still has a GPU device node open.
 */
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IONVRAM.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <sys/sysctl.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <kern/thread.h>
#include "nmx_port.h"
#include "nmx_xnu.h"

/* bring-up checkpoints, off unless the boot argument nmxtrace is set (bsdcompat/src/nmx_trace.c) */
extern "C" void nmx_trace(const char *what, long val);
extern "C" volatile int nmx_fb_resume_kick;   /* xnu/nmx_fb.cpp, lnl-0031 */
extern "C" void nmx_flight_start(void);    /* xnu/nmx_flight.cpp */
extern "C" int nmx_trace_get_level(void);  /* bsdcompat/src/nmx_trace.c */
extern "C" int nmx_xnu_nvram_int(const char *key);   /* below */
#if __has_include("nmx_buildstamp.h")
#include "nmx_buildstamp.h"      /* written by vm/tools/cycle.sh for each test build */
#else
#define NMX_BUILD_STAMP "unstamped"
#endif

#define AMD_VENDOR 0x1002
#define INTEL_VENDOR 0x8086

/* the display bridge (nmx_fb.cpp) */
IOService *nmx_fb_publish(IOService *gpu, void *dev);
extern "C" void nmx_qos_set_service(void *svc);   /* lnl-0053, xnu/nmx_pci.cpp */
void nmx_fb_retire_boot_early(IOService *gpu);     /* xnu/nmx_fb.cpp */
void nmx_fb_unpublish(IOService *fb, IOService *gpu, void *dev);

class NMXGPU : public IOService {
    OSDeclareDefaultStructors(NMXGPU)
    void *dev_;
    IOService *fb_;
    IOPCIDevice *pci_;
    volatile int attach_;   /* 0 = attach pending on its thread, 1 = attached, -1 = not attached */
    bool pm_;
    bool suspended_;        /* the driver was told to suspend; only then does a power-on mean resume */
    static void attachThread(void *arg, wait_result_t);
    void attachNow();
    /*
     * Display hold (as ericek111's NMXVGAFB): WindowServer starts before the Auxiliary KC loads, waits for a quiet
     * registry, then opens the framebuffers there once. The attach runs on its own thread and start() returned at
     * once, so the registry went quiet with only the firmware's boot framebuffer, WindowServer opened that one and
     * never NMXGPU's, published ~4 s later (Wildcat Lake tests 26-31: black panel, desktop on the retired buffer).
     * The attach keeps this driver busy until the framebuffer is published (or the attach gives up), 30 s at most.
     */
    volatile int holding_ = 0;
    thread_call_t holdCap_ = nullptr;
    void holdDisplay();
    void releaseDisplay(const char *why);
    static void holdCapFire(thread_call_param_t p0, thread_call_param_t);
    thread_call_t claimCall_ = nullptr;
    static void claimFire(thread_call_param_t p0, thread_call_param_t);
public:
    /* holding_: 0 none, 1 held, 2 paused (around the boot framebuffer's synchronous retirement, xnu/nmx_fb.cpp) */
    void pauseDisplayHold();
    void accelArmed() { releaseDisplay("the accelerator armed the head"); }
    void resumeDisplayHold();
private:
    /* nmxtrace: what macOS does to this GPU and to the firmware's boot framebuffer around the publish */
    UInt8 pmCap_ = 0;
    void watchBootFramebuffer();
    void logPciState(const char *why);
    static IOReturn fbNotify(OSObject *obj, void *ref, IOFramebuffer *fb, IOIndex event, void *info);
    static IOReturn ioMessage(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
public:
    IOReturn powerStateWillChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *dev) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *dev) override;
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    IOReturn setPowerState(unsigned long state, IOService *device) override;
    void systemWillShutdown(IOOptionBits spec) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                           IOUserClient **handler) override;
};
OSDefineMetaClassAndStructors(NMXGPU, IOService)

/*
 * Bring-up diagnostics (nmxtrace), Wildcat Lake: with the firmware's boot framebuffer (IONDRVFramebuffer) still on the
 * GPU, NMXGPU's framebuffer registering its power driver froze the Mac within milliseconds, and retiring the boot
 * framebuffer froze it too. These watch, right before the publish, every power change of the GPU's PCI device and of the
 * boot framebuffer, IOGraphics' events for the boot framebuffer and IOKit messages to both, each with the PCI command
 * register and D-state, as "watch:" lines in the flight log only: no NVRAM breadcrumb or synced write, which would block
 * inside IOGraphics' callbacks (test 26 hung during a mode change of the boot framebuffer after such writes).
 */
void NMXGPU::logPciState(const char *why)
{
    if (nmx_trace_get_level() <= 0 || pci_ == nullptr)
        return;
    char b[120];
    UInt16 cmd = pci_->configRead16(kIOPCIConfigCommand);
    int dstate = pmCap_ ? (pci_->configRead16(pmCap_ + 4) & 3) : -1;
    snprintf(b, sizeof(b), "watch: pci %s: command 0x%04x, D-state", why, cmd);
    nmx_trace(b, dstate);
}

IOReturn NMXGPU::powerStateWillChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *dev)
{
    char b[120];
    snprintf(b, sizeof(b), "watch: pm %s (%s) will change to state", dev ? dev->getName() : "?",
             dev ? dev->getMetaClass()->getClassName() : "?");
    nmx_trace(b, (long)state);
    logPciState("pm will");
    return kIOPMAckImplied;
}

IOReturn NMXGPU::powerStateDidChangeTo(IOPMPowerFlags caps, unsigned long state, IOService *dev)
{
    char b[120];
    snprintf(b, sizeof(b), "watch: pm %s (%s) did change to state", dev ? dev->getName() : "?",
             dev ? dev->getMetaClass()->getClassName() : "?");
    nmx_trace(b, (long)state);
    logPciState("pm did");
    return kIOPMAckImplied;
}

IOReturn NMXGPU::fbNotify(OSObject *obj, void *, IOFramebuffer *fb, IOIndex event, void *)
{
    char b[120];
    snprintf(b, sizeof(b), "watch: fb event from %s (%s)", fb ? fb->getName() : "?",
             fb ? fb->getMetaClass()->getClassName() : "?");
    nmx_trace(b, (long)event);
    NMXGPU *me = OSDynamicCast(NMXGPU, obj);
    if (me)
        me->logPciState("fb event");
    return kIOReturnSuccess;
}

IOReturn NMXGPU::ioMessage(void *target, void *, UInt32 type, IOService *provider, void *, vm_size_t)
{
    char b[120];
    snprintf(b, sizeof(b), "watch: message to %s (%s) 0x%08x", provider ? provider->getName() : "?",
             provider ? provider->getMetaClass()->getClassName() : "?", type);
    nmx_trace(b, (long)type);
    return kIOReturnSuccess;
}

void NMXGPU::watchBootFramebuffer()
{
    if (nmx_trace_get_level() <= 0 || pci_ == nullptr)
        return;
    /* nullmoth-fbflags 0x100 (bring-up): no watchers; shutdown stalled on every test start that had them (26-37) */
    if (nmx_xnu_nvram_int("nullmoth-fbflags") & 0x100) {
        nmx_trace("attach: boot framebuffer watchers off (nullmoth-fbflags 0x100)", 0);
        return;
    }
    pci_->findPCICapability(kIOPCIPowerManagementCapability, &pmCap_);
    pci_->registerInterestedDriver(this);
    pci_->registerInterest(gIOGeneralInterest, &NMXGPU::ioMessage, this, nullptr);
    int n = 0;
    IORegistryIterator *it = IORegistryIterator::iterateOver(pci_, gIOServicePlane, kIORegistryIterateRecursively);
    if (it != nullptr) {
        for (IORegistryEntry *e; (e = it->getNextObject()) != nullptr; ) {
            IOFramebuffer *f = OSDynamicCast(IOFramebuffer, e);
            if (f == nullptr || f->metaCast("IONDRVFramebuffer") == nullptr)
                continue;
            f->registerInterestedDriver(this);
            f->addFramebufferNotification(&NMXGPU::fbNotify, this, nullptr);
            f->registerInterest(gIOGeneralInterest, &NMXGPU::ioMessage, this, nullptr);
            n++;
        }
        it->release();
    }
    nmx_trace("attach: watching the boot framebuffer(s), PCI PM capability at", pmCap_);
    nmx_trace("attach: boot framebuffers watched", n);
    logPciState("before the publish");
}

static IOLock *g_lock;
static bool g_started;
static int g_devices;

static bool opted_in(IOPCIDevice *pci, uint16_t vendor)
{
    int v = 0;
    /* the boot picker's "Start once without NVIDIA driver" entry (-nvoff) parks every NullMoth GPU driver for that start */
    if (PE_parse_boot_argn("-nvoff", &v, sizeof(v)))
        return false;
    if (PE_parse_boot_argn(vendor == AMD_VENDOR ? "nmxamd" : "nmxintel", &v, sizeof(v)) && v != 0)
        return true;
    /*
     * One-shot opt-in for test rounds: the NVRAM variable nullmoth-gpu-once is consumed here, so a start that panics
     * or hangs later (not only during the attach the boot guard covers) is followed by a start without the driver.
     */
    if (IORegistryEntry *e = IORegistryEntry::fromPath("/options", gIODTPlane)) {
        bool once = false;
        if (IODTNVRAM *n = OSDynamicCast(IODTNVRAM, e)) {
            if (OSObject *o = n->copyProperty("nullmoth-gpu-once")) {
                o->release();
                once = true;
                if (const OSSymbol *k = OSSymbol::withCString("nullmoth-gpu-once")) {
                    n->removeProperty(k);
                    k->release();
                }
                n->sync();
            }
        }
        e->release();
        if (once) {
            IOLog("NullMoth GPU: one-shot opt-in (nullmoth-gpu-once) used for this start\n");
            return true;
        }
    }
    OSObject *p = pci->getProperty("nullmoth-gpu");
    if (OSBoolean *b = OSDynamicCast(OSBoolean, p))
        return b->isTrue();
    if (OSData *d = OSDynamicCast(OSData, p))
        return d->getLength() > 0 && ((const uint8_t *)d->getBytesNoCopy())[0] != 0;
    return false;
}

IOService *NMXGPU::probe(IOService *provider, SInt32 *score)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    uint16_t vendor = pci ? pci->configRead16(kIOPCIConfigVendorID) : 0;
    if (vendor != AMD_VENDOR && vendor != INTEL_VENDOR)
        return nullptr;
    if (!opted_in(pci, vendor))
        return nullptr;     /* not asked for: leave the device to macOS */
    return IOService::probe(provider, score);
}

bool NMXGPU::start(IOService *provider)
{
    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (pci == nullptr || g_lock == nullptr || !IOService::start(provider))
        return false;
    IOLockLock(g_lock);
    if (!g_started) {
        int err = nmx_port_start();
        if (err) {
            IOLockUnlock(g_lock);
            IOLog("NullMoth GPU: the driver layer did not start (%d)\n", err);
            IOService::stop(provider);
            return false;
        }
        g_started = true;
    }
    g_devices++;
    IOLockUnlock(g_lock);

    /*
     * amdgpu, i915 and xe load firmware while they attach. During boot matching that read would come before the root and
     * Data volumes are mounted, and mounting waits for matching to settle: the Mac would stop at the logo (seen with the
     * NPU kext on the same layer, 10-11). The attach runs on its own thread once the firmware folder exists; the firmware
     * framebuffer keeps the screen until then.
     */
    nmx_qos_set_service(pci);   /* lnl-0053: cpu_latency_qos target */
    pci_ = pci;
    dev_ = nullptr;
    fb_ = nullptr;
    pm_ = false;
    attach_ = 0;
    retain();
    thread_t t = THREAD_NULL;
    if (kernel_thread_start(&NMXGPU::attachThread, this, &t) != KERN_SUCCESS) {
        IOLog("NullMoth GPU: could not start the attach thread\n");
        attach_ = -1;
        release();
        return true;
    }
    thread_deallocate(t);
    return true;
}

void NMXGPU::attachThread(void *arg, wait_result_t)
{
    NMXGPU *self = (NMXGPU *)arg;
    self->attachNow();
    self->release();
}

/*
 * Boot guard, as in NMXNPU: the NPU kext on this layer panicked 7 s into every start until its boot argument was
 * removed from Linux. The attach, the modeset and the hand-over to macOS run between setting an NVRAM marker
 * and clearing it; a start that finds the marker still set follows an attach that never returned (a panic or a hang),
 * so this GPU stays with macOS and the driver says so. Turning the test driver off and on in the app clears it.
 */
static const char *const kAttachMarker = "nullmoth-gpu-attaching";

static IODTNVRAM *nmx_nvram()
{
    IORegistryEntry *e = IORegistryEntry::fromPath("/options", gIODTPlane);
    IODTNVRAM *n = OSDynamicCast(IODTNVRAM, e);
    if (n == nullptr && e != nullptr)
        e->release();
    return n;
}

static bool nmx_marker_set()
{
    IODTNVRAM *n = nmx_nvram();
    if (n == nullptr)
        return false;
    OSObject *v = n->copyProperty(kAttachMarker);
    bool set = v != nullptr;
    if (v)
        v->release();
    n->release();
    return set;
}

static void nmx_marker_write(bool on)
{
    IODTNVRAM *n = nmx_nvram();
    if (n == nullptr) {
        IOLog("NullMoth GPU: no NVRAM; the boot guard is off\n");
        return;
    }
    const OSSymbol *k = OSSymbol::withCString(kAttachMarker);
    if (k != nullptr) {
        if (on) {
            OSData *d = OSData::withBytes("1", 1);
            if (d == nullptr || !n->setProperty(k, d))
                IOLog("NullMoth GPU: could not set the boot guard\n");
            if (d)
                d->release();
        } else {
            n->removeProperty(k);
        }
        k->release();
    }
    n->sync();
    n->release();
}

/*
 * nmxtrace=3 (bsdcompat/src/nmx_trace.c): each checkpoint is also kept in NVRAM as nullmoth-gpu-trace and synced, so
 * a start that hangs with a black screen and no saved log still tells, at the next start, the last step it reached
 * (Wildcat Lake test 5: the panel went black during xe_gt_init_hwconfig and nothing was logged).
 */
extern "C" void nmx_xnu_nvram_note(const char *key, const char *text)
{
    IODTNVRAM *n = nmx_nvram();
    if (n == nullptr || key == nullptr || text == nullptr) {
        if (n)
            n->release();
        return;
    }
    size_t len = strlen(text);
    if (len > 120)
        len = 120;
    const OSSymbol *k = OSSymbol::withCString(key);
    OSData *d = OSData::withBytes(text, (unsigned)len);
    if (k != nullptr && d != nullptr)
        n->setProperty(k, d);
    if (d)
        d->release();
    if (k)
        k->release();
    n->sync();
    n->release();
}

/* lnl-0013: copy an NVRAM variable to another key (the GT heartbeat keeps the previous start's last line before it
 * writes its own); nothing happens when the source is absent */
extern "C" void nmx_xnu_nvram_copy(const char *from, const char *to)
{
    IODTNVRAM *n = nmx_nvram();
    if (n == nullptr || from == nullptr || to == nullptr) {
        if (n)
            n->release();
        return;
    }
    OSObject *o = n->copyProperty(from);
    OSData *d = OSDynamicCast(OSData, o);
    if (d != nullptr && d->getLength() > 0) {
        const OSSymbol *k = OSSymbol::withCString(to);
        if (k != nullptr) {
            n->setProperty(k, d);
            k->release();
        }
        n->sync();
    }
    if (o)
        o->release();
    n->release();
}

/* an NVRAM variable as a number (its data parsed as decimal text, or its first byte); 0 when absent */
extern "C" int nmx_xnu_nvram_int(const char *key)
{
    IODTNVRAM *n = nmx_nvram();
    if (n == nullptr || key == nullptr) {
        if (n)
            n->release();
        return 0;
    }
    int v = 0;
    if (OSObject *o = n->copyProperty(key)) {
        if (OSData *d = OSDynamicCast(OSData, o)) {
            const char *b = (const char *)d->getBytesNoCopy();
            unsigned len = d->getLength();
            bool text = len > 0;
            for (unsigned i = 0; i < len && text; i++)
                if (b[i] < '0' || b[i] > '9')
                    text = false;
            if (text)
                for (unsigned i = 0; i < len; i++)
                    v = v * 10 + (b[i] - '0');
            else if (len > 0)
                v = (unsigned char)b[0];
        }
        o->release();
    }
    n->release();
    return v;
}

extern "C" void nmx_xnu_trace_breadcrumb(const char *step)
{
    nmx_xnu_nvram_note("nullmoth-gpu-trace", step);
}

void NMXGPU::attachNow()
{
    nmx_trace("attach: waiting for the firmware folder", 0);
    int err = nmx_xnu_wait_firmware_root(300);
    nmx_trace("attach: firmware folder (err)", err);
    /* the root file system is up: the flight recorder (nmxtrace) starts writing what it has buffered since load */
    nmx_flight_start();
    if (err) {
        IOLog("NullMoth GPU: the firmware folder never appeared (%d); this GPU stays with macOS\n", err);
        attach_ = -1;
        return;
    }
    /* after the firmware folder, so the hold never delays the mount it waits for */
    holdDisplay();
    if (nmx_marker_set()) {
        IOLog("NullMoth GPU: the last attach of %04x:%04x never returned (the Mac stopped or restarted); this GPU stays "
              "with macOS. Send logs, then turn the test driver off and on to try again\n",
              pci_->configRead16(kIOPCIConfigVendorID), pci_->configRead16(kIOPCIConfigDeviceID));
        setProperty("nullmoth-gpu-state", "parked: the last attach never returned");
        releaseDisplay("parked by the boot guard");
        attach_ = -1;
        return;
    }
    nmx_marker_write(true);
    if (nmx_xnu_nvram_int("nullmoth-fbflags") & 0x10) {
        nmx_trace("attach: retiring the boot framebuffer before the drivers (nullmoth-fbflags 0x10)", 0);
        nmx_fb_retire_boot_early(this);
        nmx_trace("attach: PCI command after the retirement", pci_->configRead16(kIOPCIConfigCommand));
        pci_->setMemoryEnable(true);
        pci_->setBusMasterEnable(true);
        nmx_trace("attach: PCI command re-enabled", pci_->configRead16(kIOPCIConfigCommand));
    }
    nmx_trace("attach: boot guard set, offering the GPU to the drivers", 0);
    dev_ = nmx_port_attach(pci_);
    nmx_trace("attach: drivers returned (attached)", dev_ != nullptr);
    if (dev_ == nullptr) {
        nmx_marker_write(false);
        IOLog("NullMoth GPU: no driver took %04x:%04x\n", pci_->configRead16(kIOPCIConfigVendorID),
              pci_->configRead16(kIOPCIConfigDeviceID));
        releaseDisplay("no driver took the GPU");
        attach_ = -1;
        return;
    }

    static IOPMPowerState states[2] = {
        { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { kIOPMPowerStateVersion1, kIOPMPowerOn, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    PMinit();
    pci_->joinPMtree(this);
    registerPowerDriver(this, states, 2);
    /*
     * Stay on unless the system sleeps. Without a desire of its own the GPU's power state follows its power children:
     * the framebuffer published below joins the tree as one, at state 0, and power management then took this driver
     * to 0 too - suspending xe under a running display (Wildcat Lake: the whole Mac froze right after
     * IOFramebuffer::start, while the same start without a framebuffer ran on; nullmoth-fbstop=1, test 15).
     */
    changePowerStateTo(1);
    pm_ = true;
    registerService();
    /* NMXAccel (the Metal accelerator for this GPU) starts only on a device this driver has claimed; it declined while
       the claim was pending, so matching on the device runs again now that it is set */
    /*
     * nullmoth-accel-delay <seconds> (bring-up): announce the claim that long after the publish instead of now, so
     * NMXAccel starts with the desktop up and its log being recorded (the first start with NMXAccel stopped the Mac
     * ~1 s after the publish, with nothing saved). 0 or unset: now, as before.
     */
    int accelDelay = nmx_xnu_nvram_int("nullmoth-accel-delay");
    if (accelDelay > 0 && accelDelay <= 600 && (claimCall_ = thread_call_allocate(&NMXGPU::claimFire, this)) != nullptr) {
        retain();   /* for the delayed claim */
        uint64_t d;
        clock_interval_to_deadline((uint32_t)accelDelay, kSecondScale, &d);
        thread_call_enter_delayed(claimCall_, d);
        IOLog("NullMoth GPU: the claim (NMXAccel) is announced in %d s (nullmoth-accel-delay)\n", accelDelay);
        nmx_trace("attach: claim delayed (s)", accelDelay);
    } else {
        pci_->setProperty("nmxgpu-claimed", kOSBooleanTrue);
        pci_->registerService();
    }
    /* light the outputs and hand them to macOS; without it the device still renders, with no screen of its own */
    watchBootFramebuffer();
    /*
     * What System Information (SPDisplaysReporter) and About This Mac read off the GPU's PCI entry: its name ("model",
     * shown as the chipset model) and the graphics memory ("VRAM,totalMB"; an integrated GPU's is shared system RAM,
     * reported as Apple's Intel drivers do: 1536 MB with 8 GB of RAM, 2048 MB with more). Without them the GPU had no
     * name and "VRAM (Total): 7 MB" (Wildcat Lake). Only when this driver drives the GPU.
     */
    if (pci_->configRead16(kIOPCIConfigVendorID) == 0x8086 && pci_->getProperty("model") == nullptr) {
        static const char kModel[] = "Intel Graphics";
        if (OSData *m = OSData::withBytes(kModel, sizeof(kModel))) { pci_->setProperty("model", m); m->release(); }
    }
    {
        uint64_t mem = 0; size_t len = sizeof(mem);
        uint32_t vramMB = (sysctlbyname("hw.memsize", &mem, &len, nullptr, 0) == 0 && mem > (8ull << 30)) ? 2048 : 1536;
        pci_->setProperty("VRAM,totalMB", vramMB, 32);
        nmx_trace("attach: published model and VRAM,totalMB", (long)vramMB);
    }
    nmx_trace("attach: publishing the framebuffer", 0);
    fb_ = nmx_fb_publish(this, dev_);
    nmx_trace("attach: framebuffer published", fb_ != nullptr);
    /* nullmoth-fbflags 0x200: the accelerator releases the hold when it has armed the head (nmxDisplayReady, below),
       so WindowServer finds the head ready to composite on; the 30 s cap still applies */
    if (fb_ != nullptr && (nmx_xnu_nvram_int("nullmoth-fbflags") & 0x200))
        nmx_trace("attach: display hold kept for the accelerator", 0);
    else
        releaseDisplay(fb_ != nullptr ? "framebuffer published" : "no framebuffer");
    nmx_marker_write(false);
    IOLog("NullMoth GPU: driving %04x:%04x (build %s)\n", pci_->configRead16(kIOPCIConfigVendorID),
          pci_->configRead16(kIOPCIConfigDeviceID), NMX_BUILD_STAMP);
    OSSynchronizeIO();
    attach_ = 1;
}

void NMXGPU::holdDisplay()
{
    holdCap_ = thread_call_allocate(&NMXGPU::holdCapFire, this);
    if (holdCap_ == nullptr)
        return;
    retain();   /* for the cap timer */
    if (OSCompareAndSwap(0, 1, &holding_))
        adjustBusy(1);
    uint64_t d;
    clock_interval_to_deadline(30, kSecondScale, &d);
    thread_call_enter_delayed(holdCap_, d);
    nmx_trace("attach: display hold: registry busy until the framebuffer is published (30 s at most)", 0);
}

/*
 * A synchronous terminate of the boot framebuffer waits for IOKit's termination work, which did not finish while
 * NMXGPU (below the same PCI device) was busy: test 34 stopped inside the retirement with no panic. The hold is
 * lifted for it; the termination itself keeps the registry busy meanwhile.
 */
void NMXGPU::pauseDisplayHold()
{
    if (OSCompareAndSwap(1, 2, &holding_)) {
        adjustBusy(-1);
        nmx_trace("publish: display hold paused for the retirement", 0);
    }
}

void NMXGPU::resumeDisplayHold()
{
    if (OSCompareAndSwap(2, 1, &holding_)) {
        adjustBusy(1);
        nmx_trace("publish: display hold resumed", 0);
    }
}

extern "C++" void nmx_gpu_accel_armed(IOService *gpu)
{
    if (NMXGPU *g = OSDynamicCast(NMXGPU, gpu))
        g->accelArmed();
}

extern "C++" void nmx_gpu_pause_display_hold(IOService *gpu, bool pause)
{
    NMXGPU *g = OSDynamicCast(NMXGPU, gpu);
    if (g == nullptr)
        return;
    if (pause)
        g->pauseDisplayHold();
    else
        g->resumeDisplayHold();
}

void NMXGPU::releaseDisplay(const char *why)
{
    if (OSCompareAndSwap(1, 0, &holding_)) {
        adjustBusy(-1);
        IOLog("NullMoth GPU: display hold released (%s)\n", why);
        nmx_trace("attach: display hold released", 0);
    } else if (OSCompareAndSwap(2, 0, &holding_)) {
        nmx_trace("attach: display hold released (it was paused)", 0);
    }
    if (holdCap_ != nullptr && thread_call_cancel(holdCap_)) {
        thread_call_free(holdCap_);
        holdCap_ = nullptr;
        release();
    }
}

void NMXGPU::claimFire(thread_call_param_t p0, thread_call_param_t)
{
    NMXGPU *self = (NMXGPU *)p0;
    if (self->attach_ >= 0 && self->pci_ != nullptr && !self->isInactive()) {
        IOLog("NullMoth GPU: announcing the claim now (NMXAccel may start)\n");
        nmx_trace("attach: claim announced (delayed)", 0);
        self->pci_->setProperty("nmxgpu-claimed", kOSBooleanTrue);
        self->pci_->registerService();
    }
    self->release();
}

void NMXGPU::holdCapFire(thread_call_param_t p0, thread_call_param_t)
{
    NMXGPU *self = (NMXGPU *)p0;
    if (OSCompareAndSwap(1, 0, &self->holding_)) {
        self->adjustBusy(-1);
        IOLog("NullMoth GPU: display hold ran out (30 s); WindowServer goes on\n");
    } else {
        OSCompareAndSwap(2, 0, &self->holding_);
    }
    self->release();   /* the timer's reference; the call itself is freed by releaseDisplay or stays allocated */
}

void NMXGPU::stop(IOService *provider)
{
    nmx_xnu_diag_fini();
    /* an attach still running on its thread finishes first (it holds a reference on this object meanwhile) */
    for (int i = 0; attach_ == 0 && i < 6000; i++)
        IOSleep(100);
    provider->removeProperty("nmxgpu-claimed");
    if (fb_ != nullptr)
        nmx_fb_unpublish(fb_, this, dev_);
    fb_ = nullptr;
    if (pm_)
        PMstop();
    pm_ = false;
    nmx_port_detach(dev_);
    dev_ = nullptr;
    IOLockLock(g_lock);
    g_devices--;
    IOLockUnlock(g_lock);
    IOService::stop(provider);
}

IOUserClient *nmx_drm_user_client(IOService *provider, task_t owningTask, void *securityID, UInt32 type);

/* type 'NMXD': a DRM node opened through IOKit (xnu/nmx_drmuc.cpp), for sandboxed processes such as WindowServer */
IOReturn NMXGPU::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties,
                               IOUserClient **handler)
{
    if (type != 'NMXD')
        return IOService::newUserClient(owningTask, securityID, type, properties, handler);
    if (attach_ != 1)
        return kIOReturnNotReady;
    IOUserClient *c = nmx_drm_user_client(this, owningTask, securityID, type);
    if (c == nullptr)
        return kIOReturnNoResources;
    *handler = c;
    return kIOReturnSuccess;
}

/* state 0 = sleep, 1 = on */
IOReturn NMXGPU::setPowerState(unsigned long state, IOService *device)
{
    /*
     * IOKit sets the initial power state ("on") as soon as registerPowerDriver runs, and repeats a state the device is
     * already in. Forwarding those as device_resume restarted a running GPU: xe's resume path restarts the GT and
     * starts GuC submission a second time, which left its stopped count at -1, and every exec queue created afterwards
     * started paused (its jobs never reached the GuC). Only a power-on after a suspend this driver did is a resume.
     */
    bool on = state != 0;
    nmx_trace("attach: NMXGPU setPowerState (state)", (long)state);
    if (dev_ != nullptr && on == suspended_) {
        int err = nmx_port_power(dev_, on);
        if (err)
            IOLog("NullMoth GPU: %s returned %d\n", on ? "resume" : "suspend", err);
        suspended_ = !on;
        if (on && !err)
            nmx_fb_resume_kick = 1;   /* lnl-0031: xnu/nmx_fb.cpp kickFire */
        nmx_trace("attach: NMXGPU setPowerState done (err)", (long)err);
    }
    return kIOPMAckImplied;
}

void NMXGPU::systemWillShutdown(IOOptionBits spec)
{
    /* "attach:" breadcrumbs (NVRAM, synced): a shutdown that stalls leaves the last step for the next start */
    nmx_trace("attach: shutdown: systemWillShutdown (spec)", (long)spec);
    if (dev_ != nullptr) {
        nmx_trace("attach: shutdown: xe shutdown", 0);
        nmx_port_shutdown(dev_);
        nmx_trace("attach: shutdown: xe shutdown done", 0);
    }
    IOService::systemWillShutdown(spec);
    nmx_trace("attach: shutdown: acknowledged", 0);
}

/* ---- module start/stop: the stop refuses while device nodes are open ------------------------------------------------- */

extern "C" {
kern_return_t nmx_kmod_start(kmod_info_t *ki, void *data);
kern_return_t nmx_kmod_stop(kmod_info_t *ki, void *data);
}

kern_return_t nmx_kmod_start(kmod_info_t *ki, void *data)
{
    g_lock = IOLockAlloc();
    return g_lock ? KERN_SUCCESS : KERN_FAILURE;
}

kern_return_t nmx_kmod_stop(kmod_info_t *ki, void *data)
{
    IOLockLock(g_lock);
    if (g_started) {
        if (g_devices > 0 || nmx_port_busy() > 0) {
            IOLockUnlock(g_lock);
            IOLog("NullMoth GPU: still in use; not unloading\n");
            return KERN_FAILURE;
        }
        nmx_port_stop();
        g_started = false;
    }
    IOLockUnlock(g_lock);
    IOLockFree(g_lock);
    g_lock = nullptr;
    return KERN_SUCCESS;
}

/* libkmod's entry points; they call _realmain/_antimain below */
extern "C" {
kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);
KMOD_EXPLICIT_DECL(com.nullmoth.NMXGPU, "1.0.0", _start, _stop)
__private_extern__ kmod_start_func_t *_realmain = nmx_kmod_start;
__private_extern__ kmod_stop_func_t *_antimain = nmx_kmod_stop;
}
