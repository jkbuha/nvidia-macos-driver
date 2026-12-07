/* The kext's interface to the port (implemented in src/nmx_port.c); plain types only, shared with the C++ side. */
#ifndef NMX_PORT_H
#define NMX_PORT_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
int nmx_port_start(void);
void nmx_port_stop(void);
/* device-node opens still outstanding: the kext must not stop while this is nonzero */
int nmx_port_busy(void);
void *nmx_port_attach(void *iopci);
void *nmx_port_attach_pci(void *iopci);
void nmx_port_detach(void *dev);
int nmx_port_power(void *dev, int on);
int nmx_port_shutdown(void *dev);

/* the display bridge (override/src/nmx_fb_bridge.c): one scan-out buffer on every lit output of the device */
struct nmx_fb_info {
    int ok;
    uint32_t width, height, pitch;      /* the buffer: XRGB8888, 'pitch' bytes per row */
    uint64_t phys, size;                /* its physical range (contiguous, through the GPU aperture) */
    uint64_t kva;                       /* its kernel mapping */
    uint32_t pclk_khz;                  /* timing of the largest output's mode */
    uint32_t htotal, vtotal, hsync_start, hsync_end, vsync_start, vsync_end;
};
/* before the driver attaches: settings the bridge needs from the driver (scan-out buffers in contiguous VRAM) */
void nmx_fb_before_attach(void);
int nmx_fb_open(void *dev, struct nmx_fb_info *out);
void nmx_fb_close(void *dev);
int nmx_fb_power(void *dev, int on);
/* NMXAccel's double-buffered frames: the buffer on the outputs, the one to copy the next frame into, and the flip */
int nmx_fb_front(void *dev, uint64_t *kva);
int nmx_fb_back(void *dev, uint64_t *kva, uint32_t *pitch);
int nmx_fb_flip(void *dev);
/* lnl-0065 (nmxext=1): the external output as a second display: its buffer/timing (ok = lit), a generation that changes
   on every connect/disconnect/mode change, whether macOS holds a framebuffer on it, the mode switch, and the change hook */
int nmx_fb_ext_info(void *dev, struct nmx_fb_info *out, unsigned *gen);
void nmx_fb_ext_published(void *dev, int yes);
int nmx_fb_ext_mode(void);
extern void (*nmx_fb_ext_hook)(void *dev);
/*
 * MeowXE3: per-client GPU memory (one entry per open DRM file: the process that opened it, its GEM objects and their
 * size, and how much of that is shared with other processes) and the xe system-memory heap in use (TTM TT) and its size.
 * Returns the number of entries (at most max), or -1 when the device has no bridge.
 */
struct nmx_gpu_client { int pid; unsigned int objects; uint64_t bytes; uint64_t shared_bytes; };
int nmx_gpu_clients(void *dev, struct nmx_gpu_client *out, int max, uint64_t *tt_used, uint64_t *tt_size);
/*
 * MeowXE3: the built-in panel's backlight (eDP), in percent of its range. set < 0 only reads. Returns 0, or ENODEV when
 * the device has no panel with a backlight the display driver controls.
 */
int nmx_fb_backlight(void *dev, int set, int *cur);
/* MeowXE3: the GPU's clock from the GuC (MHz): actual, current request, min, max, RP0, RPe, RPn. 0 or ENODEV. */
int nmx_fb_gpufreq(void *dev, uint32_t freq[7]);
#ifdef __cplusplus
}
#endif
#endif
