// SPDX-License-Identifier: MIT
/*
 * xe's module glue for this port: its parameters with their defaults, and the init/exit sequence that brings up the
 * driver's caches and registers it for PCI devices. Written for the port (Linux's xe_module.c is GPL-2.0).
 *
 * Which Intel GPUs xe drives here: Lunar Lake and Battlemage (xe probes them by default), and Panther Lake, which
 * 6.14 xe only probes when its device ids are forced, so the default force_probe list names them. Every older part
 * xe also knows (Tiger Lake through Arrow Lake, DG1/DG2) stays with i915, which already drives it in this kext;
 * the two drivers never claim the same device.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>

#include <drm/drm_drv.h>

#include "xe_hw_fence.h"
#include "xe_module.h"
#include "xe_observation.h"
#include "xe_pci.h"
#include "xe_sched_job.h"
#include "xe_device.h"
#include "xe_bo.h"
#include <drm/ttm/ttm_device.h>
#include <drm/ttm/ttm_resource.h>
#include <drm/drm_connector.h>
#include <drm/drm_modeset_lock.h>
#include "intel_backlight.h"
#include "intel_display_types.h"
#include "xe_guc_pc.h"
#include "xe_pm.h"
#include "xe_gt_types.h"

/*
 * MeowXE3: the system-memory heap xe gives userspace (TTM's TT manager: what ANV reports as its heap and measures its
 * budget against) - bytes in use and its size. 0 for a device another driver owns.
 */
extern uint64_t (*nmx_xe_tt_usage_hook)(struct drm_device *dev, uint64_t *size);   /* override/src/nmx_fb_bridge.c */
extern int (*nmx_xe_backlight_hook)(struct drm_device *dev, int set, int *cur);     /* override/src/nmx_fb_bridge.c */
extern int (*nmx_xe_gpufreq_hook)(struct drm_device *dev, uint32_t freq[7]);        /* override/src/nmx_fb_bridge.c */

/* MeowXE3: the render GT's clock as the GuC reports it (MHz), for the 5-second report (as xe's sysfs freq0/ files). */
static int nmx_xe_gpufreq(struct drm_device *dev, uint32_t freq[7])
{
    if (dev == NULL || dev->driver == NULL || dev->driver->name == NULL || strcmp(dev->driver->name, "xe") != 0)
        return ENODEV;
    struct xe_device *xe = to_xe_device(dev);
    struct xe_gt *gt = xe_root_mmio_gt(xe);
    if (gt == NULL)
        return ENODEV;
    struct xe_guc_pc *pc = &gt->uc.guc.pc;
    memset(freq, 0, sizeof(uint32_t) * 7);
    xe_pm_runtime_get(xe);
    freq[0] = xe_guc_pc_get_act_freq(pc);
    xe_guc_pc_get_cur_freq(pc, &freq[1]);
    /* min/max are not read: each is a GuC request (pc_action_query_task_state) answered while the GuC schedules
     * work; polled every 5 s they coincided with render-engine hangs (Minecraft 1.12.2, MeowXE3 1.0.9) */
    freq[4] = xe_guc_pc_get_rp0_freq(pc);
    freq[5] = xe_guc_pc_get_rpe_freq(pc);
    freq[6] = xe_guc_pc_get_rpn_freq(pc);
    xe_pm_runtime_put(xe);
    return 0;
}

/*
 * MeowXE3: the eDP panel's backlight for macOS's brightness keys and slider (NMXIntelGPUFB's backlight handler). The
 * level goes through intel_backlight_set_acpi, the display driver's entry for firmware (ACPI) brightness requests: a
 * 0..100 level scaled into the panel's PWM range, above its minimum, applied while the backlight is on.
 */
static int nmx_xe_backlight(struct drm_device *dev, int set, int *cur)
{
    struct drm_connector_list_iter it;
    struct drm_connector *c;
    int err = ENODEV;
    if (dev == NULL || dev->driver == NULL || dev->driver->name == NULL || strcmp(dev->driver->name, "xe") != 0)
        return ENODEV;
    drm_modeset_lock(&dev->mode_config.connection_mutex, NULL);
    drm_connector_list_iter_begin(dev, &it);
    drm_for_each_connector_iter(c, &it) {
        if (c->connector_type != DRM_MODE_CONNECTOR_eDP)
            continue;
        struct intel_panel *p = &to_intel_connector(c)->panel;
        if (!p->backlight.present || p->backlight.max == 0)
            continue;
        if (set >= 0 && c->state != NULL)
            intel_backlight_set_acpi(c->state, (u32)(set > 100 ? 100 : set), 100);
        if (cur != NULL) {
            u32 lo = p->backlight.min, hi = p->backlight.max, lv = p->backlight.level;
            *cur = hi > lo && lv >= lo ? (int)((u64)(lv - lo) * 100 / (hi - lo)) : 100;
        }
        err = 0;
        break;
    }
    drm_connector_list_iter_end(&it);
    drm_modeset_unlock(&dev->mode_config.connection_mutex);
    return err;
}
static uint64_t nmx_xe_tt_usage(struct drm_device *dev, uint64_t *size)
{
    *size = 0;
    if (dev == NULL || dev->driver == NULL || dev->driver->name == NULL || strcmp(dev->driver->name, "xe") != 0)
        return 0;
    struct ttm_resource_manager *man = ttm_manager_type(&to_xe_device(dev)->ttm, XE_PL_TT);
    if (man == NULL)
        return 0;
    *size = (uint64_t)man->size << PAGE_SHIFT;
    return ttm_resource_manager_usage(man);
}

/* Panther Lake (Linux 6.14 pciids.h INTEL_PTL_IDS, plus b083-b087 and b08f from current Linux): forced so xe takes it;
 * i915 does not know it */
/* Wildcat Lake (later Linux pciids.h INTEL_WCL_IDS, which current Linux maps to ptl_desc): fd80, fd81 */
#define NMX_XE_FORCE_PROBE "b080,b081,b082,b083,b084,b085,b086,b087,b08f,b090,b091,b092,b0a0,b0a1,b0a2,b0b0,fd80,fd81"

struct xe_modparam xe_modparam = {
	.force_execlist = false,
	.probe_display = true,		/* xe lights the outputs; the port's display bridge needs that */
	.force_vram_bar_size = 0,	/* the BAR as the firmware sized it */
	.guc_log_level = 0,		/* no GuC log buffer: nothing on macOS reads it */
	.guc_firmware_path = NULL,
	.huc_firmware_path = NULL,
	.gsc_firmware_path = NULL,
	.force_probe = NMX_XE_FORCE_PROBE,
	.wedged_mode = 1,		/* wedge the device on a critical error rather than keep feeding a hung GPU */
};

module_param_named(force_execlist, xe_modparam.force_execlist, bool, 0444);
module_param_named(probe_display, xe_modparam.probe_display, bool, 0444);
module_param_named(vram_bar_size, xe_modparam.force_vram_bar_size, uint, 0600);
module_param_named(guc_log_level, xe_modparam.guc_log_level, int, 0600);
/* the string parameters (firmware paths, force_probe) keep their defaults: LinuxKPI has no string sysctl params */
module_param_named(wedged_mode, xe_modparam.wedged_mode, int, 0600);

/* drivers only take over a display when the firmware framebuffer is not the only one wanted (nomodeset) */
static int nmx_xe_check_modeset(void)
{
	return drm_firmware_drivers_only() ? -ENODEV : 0;
}

static const struct {
	int (*init)(void);
	void (*exit)(void);
} nmx_xe_steps[] = {
	{ nmx_xe_check_modeset, NULL },
	{ xe_hw_fence_module_init, xe_hw_fence_module_exit },
	{ xe_sched_job_module_init, xe_sched_job_module_exit },
	{ xe_register_pci_driver, xe_unregister_pci_driver },
	{ xe_observation_sysctl_register, xe_observation_sysctl_unregister },
};

static int nmx_xe_done;	/* how many steps succeeded, so exit undoes exactly those */

static void nmx_xe_exit(void)
{
	while (nmx_xe_done > 0) {
		nmx_xe_done--;
		if (nmx_xe_steps[nmx_xe_done].exit != NULL)
			nmx_xe_steps[nmx_xe_done].exit();
	}
}

static int nmx_xe_init(void)
{
    nmx_xe_tt_usage_hook = nmx_xe_tt_usage;
    nmx_xe_backlight_hook = nmx_xe_backlight;
    nmx_xe_gpufreq_hook = nmx_xe_gpufreq;
	for (nmx_xe_done = 0; nmx_xe_done < (int)ARRAY_SIZE(nmx_xe_steps); nmx_xe_done++) {
		int err = nmx_xe_steps[nmx_xe_done].init();
		if (err) {
			printf("NullMoth xe: init step %d failed (%d)\n", nmx_xe_done, err);
			nmx_xe_exit();
			return err;
		}
	}
	return 0;
}

LKPI_DRIVER_MODULE(xe, nmx_xe_init, nmx_xe_exit);
MODULE_DEPEND(xe, drmn, 2, 2, 2);
MODULE_DEPEND(xe, ttm, 1, 1, 1);
MODULE_DEPEND(xe, linuxkpi, 1, 1, 1);
MODULE_DEPEND(xe, dmabuf, 1, 1, 1);
MODULE_DEPEND(xe, firmware, 1, 1, 1);
