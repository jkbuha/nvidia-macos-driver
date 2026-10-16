#!/usr/bin/env python3
# gen.py: NMXAGDC's source is NVRMAGDC's (kexts/NVRMAGDC/nvrm-agdc.cpp) with the few changes a VM display needs:
#   - the GPU is the PCI device NMXGPU drives (an SR-IOV VF), and its one framebuffer is NMXVGAFB, which sits under
#     another PCI device (the VM's virtio-vga): NVRMAGDC only reports framebuffers under the GPU's own device
#   - vendor Intel; its own class, kmod and sysctl names (debug.nmxfb_agdc*)
# WindowServer builds one display pipe per framebuffer in this object's 0x980 reply; without one it found no display
# pipe for NMXVGAFB ("Unable to find display pipe for IOFB service") and composited nothing.
import os, sys
here = os.path.dirname(os.path.abspath(__file__))
s = open(os.path.join(here, "../NVRMAGDC/nvrm-agdc.cpp")).read()
def rep(old, new, n=1):
    global s
    assert s.count(old) == n, (old[:60], s.count(old))
    s = s.replace(old, new)
rep('#include "nvrm_off.h"', '#include "../NVRMAGDC/nvrm_off.h"')
rep('#include "AppleGraphicsDeviceControl_re.h"', '#include "../NVRMAGDC/AppleGraphicsDeviceControl_re.h"')
rep('#include "nvrm-agdc-k5.h"', '#include "../NVRMAGDC/nvrm-agdc-k5.h"')
rep('KMOD_EXPLICIT_DECL(com.nullmoth.NVRMAGDC,', 'KMOD_EXPLICIT_DECL(com.nullmoth.NMXAGDC,')
rep('IOLog("NVRM-agdc: "', 'IOLog("NMX-agdc: "')
s = s.replace("NVDADeviceControl", "NMXDeviceControl").replace("NVDAGDCLoader", "NMXAGDCLoader")
s = s.replace("nvrmfb_agdc", "nmxfb_agdc")
rep('strlcpy(v->vendor, "NVIDIA", sizeof v->vendor); v->vendorID = 0x10de;',
    'strlcpy(v->vendor, "Intel", sizeof v->vendor); v->vendorID = 0x8086;')
# targets: the framebuffer is NMXVGAFB, the GPU is the PCI device NMXGPU claimed
rep('''    OSDictionary *m = IOService::serviceMatching("NVRMNVDAFramebuffer"); if (!m) return;
    IOService *f = IOService::copyMatchingService(m); m->release(); if (!f) return;
    IOService *p = f->getProvider(); int hops = 0;
    while (p && !p->metaCast("IOPCIDevice") && hops++ < 8) p = p->getProvider();
    if (!p || !p->metaCast("IOPCIDevice")) { f->release(); return; }''',
    '''    // the framebuffer and GPU NMXAccel handed to nmxAgdcUp: it can arm the display while the framebuffer is still
    // registering, when a matching lookup does not find it yet; the lookups below are the fallback
    IOService *f = gAgdcHintFB, *p = gAgdcHintPCI;
    if (f && p && p->metaCast("IOPCIDevice")) { f->retain(); gAgdcFBRef = f; *fb = f; *pci = p; return; }
    OSDictionary *m = IOService::serviceMatching("NMXVGAFB"); if (!m) return;
    f = IOService::copyMatchingService(m); m->release(); if (!f) return;
    OSDictionary *g = IOService::serviceMatching("NMXGPU"); IOService *gpu = g ? IOService::copyMatchingService(g) : nullptr;
    OSSafeReleaseNULL(g);
    p = gpu ? gpu->getProvider() : nullptr; OSSafeReleaseNULL(gpu);
    if (!p || !p->metaCast("IOPCIDevice")) { f->release(); return; }''')
# the hints live next to the other AGDC state
rep('''static IOService *gAgdcFBRef = nullptr;''', '''static IOService *gAgdcFBRef = nullptr;
static IOService *gAgdcHintFB = nullptr, *gAgdcHintPCI = nullptr;   // from nmxAgdcUp (NMXAccel's framebuffer and GPU)''')
rep('''    OSDictionary *m = IOService::serviceMatching("NVRMNVDAFramebuffer");
    OSIterator *it''', '''    OSDictionary *m = IOService::serviceMatching("NMXVGAFB");
    OSIterator *it''')
rep('''        if (p != pci) { other++;''', '''        (void)p;
        if (false) { other++;''')
# no sysctl arming: NMXAccel brings the AGDC object up when it arms the VM display (phase 1, before WindowServer looks
# for displays), with the link-configuration answers (K5) on; the loader publishes itself so NMXAccel can find it
rep('''    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NMXAGDCLoader, IOService)''', '''    virtual void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
    virtual IOReturn callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4) APPLE_KEXT_OVERRIDE;
};
OSDefineMetaClassAndStructors(NMXAGDCLoader, IOService)
IOReturn NMXAGDCLoader::callPlatformFunction(const OSSymbol *fn, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fn && fn->isEqualTo("nmxAgdcUp")) {
        gAgdcK5 = 1; gAgdcWant = 1;
        gAgdcHintPCI = OSDynamicCast(IOService, (OSObject *)p1); gAgdcHintFB = OSDynamicCast(IOService, (OSObject *)p2);
        OSIncrementAtomic(&gAgdcBusy); nvdaAgdcWorkBody(); OSDecrementAtomic(&gAgdcBusy);
        gAgdcHintPCI = gAgdcHintFB = nullptr;   // not retained: only for this call
        FBLOG("AGDC: brought up for the VM display -> state %d", gAgdcState);
        return gAgdcState == 1 ? kIOReturnSuccess : kIOReturnError;
    }
    return IOService::callPlatformFunction(fn, wait, p1, p2, p3, p4);
}''')
rep('nvdaAgdcInstallSysctl(); FBLOG("loaded; idle until `sysctl debug.nmxfb_agdc=1`"); return true;',
    'nvdaAgdcInstallSysctl(); registerService(); FBLOG("loaded; comes up when NMXAccel arms a VM display"); return true;')
open(os.path.join(here, "nmx-agdc.cpp"), "w").write("// GENERATED by gen.py from ../NVRMAGDC/nvrm-agdc.cpp. Do not edit.\n" + s)
print("nmx-agdc.cpp written")
