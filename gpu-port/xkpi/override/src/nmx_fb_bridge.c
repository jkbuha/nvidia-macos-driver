/*
 * The display bridge, DRM side: lights the GPU's outputs with one scan-out buffer that macOS draws into.
 *
 * It is an in-kernel DRM client, the same mechanism Linux's fbdev emulation uses: probe the connectors, pick each
 * output's preferred mode, create one XRGB8888 buffer as large as the largest mode, point every lit CRTC at it and
 * commit. The buffer's CPU view is the GPU aperture (a CPU-visible, contiguous VRAM buffer read through the BAR), so
 * the kext publishes its physical range as the IOFramebuffer's VRAM and WindowServer draws straight into what the
 * display engine scans out. Smaller outputs show the top-left of the buffer (mirrored), as fbdev does.
 *
 * Any step that fails leaves no client behind and reports why; the kext then publishes no framebuffer.
 */
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/iosys-map.h>
#include <linux/ktime.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/wait.h>
#include <linux/delay.h>

#include <drm/drm_client.h>
#include <drm/drm_device.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_modes.h>
#include <drm/drm_crtc.h>
#include <drm/drm_connector.h>
#include <drm/drm_property.h>
#include <drm/drm_vblank.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <linux/idr.h>

#include <sys/bus.h>

#include "nmx_xnu.h"
#include "nmx_port.h"

struct nmx_fb {
    struct drm_client_dev client;
    struct drm_client_buffer *buffer;
    struct iosys_map map;
    int mapped;
    struct nmx_fb_info info;
    int registered;     /* drm_client_register returned: hotplugs from here on are real */
    int dpms_on;        /* outputs lit (the open leaves them on); nmx_fb_power skips a request for the current state */
    /*
     * Up to three scan-out buffers for NMXAccel's copied frames (nmx_fb_back / nmx_fb_flip). 'buffer'/'map' always
     * name the one on the outputs (slot[front]). A frame is copied into a buffer that is neither on the outputs nor
     * being flipped, and flipped on at vertical blank by flip_work, so the caller (WindowServer's present) does not
     * wait for the flip: waiting for it took 12 ms of every 16.7 ms frame and halved the frame rate of heavy
     * animations (genie, window drags; MeowXE3 1.0.2 timers). A copy into the buffer being scanned out tore.
     */
    struct drm_client_buffer *slot[3];
    struct iosys_map slot_map[3];
    int slot_mapped[3];
    int slot_state[3];  /* SLOT_* */
    int nslots;         /* 1 (no flips), 2 or 3 */
    int sysslots;       /* lnl-0057: flip slots created in system memory (not stolen) */
    int slot0_sys;      /* lnl-0058: slot 0 (the IOFramebuffer VRAM) is one contiguous run of system memory, not stolen */
    int front;          /* the slot on the outputs */
    int flips_ok;       /* flipping works: off when there is no second buffer or a flip failed or took over kFlipMaxNs */
    struct mutex flip_lock;
    struct workqueue_struct *flip_wq;
    struct work_struct flip_work;
    wait_queue_head_t flip_wait;    /* a slot became free, or flips went off */
    /* lnl-0080: write-back views of the flip slots for the duplicate-frame compare (nmxpsrfix), built on first use */
    const char *dd_wb[3];
    void *dd_wbh[3];
    uint64_t dd_ph[3][3];           /* physical address of the first, middle and last page when the view was built */
    /*
     * lnl-0065 (jkbuha, opt-in boot-arg nmxext=1): an external output (USB-C DP alt mode / HDMI adapter) as a second
     * display with its own buffer and CRTC instead of a clone of the panel. One external head; the buffer stays
     * allocated while macOS has a framebuffer on it (ext_published), so a disconnect only takes the output offline.
     */
    struct drm_client_buffer *ext_buf;
    struct iosys_map ext_map;
    int ext_mapped;
    int ext_lit;                    /* the external output is lit from ext_buf */
    int ext_published;              /* xnu/nmx_fb.cpp has an IOFramebuffer on ext_buf: never free or shrink it */
    unsigned ext_gen;               /* bumped on every change of the external output (connect, disconnect, mode) */
    struct nmx_fb_info ext_info;
};

enum { SLOT_FREE, SLOT_WRITING, SLOT_QUEUED, SLOT_PENDING, SLOT_FRONT, SLOT_RESERVED };

/*
 * lnl-0057: Lunar Lake must not scan out of (or have the CPU stream frames into) stolen memory. Linux applies
 * Wa_22019338487_display (PLATFORM(LUNARLAKE)): intel_fbdev_fb.c never allocates the fbdev buffer in stolen there and
 * xe_plane_initial.c drops a BIOS framebuffer that sits in stolen. The bridge put all three scan-out buffers in stolen
 * and NMXAccel memcpy'd every frame into them. With nmxfbsys (default 1) the two flip buffers are ordinary pinned
 * system-memory scan-out BOs (the Linux fbdev path), and slot 0 - the stolen buffer published as the IOFramebuffer's
 * VRAM, which must stay one physical run - is parked (SLOT_RESERVED) once the first flip moves the outputs off it, so
 * steady-state scan-out and the per-frame copies never touch stolen. nmxfbsys=0 restores the old layout.
 */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
static int nmx_fbsys_mode = -1;
/*
 * lnl-0058: nmxfbsys=2 (default) also takes slot 0 - the buffer published as the IOFramebuffer's VRAM, which
 * CoreDisplay/NMXAccel map by physical address and which must stay one physical run - out of stolen: it becomes a
 * system-memory scan-out BO whose pages are one contiguous run (nmx_ttm_want_contig, ttm_pool.c), so nothing on the
 * display or CPU frame path is in stolen any more. 1 = lnl-0057 (slot 0 stolen, parked), 0 = all stolen (old).
 */
static int nmx_fbsys(void)
{
    if (nmx_fbsys_mode < 0) {
        int v = 2;
        if (PE_parse_boot_argn("nmxfbsys", &v, sizeof(v)) && v >= 0 && v <= 2)
            nmx_fbsys_mode = v;
        else
            nmx_fbsys_mode = 2;
    }
    return nmx_fbsys_mode;
}

/* lnl-0058: set while slot 0 is created and first mapped: ttm_pool_alloc gives the BO one contiguous run */
int nmx_ttm_want_contig;
/* lnl-0080: boot-arg nmxpsrfix (duplicate-frame drop for PSR), see dd_compare() */
#define NMX_PSRFIX_DEDUP   0x1
#define NMX_PSRFIX_MEASURE 0x4
#define NMX_DD_MAX_US      20000
static int nmx_psrfix_mode = -1;
static int nmx_psrfix(void)
{
    if (nmx_psrfix_mode < 0) {
        int v = 0;
        if (!PE_parse_boot_argn("nmxpsrfix", &v, sizeof(v)) || v < 0)
            v = 0;
        nmx_psrfix_mode = v & (NMX_PSRFIX_DEDUP | NMX_PSRFIX_MEASURE);
    }
    return nmx_psrfix_mode;
}
/* lnl-0058: flip commits that returned -EBUSY and were retried */
static unsigned int nmx_fb_busy_retries, nmx_fb_busy_giveups;

void nmx_trace(const char *what, long val);	/* bsdcompat/src/nmx_trace.c: off unless nmxtrace is set */
int nmx_xnu_nvram_int(const char *key);	/* xnu/nmx_kext.cpp */

/* one bridge per PCI function the port drives */
#define MAX_FB 8
static struct { void *dev; struct nmx_fb *fb; } fbs[MAX_FB];

/* lnl-0065: boot-arg nmxext=1 turns the extended-display mode on (default 0 = clone, lnl-0064 behaviour exactly) */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
static int nmx_ext_mode = -1;
static int nmx_ext_on(void)
{
    if (nmx_ext_mode < 0) {
        int v = 0;
        nmx_ext_mode = (PE_parse_boot_argn("nmxext", &v, sizeof(v)) && v > 0) ? 1 : 0;
    }
    return nmx_ext_mode;
}
/* set by xnu/nmx_fb.cpp: the external output changed (called from the hotplug path, no locks held) */
void (*nmx_fb_ext_hook)(void *dev);
static int ms_is_panel(const struct drm_mode_set *ms)
{
    if (ms->num_connectors == 0 || ms->connectors[0] == NULL)
        return 0;
    int t = ms->connectors[0]->connector_type;
    return t == DRM_MODE_CONNECTOR_eDP || t == DRM_MODE_CONNECTOR_DSI || t == DRM_MODE_CONNECTOR_LVDS;
}

/*
 * amdgpu may put scan-out buffers in system memory on APUs (scatter-gather display); the bridge needs them in
 * contiguous VRAM so one physical range describes the whole frame. Set before the driver initialises its display.
 */
extern int amdgpu_sg_display;

/*
 * Set while the bridge creates its scan-out buffer: xe then puts a dumb buffer on an integrated GPU in stolen memory,
 * the only memory there that is one physical run (fork_xe.py, xe_bo_dumb_create). Other drivers ignore it.
 */
int nmx_fb_want_stolen;

void nmx_fb_before_attach(void)
{
    amdgpu_sg_display = 0;
}

/* the DRM device of the driver attached to the PCI function 'dev' (amdgpu keeps it as the PCI driver data) */
static struct drm_device *drm_of(device_t dev)
{
    device_t *kids = NULL;
    int n = 0;
    struct drm_device *drm = NULL;
    if (device_get_children(dev, &kids, &n) != 0)
        return NULL;
    for (int i = 0; i < n && drm == NULL; i++) {
        if (!device_is_attached(kids[i]))
            continue;
        struct pci_dev *pdev = device_get_softc(kids[i]);
        if (pdev != NULL)
            drm = pci_get_drvdata(pdev);
    }
    free(kids, M_TEMP);
    return drm;
}

/*
 * lnl-0062 (jkbuha): HDMI/DP-over-USB-C hotplug diagnostics. Every connector after the re-probe: name, status, the
 * number of modes and the preferred one, the EDID size. Printed to the kernel log (dmesg), not traced.
 */
static void nmx_hp_dump_connectors(struct drm_device *dev)
{
    struct drm_connector_list_iter it;
    struct drm_connector *c;
    mutex_lock(&dev->mode_config.mutex);
    drm_connector_list_iter_begin(dev, &it);
    drm_for_each_connector_iter(c, &it) {
        struct drm_display_mode *m, *pref = NULL;
        int n = 0;
        list_for_each_entry(m, &c->modes, head) {
            n++;
            if (pref == NULL || (m->type & DRM_MODE_TYPE_PREFERRED))
                if (pref == NULL || !(pref->type & DRM_MODE_TYPE_PREFERRED))
                    pref = m;
        }
        printf("NullMoth display: lnl-0062 connector %d %s: status %d (1 on, 2 off, 3 unknown), %d mode(s)%s%s %dx%d@%d, edid %zu bytes\n",
               c->base.id, c->name, (int)c->status, n, pref ? ", preferred " : "", pref ? pref->name : "",
               pref ? pref->hdisplay : 0, pref ? pref->vdisplay : 0, pref ? drm_mode_vrefresh(pref) : 0,
               c->edid_blob_ptr ? c->edid_blob_ptr->length : (size_t)0);
    }
    drm_connector_list_iter_end(&it);
    mutex_unlock(&dev->mode_config.mutex);
}


/* ---- lnl-0065: the external head (nmxext=1) ------------------------------------------------------------------- */
static uint64_t map_kva(struct iosys_map *m);

/* a buffer for the external output: one contiguous run of system memory (published by physical address) */
static int ext_alloc(struct nmx_fb *fb, unsigned w, unsigned h)
{
    struct drm_client_buffer *b;
    struct iosys_map m;
    nmx_fb_want_stolen = 0;
    nmx_ttm_want_contig = 1;
    b = drm_client_framebuffer_create(&fb->client, w, h, DRM_FORMAT_XRGB8888);
    if (IS_ERR(b)) {
        nmx_ttm_want_contig = 0;
        printf("NullMoth display: lnl-0065 external buffer %ux%u not created (%ld)\n", w, h, PTR_ERR(b));
        return ENOMEM;
    }
    int err = -drm_client_buffer_vmap(b, &m);
    nmx_ttm_want_contig = 0;
    if (err) {
        printf("NullMoth display: lnl-0065 external buffer would not map (%d)\n", err);
        drm_client_framebuffer_delete(b);
        return err;
    }
    const char *va = m.is_iomem ? (const char *)m.vaddr_iomem : (const char *)m.vaddr;
    uint64_t size = (uint64_t)b->fb->pitches[0] * h, base = nmx_xnu_kva_to_phys(va);
    for (uint64_t off = PAGE_SIZE; off < size && base != 0; off += PAGE_SIZE)
        if (nmx_xnu_kva_to_phys(va + off) != base + off)
            base = 0;
    if (base == 0) {
        printf("NullMoth display: lnl-0065 external buffer is not physically contiguous\n");
        drm_client_buffer_vunmap(b);
        drm_client_framebuffer_delete(b);
        return EFAULT;
    }
    memset(__DECONST(char *, va), 0, size);
    fb->ext_buf = b;
    fb->ext_map = m;
    fb->ext_mapped = 1;
    fb->ext_info.width = w;
    fb->ext_info.height = h;
    fb->ext_info.pitch = b->fb->pitches[0];
    fb->ext_info.phys = base;
    fb->ext_info.size = round_page(size);
    fb->ext_info.kva = (uint64_t)(uintptr_t)va;
    printf("NullMoth display: lnl-0065 external buffer %ux%u pitch %u at phys 0x%llx\n", w, h, fb->ext_info.pitch,
           (unsigned long long)base);
    return 0;
}

static void ext_free(struct nmx_fb *fb)
{
    if (fb->ext_buf == NULL)
        return;
    if (fb->ext_mapped)
        drm_client_buffer_vunmap(fb->ext_buf);
    drm_client_framebuffer_delete(fb->ext_buf);
    fb->ext_buf = NULL;
    fb->ext_mapped = 0;
}

/*
 * After a probe: give the first non-panel output that has a mode the external buffer (allocated or resized here while
 * macOS has no framebuffer on it), the panel its own buffer. Called with flip_lock held, before the commit.
 */
/*
 * lnl-0088: hot-plug after login. With nothing connected at boot the external head is still published (offline) over a
 * reserved buffer, so the AGDC reply and WindowServer's display pipes include it from the start (WindowServer asks
 * once). Size: boot-args nmxextw/nmxexth (default 1920x1080). Timing: a CVT-like 60 Hz guess for macOS until a monitor
 * comes; a monitor plugged in later is driven in the connector mode that matches the published buffer, if it has one.
 */
static void ext_reserve(struct nmx_fb *fb)
{
    uint32_t w = 1920, h = 1080, v;
    if (PE_parse_boot_argn("nmxextw", &v, sizeof(v)) && v >= 640 && v <= 7680) w = v;
    if (PE_parse_boot_argn("nmxexth", &v, sizeof(v)) && v >= 480 && v <= 4320) h = v;
    if (ext_alloc(fb, w, h) != 0)
        return;
    if (w == 1920 && h == 1080) {       /* CEA 1080p60 */
        fb->ext_info.pclk_khz = 148500; fb->ext_info.htotal = 2200; fb->ext_info.vtotal = 1125;
        fb->ext_info.hsync_start = 2008; fb->ext_info.hsync_end = 2052; fb->ext_info.vsync_start = 1084; fb->ext_info.vsync_end = 1089;
    } else {                            /* reduced-blanking-like guess at 60 Hz */
        fb->ext_info.htotal = w + 160; fb->ext_info.vtotal = h + 45;
        fb->ext_info.hsync_start = w + 48; fb->ext_info.hsync_end = w + 80;
        fb->ext_info.vsync_start = h + 3; fb->ext_info.vsync_end = h + 8;
        fb->ext_info.pclk_khz = (uint32_t)((uint64_t)fb->ext_info.htotal * fb->ext_info.vtotal * 60 / 1000);
    }
    fb->ext_info.ok = 0;
    printf("NullMoth display: lnl-0088 nothing on the external output at boot: %ux%u reserved, head published offline\n", w, h);
}

/* lnl-0088: the connected output's mode list has the published buffer's size: drive it in that mode instead */
static int ext_match_mode(struct nmx_fb *fb, struct drm_mode_set *ems, struct drm_display_mode *want)
{
    struct drm_device *dev = fb->client.dev;
    struct drm_connector *conn;
    struct drm_display_mode *m, best = {0};
    int have = 0;
    mutex_lock(&fb->client.modeset_mutex);
    conn = (ems->num_connectors > 0) ? ems->connectors[0] : NULL;
    mutex_unlock(&fb->client.modeset_mutex);
    if (conn == NULL)
        return 0;
    mutex_lock(&dev->mode_config.mutex);
    list_for_each_entry(m, &conn->modes, head) {
        if (m->hdisplay != (int)fb->ext_info.width || m->vdisplay != (int)fb->ext_info.height)
            continue;
        if (m->flags & DRM_MODE_FLAG_INTERLACE)
            continue;
        int r = drm_mode_vrefresh(m), br = have ? drm_mode_vrefresh(&best) : 0;
        if (!have || (br > 60 && r >= 59 && r < br) || (br < 59 && r > br)) { best = *m; have = 1; }
    }
    mutex_unlock(&dev->mode_config.mutex);
    if (!have)
        return 0;
    struct drm_display_mode *dup = drm_mode_duplicate(dev, &best);
    if (dup == NULL)
        return 0;
    mutex_lock(&fb->client.modeset_mutex);
    if (ems->mode != NULL)
        drm_mode_destroy(dev, ems->mode);
    ems->mode = dup;
    mutex_unlock(&fb->client.modeset_mutex);
    *want = best;
    printf("NullMoth display: lnl-0088 external output driven at %dx%d@%d to match the published buffer\n",
           best.hdisplay, best.vdisplay, drm_mode_vrefresh(&best));
    return 1;
}

static void ext_setup(struct nmx_fb *fb, int boot)
{
    struct drm_mode_set *ms, *ems = NULL;
    struct drm_display_mode want = {0};
    int found = 0, was = fb->ext_lit;
    mutex_lock(&fb->client.modeset_mutex);
    drm_client_for_each_modeset(ms, &fb->client)
        if (ms->mode != NULL && !ms_is_panel(ms) && !found) {
            want = *ms->mode;
            ems = ms;
            found = 1;
        }
    mutex_unlock(&fb->client.modeset_mutex);
    if (found && fb->ext_buf != NULL && fb->ext_published &&
        (fb->ext_info.width != (unsigned)want.hdisplay || fb->ext_info.height != (unsigned)want.vdisplay))
        ext_match_mode(fb, ems, &want);

    if (found && fb->ext_buf != NULL &&
        (fb->ext_info.width != (unsigned)want.hdisplay || fb->ext_info.height != (unsigned)want.vdisplay)) {
        if (fb->ext_published && fb->ext_info.width >= (unsigned)want.hdisplay && fb->ext_info.height >= (unsigned)want.vdisplay)
            printf("NullMoth display: lnl-0065 new external mode %dx%d fits the published %ux%u buffer\n",
                   want.hdisplay, want.vdisplay, fb->ext_info.width, fb->ext_info.height);
        else if (fb->ext_published) {
            printf("NullMoth display: lnl-0065 external mode %dx%d does not fit the published %ux%u buffer: kept off\n",
                   want.hdisplay, want.vdisplay, fb->ext_info.width, fb->ext_info.height);
            found = 0;
        } else
            ext_free(fb);
    }
    if (found && fb->ext_buf == NULL && ext_alloc(fb, want.hdisplay, want.vdisplay) != 0)
        found = 0;
    if (found) {
        fb->ext_info.pclk_khz = (uint32_t)want.clock;
        fb->ext_info.htotal = want.htotal;
        fb->ext_info.vtotal = want.vtotal;
        fb->ext_info.hsync_start = want.hsync_start;
        fb->ext_info.hsync_end = want.hsync_end;
        fb->ext_info.vsync_start = want.vsync_start;
        fb->ext_info.vsync_end = want.vsync_end;
        fb->ext_info.ok = 1;
    } else {
        fb->ext_info.ok = 0;
        if (boot && fb->ext_buf == NULL)
            ext_reserve(fb);
    }
    fb->ext_lit = found;
    /* the panel and the external output get their own buffers; any further output clones the panel */
    mutex_lock(&fb->client.modeset_mutex);
    int ext_given = 0;
    drm_client_for_each_modeset(ms, &fb->client) {
        if (ms->mode == NULL)
            continue;
        if (ms_is_panel(ms))
            ms->fb = fb->buffer->fb;
        else if (found && !ext_given) {
            ms->fb = fb->ext_buf->fb;
            ext_given = 1;
        } else {
            ms->fb = fb->buffer->fb;    /* not ours to extend: a clone of the panel, as without nmxext */
        }
    }
    mutex_unlock(&fb->client.modeset_mutex);
    if (was != fb->ext_lit || found)
        fb->ext_gen++;
    printf("NullMoth display: lnl-0065 external output %s%s (gen %u)\n", found ? "lit " : "off",
           found ? "from its own buffer" : "", fb->ext_gen);
}

/* a monitor plugged or unplugged: probe again and light what is there now with the same buffer */
static int bridge_hotplug(struct drm_client_dev *client)
{
    struct nmx_fb *fb = container_of(client, struct nmx_fb, client);
    struct drm_mode_set *ms;
    if (fb->buffer == NULL)
        return 0;
    /*
     * drm_client_register() calls this at once, for the configuration nmx_fb_open() has just committed: committing it
     * again only queued a plane flip, and on Wildcat Lake that flip's vblank never came (flip_done timed out after 10 s,
     * stalling the publish). Only hotplugs after registration (an output plugged or unplugged) re-commit.
     */
    if (!fb->registered) {
        nmx_trace("fb: hotplug during registration skipped", 0);
        return 0;
    }
    printf("NullMoth display: lnl-0063 hotplug: bridge callback reached\n");
    if (nmx_ext_on()) {     /* lnl-0065: the external output gets its own buffer and its preferred mode */
        if (fb->flip_wq != NULL)
            flush_work(&fb->flip_work);
        mutex_lock(&fb->flip_lock);
        int perr = drm_client_modeset_probe(client, 0, 0);
        printf("NullMoth display: lnl-0065 hotplug: probe -> %d\n", perr);
        nmx_hp_dump_connectors(client->dev);
        if (perr == 0)
            ext_setup(fb, 0);
        mutex_unlock(&fb->flip_lock);
        if (perr != 0)
            return 0;
        int cerr = drm_client_modeset_commit(client);
        for (int tries = 0; cerr == -EBUSY && tries < 5; tries++) {
            msleep(2);
            cerr = drm_client_modeset_commit(client);
        }
        printf("NullMoth display: lnl-0065 hotplug: commit -> %d\n", cerr);
        if (nmx_fb_ext_hook != NULL)
            for (int i = 0; i < MAX_FB; i++)
                if (fbs[i].fb == fb)
                    nmx_fb_ext_hook(fbs[i].dev);
        return 0;
    }
    {
        int perr = drm_client_modeset_probe(client, fb->info.width, fb->info.height);
        int cerr;
        printf("NullMoth display: lnl-0062 hotplug: probe for %ux%u -> %d\n", fb->info.width, fb->info.height, perr);
        nmx_hp_dump_connectors(client->dev);
        if (perr != 0)
            return 0;
        mutex_lock(&client->modeset_mutex);
        drm_client_for_each_modeset(ms, client) {
            if (ms->mode != NULL)
                ms->fb = fb->buffer->fb;
            printf("NullMoth display: lnl-0062 hotplug: crtc %d: %u connector(s)%s%s mode %s %dx%d@%d at %d,%d\n",
                   ms->crtc ? ms->crtc->base.id : -1, ms->num_connectors,
                   ms->num_connectors > 0 && ms->connectors[0] ? " " : "",
                   ms->num_connectors > 0 && ms->connectors[0] ? ms->connectors[0]->name : "",
                   ms->mode ? ms->mode->name : "(none)", ms->mode ? ms->mode->hdisplay : 0,
                   ms->mode ? ms->mode->vdisplay : 0, ms->mode ? drm_mode_vrefresh(ms->mode) : 0, ms->x, ms->y);
        }
        mutex_unlock(&client->modeset_mutex);
        cerr = drm_client_modeset_commit(client);
        printf("NullMoth display: lnl-0062 hotplug: commit -> %d\n", cerr);
    }
    return 0;
}

static void bridge_free(struct nmx_fb *fb);
static void flip_worker(struct work_struct *work);

/* a userland KMS client (a DRM master) closed: put our scan-out back on the outputs */
static int bridge_restore(struct drm_client_dev *client)
{
    return drm_client_modeset_commit(client);
}

/*
 * The DRM device is going away (driver detach): the DRM core has taken the client off its list and hands it back
 * here to free. Once registered, this is the only place a bridge is freed.
 */
static void bridge_unregister(struct drm_client_dev *client)
{
    struct nmx_fb *fb = container_of(client, struct nmx_fb, client);
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].fb == fb) {
            fbs[i].dev = NULL;
            fbs[i].fb = NULL;
        }
    bridge_free(fb);
}

/*
 * lnl-0063: called from drm_kms_helper_(connector_)hotplug_event (drm-kmod drm_probe_helper.c), standing in for
 * drm_client_dev_hotplug, which is an empty stub without CONFIG_DRM_CLIENT. Same locking as the real one: the
 * device's client list mutex is held around the callback.
 */
void nmx_fb_dev_hotplug(struct drm_device *dev);
void nmx_fb_dev_hotplug(struct drm_device *dev)
{
    printf("NullMoth display: lnl-0063 hotplug event for the DRM device\n");
    mutex_lock(&dev->clientlist_mutex);
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].fb != NULL && fbs[i].fb->client.dev == dev)
            (void)bridge_hotplug(&fbs[i].fb->client);
    mutex_unlock(&dev->clientlist_mutex);
}

static const struct drm_client_funcs bridge_funcs = {
    .owner = NULL,
    .unregister = bridge_unregister,
    .restore = bridge_restore,
    .hotplug = bridge_hotplug,
};

static void bridge_free(struct nmx_fb *fb)
{
    if (fb->flip_wq != NULL) {
        cancel_work_sync(&fb->flip_work);
        destroy_workqueue(fb->flip_wq);
    }
    if (fb->nslots == 0) {     /* failed before the flip buffers were set up: only 'buffer' exists */
        if (fb->mapped)
            drm_client_buffer_vunmap(fb->buffer);
        if (fb->buffer != NULL)
            drm_client_framebuffer_delete(fb->buffer);
    }
    for (int i = 0; i < fb->nslots; i++) {
        if (fb->dd_wbh[i] != NULL)       /* lnl-0080 */
            nmx_xnu_unmap(fb->dd_wbh[i]);
        if (fb->slot_mapped[i])
            drm_client_buffer_vunmap(fb->slot[i]);
        if (fb->slot[i] != NULL)
            drm_client_framebuffer_delete(fb->slot[i]);
    }
    ext_free(fb);       /* lnl-0065 */
    drm_client_release(&fb->client);
    kfree(fb);
}

/* debug (nullmoth-fbstop=2, set by xnu/nmx_fb.cpp): everything but the modeset commit */
int nmx_fb_skip_commit;

int nmx_fb_open(void *devp, struct nmx_fb_info *out)
{
    device_t dev = devp;
    struct drm_device *drm = drm_of(dev);
    struct drm_mode_set *ms;
    const struct drm_display_mode *best = NULL;
    int slot = -1, err;

    memset(out, 0, sizeof(*out));
    if (drm == NULL)
        return ENODEV;
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].dev == NULL) { slot = i; break; }
    if (slot < 0)
        return ENOSPC;

    struct nmx_fb *fb = kzalloc(sizeof(*fb), GFP_KERNEL);
    if (fb == NULL)
        return ENOMEM;
    nmx_trace("fb: drm_client_init", 0);
    err = -drm_client_init(drm, &fb->client, "nmxfb", &bridge_funcs);
    if (err) {
        printf("NullMoth display: DRM client refused (%d)\n", err);
        kfree(fb);
        return err;
    }
    nmx_trace("fb: drm_client_modeset_probe", 0);
    err = -drm_client_modeset_probe(&fb->client, 0, 0);
    nmx_trace("fb: modeset probe (err)", err);
    if (err) {
        printf("NullMoth display: probing the outputs failed (%d)\n", err);
        goto fail;
    }
    /* lnl-0064 (jkbuha): log what the boot probe saw and chose, so an output left dark at boot can be explained */
    nmx_hp_dump_connectors(drm);
    mutex_lock(&fb->client.modeset_mutex);
    drm_client_for_each_modeset(ms, &fb->client)
        printf("NullMoth display: lnl-0064 boot: crtc %d: %u connector(s)%s%s mode %s %dx%d@%d at %d,%d\n",
               ms->crtc ? ms->crtc->base.id : -1, ms->num_connectors,
               ms->num_connectors > 0 && ms->connectors[0] ? " " : "",
               ms->num_connectors > 0 && ms->connectors[0] ? ms->connectors[0]->name : "",
               ms->mode ? ms->mode->name : "(none)", ms->mode ? ms->mode->hdisplay : 0,
               ms->mode ? ms->mode->vdisplay : 0, ms->mode ? drm_mode_vrefresh(ms->mode) : 0, ms->x, ms->y);
    mutex_unlock(&fb->client.modeset_mutex);
    /* the buffer is as large as the largest mode any connected output asked for */
    mutex_lock(&fb->client.modeset_mutex);
    drm_client_for_each_modeset(ms, &fb->client)
        if (ms->mode != NULL && (best == NULL ||
            (u64)ms->mode->hdisplay * ms->mode->vdisplay > (u64)best->hdisplay * best->vdisplay) &&
            !(nmx_ext_on() && !ms_is_panel(ms)))     /* lnl-0065: with nmxext=1 the buffer is the panel's */
            best = ms->mode;
    if (best != NULL) {
        out->width = best->hdisplay;
        out->height = best->vdisplay;
        out->pclk_khz = (uint32_t)best->clock;
        out->htotal = best->htotal;
        out->vtotal = best->vtotal;
        out->hsync_start = best->hsync_start;
        out->hsync_end = best->hsync_end;
        out->vsync_start = best->vsync_start;
        out->vsync_end = best->vsync_end;
    }
    mutex_unlock(&fb->client.modeset_mutex);
    if (best == NULL) {
        printf("NullMoth display: no output is connected\n");
        err = ENXIO;
        goto fail;
    }

    nmx_trace("fb: scan-out buffer (width)", out->width);
    int s0sys = nmx_fbsys() >= 2;
    const char *va;
    uint64_t size, base;
slot0_again:
    nmx_fb_want_stolen = !s0sys;
    nmx_ttm_want_contig = s0sys;
    fb->buffer = drm_client_framebuffer_create(&fb->client, out->width, out->height, DRM_FORMAT_XRGB8888);
    nmx_fb_want_stolen = 0;
    if (IS_ERR(fb->buffer)) {
        nmx_ttm_want_contig = 0;
        err = -PTR_ERR(fb->buffer);
        fb->buffer = NULL;
        if (s0sys) {
            printf("NullMoth display: lnl-0058 slot 0 in system memory not created (%d): stolen instead\n", err);
            s0sys = 0;
            goto slot0_again;
        }
        printf("NullMoth display: no %ux%u scan-out buffer (%d)\n", out->width, out->height, err);
        goto fail;
    }
    out->pitch = fb->buffer->fb->pitches[0];

    nmx_trace("fb: drm_client_buffer_vmap", 0);
    err = -drm_client_buffer_vmap(fb->buffer, &fb->map);    /* populates the BO: still under nmx_ttm_want_contig */
    nmx_ttm_want_contig = 0;
    nmx_trace("fb: vmap (err)", err);
    if (err) {
        if (s0sys) {
            printf("NullMoth display: lnl-0058 slot 0 in system memory would not map (%d): stolen instead\n", err);
            drm_client_framebuffer_delete(fb->buffer);
            fb->buffer = NULL;
            s0sys = 0;
            goto slot0_again;
        }
        printf("NullMoth display: the scan-out buffer would not map (%d)\n", err);
        goto fail;
    }
    fb->mapped = 1;

    /* the published range must be one physical run: check every page of the CPU view */
    va = fb->map.is_iomem ? (const char *)fb->map.vaddr_iomem : (const char *)fb->map.vaddr;
    size = (uint64_t)out->pitch * out->height;
    nmx_trace("fb: contiguity check (iomem)", fb->map.is_iomem);
    base = nmx_xnu_kva_to_phys(va);
    for (uint64_t off = PAGE_SIZE; off < size && base != 0; off += PAGE_SIZE)
        if (nmx_xnu_kva_to_phys(va + off) != base + off) {
            printf("NullMoth display: the scan-out buffer is not physically contiguous (page %llu)%s\n",
                   (unsigned long long)(off / PAGE_SIZE), s0sys ? ": lnl-0058 falls back to stolen" : "");
            base = 0;
            break;
        }
    if (base == 0) {
        if (s0sys) {
            drm_client_buffer_vunmap(fb->buffer);
            fb->mapped = 0;
            drm_client_framebuffer_delete(fb->buffer);
            fb->buffer = NULL;
            s0sys = 0;
            goto slot0_again;
        }
        err = EFAULT;
        goto fail;
    }
    fb->slot0_sys = s0sys;
    printf("NullMoth display: lnl-0058 slot 0 (VRAM) in %s memory at phys 0x%llx\n", s0sys ? "SYSTEM" : "stolen",
           (unsigned long long)base);
    out->phys = base;
    out->size = round_page(size);
    out->kva = (uint64_t)(uintptr_t)va;
    nmx_trace("fb: clearing the buffer (phys)", (long)base);
    memset(__DECONST(char *, va), 0, size);       /* black until WindowServer draws */

    /* NMXAccel's flip buffers: slot 0 is 'buffer'; up to two more (optional: without them frames are copied onto it) */
    mutex_init(&fb->flip_lock);
    init_waitqueue_head(&fb->flip_wait);
    fb->slot[0] = fb->buffer; fb->slot_map[0] = fb->map; fb->slot_mapped[0] = fb->mapped;
    fb->slot_state[0] = SLOT_FRONT; fb->front = 0; fb->nslots = 1;
    while (fb->nslots < 3) {
        int i = fb->nslots;
        struct drm_client_buffer *b;
        nmx_fb_want_stolen = nmx_fbsys() ? 0 : 1;
        b = drm_client_framebuffer_create(&fb->client, out->width, out->height, DRM_FORMAT_XRGB8888);
        nmx_fb_want_stolen = 0;
        if (IS_ERR(b)) {
            printf("NullMoth display: scan-out buffer %d not created (%ld)\n", i + 1, PTR_ERR(b));
            break;
        }
        if (b->fb->pitches[0] != out->pitch || drm_client_buffer_vmap(b, &fb->slot_map[i]) != 0) {
            printf("NullMoth display: scan-out buffer %d is unusable\n", i + 1);
            drm_client_framebuffer_delete(b);
            break;
        }
        fb->slot[i] = b; fb->slot_mapped[i] = 1; fb->slot_state[i] = SLOT_FREE; fb->nslots++;
        if (nmx_fbsys())
            fb->sysslots++;
        memset(fb->slot_map[i].is_iomem ? (char *)fb->slot_map[i].vaddr_iomem : (char *)fb->slot_map[i].vaddr, 0, size);
    }
    /*
     * Opt-in (nullmoth-fbflags 0x400): on Wildcat Lake a flip's commit first took the DSB path, whose completion
     * interrupt never came (0100 keeps flips off the DSB).
     */
    fb->flips_ok = fb->nslots >= 2 && (nmx_xnu_nvram_int("nullmoth-fbflags") & 0x400) != 0;
    if (fb->flips_ok) {
        INIT_WORK(&fb->flip_work, flip_worker);
        fb->flip_wq = alloc_ordered_workqueue("nmx_flip", 0);
        if (fb->flip_wq == NULL)
            fb->flips_ok = 0;
    }
    printf("NullMoth display: %d scan-out buffers, flips %s\n", fb->nslots, fb->flips_ok ? "on (queued)" : "off");
    printf("NullMoth display: lnl-0080 nmxpsrfix=0x%x: duplicate frames %s\n", nmx_psrfix(),
           (nmx_psrfix() & NMX_PSRFIX_MEASURE) ? "compared and counted, still flipped (measure only)" :
           (nmx_psrfix() & NMX_PSRFIX_DEDUP) ? "dropped (no flip commit)" : "flipped (stock)");
    printf("NullMoth display: lnl-0058 nmxfbsys=%d: slot 0 %s, %d flip buffer(s) in system memory%s\n", nmx_fbsys(),
           fb->slot0_sys ? "system (contiguous)" : "stolen", fb->sysslots,
           (!fb->slot0_sys && fb->sysslots >= 2) ? ", stolen buffer parked after the first flip" : "");
    nmx_trace("fb: back buffer for flips", fb->flips_ok);

    if (nmx_ext_on()) {
        ext_setup(fb, 1);   /* lnl-0065: an external output connected at boot gets its own buffer */
    } else {
        mutex_lock(&fb->client.modeset_mutex);
        drm_client_for_each_modeset(ms, &fb->client)
            if (ms->mode != NULL)
                ms->fb = fb->buffer->fb;
        mutex_unlock(&fb->client.modeset_mutex);
    }
    nmx_trace("fb: drm_client_modeset_commit (skipped)", nmx_fb_skip_commit);
    err = nmx_fb_skip_commit ? 0 : -drm_client_modeset_commit(&fb->client);
    nmx_trace("fb: modeset commit (err)", err);
    printf("NullMoth display: lnl-0064 boot: commit -> %d\n", -err);
    if (err) {
        printf("NullMoth display: the mode set failed (%d)\n", err);
        goto fail;
    }
    nmx_trace("fb: drm_client_register", 0);
    drm_client_register(&fb->client);       /* from here on hotplug reaches bridge_hotplug */
    fb->registered = 1;
    fb->dpms_on = 1;                        /* the commit above (or, with fbstop=2, xe's own takeover) lit the outputs */

    fb->info = *out;
    fbs[slot].dev = dev;
    fbs[slot].fb = fb;
    out->ok = 1;
    printf("NullMoth display: %ux%u, pitch %u, phys 0x%llx, %u kHz pixel clock\n", out->width, out->height,
           out->pitch, (unsigned long long)out->phys, out->pclk_khz);
    return 0;

fail:
    bridge_free(fb);
    memset(out, 0, sizeof(*out));
    return err ? err : EIO;
}

/*
 * The framebuffer is gone from macOS: blank the outputs. The client itself is freed by the DRM core when the driver
 * detaches (bridge_unregister), which the kext does right after.
 */
void nmx_fb_close(void *dev)
{
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].dev == dev && fbs[i].fb != NULL)
            drm_client_modeset_dpms(&fbs[i].fb->client, DRM_MODE_DPMS_OFF);
}

static struct nmx_fb *fb_of(void *dev)
{
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].dev == dev && fbs[i].fb != NULL)
            return fbs[i].fb;
    return NULL;
}

static uint64_t map_kva(struct iosys_map *m)
{
    return (uint64_t)(uintptr_t)(m->is_iomem ? (void *)m->vaddr_iomem : m->vaddr);
}

/* the buffer on the outputs now (where an unflipped copy must go) */
/* lnl-0030: frame path counters for the heartbeat (nmx_fb_diag), to see where frames stop after a resume */
static struct {
    unsigned back_ok, back_busy, back_nodev, flip_ok, flip_nodev, flip_einval, commit_ok, commit_err, commit_slow,
        pwr_on, pwr_off, pwr_skip, pwr_err, front;
    int last_commit_err;
    unsigned last_commit_ms;
} nmx_fbd;

/*
 * lnl-0060: flip-stage telemetry and a stall check. Stage 0 idle, 1 queued, 2 in commit, 3 commit returned, 4 copy-mode
 * write. nmx_fb_flp_state() (UDP every 20 ms and the evlog every 250 ms) reports
 * " flp=<stage>/<ms in stage>/<last commit ms>/<max commit ms>/<commits over 50 ms>/<vblank count>/<ms since vblank>/
 * <completed commits>" plus "/k<stalls>/r<slow streak>", and logs once per stall when a commit has been running for
 * over 1 s (display registers via nmx_xe_de_hook). The commit is never aborted.
 */
static volatile int nmx_flp_stage;
static volatile uint64_t nmx_flp_stage_t;
static unsigned nmx_flp_last_ms, nmx_flp_max_ms, nmx_flp_slow50, nmx_flp_done, nmx_flp_stalls, nmx_flp_streak;
static int nmx_flp_stall_logged;
static uint64_t nmx_flp_vbl_count;
static int64_t nmx_flp_vbl_time;
int (*nmx_xe_de_hook)(char *buf, unsigned len);   /* set by override/xe/nmx_xe_debug.c */
static void flp_stage(int st)
{
    nmx_flp_stage = st;
    nmx_flp_stage_t = ktime_get_ns();
    if (st != 2)
        nmx_flp_stall_logged = 0;
}

int nmx_fb_front(void *dev, uint64_t *kva)
{
    struct nmx_fb *fb = fb_of(dev);
    if (fb == NULL || !fb->mapped)
        return ENODEV;
    mutex_lock(&fb->flip_lock);
    nmx_fbd.front++;
    if (!fb->flips_ok && nmx_flp_stage != 2)
        flp_stage(4);   /* lnl-0060: copy-mode write onto the visible buffer */
    *kva = map_kva(&fb->map);
    mutex_unlock(&fb->flip_lock);
    return 0;
}

int nmx_fb_diag(char *buf, int len)
{
    struct nmx_fb *fb = fbs[0].fb;
    int n = snprintf(buf, len, "fb back=%u/b%u/n%u flip=%u/n%u/i%u commit=%u/e%u/s%u(last %d %ums) pwr=on%u off%u skip%u err%u front=%u",
        nmx_fbd.back_ok, nmx_fbd.back_busy, nmx_fbd.back_nodev, nmx_fbd.flip_ok, nmx_fbd.flip_nodev, nmx_fbd.flip_einval,
        nmx_fbd.commit_ok, nmx_fbd.commit_err, nmx_fbd.commit_slow, nmx_fbd.last_commit_err, nmx_fbd.last_commit_ms,
        nmx_fbd.pwr_on, nmx_fbd.pwr_off, nmx_fbd.pwr_skip, nmx_fbd.pwr_err, nmx_fbd.front);
    if (fb != NULL && n < len)
        n += snprintf(buf + n, len - n, " | flips_ok=%d dpms=%d nslots=%d front=%d st=%d%d%d",
            fb->flips_ok, fb->dpms_on, fb->nslots, fb->front, fb->slot_state[0], fb->slot_state[1], fb->slot_state[2]);
    return n < len ? n : len - 1;
}

/* lnl-0057 UDP field: " fbs=<mode>/<sys slots>/<front>/<flips_ok>/<slot0 state>/<flips ok count>"
 * lnl-0058 adds "/s<slot0 in stolen: 1, 0 none>/b<EBUSY retries>/g<EBUSY give-ups>/c<contig runs ok>:<failed>" */
extern unsigned int nmx_ttm_contig_ok, nmx_ttm_contig_fail;   /* drm-kmod ttm_pool.c, lnl-0058 */
int nmx_fb_sys_state(char *buf, int len);
int nmx_fb_sys_state(char *buf, int len)
{
    struct nmx_fb *fb = fbs[0].fb;
    int n;
    if (fb == NULL)
        n = snprintf(buf, len, " fbs=%d/-", nmx_fbsys_mode);
    else
        n = snprintf(buf, len, " fbs=%d/%d/%d/%d/%d/%u/s%d/b%u/g%u/c%u:%u", nmx_fbsys_mode, fb->sysslots, fb->front,
                     fb->flips_ok, fb->slot_state[0], nmx_fbd.flip_ok, !fb->slot0_sys, nmx_fb_busy_retries,
                     nmx_fb_busy_giveups, nmx_ttm_contig_ok, nmx_ttm_contig_fail);
    return n < 0 ? 0 : (n < len ? n : len - 1);
}

int nmx_fb_flp_state(char *buf, int len);
int nmx_fb_flp_state(char *buf, int len)
{
    struct nmx_fb *fb = fbs[0].fb;
    uint64_t now = ktime_get_ns();
    int st = nmx_flp_stage;
    uint64_t in_ms = nmx_flp_stage_t ? (now - nmx_flp_stage_t) / 1000000ull : 0;
    /* vblank counter of the first output's CRTC; never blocks (trylock, else the last values) */
    if (fb != NULL && mutex_trylock(&fb->client.modeset_mutex)) {
        struct drm_mode_set *ms;
        drm_client_for_each_modeset(ms, &fb->client) {
            if (ms->crtc != NULL && ms->mode != NULL) {
                ktime_t t = 0;
                nmx_flp_vbl_count = drm_crtc_vblank_count_and_time(ms->crtc, &t);
                nmx_flp_vbl_time = t;
                break;
            }
        }
        mutex_unlock(&fb->client.modeset_mutex);
    }
    int64_t since = nmx_flp_vbl_time > 0 && (int64_t)now > nmx_flp_vbl_time ? ((int64_t)now - nmx_flp_vbl_time) / 1000000 : -1;
    /* stall check: a commit running for over 1 s is logged once, with the display interrupt registers */
    if (st == 2 && in_ms > 1000 && !nmx_flp_stall_logged) {
        char de[200];
        de[0] = 0;
        if (nmx_xe_de_hook)
            nmx_xe_de_hook(de, sizeof(de));
        nmx_flp_stall_logged = 1;
        nmx_flp_stalls++;
        printf("NullMoth display: flip stalled %llu ms in commit (vblanks %llu, last vblank %lld ms ago, commits done %u)%s\n",
               (unsigned long long)in_ms, (unsigned long long)nmx_flp_vbl_count, (long long)since, nmx_flp_done, de);
    }
    int n = snprintf(buf, len, " flp=%d/%llu/%u/%u/%u/%llu/%lld/%u/k%u/r%u", st, (unsigned long long)in_ms, nmx_flp_last_ms,
                     nmx_flp_max_ms, nmx_flp_slow50, (unsigned long long)nmx_flp_vbl_count, (long long)since, nmx_flp_done,
                     nmx_flp_stalls, nmx_flp_streak);
    return n < 0 ? 0 : (n < len ? n : len - 1);
}

static int slot_in(struct nmx_fb *fb, int state)
{
    for (int i = 0; i < fb->nslots; i++)
        if (fb->slot_state[i] == state)
            return i;
    return -1;
}

/*
 * lnl-0080 (jkbuha): duplicate-frame drop for PSR. On the 9350 (lnl-0079 evlog) PSR1 never reached self-refresh on a
 * static desktop: NMXAccel hands the bridge a frame ~19-31 times a second whether or not anything changed, every one
 * became a flip commit (flp commits done == intel_psr_flush calls, all ORIGIN_FLIP), and each commit writes the plane
 * surface (PSR_EVENT "pipe registers updated"), takes a vblank reference for its event (PSR_EVENT "VBI enable") and
 * comes sooner than the 7 idle frames PSR1 waits for before entry. Linux flips only on damage. Boot-arg nmxpsrfix
 * (bitmask, default 0 = stock):
 *   0x1  a frame byte-identical to the one on the outputs is dropped: its slot is freed, no commit, no frontbuffer
 *        flush, no vblank reference, so PSR can enter and the vblank interrupt turns off (vblank_disable_immediate)
 *   0x4  measure only: compare and count identical frames (evlog D line dd=), flip them anyway (overrides 0x1)
 * The compare reads both buffers through write-back views of the same pages (the scan-out mappings are
 * write-combined: reading those would take ~100 ms a frame), then flushes what it read from the CPU caches so a later
 * write-combined copy into the slot can never be hidden behind a stale line. Only when nothing is queued or in a
 * commit (the outputs show 'front' and nothing replaces it meanwhile); a compare over NMX_DD_MAX_US turns the drop
 * off for this boot. Frames are whole frames (NMXAccel copies each one into a free slot), so the newest frame being
 * equal to the visible one means the screen is already current.
 */
static unsigned nmx_dd_cmp, nmx_dd_same, nmx_dd_skip, nmx_dd_last_us, nmx_dd_max_us, nmx_dd_views;
/* lnl-0083: last differing frame's first/last differing row+column, row union since the previous D line, counts */
static unsigned nmx_dd_fr, nmx_dd_fc, nmx_dd_lr, nmx_dd_lc, nmx_dd_ufr = 0xffffffffu, nmx_dd_ulr = 0xffffffffu;
static unsigned nmx_dd_ndiff, nmx_dd_small;
static int nmx_dd_off;

static void dd_off(const char *why, unsigned long long v)
{
    if (!nmx_dd_off)
        printf("NullMoth display: lnl-0080 duplicate-frame drop OFF for this boot: %s (%llu)\n", why, v);
    nmx_dd_off = 1;
}

/* the write-back view of slot i (rebuilt if the slot's pages are no longer the ones it was built on) */
static const char *dd_wb(struct nmx_fb *fb, int i, uint64_t size)
{
    const char *va = (const char *)(uintptr_t)map_kva(&fb->slot_map[i]);
    size_t npg = (size_t)(round_page(size) / PAGE_SIZE);
    if (va == NULL || npg == 0)
        return NULL;
    if (fb->dd_wb[i] != NULL) {
        if (nmx_xnu_kva_to_phys(va) == fb->dd_ph[i][0] &&
            nmx_xnu_kva_to_phys(va + (npg / 2) * PAGE_SIZE) == fb->dd_ph[i][1] &&
            nmx_xnu_kva_to_phys(va + (npg - 1) * PAGE_SIZE) == fb->dd_ph[i][2])
            return fb->dd_wb[i];
        printf("NullMoth display: lnl-0080 slot %d pages moved: write-back view rebuilt\n", i);
        nmx_xnu_unmap(fb->dd_wbh[i]);
        fb->dd_wb[i] = NULL;
        fb->dd_wbh[i] = NULL;
    }
    uint64_t *ph = kmalloc(sizeof(*ph) * npg, GFP_KERNEL);
    if (ph == NULL)
        return NULL;
    for (size_t p = 0; p < npg; p++)
        if ((ph[p] = nmx_xnu_kva_to_phys(va + p * PAGE_SIZE)) == 0) {
            kfree(ph);
            return NULL;
        }
    void *h = NULL;
    const char *wb = nmx_xnu_map_pages(ph, npg, NMX_CACHE_WB, &h);
    if (wb != NULL) {
        fb->dd_wb[i] = wb;
        fb->dd_wbh[i] = h;
        fb->dd_ph[i][0] = ph[0];
        fb->dd_ph[i][1] = ph[npg / 2];
        fb->dd_ph[i][2] = ph[npg - 1];
        nmx_dd_views++;
    }
    kfree(ph);
    return wb;
}

static void dd_flush(const char *p, uint64_t len)
{
    for (uint64_t o = 0; o < len; o += 64)
        __asm__ volatile("clflushopt %0" : "+m" (*(volatile char *)(p + o)));
    __asm__ volatile("mfence" ::: "memory");
}

/* 1: slot w holds exactly what slot f (on the outputs) holds, 0: it differs, -1: not compared */
static int dd_compare(struct nmx_fb *fb, int w, int f)
{
    uint64_t size = (uint64_t)fb->info.pitch * fb->info.height;
    if (size == 0 || (size & 63) != 0 || w == f || fb->slot_map[w].is_iomem || fb->slot_map[f].is_iomem ||
        ((w == 0 || f == 0) && !fb->slot0_sys))
        return -1;     /* stolen memory (nmxfbsys < 2) is not compared */
    const char *a = dd_wb(fb, w, size), *b = dd_wb(fb, f, size);
    if (a == NULL || b == NULL) {
        dd_off("no write-back view of a flip slot", (unsigned long long)(a == NULL ? w : f));
        return -1;
    }
    uint64_t t0 = ktime_get_ns();
    __asm__ volatile("mfence" ::: "memory");   /* write-combined stores of the copy are globally visible */
    const volatile uint64_t *x = (const volatile uint64_t *)a, *y = (const volatile uint64_t *)b;
    uint64_t n = size / 8, i = 0;
    int same = 1;
    for (; i < n; i += 8)
        if (((x[i] ^ y[i]) | (x[i + 1] ^ y[i + 1]) | (x[i + 2] ^ y[i + 2]) | (x[i + 3] ^ y[i + 3]) |
             (x[i + 4] ^ y[i + 4]) | (x[i + 5] ^ y[i + 5]) | (x[i + 6] ^ y[i + 6]) | (x[i + 7] ^ y[i + 7])) != 0) {
            same = 0;
            break;
        }
    /* flush what was read plus the rest of that page and the next (prefetch stays within a page) */
    uint64_t rd = round_page((i + 8) * 8) + PAGE_SIZE;
    if (rd > size)
        rd = size;
    dd_flush(a, rd);
    dd_flush(b, rd);
    /*
     * lnl-0083 (measure mode only): where a differing frame differs. Scan back from the end to the last differing
     * 64-byte block; the first one is block i above. Rows/columns assume 4 bytes per pixel (the bridge's XRGB8888).
     */
    if (!same && (nmx_psrfix() & NMX_PSRFIX_MEASURE) && fb->info.pitch != 0) {
        uint64_t j = n - 8;
        while (j > i && ((x[j] ^ y[j]) | (x[j + 1] ^ y[j + 1]) | (x[j + 2] ^ y[j + 2]) | (x[j + 3] ^ y[j + 3]) |
                         (x[j + 4] ^ y[j + 4]) | (x[j + 5] ^ y[j + 5]) | (x[j + 6] ^ y[j + 6]) | (x[j + 7] ^ y[j + 7])) == 0)
            j -= 8;
        uint64_t ts = (j * 8) & ~(uint64_t)(PAGE_SIZE - 1);
        if (ts >= PAGE_SIZE)
            ts -= PAGE_SIZE;
        if (ts < rd)
            ts = rd;
        if (ts < size) {
            dd_flush(a + ts, size - ts);
            dd_flush(b + ts, size - ts);
        }
        unsigned pitch = fb->info.pitch;
        unsigned fr = (unsigned)((i * 8) / pitch), fc = (unsigned)(((i * 8) % pitch) / 4);
        unsigned lr = (unsigned)((j * 8 + 63) / pitch), lc = (unsigned)(((j * 8 + 63) % pitch) / 4);
        nmx_dd_fr = fr; nmx_dd_fc = fc; nmx_dd_lr = lr; nmx_dd_lc = lc;
        if (fr < nmx_dd_ufr)
            nmx_dd_ufr = fr;
        if (lr > nmx_dd_ulr || nmx_dd_ulr == 0xffffffffu)
            nmx_dd_ulr = lr;
        nmx_dd_ndiff++;
        if (lr - fr < 64)
            nmx_dd_small++;
    }
    unsigned us = (unsigned)((ktime_get_ns() - t0) / 1000);
    nmx_dd_cmp++;
    if (same)
        nmx_dd_same++;
    nmx_dd_last_us = us;
    if (us > nmx_dd_max_us)
        nmx_dd_max_us = us;
    if (us > NMX_DD_MAX_US)
        dd_off("compare too slow, us", us);
    return same;
}

/* evlog D line (override/xe/nmx_xe_debug.c): " dd=<nmxpsrfix>/<off>/<compared>/<identical>/<dropped>/<last us>/<max us>/<views>" */
int nmx_fb_dd_state(char *buf, int len);
int nmx_fb_dd_state(char *buf, int len)
{
    int n = snprintf(buf, len, " dd=%x/%d/%u/%u/%u/%u/%u/%u", nmx_psrfix_mode < 0 ? 0 : nmx_psrfix_mode, nmx_dd_off,
                     nmx_dd_cmp, nmx_dd_same, nmx_dd_skip, nmx_dd_last_us, nmx_dd_max_us, nmx_dd_views);
    /* lnl-0083: ' ddr=<first row>,<col>-<last row>,<col>/<union first row>-<last row since previous D line>/
     * <differing frames>/<of them spanning < 64 rows>' (measure mode) */
    if (n > 0 && n < len && (nmx_psrfix_mode > 0) && (nmx_psrfix_mode & NMX_PSRFIX_MEASURE)) {
        int m = snprintf(buf + n, len - n, " ddr=%u,%u-%u,%u/%d-%d/%u/%u", nmx_dd_fr, nmx_dd_fc, nmx_dd_lr, nmx_dd_lc,
                         nmx_dd_ufr == 0xffffffffu ? -1 : (int)nmx_dd_ufr,
                         nmx_dd_ulr == 0xffffffffu ? -1 : (int)nmx_dd_ulr, nmx_dd_ndiff, nmx_dd_small);
        if (m > 0)
            n += m;
        nmx_dd_ufr = 0xffffffffu;
        nmx_dd_ulr = 0xffffffffu;
    }
    return n < 0 ? 0 : (n < len ? n : len - 1);
}

/*
 * The buffer the next frame goes into: one neither on the outputs nor being flipped. A queued frame that has not been
 * flipped yet is overwritten (the newer frame wins). Waits only with two buffers while a flip is in progress.
 */
int nmx_fb_back(void *dev, uint64_t *kva, uint32_t *pitch)
{
    struct nmx_fb *fb = fb_of(dev);
    if (fb == NULL)
        return ENODEV;
    mutex_lock(&fb->flip_lock);
    int i = -1;
    for (int tries = 0; tries < 2 && fb->flips_ok; tries++) {
        if ((i = slot_in(fb, SLOT_WRITING)) >= 0 || (i = slot_in(fb, SLOT_FREE)) >= 0 || (i = slot_in(fb, SLOT_QUEUED)) >= 0)
            break;
        mutex_unlock(&fb->flip_lock);
        wait_event_timeout(fb->flip_wait, !fb->flips_ok || slot_in(fb, SLOT_PENDING) < 0, HZ / 10);
        mutex_lock(&fb->flip_lock);
    }
    int err = fb->flips_ok && i >= 0 ? 0 : (fb->flips_ok ? EBUSY : ENODEV);
    if (err == 0) nmx_fbd.back_ok++; else if (err == EBUSY) nmx_fbd.back_busy++; else nmx_fbd.back_nodev++;
    if (!err) {
        fb->slot_state[i] = SLOT_WRITING;
        *kva = map_kva(&fb->slot_map[i]);
        *pitch = fb->slot[i]->fb->pitches[0];
    }
    mutex_unlock(&fb->flip_lock);
    return err;
}

static void point_outputs_at(struct nmx_fb *fb, struct drm_client_buffer *b)
{
    struct drm_mode_set *ms;
    mutex_lock(&fb->client.modeset_mutex);
    drm_client_for_each_modeset(ms, &fb->client)
        if (ms->mode != NULL) {
            if (nmx_ext_on() && !ms_is_panel(ms))
                ms->fb = fb->ext_lit && fb->ext_buf ? fb->ext_buf->fb : b->fb;     /* lnl-0065 */
            else
                ms->fb = b->fb;
        }
    mutex_unlock(&fb->client.modeset_mutex);
}

/*
 * Flips queued frames onto the outputs, one blocking commit each (the plane's new address latches at vertical blank).
 * A commit that fails or takes longer than kFlipMaxNs (the 10 s flip_done timeout of a commit whose vblank never
 * comes, seen on this display engine) turns flipping off for this start: the outputs keep the buffer they had and
 * NMXAccel copies onto it from then on (nmx_fb_back fails).
 */
#define kFlipMaxNs (100ull * 1000 * 1000)
static void flip_worker(struct work_struct *work)
{
    struct nmx_fb *fb = container_of(work, struct nmx_fb, flip_work);
    for (;;) {
        mutex_lock(&fb->flip_lock);
        int q = fb->flips_ok && fb->dpms_on ? slot_in(fb, SLOT_QUEUED) : -1;
        if (q < 0) {
            mutex_unlock(&fb->flip_lock);
            if (nmx_flp_stage != 4)
                flp_stage(0);
            return;
        }
        fb->slot_state[q] = SLOT_PENDING;
        point_outputs_at(fb, fb->slot[q]);
        mutex_unlock(&fb->flip_lock);

        flp_stage(2);
        uint64_t t0 = ktime_get_ns();
        int err = -drm_client_modeset_commit(&fb->client);
        /* lnl-0058: EBUSY (a commit racing another modeset/DPMS, seen once as the screensaver ended) is retried */
        for (int tries = 0; err == EBUSY && tries < 5; tries++) {
            nmx_fb_busy_retries++;
            msleep(2);
            err = -drm_client_modeset_commit(&fb->client);
        }
        if (err == EBUSY)
            nmx_fb_busy_giveups++;
        uint64_t dt = ktime_get_ns() - t0;
        nmx_fbd.last_commit_err = err;
        nmx_fbd.last_commit_ms = (unsigned)(dt / 1000000);
        if (err) nmx_fbd.commit_err++; else if (dt > kFlipMaxNs) nmx_fbd.commit_slow++; else nmx_fbd.commit_ok++;
        /* lnl-0060 telemetry */
        nmx_flp_last_ms = (unsigned)(dt / 1000000);
        if (nmx_flp_last_ms > nmx_flp_max_ms) nmx_flp_max_ms = nmx_flp_last_ms;
        if (dt > 50ull * 1000 * 1000) nmx_flp_slow50++;
        if (!err) nmx_flp_done++;
        flp_stage(3);

        mutex_lock(&fb->flip_lock);
        /*
         * lnl-0060: one failed or slow commit no longer turns flipping off for the rest of the boot (lnl-0059 lost its
         * display after one 116 ms commit). A failed commit drops that frame; a slow one that succeeded still counts as
         * flipped. Flipping turns off only after 3 failed/slow commits in a row.
         */
        int bad = err || dt > kFlipMaxNs;
        nmx_flp_streak = bad ? nmx_flp_streak + 1 : 0;
        if (bad)
            printf("NullMoth display: flip commit %s (%d, %llu ms), streak %u/3\n", err ? "failed" : "slow", err,
                   (unsigned long long)(dt / 1000000), nmx_flp_streak);
        if (!err) {
            /* lnl-0057: with two system-memory flip buffers the stolen slot 0 leaves the rotation for good */
            fb->slot_state[fb->front] = (!fb->slot0_sys && fb->sysslots >= 2 && fb->front == 0) ? SLOT_RESERVED : SLOT_FREE;
            fb->slot_state[q] = SLOT_FRONT;
            fb->front = q;
            fb->buffer = fb->slot[q];
            fb->map = fb->slot_map[q];
        } else {
            fb->slot_state[q] = SLOT_FREE;        /* this frame never reached the outputs */
            point_outputs_at(fb, fb->slot[fb->front]);
        }
        if (bad && nmx_flp_streak >= 3) {
            for (int i = 0; i < fb->nslots; i++)
                if (fb->slot_state[i] != SLOT_FRONT)
                    fb->slot_state[i] = SLOT_FREE;
            fb->flips_ok = 0;
            point_outputs_at(fb, fb->slot[fb->front]);
            printf("NullMoth display: 3 failed/slow flips in a row: flips off, frames are copied onto the visible buffer\n");
        }
        mutex_unlock(&fb->flip_lock);
        wake_up_all(&fb->flip_wait);
    }
}

/* Queues the frame just copied (nmx_fb_back) for the next vertical blank and returns without waiting for it. */
int nmx_fb_flip(void *dev)
{
    struct nmx_fb *fb = fb_of(dev);
    if (fb == NULL)
        return ENODEV;
    mutex_lock(&fb->flip_lock);
    int w = slot_in(fb, SLOT_WRITING);
    if (!fb->flips_ok || !fb->dpms_on || w < 0) {
        if (w >= 0)
            fb->slot_state[w] = SLOT_FREE;
        mutex_unlock(&fb->flip_lock);
        if (w < 0) nmx_fbd.flip_einval++; else nmx_fbd.flip_nodev++;
        return w < 0 ? EINVAL : ENODEV;
    }
    /*
     * lnl-0080 (nmxpsrfix): with nothing queued or in a commit, a frame identical to the visible one is dropped
     * (0x1) or only counted (0x4). The compare runs without the lock; the slot is ours (SLOT_WRITING) and the front
     * cannot change while nothing is queued. Everything is re-checked under the lock afterwards.
     */
    if ((nmx_psrfix() & (NMX_PSRFIX_DEDUP | NMX_PSRFIX_MEASURE)) && !nmx_dd_off &&
        slot_in(fb, SLOT_QUEUED) < 0 && slot_in(fb, SLOT_PENDING) < 0) {
        int f = fb->front;
        mutex_unlock(&fb->flip_lock);
        int same = dd_compare(fb, w, f);
        mutex_lock(&fb->flip_lock);
        if (!fb->flips_ok || !fb->dpms_on || fb->slot_state[w] != SLOT_WRITING) {
            if (fb->slot_state[w] == SLOT_WRITING)
                fb->slot_state[w] = SLOT_FREE;
            mutex_unlock(&fb->flip_lock);
            nmx_fbd.flip_nodev++;
            return ENODEV;
        }
        if (same == 1 && !(nmx_psrfix() & NMX_PSRFIX_MEASURE) && fb->front == f &&
            slot_in(fb, SLOT_QUEUED) < 0 && slot_in(fb, SLOT_PENDING) < 0) {
            fb->slot_state[w] = SLOT_FREE;   /* the outputs already show this frame */
            nmx_dd_skip++;
            mutex_unlock(&fb->flip_lock);
            wake_up_all(&fb->flip_wait);
            return 0;
        }
    }
    int old = slot_in(fb, SLOT_QUEUED);
    if (old >= 0)
        fb->slot_state[old] = SLOT_FREE;     /* replaced by this newer frame before it reached the outputs */
    fb->slot_state[w] = SLOT_QUEUED;
    mutex_unlock(&fb->flip_lock);
    nmx_fbd.flip_ok++;
    if (nmx_flp_stage != 2)
        flp_stage(1);   /* lnl-0060 */
    queue_work(fb->flip_wq, &fb->flip_work);
    return 0;
}

/*
 * Set by xe's module init (override/xe/nmx_xe_module.c): xe is linked as its own unit with its symbols local, so the
 * bridge reaches its TT heap query through this pointer, as xe reaches nmx_fb_want_stolen the other way.
 */
uint64_t (*nmx_xe_tt_usage_hook)(struct drm_device *dev, uint64_t *size);

/*
 * After a device file opened (linux_compat.c): if it is a DRM client of a device the bridge drives, record the opening
 * process. drm-kmod's FreeBSD branch stores task_pid(current), which in this port is the thread's id: the per-app GPU
 * memory report could not name anyone.
 */
void nmx_drm_file_opened(void *filp, int pid);
void nmx_drm_file_opened(void *filp, int pid)
{
    for (int i = 0; i < MAX_FB; i++) {
        struct nmx_fb *fb = fbs[i].fb;
        struct drm_file *file;
        if (fb == NULL || fb->client.dev == NULL)
            continue;
        mutex_lock(&fb->client.dev->filelist_mutex);
        list_for_each_entry(file, &fb->client.dev->filelist, lhead)
            if ((void *)file->filp == filp) {
                file->pid = pid;
                break;
            }
        mutex_unlock(&fb->client.dev->filelist_mutex);
    }
}

int nmx_gpu_clients(void *devp, struct nmx_gpu_client *out, int max, uint64_t *tt_used, uint64_t *tt_size)
{
    struct nmx_fb *fb = fb_of(devp);
    struct drm_file *file;
    int n = 0;
    *tt_used = 0;
    *tt_size = 0;
    if (fb == NULL || fb->client.dev == NULL)
        return -1;
    struct drm_device *dev = fb->client.dev;
    mutex_lock(&dev->filelist_mutex);
    list_for_each_entry(file, &dev->filelist, lhead) {
        if (n >= max)
            break;
        struct nmx_gpu_client *c = &out[n++];
        struct drm_gem_object *obj;
        int id;
        memset(c, 0, sizeof(*c));
        c->pid = (int)file->pid;
        spin_lock(&file->table_lock);
        idr_for_each_entry(&file->object_idr, obj, id) {
            c->objects++;
            c->bytes += obj->size;
            if (obj->handle_count > 1 || obj->dma_buf != NULL || obj->import_attach != NULL)
                c->shared_bytes += obj->size;
        }
        spin_unlock(&file->table_lock);
    }
    mutex_unlock(&dev->filelist_mutex);
    if (nmx_xe_tt_usage_hook != NULL)
        *tt_used = nmx_xe_tt_usage_hook(dev, tt_size);
    return n;
}

/* set by xe's module init (override/xe/nmx_xe_module.c), like nmx_xe_tt_usage_hook */
int (*nmx_xe_backlight_hook)(struct drm_device *dev, int set, int *cur);

int nmx_fb_backlight(void *devp, int set, int *cur)
{
    struct nmx_fb *fb = fb_of(devp);
    if (fb == NULL || fb->client.dev == NULL || nmx_xe_backlight_hook == NULL)
        return ENODEV;
    return nmx_xe_backlight_hook(fb->client.dev, set, cur);
}

int (*nmx_xe_gpufreq_hook)(struct drm_device *dev, uint32_t freq[7]);   /* set by xe's module init */

int nmx_fb_gpufreq(void *devp, uint32_t freq[7])
{
    struct nmx_fb *fb = fb_of(devp);
    if (fb == NULL || fb->client.dev == NULL || nmx_xe_gpufreq_hook == NULL)
        return ENODEV;
    return nmx_xe_gpufreq_hook(fb->client.dev, freq);
}

/* display sleep and wake from macOS (IOFramebuffer power) */
int nmx_fb_power(void *dev, int on)
{
    for (int i = 0; i < MAX_FB; i++)
        if (fbs[i].dev == dev) {
            /*
             * A request for the state the outputs are already in commits nothing on the pipe, so nothing arms the
             * commit's completion event and DRM waits its full flip_done timeout: IOGraphics' power-on right after
             * WindowServer's open took 10 s ("[CRTC:82:pipe A] flip_done timed out", Wildcat Lake test 36), and the
             * same waits stack up at shutdown. Skipped, as the redundant hotplug flip is (bridge_hotplug).
             */
            if (on) nmx_fbd.pwr_on++; else nmx_fbd.pwr_off++;
            if (!!on == fbs[i].fb->dpms_on) {
                nmx_fbd.pwr_skip++;
                nmx_trace("fb: power (already in that state)", on);
                return 0;
            }
            nmx_trace("fb: power (on)", on);
            if (fbs[i].fb->flip_wq != NULL)
                flush_work(&fbs[i].fb->flip_work);     /* no flip commit racing the power change */
            int err = -drm_client_modeset_dpms(&fbs[i].fb->client, on ? DRM_MODE_DPMS_ON : DRM_MODE_DPMS_OFF);
            nmx_trace("fb: power done (err)", err);
            if (err == 0)
                fbs[i].fb->dpms_on = !!on;
            else
                nmx_fbd.pwr_err++;
            return err;
        }
    return ENODEV;
}


/* ---- lnl-0065: the external head for xnu/nmx_fb.cpp --------------------------------------------------------- */
int nmx_fb_ext_info(void *dev, struct nmx_fb_info *out, unsigned *gen)
{
    struct nmx_fb *fb = fb_of(dev);
    memset(out, 0, sizeof(*out));
    if (fb == NULL || !nmx_ext_on())
        return ENODEV;
    mutex_lock(&fb->flip_lock);
    if (fb->ext_buf != NULL) {
        *out = fb->ext_info;
        out->ok = fb->ext_lit;
    }
    if (gen) *gen = fb->ext_gen;
    mutex_unlock(&fb->flip_lock);
    return fb->ext_buf != NULL ? 0 : ENOENT;
}

/* macOS has (1) or no longer has (0) a framebuffer over the external buffer: it must not be freed while it has one */
void nmx_fb_ext_published(void *dev, int yes)
{
    struct nmx_fb *fb = fb_of(dev);
    if (fb == NULL)
        return;
    mutex_lock(&fb->flip_lock);
    fb->ext_published = !!yes;
    mutex_unlock(&fb->flip_lock);
}

int nmx_fb_ext_mode(void)
{
    return nmx_ext_on();
}
