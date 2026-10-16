// NMXVirtioGPU: the virtio-gpu side of QEMU's virtio-vga, enough to show a guest-memory frame on the host.
//
// virtio-vga starts in VGA mode (the firmware's linear framebuffer in BAR0). Once the guest sets a virtio scanout,
// QEMU shows that instead; with blob=true (and a memfd-backed guest RAM) a scanout can be a "blob" resource made of
// guest pages, which QEMU exports to the host as a dmabuf (udmabuf) and its GL display shows without copying. A device
// reset puts QEMU back in VGA mode.
//
// One control queue, one command in flight, completion by polling: commands are rare (setup, then one flush per frame).
#pragma once
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLocks.h>

class NMXVirtioGPU {
public:
    // the virtio transport, feature negotiation and the control queue; false leaves the device in VGA mode
    bool init(IOPCIDevice *pci);
    // back to VGA mode (device reset) and everything freed
    void reset();
    bool ready() const { return fReady; }
    bool hasBlob() const { return fBlob; }
    bool hasEdid() const { return fEdid; }

    // scanout 0's preferred size (the host window), 0 x 0 when the host reports none
    bool displayInfo(uint32_t *w, uint32_t *h, bool *enabled);
    // a guest-memory blob resource over one physically contiguous range
    bool createBlob(uint32_t resourceId, uint64_t phys, uint64_t size);
    // the same over a scatter list (addr/len pairs, page-aligned); at most kMaxEntries
    struct Range { uint64_t addr; uint32_t len; };
    static constexpr uint32_t kMaxEntries = 4000;
    bool createBlobSG(uint32_t resourceId, const Range *r, uint32_t n, uint64_t size);
    bool unrefResource(uint32_t resourceId);
    // shows the blob on scanout 0 (XRGB8888, little-endian: memory order B G R X)
    bool setScanoutBlob(uint32_t resourceId, uint32_t w, uint32_t h, uint32_t stride);
    // disables scanout 0 (resource 0): QEMU keeps the last frame
    bool disableScanout();
    // tells the host the rectangle changed
    bool flush(uint32_t resourceId, uint32_t x, uint32_t y, uint32_t w, uint32_t h);

    uint64_t commands() const { return fCommands; }
    uint64_t failures() const { return fFailures; }
    // round-trip time per command kind (0 flush, 1 set scanout, 2 other): count, total and longest, in ns
    struct Timing { uint64_t n, totalNs, maxNs; };
    Timing timing(unsigned kind) const { return kind < 3 ? fTiming[kind] : Timing{}; }

private:
    IOPCIDevice *fPci = nullptr;
    IOMemoryMap *fBarMap[6] = {};
    volatile uint8_t *fCommon = nullptr, *fNotifyBase = nullptr, *fIsr = nullptr, *fDevCfg = nullptr;
    uint32_t fNotifyMult = 0;
    volatile uint16_t *fNotify = nullptr;      // the control queue's notify register
    IOBufferMemoryDescriptor *fRing = nullptr; // descriptors, avail and used rings, then the response area
    uint64_t fRingPhys = 0;
    uint8_t *fRingKva = nullptr;
    IOBufferMemoryDescriptor *fCmd = nullptr;  // the command area (a blob's scatter list makes it large)
    uint64_t fCmdPhys = 0;
    uint8_t *fCmdKva = nullptr;
    uint16_t fQSize = 0, fAvailIdx = 0, fUsedSeen = 0;
    IOLock *fLock = nullptr;
    bool fReady = false, fBlob = false, fEdid = false;
    uint64_t fCommands = 0, fFailures = 0;
    Timing fTiming[3] = {};

    volatile uint8_t *mapCap(uint8_t bar, uint32_t offset, uint32_t length);
    bool setupQueue();
    // sends cmd and waits for the response; returns the response type (0 on timeout)
    uint32_t submit(const void *cmd, uint32_t cmdLen, void *resp, uint32_t respLen);
    bool submitNoData(const void *cmd, uint32_t cmdLen, const char *what);
};
