# fork_xe.py <xe-src>: the few places where Intel's 6.14 xe needs a macOS form. Everything else is Intel's file
# unchanged. Every anchor is exact with an asserted count, each file is rewritten atomically, and the script runs
# on a fresh copy of the pristine tree each build (all-xe.sh rsyncs xe-src first).
import os, sys
root = sys.argv[1]

def edit(name, pairs):
    p = os.path.join(root, name)
    t = open(p).read()
    for old, new, n in pairs:
        assert t.count(old) == n, (name, old[:70], t.count(old))
        t = t.replace(old, new)
    open(p + ".tmp", "w").write(t)
    os.replace(p + ".tmp", p)

def cut(name, start, end, replacement=""):
    p = os.path.join(root, name)
    t = open(p).read()
    assert t.count(start) == 1 and t.count(end) == 1, (name, start[:50])
    i, j = t.index(start), t.index(end)
    assert i < j
    t = t[:i] + replacement + t[j:]
    open(p + ".tmp", "w").write(t)
    os.replace(p + ".tmp", p)

# Resizable BAR: under macOS the PCI windows belong to IOPCIFamily and are fixed by the firmware/boot loader
# (OpenCore's ResizeAppleGpuBars) before the kernel starts, so the port uses the BAR as it finds it.
cut("xe_vram.c", "static void\n_resize_bar(struct xe_device *xe, int resno, resource_size_t size)\n",
    "static bool resource_is_valid(struct pci_dev *pdev, int bar)\n")
edit("xe_vram.c", [("\tresize_vram_bar(xe);\n", "\t/* the BAR stays the size the firmware gave it (see fork_xe.py) */\n", 1)])

# drm-kmod's drm_file keeps the opener's pid as a pid_t (no struct pid), and its TTM takes no address_space
# (amdgpu passes NULL on FreeBSD for the same reason).
edit("xe_device.c", [
    ("get_pid_task(rcu_access_pointer(file->pid), PIDTYPE_PID)", "get_pid_task(file->pid, PIDTYPE_PID)", 1),
    ("\t\t\t      xe->drm.anon_inode->i_mapping,\n", "\t\t\t      NULL,\n", 1),
])

# user fences and VM snapshots written/read by a worker thread in the owning process's memory: the port's form of
# kthread_use_mm + copy_*_user (nmx_mm_copy.c)
edit("xe_sync.c", [
    ("\t\tkthread_use_mm(ufence->mm);\n\t\tif (copy_to_user(ufence->addr, &ufence->value, sizeof(ufence->value)))\n",
     "\t\tif (nmx_mm_copy_to_user(ufence->mm, ufence->addr, &ufence->value, sizeof(ufence->value)))\n", 1),
    ("\t\tkthread_unuse_mm(ufence->mm);\n", "", 1),
])
edit("xe_vm.c", [
    ("\t\t\tkthread_use_mm(snap->snap[i].mm);\n\t\t\tif (!copy_from_user(snap->snap[i].data, userptr, snap->snap[i].len))\n",
     "\t\t\tif (!nmx_mm_copy_from_user(snap->snap[i].mm, snap->snap[i].data, userptr, snap->snap[i].len))\n", 1),
    ("\t\t\tkthread_unuse_mm(snap->snap[i].mm);\n", "", 1),
])

# LinuxKPI's ktime_get_*_ns return s64; xe's clock table holds u64 (*)(void). Same values, matching types.
edit("xe_query.c", [("\t\treturn &ktime_get_", "\t\treturn &nmx_ktime_get_", 5)])

# runtime-PM state is not tracked per device on macOS; this helper only silences a debug warning on Linux
edit("xe_pm.c", [
    ("\treturn dev->power.runtime_status == RPM_SUSPENDING ||\n\t\tdev->power.runtime_status == RPM_RESUMING ||\n"
     "\t\tpm_suspend_target_state != PM_SUSPEND_ON;\n",
     "\t(void)dev;\n\treturn false;\n", 1),
])

# no SR-IOV under macOS (pci_driver has no sriov_configure in LinuxKPI); the PF path is never entered
edit("xe_pci.c", [("\t.sriov_configure = xe_pci_sriov_configure,\n", "", 1)])
# every PCI bridge under macOS is driven by IOPCIFamily, so the "unbound bridge" case cannot arise
edit("xe_pm.c", [("\tif (!bridge->driver) {\n\t\tdrm_warn(&xe->drm, \"unbounded parent pci bridge, device won't support any PM support.\\n\");\n"
                  "\t\tdevice_set_pm_not_required(&pdev->dev);\n\t}\n",
                  "\t/* the bridge is IOPCIFamily's: always bound */\n", 1)])
# Panther Lake firmware: 6.14 xe probes PTL (when forced) but names no GuC/HuC blob for it; later Intel trees add
# xe/ptl_guc_70.bin and xe/ptl_huc.bin, which linux-firmware ships. The same minimum GuC version as LNL/BMG is used.
# PTL's GSC (release 105) is not added: 6.14's GSC code knows release 102/104 only, so HuC stays unauthenticated there.
edit("xe_uc_fw.c", [
    ("\tfw_def(BATTLEMAGE,\tmajor_ver(xe,\tguc,\tbmg,\t70, 29, 2))\t\\\n",
     "\tfw_def(PANTHERLAKE,\tmajor_ver(xe,\tguc,\tptl,\t70, 29, 2))\t\\\n\tfw_def(BATTLEMAGE,\tmajor_ver(xe,\tguc,\tbmg,\t70, 29, 2))\t\\\n", 1),
    ("\tfw_def(BATTLEMAGE,\tno_ver(xe,\thuc,\t\tbmg))\t\t\\\n",
     "\tfw_def(PANTHERLAKE,\tno_ver(xe,\thuc,\t\tptl))\t\t\\\n\tfw_def(BATTLEMAGE,\tno_ver(xe,\thuc,\t\tbmg))\t\t\\\n", 1),
])
# acpi_target_system_state() is declared by Linux's linux/acpi.h, which xe_display.c gets indirectly on Linux only
edit("display/xe_display.c", [('#include "intel_acpi.h"\n', '#include "intel_acpi.h"\n#include <linux/acpi.h>\n', 1)])
# SR-IOV VF (a Panther Lake VF passed to a macOS VM): 6.14 carries the VF driver but enables it on no platform. With
# has_sriov set, xe_sriov_probe_early() reads VF_CAP_REG and runs in VF mode on a VF, where update_device_info()
# already turns off display, GSC, GuC PC and pcode. On the physical function nothing changes (the PF path needs
# sriov_configure, removed above, and stays off: pf readiness fails without VFs to provision).
# (ericek 0001 enabled .has_sriov for the VF guest; on bare metal the GPU is the physical function, and 6.14 xe's
# PF path is not ready for Panther Lake, so it stays off here.)
# LinuxKPI puts a PCI driver on the "vgapci" bus class (where NMXGPU offers display devices, nmx_port_attach) only
# when it is named "drmn" - drm-kmod renames i915's and amdgpu's driver for that. xe kept "xe", registered on plain
# "pci" and was never offered the GPU: every xe device ended in "vgapci0: no driver attached".
edit("xe_pci.c", [("static struct pci_driver xe_pci_driver = {\n\t.name = DRIVER_NAME,\n",
                   "static struct pci_driver xe_pci_driver = {\n\t.name = \"drmn\",\t/* LinuxKPI: a DRM driver, on vgapci */\n", 1)])
# VF GMD_ID read (6.14 bug, fixed upstream by giving read_gmdid() a dummy GT with xe_gt_mmio_init()): 6.14 talks to
# the GuC through the root GT before that GT's MMIO is set up, so the first VF_SW_FLAG write went through a NULL base
# (panic in xe_mmio_write32 from xe_gt_sriov_vf_bootstrap). Map it first; since 6.14 reuses the real root GT, drop the
# media GSI offset afterwards so the main GT does not keep it after the GMDID_MEDIA read.
edit("xe_pci.c", [
    ("\t\txe_guc_comm_init_early(&gt->uc.guc);\n\n\t\t/* Don't bother with GMDID if failed to negotiate the GuC ABI */\n",
     "\t\txe_gt_mmio_init(gt);\n\t\txe_guc_comm_init_early(&gt->uc.guc);\n\n\t\t/* Don't bother with GMDID if failed to negotiate the GuC ABI */\n", 1),
    ("\t\tgt->info.id = 0;\n\t\tgt->info.type = XE_GT_TYPE_UNINITIALIZED;\n",
     "\t\tgt->info.id = 0;\n\t\tgt->info.type = XE_GT_TYPE_UNINITIALIZED;\n\t\tgt->mmio.adj_offset = 0;\n\t\tgt->mmio.adj_limit = 0;\n", 1),
])
# VF before interrupts: 6.14 runs the VF/PF handshake (VF2GUC relay over CT) in xe_gt_init_hwconfig(), before
# xe_irq_install(); upstream later moved it after IRQs. The GuC answers (G2H tail moves) but nothing processes the
# reply, so the wait timed out. While xe's IRQs are not enabled, poll: kick the G2H handling every 2 ms.
edit("xe_guc_ct.c", [("\tret = wait_event_timeout(ct->g2h_fence_wq, g2h_fence.done, HZ);\n",
    "\tif (!atomic_read(&ct_to_xe(ct)->irq.enabled)) {\n"
    "\t\tunsigned long nmx_end = jiffies + HZ;\n\n"
    "\t\tdo {\n\t\t\txe_guc_ct_irq_handler(ct);\n"
    "\t\t\tret = wait_event_timeout(ct->g2h_fence_wq, g2h_fence.done, msecs_to_jiffies(2));\n"
    "\t\t} while (!ret && time_before(jiffies, nmx_end));\n"
    "\t} else {\n\t\tret = wait_event_timeout(ct->g2h_fence_wq, g2h_fence.done, HZ);\n\t}\n", 1)])
# Runtime PM: macOS never suspends the device under the driver, but LinuxKPI's pm_runtime_get_if_active() and
# pm_runtime_get_if_in_use() are TODO stubs returning -EINVAL. xe's G2H worker and CT fast path bail out unless
# get_if_active succeeds, so every GuC reply was dropped. The device is always awake here: say so.
edit("xe_pm.c", [
    ("\treturn pm_runtime_get_if_active(xe->drm.dev) > 0;\n",
     "\t/* macOS port: no runtime PM, the device is always active (LinuxKPI's helper is a -EINVAL stub) */\n"
     "\tpm_runtime_get_noresume(xe->drm.dev);\n\treturn true;\n", 1),
    ("\treturn pm_runtime_get_if_in_use(xe->drm.dev) > 0;\n",
     "\t/* macOS port: no runtime PM (see xe_pm_runtime_get_if_active) */\n"
     "\tpm_runtime_get_noresume(xe->drm.dev);\n\treturn true;\n", 1),
])
# Shutdown on a VF (backport of upstream, as in Linux 7.2): the driver-initiated FLR and the GDRST full-GT reset are PF
# registers. A VF reads GU_CNTL_PROTECTED as 0 ("FLR allowed"), so 6.14's xe_device_shutdown wrote GU_CNTL, which a
# VF cannot, and waited out its 3 s completion timeout ("Driver-FLR-reinit wait completion failed! -60") inside
# NMXGPU's systemWillShutdown, on every restart ("Restart still waiting on NMXGPU"). A VF quiesces its GTs and asks the
# GuC to reset its own state (VF2GUC_VF_RESET) instead; the PF resets the function itself.
edit("xe_device.c", [("static bool xe_driver_flr_disabled(struct xe_device *xe)\n{\n"
                      "\treturn xe_mmio_read32(xe_root_tile_mmio(xe), GU_CNTL_PROTECTED) & DRIVERINT_FLR_DIS;\n}\n",
                      "static bool xe_driver_flr_disabled(struct xe_device *xe)\n{\n"
                      "\tif (IS_SRIOV_VF(xe))\n\t\treturn true;\n\n"
                      "\treturn xe_mmio_read32(xe_root_tile_mmio(xe), GU_CNTL_PROTECTED) & DRIVERINT_FLR_DIS;\n}\n", 1)])
edit("xe_gt_sriov_vf.c", [("\terr = guc_action_vf_reset(guc);\n\tif (unlikely(err))\n"
                           "\t\txe_gt_sriov_err(gt, \"Failed to reset GuC state (%pe)\\n\", ERR_PTR(err));\n\treturn err;\n}\n",
                           "\terr = guc_action_vf_reset(guc);\n\tif (unlikely(err))\n"
                           "\t\txe_gt_sriov_err(gt, \"Failed to reset GuC state (%pe)\\n\", ERR_PTR(err));\n\treturn err;\n}\n\n"
                           "/* xe_gt_sriov_vf_reset - reset the GuC's state for this VF (needs GuC MMIO communication) */\n"
                           "int xe_gt_sriov_vf_reset(struct xe_gt *gt)\n{\n"
                           "\tif (!xe_device_uc_enabled(gt_to_xe(gt)))\n\t\treturn -ENODEV;\n\n"
                           "\treturn vf_reset_guc_state(gt);\n}\n", 1)])
edit("xe_gt_sriov_vf.h", [("int xe_gt_sriov_vf_bootstrap(struct xe_gt *gt);\n",
                           "int xe_gt_sriov_vf_bootstrap(struct xe_gt *gt);\nint xe_gt_sriov_vf_reset(struct xe_gt *gt);\n", 1)])
edit("xe_gt.c", [("#include \"xe_sriov.h\"\n", "#include \"xe_sriov.h\"\n#include \"xe_gt_sriov_vf.h\"\n", 1),
                 ("static int do_gt_reset(struct xe_gt *gt)\n{\n\tint err;\n\n",
                  "static int do_gt_reset(struct xe_gt *gt)\n{\n\tint err;\n\n"
                  "\tif (IS_SRIOV_VF(gt_to_xe(gt)))\n\t\treturn xe_gt_sriov_vf_reset(gt);\n\n", 1)])
# Memory-based interrupts on a VF (backport of upstream, as in Linux 7.2 xe_memirq.c): Intel's programming note says
# to assume an engine's MI_USER_INTERRUPT and the GuC's GUC2HOST status bytes are always set. 6.14 handled them only
# when the byte read non-zero, so a report whose source byte arrived without its status byte lost a fence signal or
# a GuC reply (a stall until some later interrupt, or a G2H timeout). Both handlers are idempotent; the bytes are
# still cleared.
edit("xe_memirq.c", [
    ("\tif (memirq_received(memirq, status, ilog2(GT_RENDER_USER_INTERRUPT), hwe->name))\n"
     "\t\txe_hw_engine_handle_irq(hwe, GT_RENDER_USER_INTERRUPT);\n",
     "\t/* the programming note says to assume GT_MI_USER_INTERRUPT is always set (backport) */\n"
     "\tmemirq_received(memirq, status, ilog2(GT_RENDER_USER_INTERRUPT), hwe->name);\n"
     "\txe_hw_engine_handle_irq(hwe, GT_RENDER_USER_INTERRUPT);\n", 1),
    ("\tif (memirq_received(memirq, status, ilog2(GUC_INTR_GUC2HOST), name))\n"
     "\t\txe_guc_irq_handler(guc, GUC_INTR_GUC2HOST);\n",
     "\t/* the programming note says to assume GUC_INTR_GUC2HOST is always set (backport) */\n"
     "\tmemirq_received(memirq, status, ilog2(GUC_INTR_GUC2HOST), name);\n"
     "\txe_guc_irq_handler(guc, GUC_INTR_GUC2HOST);\n", 1),
])
# Xe3 render workarounds (backport of upstream, as in Linux 7.2 xe_wa.c lrc_was): 14026781792 (FF_MODE
# DIS_TE_PATCH_CTRL), 22021007897 for Xe3 (SBE_PUSH_CONSTANT_BEHIND_FIX_ENABLE) and 14024681466
# (FAST_CLEAR_VALIGN_FIX). They live in the context image, so a VF applies them itself.
edit("regs/xe_gt_regs.h", [
    ("#define   DIS_MESH_AUTOSTRIP\t\t\tREG_BIT(15)\n",
     "#define   DIS_MESH_AUTOSTRIP\t\t\tREG_BIT(15)\n#define   DIS_TE_PATCH_CTRL\t\t\tREG_BIT(4)\n", 1),
    ("#define COMMON_SLICE_CHICKEN4\t\t\tXE_REG(0x7300, XE_REG_OPTION_MASKED)\n",
     "#define COMMON_SLICE_CHICKEN4\t\t\tXE_REG(0x7300, XE_REG_OPTION_MASKED)\n"
     "#define XEHP_COMMON_SLICE_CHICKEN4\t\tXE_REG_MCR(0x7300, XE_REG_OPTION_MASKED)\n"
     "#define   SBE_PUSH_CONSTANT_BEHIND_FIX_ENABLE\tREG_BIT(12)\n", 1),
    ("#define   MSC_MSAA_REODER_BUF_BYPASS_DISABLE\tREG_BIT(14)\n",
     "#define   MSC_MSAA_REODER_BUF_BYPASS_DISABLE\tREG_BIT(14)\n#define   FAST_CLEAR_VALIGN_FIX\t\t\tREG_BIT(13)\n", 1),
])
edit("xe_wa.c", [("\t/* Xe3_LPG */\n\t{ XE_RTP_NAME(\"14021490052\"),",
    "\t/* Xe3_LPG */\n"
    "\t{ XE_RTP_NAME(\"14026781792\"),\n"
    "\t  XE_RTP_RULES(GRAPHICS_VERSION_RANGE(3000, 3510), ENGINE_CLASS(RENDER)),\n"
    "\t  XE_RTP_ACTIONS(SET(FF_MODE, DIS_TE_PATCH_CTRL))\n\t},\n"
    "\t{ XE_RTP_NAME(\"22021007897\"),\n"
    "\t  XE_RTP_RULES(GRAPHICS_VERSION_RANGE(3000, 3005), ENGINE_CLASS(RENDER)),\n"
    "\t  XE_RTP_ACTIONS(SET(XEHP_COMMON_SLICE_CHICKEN4, SBE_PUSH_CONSTANT_BEHIND_FIX_ENABLE))\n\t},\n"
    "\t{ XE_RTP_NAME(\"14024681466\"),\n"
    "\t  XE_RTP_RULES(GRAPHICS_VERSION_RANGE(3000, 3005), ENGINE_CLASS(RENDER)),\n"
    "\t  XE_RTP_ACTIONS(SET(XEHP_SLICE_COMMON_ECO_CHICKEN1, FAST_CLEAR_VALIGN_FIX))\n\t},\n"
    "\t{ XE_RTP_NAME(\"14021490052\"),", 1)])
# G2H fence completion flag (backport of upstream, as in Linux 7.2 xe_guc_ct.c): the waiter reads g2h_fence.done
# with READ_ONCE and parse_g2h_response sets it with WRITE_ONCE. (Runs after the IRQ-less poll edit above, which
# split the wait into two.)
edit("xe_guc_ct.c", [
    ("ct->g2h_fence_wq, g2h_fence.done, ", "ct->g2h_fence_wq, READ_ONCE(g2h_fence.done), ", 2),
    ("\t\tif (g2h_fence.done) {\n", "\t\tif (READ_ONCE(g2h_fence.done)) {\n", 1),
    ("\tg2h_fence->done = true;\n\tsmp_mb();\n", "\tWRITE_ONCE(g2h_fence->done, true);\n\tsmp_mb();\n", 1),
])
# Runtime resume from reclaim on a VF (backport of upstream, as in Linux 7.2 xe_pm.c): only D3cold makes it unsafe.
# 6.14 also excluded SR-IOV, so on this VF every BO move that handles system CCS pages (Xe3 iGPU: most user BOs)
# took the noresume branch and hit drm_WARN_ON(handle_system_ccs), ~80 times a minute on the desktop.
edit("xe_pm.c", [("\treturn !xe->d3cold.capable && !xe->info.has_sriov;\n", "\treturn !xe->d3cold.capable;\n", 1)])
# --- NMX VF DIAGNOSTICS (temporary, for bring-up on the VF) ---
# count VF interrupts, and on a G2H timeout print both CT descriptors: tells "GuC never read the H2G" (DMA/GGTT) from
# "GuC answered but no interrupt arrived" (IRQ path)
edit("xe_irq.c", [("static irqreturn_t vf_mem_irq_handler(int irq, void *arg)\n{\n\tstruct xe_device *xe = arg;\n",
                   "unsigned int nmx_vf_irq_count;\nstatic irqreturn_t vf_mem_irq_handler(int irq, void *arg)\n{\n\tstruct xe_device *xe = arg;\n\n\tnmx_vf_irq_count++;\n", 1)])
edit("xe_guc_ct.c", [("\t\txe_gt_err(gt, \"Timed out wait for G2H, fence %u, action %04x, done %s\",\n\t\t\t  g2h_fence.seqno, action[0], str_yes_no(g2h_fence.done));\n",
    "\t\txe_gt_err(gt, \"Timed out wait for G2H, fence %u, action %04x, done %s\",\n\t\t\t  g2h_fence.seqno, action[0], str_yes_no(g2h_fence.done));\n"
    "\t\t{\n\t\t\textern unsigned int nmx_vf_irq_count;\n\t\t\tstruct xe_device *nxe = ct_to_xe(ct);\n"
    "\t\t\txe_gt_err(gt, \"NMX CT: h2g head %u tail %u status %#x | g2h head %u tail %u status %#x | info h2g tail %u g2h head %u | ggtt %#x | vf irqs %u enabled %d memirq %d\\n\",\n"
    "\t\t\t\t  desc_read(nxe, (&ct->ctbs.h2g), head), desc_read(nxe, (&ct->ctbs.h2g), tail), desc_read(nxe, (&ct->ctbs.h2g), status),\n"
    "\t\t\t\t  desc_read(nxe, (&ct->ctbs.g2h), head), desc_read(nxe, (&ct->ctbs.g2h), tail), desc_read(nxe, (&ct->ctbs.g2h), status),\n"
    "\t\t\t\t  ct->ctbs.h2g.info.tail, ct->ctbs.g2h.info.head, xe_bo_ggtt_addr(ct->bo), nmx_vf_irq_count,\n"
    "\t\t\t\t  atomic_read(&nxe->irq.enabled), xe_device_uses_memirq(nxe));\n\t\t}\n", 1)])
# Wildcat Lake (8086:FD80/FD81). Later Linux lists INTEL_WCL_IDS beside INTEL_PTL_IDS with the same ptl_desc, so 6.14
# xe takes it as a Panther Lake part (forced, like PTL; see override/xe/nmx_xe_module.c). Its GMD_ID versions are newer
# than 6.14 knows: later Linux maps Xe3_LPG graphics 30.03-30.05 to graphics_xe2 and Xe3_LPM media 30.02 to the same
# media IP as 30.00, so those entries are added here. The newer workaround rules for 30.03-30.05 / 30.02 are NOT
# backported (first bring-up only). Display IP 30.02 stays unknown to 6.14, which logs "Unrecognized display IP version
# 30.02; disabling display" and runs without display: the firmware framebuffer keeps the panel.
edit("xe_pci.c", [
    ("	INTEL_PTL_IDS(INTEL_VGA_DEVICE, &ptl_desc),\n",
     "	INTEL_PTL_IDS(INTEL_VGA_DEVICE, &ptl_desc),\n	INTEL_VGA_DEVICE(0xFD80, &ptl_desc),\n	INTEL_VGA_DEVICE(0xFD81, &ptl_desc),\n", 1),
    ("	{ 3001, &graphics_xe2 },\n",
     "	{ 3001, &graphics_xe2 },\n	{ 3003, &graphics_xe2 },\n	{ 3004, &graphics_xe2 },\n	{ 3005, &graphics_xe2 },\n", 1),
    ("	{ 3000, &media_xe2 },\n",
     "	{ 3000, &media_xe2 },\n	{ 3002, &media_xe2 },\n", 1),
])
# NullMoth on an integrated GPU (Wildcat Lake): the display bridge needs its scan-out buffer to be one physical run,
# which VRAM is on a discrete GPU but system RAM is not. While the bridge creates it (nmx_fb_want_stolen set by
# override/src/nmx_fb_bridge.c), a dumb buffer on an IGP goes into stolen memory, GGTT-mapped (so contiguous), as
# Linux's own fbdev does (display/intel_fbdev_fb.c); Xe2+/Xe3 reach stolen directly through BAR2. Falls back to the
# usual placement if stolen is full.
edit("xe_bo.c", [(
    "\tbo = xe_bo_create_user(xe, NULL, NULL, args->size,\n"
    "\t\t\t       DRM_XE_GEM_CPU_CACHING_WC,\n"
    "\t\t\t       XE_BO_FLAG_VRAM_IF_DGFX(xe_device_get_root_tile(xe)) |\n"
    "\t\t\t       XE_BO_FLAG_SCANOUT |\n"
    "\t\t\t       XE_BO_FLAG_NEEDS_CPU_ACCESS);\n",
    "\tbo = NULL;\n"
    "\tif (nmx_fb_want_stolen && !IS_DGFX(xe) && !xe_ttm_stolen_cpu_access_needs_ggtt(xe)) {\n"
    "\t\tbo = xe_bo_create_user(xe, NULL, NULL, args->size,\n"
    "\t\t\t\t       DRM_XE_GEM_CPU_CACHING_WC,\n"
    "\t\t\t\t       XE_BO_FLAG_STOLEN | XE_BO_FLAG_GGTT |\n"
    "\t\t\t\t       XE_BO_FLAG_SCANOUT |\n"
    "\t\t\t\t       XE_BO_FLAG_NEEDS_CPU_ACCESS);\n"
    "\t\tif (IS_ERR(bo)) {\n"
    "\t\t\tdrm_info(&xe->drm, \"NullMoth: scan-out buffer in stolen memory failed (%ld)\\n\", PTR_ERR(bo));\n"
    "\t\t\tbo = NULL;\n"
    "\t\t} else {\n"
    "\t\t\tdrm_info(&xe->drm, \"NullMoth: scan-out buffer in stolen memory\\n\");\n"
    "\t\t}\n"
    "\t}\n"
    "\tif (bo == NULL)\n"
    "\t\tbo = xe_bo_create_user(xe, NULL, NULL, args->size,\n"
    "\t\t\t\t       DRM_XE_GEM_CPU_CACHING_WC,\n"
    "\t\t\t\t       XE_BO_FLAG_VRAM_IF_DGFX(xe_device_get_root_tile(xe)) |\n"
    "\t\t\t\t       XE_BO_FLAG_SCANOUT |\n"
    "\t\t\t\t       XE_BO_FLAG_NEEDS_CPU_ACCESS);\n", 1),
    ("int xe_bo_dumb_create(struct drm_file *file_priv,\n",
     "extern int nmx_fb_want_stolen;\t/* override/src/nmx_fb_bridge.c */\n\nint xe_bo_dumb_create(struct drm_file *file_priv,\n", 1),
])

print("xe fork applied")

# debug.nmxgpu_dump (override/xe/nmx_xe_debug.c): the probed device prints its GuC, queue and fence state on demand
edit("xe_pci.c", [("\terr = xe_device_probe(xe);\n\tif (err)\n\t\treturn err;\n",
     "\terr = xe_device_probe(xe);\n\tif (err)\n\t\treturn err;\n\t{ void nmx_xe_debug_register(struct xe_device *); nmx_xe_debug_register(xe); }\n", 1)])

# TEMPORARY (2026-10-16): a VM_BIND that fails with EFAULT in WindowServer only - say which copy failed
edit("xe_vm.c", [("\t\t\terr = -EFAULT;\n\t\t\tgoto free_bind_ops;\n",
     "\t\t\terr = -EFAULT;\n\t\t\tprintf(\"xe vm_bind: copying %u bind ops from 0x%llx failed\\n\", args->num_binds, (unsigned long long)args->vector_of_binds);\n\t\t\tgoto free_bind_ops;\n", 1)])

# Bring-up checkpoints (Wildcat Lake: the first bare-metal attach froze before xe printed a line). Before each call in
# xe's probe path, nmx_trace("<function>: <call>") prints a line when the boot argument nmxtrace is set
# (bsdcompat/src/nmx_trace.c), so the last line on the screen names the step that never returned. Off by default;
# a line is inserted only before a statement of its own (not the body of a brace-less if/for, not a continuation).
import re
def trace_calls(name, header):
    p = os.path.join(root, name)
    t = open(p).read()
    assert t.count(header) == 1, (name, header[:60])
    i = t.index(header) + len(header)
    j = t.index("\n}\n", i)
    func = re.search(r"(\w+)\(", header).group(1)
    skip = ("if", "for", "while", "switch", "return", "sizeof", "goto")
    out, prev, n, locked = [], "{", 0, 0
    lock_re = re.compile(r"\b(spin_lock\w*|raw_spin_lock\w*|local_irq_disable|local_irq_save|preempt_disable)\(")
    unlock_re = re.compile(r"\b(spin_unlock\w*|raw_spin_unlock\w*|local_irq_enable|local_irq_restore|preempt_enable)\(")
    for line in t[i:j].split("\n"):
        m = re.match(r"^(\t+)(?:\w+ = )?([a-z_][a-z0-9_]*)\(", line)
        p_ = prev.strip()
        own = p_ == "" or p_.endswith((";", "{", "}", "*/")) or p_.endswith(":")
        # never inside a spinlock / irq-off / preempt-off region: nmxtrace=3 writes NVRAM, which may sleep
        if (m and own and locked == 0 and m.group(2) not in skip
                and not m.group(2).startswith(("drm_", "dev_", "for_each", "str_", "nmx_trace"))):
            out.append(f'{m.group(1)}nmx_trace("{func}: {m.group(2)}", 0);')
            n += 1
        out.append(line)
        locked += len(lock_re.findall(line)) - len(unlock_re.findall(line))
        assert locked >= 0, (name, func, line)
        if line.strip():
            prev = line
    t = t[:i] + "\n".join(out) + t[j:]
    if "void nmx_trace(const char *what, long val);" not in t:
        k = t.index("#include")
        t = t[:k] + "void nmx_trace(const char *what, long val);\t/* NullMoth: bsdcompat/src/nmx_trace.c */\n" + t[k:]
    open(p + ".tmp", "w").write(t)
    os.replace(p + ".tmp", p)
    assert n > 0, (name, func)
    print(f"trace: {n} checkpoints in {func}")

trace_calls("xe_pci.c", "static int xe_pci_probe(struct pci_dev *pdev, const struct pci_device_id *ent)\n{\n")
trace_calls("xe_device.c", "int xe_device_probe_early(struct xe_device *xe)\n{\n")
trace_calls("xe_device.c", "int xe_device_probe(struct xe_device *xe)\n{\n")
# the display side of xe's probe (Wildcat Lake test 6: the panel went black after "using preferred EDID fixed mode",
# inside xe_display_init_noaccel): xe's takeover of the firmware framebuffer and its later display init
trace_calls("display/xe_plane_initial.c", "void intel_initial_plane_config(struct intel_display *display)\n{\n")
trace_calls("display/xe_plane_initial.c", "static struct xe_bo *\ninitial_plane_bo(struct xe_device *xe,\n\t\t struct intel_initial_plane_config *plane_config)\n{\n")
trace_calls("display/xe_plane_initial.c", "static bool\nintel_alloc_initial_plane_obj(struct intel_crtc *crtc,\n\t\t\t      struct intel_initial_plane_config *plane_config)\n{\n")
trace_calls("display/xe_plane_initial.c", "static void\nintel_find_initial_plane_obj(struct intel_crtc *crtc,\n\t\t\t     struct intel_initial_plane_config plane_configs[])\n{\n")

# NullMoth's display bridge maps its scan-out buffer with drm_client_buffer_vmap() -> drm_gem_vmap(), which needs
# the GEM object's .vmap. amdgpu's objects have it (drm_gem_ttm_vmap); 6.14 xe's have none, because Linux's xe console
# maps its buffer through xe_bo_vmap() instead. Wildcat Lake test 10: "the scan-out buffer would not map (102)"
# (EOPNOTSUPP). The generic TTM helpers (ttm_bo_vmap: BAR2, write-combined, for stolen memory) are added here.
edit("xe_bo.c", [("\t.mmap = drm_gem_ttm_mmap,\n\t.export = xe_gem_prime_export,\n",
                  "\t.mmap = drm_gem_ttm_mmap,\n\t.vmap = drm_gem_ttm_vmap,\t/* NullMoth: drm_client_buffer_vmap */\n"
                  "\t.vunmap = drm_gem_ttm_vunmap,\n\t.export = xe_gem_prime_export,\n", 1)])

# NullMoth's scan-out buffer, created through the dumb-buffer path, is a user (device) BO; xe clears a new user BO
# with a GPU job (xe_migrate_clear), and in stolen memory that job is where Wildcat Lake test 9 froze (last step
# "xe_bo_move: dma_resv_add_fence", right after the clear was queued). Linux never puts a user BO in stolen memory: its
# own console framebuffer there is a kernel BO, which xe does not clear. While NullMoth creates its buffer
# (nmx_fb_want_stolen) and the destination is stolen, the GPU clear is skipped; nmx_fb_open() clears it with the CPU.
edit("xe_bo.c", [("\tneeds_clear = (ttm && ttm->page_flags & TTM_TT_FLAG_ZERO_ALLOC) ||\n"
                  "\t\t(!ttm && ttm_bo->type == ttm_bo_type_device);\n",
                  "\tneeds_clear = (ttm && ttm->page_flags & TTM_TT_FLAG_ZERO_ALLOC) ||\n"
                  "\t\t(!ttm && ttm_bo->type == ttm_bo_type_device);\n"
                  "\t{\n\t\textern int nmx_fb_want_stolen;\t/* override/src/nmx_fb_bridge.c */\n\n"
                  "\t\tif (nmx_fb_want_stolen && new_mem->mem_type == XE_PL_STOLEN && needs_clear) {\n"
                  "\t\t\tdrm_info(&xe->drm, \"NullMoth: scan-out buffer in stolen memory, cleared by the CPU\\n\");\n"
                  "\t\t\tneeds_clear = false;\n\t\t}\n\t}\n", 1)])

# NullMoth's scan-out buffer (Wildcat Lake test 8 stopped in drm_client_framebuffer_create with "fb: scan-out buffer"):
# the dumb buffer in stolen memory, its BO creation and placement (xe_bo_move clears new stolen memory with a GPU job),
# its GGTT mapping and the GGTT TLB invalidation that follows (through the GuC once it runs). xe_ggtt_map_bo is left
# out on purpose: it loops once per page.
trace_calls("xe_bo.c", "int xe_bo_dumb_create(struct drm_file *file_priv,\n\t\t      struct drm_device *dev,\n\t\t      struct drm_mode_create_dumb *args)\n{\n")
trace_calls("xe_bo.c", "static struct xe_bo *\n__xe_bo_create_locked(struct xe_device *xe,\n\t\t      struct xe_tile *tile, struct xe_vm *vm,\n\t\t      size_t size, u64 start, u64 end,\n\t\t      u16 cpu_caching, enum ttm_bo_type type, u32 flags,\n\t\t      u64 alignment)\n{\n")
trace_calls("xe_bo.c", "static int xe_bo_move(struct ttm_buffer_object *ttm_bo, bool evict,\n\t\t      struct ttm_operation_ctx *ctx,\n\t\t      struct ttm_resource *new_mem,\n\t\t      struct ttm_place *hop)\n{\n")
trace_calls("xe_ggtt.c", "static int __xe_ggtt_insert_bo_at(struct xe_ggtt *ggtt, struct xe_bo *bo,\n\t\t\t\t  u64 start, u64 end)\n{\n")
trace_calls("xe_ggtt.c", "static void xe_ggtt_invalidate(struct xe_ggtt *ggtt)\n{\n")
trace_calls("xe_gt_tlb_invalidation.c", "int xe_gt_tlb_invalidation_ggtt(struct xe_gt *gt)\n{\n")

# GPU interrupt delivery (Wildcat Lake: after the first panel modeset no GPU interrupt arrived again - the flip_done of
# the next commit timed out and the start died): every step of xe's top-level handler, so the flight recorder shows the
# last step of the last interrupt (the display part is traced in drm-kmod, 0076). Nothing inside spin-locked regions.
trace_calls("xe_irq.c", "static irqreturn_t dg1_irq_handler(int irq, void *arg)\n{\n")

# LNL bare-metal bring-up (jkbuha): a GuC load failure in xe_gt_init_hwconfig declares the device wedged before
# xe_guc_submit_init ran, and xe_guc_submit_wedge then takes submission_state.lock before its init (Linux tolerates a
# zeroed mutex; the port's sx panics: "sx used before sx_init"). Later Linux returns early in that case
# (submission_state.initialized); backported here.
edit("xe_guc_types.h", [("\t\t/** @submission_state.enabled: submission is enabled */\n\t\tbool enabled;\n",
    "\t\t/** @submission_state.enabled: submission is enabled */\n\t\tbool enabled;\n"
    "\t\t/** @submission_state.initialized: xe_guc_submit_init() completed (later Linux) */\n\t\tbool initialized;\n", 1)])
edit("xe_guc_submit.c", [
    ("\tprimelockdep(guc);\n\n\treturn drmm_add_action_or_reset(&xe->drm, guc_submit_fini, guc);\n",
     "\tprimelockdep(guc);\n\n\tguc->submission_state.initialized = true;\n\n"
     "\treturn drmm_add_action_or_reset(&xe->drm, guc_submit_fini, guc);\n", 1),
    ("\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n\n\terr = devm_add_action_or_reset(",
     "\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n\n"
     "\t/* wedged before submission_state was initialized: nothing to do (later Linux) */\n"
     "\tif (!guc->submission_state.initialized)\n\t\treturn;\n\n\terr = devm_add_action_or_reset(", 1)])
print("LNL wedge-before-init guard applied")
# LNL bring-up (jkbuha) 2: same failure, next step: xe_guc_declare_wedged -> xe_guc_submit_reset_prepare wakes
# guc->ct.wq and xe_guc_ct_stop touches CT state before CT/submission init ("mutex used before mtx_init"). Before
# submission init there are no queues and the CT was never enabled, so the whole GuC wedge is skipped.
edit("xe_guc.c", [("void xe_guc_declare_wedged(struct xe_guc *guc)\n{\n\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n\n",
    "void xe_guc_declare_wedged(struct xe_guc *guc)\n{\n\txe_gt_assert(guc_to_gt(guc), guc_to_xe(guc)->wedged.mode);\n\n"
    "\t/* wedged before GuC submission/CT init (e.g. GuC load failure during hwconfig): nothing to stop */\n"
    "\tif (!guc->submission_state.initialized)\n\t\treturn;\n\n", 1)])
print("LNL declare-wedged-before-init guard applied")
# LNL bring-up (jkbuha) 3: and xe_gt_tlb_invalidation_reset takes guc.ct.lock, also uninitialized before xe_uc_init.
# A GT whose GuC CT was never initialized has nothing to wedge (no CT, no queues, no TLB requests): skip it whole.
edit("xe_gt.c", [("void xe_gt_declare_wedged(struct xe_gt *gt)\n{\n\txe_gt_assert(gt, gt_to_xe(gt)->wedged.mode);\n\n",
    "void xe_gt_declare_wedged(struct xe_gt *gt)\n{\n\txe_gt_assert(gt, gt_to_xe(gt)->wedged.mode);\n\n"
    "\t/* wedged before this GT's GuC CT was initialized (GuC load failure during hwconfig): nothing to wedge */\n"
    "\tif (gt->uc.guc.ct.state == XE_GUC_CT_STATE_NOT_INITIALIZED) {\n"
    "\t\txe_gt_err(gt, \"wedged before GuC CT init: skipping GT wedge\\n\");\n\t\treturn;\n\t}\n\n", 1)])
print("LNL gt-wedge-before-ct-init guard applied")
# LNL bring-up (jkbuha) 4: keep the GuC load-failure status in NVRAM (nullmoth-guc-fail), synced, so the reason
# survives a hang/panic that loses the kernel log.
edit("xe_guc.c", [("\tif (load_done != 1) {\n\t\tu32 ukernel = REG_FIELD_GET(GS_UKERNEL_MASK, status);\n\t\tu32 bootrom = REG_FIELD_GET(GS_BOOTROM_MASK, status);\n",
    "\tif (load_done != 1) {\n\t\tu32 ukernel = REG_FIELD_GET(GS_UKERNEL_MASK, status);\n\t\tu32 bootrom = REG_FIELD_GET(GS_BOOTROM_MASK, status);\n"
    "\t\t{\n\t\t\textern void nmx_xnu_nvram_note(const char *key, const char *text);\n\t\t\tchar nb[120];\n"
    "\t\t\tsnprintf(nb, sizeof(nb), \"gt%u st=%08x boot=%02x uk=%02x mia=%02x auth=%02x t=%lldms done=%d\",\n"
    "\t\t\t\t gt->info.id, status, bootrom, ukernel, (u32)REG_FIELD_GET(GS_MIA_MASK, status),\n"
    "\t\t\t\t (u32)REG_FIELD_GET(GS_AUTH_STATUS_MASK, status), (long long)delta_ms, load_done);\n"
    "\t\t\tnmx_xnu_nvram_note(\"nullmoth-guc-fail\", nb);\n\t\t}\n", 1)])
print("LNL GuC-fail NVRAM note applied")
# LNL bring-up (jkbuha) 5, test 13 keep-awake: the machine froze 2-8 s after the attach went idle with display
# power saving off. Take RC6 back from the GuC as xe does on PVC (host control + C6 off) and hold forcewake ALL for
# good, so no GT power transition happens at all.
edit("xe_guc_pc.c", [("\tif (xe->info.platform == XE_PVC) {\n\t\txe_guc_pc_gucrc_disable(pc);\n\t\tret = 0;\n\t\tgoto out;\n\t}\n",
    # lnl-0012: which GTs stay out of RC6 is the boot argument nmxlnlawake (bit 0 render, bit 1 media; default 3 =
    # both, the stable d4f62836 behaviour). The render-RC6 freeze test boots with nmxlnlawake=2.
    "\tif (xe->info.platform == XE_PVC || (xe->info.platform == XE_LUNARLAKE && ({ extern int PE_parse_boot_argn(const char *, void *, int); "
    "unsigned int m_ = 3; PE_parse_boot_argn(\"nmxlnlawake\", &m_, sizeof(m_)); (m_ & (xe_gt_is_media_type(gt) ? 2u : 1u)) != 0; }))) {\n\t\txe_guc_pc_gucrc_disable(pc);\n"
    "\t\tif (xe->info.platform == XE_LUNARLAKE)\n"
    "\t\t\txe_gt_info(gt, \"LNL bring-up: GuC RC off, C6 off (nmxlnlawake keeps this GT awake)\\n\");\n"
    "\t\tret = 0;\n\t\tgoto out;\n\t}\n", 1)])
print("LNL keep-awake applied")
# lnl-0089 (jkbuha): boot-arg nmxgtmin=<MHz> raises the render GT's SLPC minimum (clamped RPn..RP0). On the 9350
# SLPC held the render GT at RPe (800 MHz) through UI animations and never boosted. Stored as user_requested_min so
# every SLPC start (boot, resume, GT reset) applies it again; media GT untouched.
edit("xe_guc_pc.c", [("\tlockdep_assert_held(&pc->freq_lock);\n\n\tif (pc->user_requested_min != 0) {\n",
    "\tlockdep_assert_held(&pc->freq_lock);\n\n"
    "\tif (pc->user_requested_min == 0 && !xe_gt_is_media_type(pc_to_gt(pc))) {\n"
    "\t\textern int PE_parse_boot_argn(const char *, void *, int);\n"
    "\t\tunsigned int m_ = 0;\n"
    "\t\tif (PE_parse_boot_argn(\"nmxgtmin\", &m_, sizeof(m_)) && m_ != 0) {\n"
    "\t\t\tif (m_ < pc->rpn_freq)\n\t\t\t\tm_ = pc->rpn_freq;\n"
    "\t\t\tif (m_ > pc->rp0_freq)\n\t\t\t\tm_ = pc->rp0_freq;\n"
    "\t\t\tpc->user_requested_min = m_;\n"
    "\t\t\txe_gt_info(pc_to_gt(pc), \"lnl-0089: nmxgtmin -> SLPC min %u MHz (RPn %u, RPe %u, RP0 %u)\\n\",\n"
    "\t\t\t\t   m_, pc->rpn_freq, pc->rpe_freq, pc->rp0_freq);\n"
    "\t\t}\n\t}\n\n"
    "\tif (pc->user_requested_min != 0) {\n", 1)])
print("SLPC min boot-arg nmxgtmin (lnl-0089) applied")
# lnl-0015 (jkbuha): interrupt source counters. The 9350 froze at 15 min with the GPU interrupt rate climbing
# 80 -> 750/s; count what dg1_irq_handler sees so the heartbeat file can show which source climbs.
edit("xe_irq.c", [("static irqreturn_t dg1_irq_handler(int irq, void *arg)\n{\n",
    "unsigned int nmx_ic_all, nmx_ic_none, nmx_ic_disp, nmx_ic_gu, nmx_ic_mst[32], nmx_ic_de[32], nmx_ic_pa[32];\n"
    "unsigned int nmx_ic_eng[8][16], nmx_ic_vec[8][16], nmx_ic_port_or, nmx_ic_misc_or;\n"
    "static irqreturn_t dg1_irq_handler(int irq, void *arg)\n{\n", 1),
    ("\tif (!master_tile_ctl) {\n", "\tnmx_ic_all++;\n\tif (!master_tile_ctl) {\n\t\tnmx_ic_none++;\n", 1),
    ("\t\tif (id == 0) {\n",
     "\t\tif (id == 0) {\n"
     "\t\t\tfor (int b_ = 0; b_ < 32; b_++)\n\t\t\t\tif (master_ctl & (1u << b_))\n\t\t\t\t\tnmx_ic_mst[b_]++;\n"
     "\t\t\tif (master_ctl & (1u << 16)) {\n"
     "\t\t\t\tu32 de_ = xe_mmio_read32(mmio, XE_REG(0x44200));\n\t\t\t\tnmx_ic_disp++;\n"
     "\t\t\t\tfor (int b_ = 0; b_ < 32; b_++)\n\t\t\t\t\tif (de_ & (1u << b_))\n\t\t\t\t\t\tnmx_ic_de[b_]++;\n"
     "\t\t\t\tif (de_ & (1u << 16)) {\n\t\t\t\t\tu32 pa_ = xe_mmio_read32(mmio, XE_REG(0x44408));\n"
     "\t\t\t\t\tfor (int b_ = 0; b_ < 32; b_++)\n\t\t\t\t\t\tif (pa_ & (1u << b_))\n\t\t\t\t\t\t\tnmx_ic_pa[b_]++;\n\t\t\t\t}\n"
     "\t\t\t\tnmx_ic_port_or |= xe_mmio_read32(mmio, XE_REG(0x44448));\n"
     "\t\t\t\tnmx_ic_misc_or |= xe_mmio_read32(mmio, XE_REG(0x44468));\n\t\t\t}\n"
     "\t\t\tif (master_ctl & (1u << 29))\n\t\t\t\tnmx_ic_gu++;\n", 1),
    ("\t\t\tintr_vec = INTR_ENGINE_INTR(identity[bit]);\n",
     "\t\t\tintr_vec = INTR_ENGINE_INTR(identity[bit]);\n"
     "\t\t\t{ extern unsigned int nmx_ic_eng[8][16], nmx_ic_vec[8][16]; nmx_ic_eng[class & 7][instance & 15]++; nmx_ic_vec[class & 7][instance & 15] |= intr_vec; }\n", 1)])
print("LNL irq source counters applied")
# lnl-0016 (jkbuha): GuC-to-host message counters per GT and action (GuC interrupts were the largest source).
edit("xe_guc_ct.c", [("static int parse_g2h_msg(struct xe_guc_ct *ct, u32 *msg, u32 len)\n{\n",
    "unsigned int nmx_g2h_act[2][10], nmx_g2h_cnt[2][10], nmx_g2h_resp[2], nmx_g2h_fast[2];\n"
    "static void nmx_g2h_count(unsigned int gt, unsigned int action)\n{\n\tint i;\n\n\tgt &= 1;\n"
    "\tfor (i = 0; i < 10; i++) {\n\t\tif (nmx_g2h_cnt[gt][i] && nmx_g2h_act[gt][i] == action) {\n\t\t\tnmx_g2h_cnt[gt][i]++;\n\t\t\treturn;\n\t\t}\n"
    "\t\tif (!nmx_g2h_cnt[gt][i]) {\n\t\t\tnmx_g2h_act[gt][i] = action;\n\t\t\tnmx_g2h_cnt[gt][i] = 1;\n\t\t\treturn;\n\t\t}\n\t}\n}\n\n"
    "static int parse_g2h_msg(struct xe_guc_ct *ct, u32 *msg, u32 len)\n{\n", 1),
    ("\ttype = FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]);\n\tswitch (type) {\n",
     "\ttype = FIELD_GET(GUC_HXG_MSG_0_TYPE, hxg[0]);\n"
     "\tif (type == GUC_HXG_TYPE_EVENT)\n\t\tnmx_g2h_count(gt->info.id, FIELD_GET(GUC_HXG_EVENT_MSG_0_ACTION, hxg[0]));\n"
     "\telse\n\t\tnmx_g2h_resp[gt->info.id & 1]++;\n\tswitch (type) {\n", 1),
    ("\tu32 action = FIELD_GET(GUC_HXG_EVENT_MSG_0_ACTION, hxg[0]);\n\tu32 *payload = hxg + GUC_HXG_MSG_MIN_LEN;\n",
     "\tu32 action = FIELD_GET(GUC_HXG_EVENT_MSG_0_ACTION, hxg[0]);\n\tu32 *payload = hxg + GUC_HXG_MSG_MIN_LEN;\n"
     "\tnmx_g2h_fast[gt->info.id & 1]++;\n\tnmx_g2h_count(gt->info.id, action | 0x10000);\n", 1)])
print("LNL G2H counters applied")
# lnl-0017 (jkbuha): live xe BO count and bytes (kernel memory grew +230 MB/min before the 9350 froze)
edit("xe_bo.c", [("\tbo->size = size;\n", "\tbo->size = size;\n\t{ extern long nmx_bo_live, nmx_bo_bytes; __atomic_fetch_add(&nmx_bo_live, 1, __ATOMIC_RELAXED); __atomic_fetch_add(&nmx_bo_bytes, (long)size, __ATOMIC_RELAXED); }\n", 1),
    ("static void xe_ttm_bo_destroy(struct ttm_buffer_object *ttm_bo)\n{\n\tstruct xe_bo *bo = ttm_to_xe_bo(ttm_bo);\n",
     "long nmx_bo_live, nmx_bo_bytes;\nstatic void xe_ttm_bo_destroy(struct ttm_buffer_object *ttm_bo)\n{\n\tstruct xe_bo *bo = ttm_to_xe_bo(ttm_bo);\n"
     "\t__atomic_fetch_sub(&nmx_bo_live, 1, __ATOMIC_RELAXED);\n\t__atomic_fetch_sub(&nmx_bo_bytes, (long)bo->size, __ATOMIC_RELAXED);\n", 1)])
print("LNL BO counters applied")
# lnl-0020 (jkbuha): check every address put into a GPU page-table entry against the port's page registry
# (bsdcompat nmx_page.c nmx_pte_check): kind 1 PPGTT vma, 2 PPGTT bo, 3 PPGTT addr, 4 GGTT bo.
edit("xe_vm.c", [("\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n",
    "\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n\tif (!xe_bo_is_vram(bo) && !xe_bo_is_stolen(bo)) { extern void nmx_pte_check(u64, int, int); nmx_pte_check(pte, 2, pt_level); }\n\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n", 1),
    ("static u64 xelp_pte_encode_vma(u64 pte, struct xe_vma *vma,\n\t\t\t       u16 pat_index, u32 pt_level)\n{\n",
     "static u64 xelp_pte_encode_vma(u64 pte, struct xe_vma *vma,\n\t\t\t       u16 pat_index, u32 pt_level)\n{\n\t{ extern void nmx_pte_check(u64, int, int); nmx_pte_check(pte, 1, pt_level); }\n", 1),
    ("\tpte = addr;\n\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n",
     "\tpte = addr;\n\tif (!devmem) { extern void nmx_pte_check(u64, int, int); nmx_pte_check(addr, 3, pt_level); }\n\tpte |= XE_PAGE_PRESENT | XE_PAGE_RW;\n", 1)])
print("LNL PTE check applied")
# lnl-0022 (jkbuha): the PTE check also on page-directory entries (kind 5) and GGTT entries (kind 4)
edit("xe_vm.c", [("\tpde = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n",
    "\tpde = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n\tif (!xe_bo_is_vram(bo) && !xe_bo_is_stolen(bo)) { extern void nmx_pte_check(u64, int, int); nmx_pte_check(pde, 5, 9); }\n", 1)])
edit("xe_ggtt.c", [("\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n\tpte |= XE_PAGE_PRESENT;\n",
    "\tpte = xe_bo_addr(bo, bo_offset, XE_PAGE_SIZE);\n\tif (!xe_bo_is_vram(bo) && !xe_bo_is_stolen(bo)) { extern void nmx_pte_check(u64, int, int); nmx_pte_check(pte, 4, 0); }\n\tpte |= XE_PAGE_PRESENT;\n", 1)])
print("LNL PDE/GGTT check applied")
# lnl-0027 (jkbuha): GPU event log for the freeze hunt (override/xe/nmx_xe_debug.c nmx_ev, written every 250 ms).
edit("xe_exec.c", [("\tjob = xe_sched_job_create(q, xe_exec_queue_is_parallel(q) ?\n",
    "\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('X', q->class | (q->width << 8) | ((u32)(q->logical_mask & 0xffff) << 16), args->address, args->num_batch_buffer); }\n"
    "\tjob = xe_sched_job_create(q, xe_exec_queue_is_parallel(q) ?\n", 1)])
edit("xe_vm.c", [("\t\tu16 pat_index = (*bind_ops)[i].pat_index;\n\t\tu16 coh_mode;\n",
    "\t\tu16 pat_index = (*bind_ops)[i].pat_index;\n\t\tu16 coh_mode;\n"
    "\t\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('B', (op & 0xff) | ((flags & 0xff) << 8) | (obj << 16), addr, range); }\n", 1)])
edit("xe_guc_submit.c", [("\telse\n\t\txe_lrc_set_ring_tail(lrc, lrc->ring.tail);\n",
    "\telse\n\t\txe_lrc_set_ring_tail(lrc, lrc->ring.tail);\n"
    "\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('S', q->guc->id, lrc->ring.tail, q->class); }\n", 1)])
edit("xe_bo.c", [("static void xe_ttm_bo_destroy(struct ttm_buffer_object *ttm_bo)\n{\n\tstruct xe_bo *bo = ttm_to_xe_bo(ttm_bo);\n",
    "static void xe_ttm_bo_destroy(struct ttm_buffer_object *ttm_bo)\n{\n\tstruct xe_bo *bo = ttm_to_xe_bo(ttm_bo);\n"
    "\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('F', bo->flags, bo->size, 0); }\n", 1)])
print("LNL event log applied")
# lnl-0029 (jkbuha): hibernation resume. The scan-out buffers (xe_bo_dumb_create above: user BOs in stolen memory with
# XE_BO_FLAG_GGTT) keep the GGTT node made at creation, and display pins reuse it. They are on none of xe's pinned
# lists, so nothing rewrites their GGTT entries after the GGTT (in stolen memory) lost power in S4: the restored
# plane scanned unmapped addresses ("Fault errors on pipe A: 0x80" = plane 1 fault, IRQ storm, black panel).
# Rewrite the GGTT entries of every framebuffer's BO before the display state is committed again.
edit("display/xe_display.c", [
    ('#include "xe_module.h"\n',
     '#include "xe_module.h"\n#include "xe_bo.h"\n#include "xe_device.h"\n#include "xe_ggtt.h"\n#include "intel_fb.h"\n', 1),
    ("static void __xe_display_pm_resume(struct xe_device *xe, bool runtime)\n{\n",
     "static void nmx_display_restore_fb_ggtt(struct xe_device *xe)\n"
     "{\n"
     "\tstruct xe_ggtt *ggtt = xe_device_get_root_tile(xe)->mem.ggtt;\n"
     "\tstruct drm_framebuffer *fb;\n"
     "\tint n = 0, m = 0;\n"
     "\n"
     "\tmutex_lock(&xe->drm.mode_config.fb_lock);\n"
     "\tmutex_lock(&ggtt->lock);\n"
     "\tlist_for_each_entry(fb, &xe->drm.mode_config.fb_list, head) {\n"
     "\t\tstruct drm_gem_object *obj = intel_fb_bo(fb);\n"
     "\t\tstruct xe_bo *bo;\n"
     "\n"
     "\t\tn++;\n"
     "\t\tif (!obj)\n"
     "\t\t\tcontinue;\n"
     "\t\tbo = gem_to_xe_bo(obj);\n"
     "\t\tif (!xe_ggtt_node_allocated(bo->ggtt_node[ggtt->tile->id]))\n"
     "\t\t\tcontinue;\n"
     "\t\txe_ggtt_map_bo(ggtt, bo);\n"
     "\t\tm++;\n"
     "\t}\n"
     "\tmutex_unlock(&ggtt->lock);\n"
     "\tmutex_unlock(&xe->drm.mode_config.fb_lock);\n"
     "\txe_device_l2_flush(xe);\n"
     "\tdrm_info(&xe->drm, \"NullMoth: resume: GGTT rewritten for %d of %d framebuffers\\n\", m, n);\n"
     "}\n"
     "\n"
     "static void __xe_display_pm_resume(struct xe_device *xe, bool runtime)\n{\n", 1),
    ("\tif (!runtime && has_display(xe)) {\n\t\tintel_display_driver_resume(display);\n",
     "\tif (!runtime)\n\t\tnmx_display_restore_fb_ggtt(xe);\n\n"
     "\tif (!runtime && has_display(xe)) {\n\t\tintel_display_driver_resume(display);\n", 1),
])
print("LNL resume GGTT restore applied")
edit("display/xe_display.c", [('#include "xe_ggtt.h"\n', '#include "xe_ggtt.h"\n#include "xe_mmio.h"\n', 1)])
# lnl-0030 (jkbuha): resume diagnostics - each framebuffer's GGTT range, and the plane 1 A surface before/after the
# display state is committed again (which buffer the panel scans after a resume).
edit("display/xe_display.c", [
    ("\t\txe_ggtt_map_bo(ggtt, bo);\n\t\tm++;\n",
     "\t\txe_ggtt_map_bo(ggtt, bo);\n"
     "\t\tdrm_info(&xe->drm, \"NullMoth: resume: fb %d ggtt %#llx+%#llx flags %#x\\n\", fb->base.id,\n"
     "\t\t\t (unsigned long long)bo->ggtt_node[ggtt->tile->id]->base.start, (unsigned long long)bo->size, bo->flags);\n"
     "\t\tm++;\n", 1),
    ("\t\tintel_display_driver_resume(display);\n",
     "\t\tdrm_info(&xe->drm, \"NullMoth: resume: before commit plane1A ctl %#x surf %#x live %#x\\n\",\n"
     "\t\t\t xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x70180)), xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x7019c)),\n"
     "\t\t\t xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x701ac)));\n"
     "\t\tintel_display_driver_resume(display);\n"
     "\t\tdrm_info(&xe->drm, \"NullMoth: resume: after commit plane1A ctl %#x surf %#x live %#x\\n\",\n"
     "\t\t\t xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x70180)), xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x7019c)),\n"
     "\t\t\t xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x701ac)));\n", 1),
])
print("LNL resume display diagnostics applied")
# lnl-0032 (jkbuha): hibernation resume. On an igpu with flat CCS, xe_bo_evict_all moves every TT BO to new system
# pages before suspend (to keep CCS state that lives in stolen memory). Linux users re-fault their mmaps; MeowXE3's
# NMXAccel keeps long-lived kernel mappings (stamp memory, surfaces), so after resume GPU and NMXAccel see different
# copies: GPU work completes, NMXAccel never sees it and stops presenting (white-noise panel). Keep TT BOs in place.
edit("xe_bo_evict.c", [("\t\tif (mem_type == XE_PL_TT && (IS_DGFX(xe) || !xe_device_has_flat_ccs(xe)))\n",
     "\t\tif (mem_type == XE_PL_TT)	/* NullMoth lnl-0032: never move TT BOs (see fork_xe.py) */\n", 1)])
print("LNL keep TT BOs on suspend applied")
# lnl-0035 (jkbuha): backport of seven Lunar Lake (Xe2_LPG 20.04 / Xe2_LPM 20.00) workarounds that Linux 7.3 applies
# on this exact 9350 (sysfs/debugfs readout 2026-11-22) and that 6.14 does not have. Same GuC firmware (70.72.1) as
# Linux, so every GuC KLV below is understood by it. Ported from upstream drivers/gpu/drm/xe (torvalds master):
#   13012615864 TDL_TSL_CHICKEN RES_CHK_SPR_DIS                            (xe_wa.c engine_was, 2025-02/08)
#   16023105232 RING_PSMI_CTL RC_SEMA_IDLE_MSG_DISABLE on every engine      (7c53ff050ba8: no DOP clock gating in a
#               semaphore wait; idle delay below PWRCTX_MAXCNT) + IDLEDLY in the GuC save/restore list (df1cfe24743a)
#   14025941587 RING_IDLEDLY never below 5 us (cc319238e3f6)
#   16028005424 GUC_INTR_CHICKEN DISABLE_SIGNALING_ENGINES (media)
#   14025515070 GuC KLV CLR_CS_INDIRECT_RING_STATE_IF_IDLE_AT_CTX_REG (GuC >= 70.53)
#   16026508708 GuC KLV RESET_BB_STACK_PTR_ON_VF_SWITCH (GuC >= 70.44)
#   14025883347 wait for GuC SRAM save/restore before a GuC-only reset
edit("xe_wa_oob.rules", [("16023588340\tGRAPHICS_VERSION(2001)\n",
    "16023588340\tGRAPHICS_VERSION(2001)\n"
    "16023105232\tGRAPHICS_VERSION_RANGE(2001, 3005)\n\t\tMEDIA_VERSION_RANGE(1301, 3002)\n"
    "16026508708\tGRAPHICS_VERSION_RANGE(1200, 3005)\n\t\tMEDIA_VERSION_RANGE(1300, 3002)\n"
    "14025515070\tGRAPHICS_VERSION(2004)\n\t\tMEDIA_VERSION_RANGE(1301, 3000)\n"
    "14025883347\tMEDIA_VERSION_RANGE(1301, 3500)\n"
    "14025941587\tGRAPHICS_VERSION_RANGE(2001, 3511)\n\t\tMEDIA_VERSION_RANGE(1301, 3503)\n", 1)])
edit("regs/xe_gt_regs.h", [("#define TDL_TSL_CHICKEN\t\t\t\tXE_REG_MCR(0xe4c4, XE_REG_OPTION_MASKED)\n",
    "#define TDL_TSL_CHICKEN\t\t\t\tXE_REG_MCR(0xe4c4, XE_REG_OPTION_MASKED)\n#define   RES_CHK_SPR_DIS\t\t\tREG_BIT(6)\n", 1)])
edit("regs/xe_engine_regs.h", [("#define RING_CONTEXT_CONTROL(base)\t\tXE_REG((base) + 0x244, XE_REG_OPTION_MASKED)\n",
    "#define RING_IDLEDLY(base)\t\t\tXE_REG((base) + 0x23c)\n#define   INHIBIT_SWITCH_UNTIL_PREEMPTED\tREG_BIT(31)\n"
    "#define   IDLE_DELAY\t\t\t\tREG_GENMASK(20, 0)\n\n"
    "#define RING_CONTEXT_CONTROL(base)\t\tXE_REG((base) + 0x244, XE_REG_OPTION_MASKED)\n", 1)])
edit("regs/xe_guc_regs.h", [
    ("#define GUC_HEADER_INFO\t\t\t\tXE_REG(0xc014)\n",
     "#define BOOT_HASH_CHK\t\t\t\tXE_REG(0xc010)\n#define   GUC_BOOT_UKERNEL_VALID\t\tREG_BIT(31)\n\n"
     "#define GUC_HEADER_INFO\t\t\t\tXE_REG(0xc014)\n", 1),
    ("#define GUC_MAX_IDLE_COUNT\t\t\tXE_REG(0xc3e4)\n",
     "#define GUC_SRAM_STATUS\t\t\t\tXE_REG(0xc398)\n#define   GUC_SRAM_HANDLING_MASK\t\tREG_GENMASK(8, 7)\n"
     "#define GUC_MAX_IDLE_COUNT\t\t\tXE_REG(0xc3e4)\n#define   GUC_IDLE_FLOW_DISABLE\t\t\tREG_BIT(31)\n", 1),
    ("#define GUC_SEND_INTERRUPT\t\t\tXE_REG(0xc4c8)\n",
     "#define GUC_INTR_CHICKEN\t\t\tXE_REG(0xc50c)\n#define   DISABLE_SIGNALING_ENGINES\t\tREG_BIT(1)\n\n"
     "#define GUC_SEND_INTERRUPT\t\t\tXE_REG(0xc4c8)\n", 1)])
edit("abi/guc_klvs_abi.h", [("\tGUC_WA_KLV_WAKE_POWER_DOMAINS_FOR_OUTBOUND_MMIO\t\t\t\t\t= 0x900a,\n",
    "\tGUC_WA_KLV_WAKE_POWER_DOMAINS_FOR_OUTBOUND_MMIO\t\t\t\t\t= 0x900a,\n"
    "\tGUC_WA_KLV_RESET_BB_STACK_PTR_ON_VF_SWITCH\t\t\t\t\t= 0x900b,\n"
    "\tGUC_WA_KLV_CLR_CS_INDIRECT_RING_STATE_IF_IDLE_AT_CTX_REG\t\t\t= 0x900e,\n", 1)])
edit("xe_wa.c", [
    ('#include "regs/xe_gt_regs.h"\n', '#include "regs/xe_gt_regs.h"\n#include "regs/xe_guc_regs.h"\n', 1),
    # gt_was, Xe2_LPM section
    ("\t/* Xe2_LPM */\n\n\t{ XE_RTP_NAME(\"14017421178\"),\n",
     "\t/* Xe2_LPM */\n\n"
     "\t{ XE_RTP_NAME(\"16028005424\"),\t/* NullMoth lnl-0035 backport */\n"
     "\t  XE_RTP_RULES(GRAPHICS_VERSION_RANGE(3000, 3005), OR,\n\t\t       MEDIA_VERSION_RANGE(1301, 3500)),\n"
     "\t  XE_RTP_ACTIONS(SET(GUC_INTR_CHICKEN, DISABLE_SIGNALING_ENGINES))\n\t},\n"
     "\t{ XE_RTP_NAME(\"14017421178\"),\n", 1),
    # engine_was, Xe2_LPG section (after 16018712365)
    ("\t{ XE_RTP_NAME(\"16018712365\"),\n\t  XE_RTP_RULES(GRAPHICS_VERSION(2004), FUNC(xe_rtp_match_first_render_or_compute)),\n"
     "\t  XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0_UDW, XE2_ALLOC_DPA_STARVE_FIX_DIS))\n\t},\n",
     "\t{ XE_RTP_NAME(\"16018712365\"),\n\t  XE_RTP_RULES(GRAPHICS_VERSION(2004), FUNC(xe_rtp_match_first_render_or_compute)),\n"
     "\t  XE_RTP_ACTIONS(SET(LSC_CHICKEN_BIT_0_UDW, XE2_ALLOC_DPA_STARVE_FIX_DIS))\n\t},\n"
     "\t{ XE_RTP_NAME(\"13012615864\"),\t/* NullMoth lnl-0035 backport */\n"
     "\t  XE_RTP_RULES(GRAPHICS_VERSION_RANGE(2001, 3005),\n\t\t       FUNC(xe_rtp_match_first_render_or_compute)),\n"
     "\t  XE_RTP_ACTIONS(SET(TDL_TSL_CHICKEN, RES_CHK_SPR_DIS))\n\t},\n"
     "\t{ XE_RTP_NAME(\"16023105232\"),\t/* NullMoth lnl-0035 backport, in sync with xe_wa_oob.rules */\n"
     "\t  XE_RTP_RULES(MEDIA_VERSION_RANGE(1301, 3002), OR,\n\t\t       GRAPHICS_VERSION_RANGE(2001, 3005)),\n"
     "\t  XE_RTP_ACTIONS(SET(RING_PSMI_CTL(0), RC_SEMA_IDLE_MSG_DISABLE,\n\t\t\t     XE_RTP_ACTION_FLAG(ENGINE_BASE)))\n\t},\n", 1),
])
edit("xe_guc_ads.c", [
    ("\tif (XE_WA(gt, 14022293748) || XE_WA(gt, 22019794406))\n"
     "\t\tguc_waklv_enable_simple(ads,\n\t\t\t\t\tGUC_WORKAROUND_KLV_ID_BACK_TO_BACK_RCS_ENGINE_RESET,\n\t\t\t\t\t&offset, &remain);\n",
     "\tif (XE_WA(gt, 14022293748) || XE_WA(gt, 22019794406))\n"
     "\t\tguc_waklv_enable_simple(ads,\n\t\t\t\t\tGUC_WORKAROUND_KLV_ID_BACK_TO_BACK_RCS_ENGINE_RESET,\n\t\t\t\t\t&offset, &remain);\n"
     "\t/* NullMoth lnl-0035: backports of upstream GuC workaround KLVs */\n"
     "\tif (GUC_FIRMWARE_VER(&gt->uc.guc) >= MAKE_GUC_VER(70, 44, 0) && XE_WA(gt, 16026508708))\n"
     "\t\tguc_waklv_enable_simple(ads, GUC_WA_KLV_RESET_BB_STACK_PTR_ON_VF_SWITCH, &offset, &remain);\n"
     "\tif (XE_WA(gt, 14025515070) && GUC_FIRMWARE_VER(&gt->uc.guc) >= MAKE_GUC_VER(70, 53, 0))\n"
     "\t\tguc_waklv_enable_simple(ads, GUC_WA_KLV_CLR_CS_INDIRECT_RING_STATE_IF_IDLE_AT_CTX_REG, &offset, &remain);\n", 1),
    ("\t\t{ .reg = RING_IMR(hwe->mmio_base),\t\t\t},\n",
     "\t\t{ .reg = RING_IMR(hwe->mmio_base),\t\t\t},\n"
     "\t\t{ .reg = RING_IDLEDLY(hwe->mmio_base),\t/* NullMoth lnl-0035: restored by GuC after engine reset */\n"
     "\t\t  .skip = !(XE_WA(hwe->gt, 16023105232) || XE_WA(hwe->gt, 14025941587)) },\n", 1),
])
edit("xe_guc.c", [("int xe_guc_reset(struct xe_guc *guc)\n{\n",
    "/*\n * NullMoth lnl-0035 backport of Wa_14025883347: prevent GuC firmware DMA failures during a GuC-only reset by\n"
    " * letting SRAM save/restore finish first.\n */\n"
    "static void nmx_guc_prevent_fw_dma_failure_on_reset(struct xe_guc *guc)\n{\n"
    "\tstruct xe_gt *gt = guc_to_gt(guc);\n\tu32 boot_hash_chk, guc_status, sram_status;\n\tint ret;\n\n"
    "\tguc_status = xe_mmio_read32(&gt->mmio, GUC_STATUS);\n\tif (guc_status & GS_MIA_IN_RESET)\n\t\treturn;\n"
    "\tboot_hash_chk = xe_mmio_read32(&gt->mmio, BOOT_HASH_CHK);\n\tif (!(boot_hash_chk & GUC_BOOT_UKERNEL_VALID))\n\t\treturn;\n"
    "\t/* disable idle flow during reset (the GuC reset re-enables it) */\n"
    "\txe_mmio_rmw32(&gt->mmio, GUC_MAX_IDLE_COUNT, 0, GUC_IDLE_FLOW_DISABLE);\n"
    "\tret = xe_mmio_wait32(&gt->mmio, GUC_STATUS, GS_UKERNEL_MASK,\n\t\t\t     FIELD_PREP(GS_UKERNEL_MASK, XE_GUC_LOAD_STATUS_READY),\n"
    "\t\t\t     100000, &guc_status, false);\n"
    "\tif (ret)\n\t\txe_gt_warn(gt, \"GuC not ready after disabling idle flow (GUC_STATUS: 0x%x)\\n\", guc_status);\n"
    "\tret = xe_mmio_wait32(&gt->mmio, GUC_SRAM_STATUS, GUC_SRAM_HANDLING_MASK, 0, 5000, &sram_status, false);\n"
    "\tif (ret)\n\t\txe_gt_warn(gt, \"SRAM handling not complete (GUC_SRAM_STATUS: 0x%x)\\n\", sram_status);\n}\n\n"
    "int xe_guc_reset(struct xe_guc *guc)\n{\n", 1),
    ("\tif (IS_SRIOV_VF(gt_to_xe(gt)))\n\t\treturn xe_gt_sriov_vf_bootstrap(gt);\n\n\txe_mmio_write32(mmio, GDRST, GRDOM_GUC);\n",
     "\tif (IS_SRIOV_VF(gt_to_xe(gt)))\n\t\treturn xe_gt_sriov_vf_bootstrap(gt);\n\n"
     "\tif (XE_WA(gt, 14025883347))\n\t\tnmx_guc_prevent_fw_dma_failure_on_reset(guc);\n\n"
     "\txe_mmio_write32(mmio, GDRST, GRDOM_GUC);\n", 1),
])
# Wa_16023105232 / Wa_14025941587: idle delay at least 5 us and below the idle wait time (PWRCTX_MAXCNT), checked on
# each engine after its register state is applied (upstream adjust_idledly; 6.14 has no gt->info.timestamp_base,
# so it is derived here from RPM_CONFIG0's crystal clock the way upstream xe_gt_clock.c does).
edit("xe_hw_engine.c", [('#include "regs/xe_engine_regs.h"\n', '#include <generated/xe_wa_oob.h>\n\n#include "regs/xe_engine_regs.h"\n', 1), ("static int hw_engine_init(struct xe_gt *gt, struct xe_hw_engine *hwe,\n\t\t\t  enum xe_hw_engine_id id)\n{\n",
    "static u32 nmx_timestamp_base(struct xe_gt *gt)\n{\n"
    "\tswitch (REG_FIELD_GET(RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_MASK, xe_mmio_read32(&gt->mmio, RPM_CONFIG0))) {\n"
    "\tcase RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_24_MHZ: return 83333;\n"
    "\tcase RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_19_2_MHZ: return 52083;\n"
    "\tcase RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_38_4_MHZ: return 52083;\n"
    "\tcase RPM_CONFIG0_CRYSTAL_CLOCK_FREQ_25_MHZ: return 80000;\n"
    "\tdefault: return 0;\n\t}\n}\n\n"
    "/* NullMoth lnl-0035: port of upstream adjust_idledly (Wa_16023105232, Wa_14025941587) */\n"
    "static void nmx_adjust_idledly(struct xe_hw_engine *hwe)\n{\n"
    "\tstruct xe_gt *gt = hwe->gt;\n"
    "\tu32 units_ps = 8 * nmx_timestamp_base(gt), maxcnt_units_ns = 640;\n"
    "\tu32 val, idledly, idledly_hw, maxcnt, idl_ticks;\n\tbool applied = false, clamped = false;\n\n"
    "\tif (!(XE_WA(gt, 16023105232) || XE_WA(gt, 14025941587)) || !units_ps)\n\t\treturn;\n"
    "\tval = xe_mmio_read32(&gt->mmio, RING_IDLEDLY(hwe->mmio_base));\n"
    "\tmaxcnt = REG_FIELD_GET(IDLE_WAIT_TIME, xe_mmio_read32(&gt->mmio, RING_PWRCTX_MAXCNT(hwe->mmio_base))) * maxcnt_units_ns;\n"
    "\tidledly = (u32)(((u64)REG_FIELD_GET(IDLE_DELAY, val) * units_ps + 500) / 1000);\n\tidledly_hw = idledly;\n"
    "\tif (XE_WA(gt, 14025941587) && idledly < 5000) {\n\t\tidledly = 5000;\n\t\tapplied = true;\n\t}\n"
    "\tif (XE_WA(gt, 16023105232)) {\n"
    "\t\tif (val & INHIBIT_SWITCH_UNTIL_PREEMPTED) {\n\t\t\tval &= ~INHIBIT_SWITCH_UNTIL_PREEMPTED;\n\t\t\tapplied = true;\n\t\t}\n"
    "\t\tif (idledly >= maxcnt) {\n\t\t\tidledly = maxcnt ? maxcnt - 1 : 0;\n\t\t\tclamped = applied = true;\n\t\t}\n\t}\n"
    "\tif (!applied) {\n"
    "\t\txe_gt_info(gt, \"NullMoth: %s idledly %u ns (maxcnt %u ns) already compliant\\n\", hwe->name, idledly_hw, maxcnt);\n"
    "\t\treturn;\n\t}\n"
    "\tidl_ticks = clamped ? (u32)(((u64)idledly * 1000) / units_ps) : (u32)(((u64)idledly * 1000 + units_ps - 1) / units_ps);\n"
    "\tif (!clamped && XE_WA(gt, 16023105232) && (u64)idl_ticks * units_ps >= (u64)maxcnt * 1000) {\n"
    "\t\tidledly = maxcnt ? maxcnt - 1 : 0;\n\t\tidl_ticks = (u32)(((u64)idledly * 1000) / units_ps);\n\t}\n"
    "\tval &= ~IDLE_DELAY;\n\tval |= REG_FIELD_PREP(IDLE_DELAY, idl_ticks);\n"
    "\txe_mmio_write32(&gt->mmio, RING_IDLEDLY(hwe->mmio_base), val);\n"
    "\txe_gt_info(gt, \"NullMoth: %s idledly %u -> %u ns (maxcnt %u ns, %u ticks)\\n\", hwe->name, idledly_hw, idledly, maxcnt, idl_ticks);\n}\n\n"
    "static int hw_engine_init(struct xe_gt *gt, struct xe_hw_engine *hwe,\n\t\t\t  enum xe_hw_engine_id id)\n{\n", 1),
    ("\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n\n\thwe->hwsp = xe_managed_bo_create_pin_map(",
     "\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n\tnmx_adjust_idledly(hwe);\t/* NullMoth lnl-0035 */\n\n\thwe->hwsp = xe_managed_bo_create_pin_map(", 1),
])
print("LNL upstream workaround backport (lnl-0035) applied")

# lnl-0040: per-CPU in-flight MMIO breadcrumbs (bsdcompat/src/nmx_task.c). Freezes 2026-11-21/22: one delayed thread
# call (the GT heartbeat) stops firing 8-17 s before the whole machine stops while others keep running = one CPU
# presumably stuck, most likely on a GPU register access that never completes. Every xe register access records
# (cpu, register, start, caller) for the event-log writer, which reports any access in flight for over 1 ms.
_mm_decl = ("u8 xe_mmio_read8(struct xe_mmio *mmio, struct xe_reg reg)\n{",
            "unsigned int nmx_mmio_begin(u32 addr, int kind, void *caller);\t/* NullMoth lnl-0040 */\n"
            "void nmx_mmio_end(unsigned int token);\n\n"
            "u8 xe_mmio_read8(struct xe_mmio *mmio, struct xe_reg reg)\n{", 1)
edit("xe_mmio.c", [
    _mm_decl,
    ("\tval = readb(mmio->regs + addr);\n",
     "\t{ unsigned int t_ = nmx_mmio_begin(addr, 1, __builtin_return_address(0));\n"
     "\tval = readb(mmio->regs + addr);\n\tnmx_mmio_end(t_); }\n", 1),
    ("\tval = readw(mmio->regs + addr);\n",
     "\t{ unsigned int t_ = nmx_mmio_begin(addr, 2, __builtin_return_address(0));\n"
     "\tval = readw(mmio->regs + addr);\n\tnmx_mmio_end(t_); }\n", 1),
    ("\telse\n\t\twritel(val, mmio->regs + addr);\n}\n",
     "\telse {\n\t\tunsigned int t_ = nmx_mmio_begin(addr, 3, __builtin_return_address(0));\n"
     "\t\twritel(val, mmio->regs + addr);\n\t\tnmx_mmio_end(t_);\n\t}\n}\n", 1),
    ("\telse\n\t\tval = readl(mmio->regs + addr);\n",
     "\telse {\n\t\tunsigned int t_ = nmx_mmio_begin(addr, 0, __builtin_return_address(0));\n"
     "\t\tval = readl(mmio->regs + addr);\n\t\tnmx_mmio_end(t_);\n\t}\n", 1),
])
print("per-CPU MMIO breadcrumbs (lnl-0040) applied")

# lnl-0041: deferred LRC free + late-write check, GuC deregister bookkeeping. Freezes 2026-11-22 23:26 and
# 2026-11-23 08:34 both end right after a client's VM page tables (F 0x31c2) and then a 36 KB GGTT|GGTT_INVALIDATE BO
# (an exec-queue LRC) are freed. An LRC freed while the GuC/hardware can still save context state into it would
# corrupt reused memory. Each destroyed LRC is kept alive (pinned, GGTT-mapped, VM referenced) for 60 s with a copy
# of its contents; at the real free the contents are compared: any change is a late write (counted, offset logged).
_lrc_defer = r'''
/* NullMoth lnl-0041 (fork_xe.py): see there */
unsigned int nmx_dereg_sent, nmx_dereg_done, nmx_fini_registered;
struct nmx_lrc_defer {
	struct list_head link;
	struct xe_lrc *lrc;
	struct xe_vm *vm;
	void *copy;
	size_t size;
	unsigned long when;
};
static LIST_HEAD(nmx_lrc_list);
static DEFINE_SPINLOCK(nmx_lrc_lock);
static unsigned int nmx_lrc_n, nmx_lrc_deferred, nmx_lrc_late, nmx_lrc_ovf, nmx_lrc_checked;
static unsigned int nmx_lrc_late_size, nmx_lrc_late_off, nmx_lrc_late_ms, nmx_lrc_late_nq;
static void nmx_lrc_reap(struct work_struct *w);
static DECLARE_DELAYED_WORK(nmx_lrc_work, nmx_lrc_reap);
#define NMX_LRC_HOLD (60 * HZ)
#define NMX_LRC_MAX 2048

static const u64 *nmx_lrc_vaddr(struct xe_lrc *lrc)
{
	if (iosys_map_is_null(&lrc->bo->vmap) || lrc->bo->vmap.is_iomem)
		return NULL;
	return lrc->bo->vmap.vaddr;
}

static void nmx_lrc_release(struct nmx_lrc_defer *d)
{
	const u64 *now = nmx_lrc_vaddr(d->lrc);
	if (now && d->copy) {
		const u64 *old = d->copy;
		size_t n = d->size / 8, first = n, nq = 0;
		for (size_t i = 0; i < n; i++)
			if (READ_ONCE(now[i]) != old[i]) {
				if (first == n)
					first = i;
				nq++;
			}
		nmx_lrc_checked++;
		if (nq) {
			nmx_lrc_late++;
			nmx_lrc_late_size = (unsigned int)d->size;
			nmx_lrc_late_off = (unsigned int)(first * 8);
			nmx_lrc_late_ms = jiffies_to_msecs(jiffies - d->when);
			nmx_lrc_late_nq = (unsigned int)nq;
			printk("NullMoth: LRC late write: size 0x%zx, %zu qwords changed, first at 0x%zx, ggtt 0x%llx\n",
			       d->size, nq, first * 8, (unsigned long long)xe_bo_ggtt_addr(d->lrc->bo));
		}
	}
	xe_lrc_finish(d->lrc);
	kfree(d->lrc);
	if (d->vm)
		xe_vm_put(d->vm);
	kfree(d->copy);
	kfree(d);
}

static void nmx_lrc_reap(struct work_struct *w)
{
	LIST_HEAD(ripe);
	struct nmx_lrc_defer *d, *t;
	bool more;
	spin_lock(&nmx_lrc_lock);
	list_for_each_entry_safe(d, t, &nmx_lrc_list, link)
		if (time_after_eq(jiffies, d->when + NMX_LRC_HOLD)) {
			list_move_tail(&d->link, &ripe);
			nmx_lrc_n--;
		}
	more = !list_empty(&nmx_lrc_list);
	spin_unlock(&nmx_lrc_lock);
	list_for_each_entry_safe(d, t, &ripe, link) {
		list_del(&d->link);
		nmx_lrc_release(d);
	}
	if (more)
		schedule_delayed_work(&nmx_lrc_work, 5 * HZ);
}

/* true: the LRC now waits NMX_LRC_HOLD before xe_lrc_finish */
static bool nmx_lrc_defer(struct xe_lrc *lrc)
{
	struct nmx_lrc_defer *d;
	const u64 *v = nmx_lrc_vaddr(lrc);
	if (nmx_lrc_n >= NMX_LRC_MAX) {
		nmx_lrc_ovf++;
		return false;
	}
	d = kzalloc(sizeof(*d), GFP_NOWAIT);
	if (!d)
		return false;
	d->lrc = lrc;
	d->size = lrc->bo->size;
	d->when = jiffies;
	if (v) {
		d->copy = kmalloc(d->size, GFP_NOWAIT);
		if (d->copy)
			memcpy(d->copy, v, d->size);
	}
	if (lrc->bo->vm)
		d->vm = xe_vm_get(lrc->bo->vm);
	spin_lock(&nmx_lrc_lock);
	list_add_tail(&d->link, &nmx_lrc_list);
	nmx_lrc_n++;
	nmx_lrc_deferred++;
	spin_unlock(&nmx_lrc_lock);
	schedule_delayed_work(&nmx_lrc_work, 5 * HZ);
	return true;
}

/* event-log header: " lrc=<held>/<deferred>/<checked>/<late>/<overflow> dg=<dereg sent>/<done>/<fini while registered>" */
int nmx_lrc_state(char *buf, unsigned int len)
{
	int n = snprintf(buf, len, " lrc=%u/%u/%u/%u/%u dg=%u/%u/%u", nmx_lrc_n, nmx_lrc_deferred, nmx_lrc_checked,
			 nmx_lrc_late, nmx_lrc_ovf, nmx_dereg_sent, nmx_dereg_done, nmx_fini_registered);
	if (nmx_lrc_late && n > 0 && (unsigned int)n < len)
		n += snprintf(buf + n, len - n, " LATE=%x/%x/%ums/%u", nmx_lrc_late_size, nmx_lrc_late_off,
			      nmx_lrc_late_ms, nmx_lrc_late_nq);
	return n;
}

void xe_lrc_destroy(struct kref *ref)
{
	struct xe_lrc *lrc = container_of(ref, struct xe_lrc, refcount);

	if (nmx_lrc_defer(lrc))
		return;
	xe_lrc_finish(lrc);
	kfree(lrc);
}
'''
edit("xe_lrc.c", [
    ('#include <linux/ascii85.h>\n', '#include <linux/ascii85.h>\n#include <linux/workqueue.h>\n#include <linux/slab.h>\n#include <linux/spinlock.h>\n#include <linux/jiffies.h>\n\nint nmx_lrc_state(char *buf, unsigned int len);\t/* NullMoth lnl-0041 */\nextern int (*nmx_lrc_state_hook)(char *buf, unsigned int len);\n', 1),
    ('\tkref_init(&lrc->refcount);\n\tlrc->flags = 0;\n',
     '\tkref_init(&lrc->refcount);\n\tlrc->flags = 0;\n\tnmx_lrc_state_hook = nmx_lrc_state;\t/* NullMoth lnl-0041 */\n', 1),
    ('void xe_lrc_destroy(struct kref *ref)\n{\n\tstruct xe_lrc *lrc = container_of(ref, struct xe_lrc, refcount);\n\n\txe_lrc_finish(lrc);\n\tkfree(lrc);\n}\n', _lrc_defer, 1),
])
edit("xe_guc_submit.c", [
    ('static void __guc_exec_queue_fini_async(struct work_struct *w)\n{\n',
     'extern unsigned int nmx_dereg_sent, nmx_dereg_done, nmx_fini_registered;\t/* NullMoth lnl-0041, xe_lrc.c */\n\n'
     'static void __guc_exec_queue_fini_async(struct work_struct *w)\n{\n', 1),
    ('\ttrace_xe_exec_queue_deregister(q);\n\n\txe_guc_ct_send_g2h_handler(&guc->ct, action, ARRAY_SIZE(action));\n',
     '\ttrace_xe_exec_queue_deregister(q);\n\tnmx_dereg_sent++;\n\n\txe_guc_ct_send_g2h_handler(&guc->ct, action, ARRAY_SIZE(action));\n', 1),
    ('\ttrace_xe_exec_queue_deregister_done(q);\n\n\tclear_exec_queue_registered(q);\n',
     '\ttrace_xe_exec_queue_deregister_done(q);\n\tnmx_dereg_done++;\n\n\tclear_exec_queue_registered(q);\n', 1),
    ('\tkfree(ge);\n\txe_exec_queue_fini(q);\n',
     '\tkfree(ge);\n\tif (exec_queue_registered(q))\n\t\tnmx_fini_registered++;\n\txe_exec_queue_fini(q);\n', 1),
])
print("deferred LRC free + deregister bookkeeping (lnl-0041) applied")

# lnl-0042: continuous GPU page-table scan. CachyOS (same xe) never freezes on the 9350; every CPU-side probe was
# clean at each freeze while the GPU ran normally to the end. The PTE check (lnl-0020) sees addresses only when they
# are written; a page freed while a live page table still points at it (stale mapping) is reused by xnu and a later
# GPU access corrupts it. Every live PT BO is listed; the event-log writer scans 32 of them per 250 ms slot and
# classifies every present entry with nmx_pa_state (bsdcompat nmx_page.c): FREE / unknown / unpinned fictitious.
edit("xe_pt_types.h", [("\tbool rebind;\n\tbool is_compact;\n", "\tbool rebind;\n\tbool is_compact;\n\tvoid *nmx_scan;\t/* NullMoth lnl-0042 */\n", 1)])
_pts = r'''
/* NullMoth lnl-0042 (fork_xe.py): see there */
struct nmx_pts {
	struct list_head link;
	struct xe_bo *bo;
	unsigned int level;
};
static LIST_HEAD(nmx_pts_list);
static DEFINE_SPINLOCK(nmx_pts_lock);
static struct nmx_pts *nmx_pts_cur;
static unsigned int nmx_pts_live;
static u64 nmx_pts_entries, nmx_pts_passes_pt, nmx_pts_bad[5];
static u64 nmx_pts_bad_pa, nmx_pts_bad_e;
static u32 nmx_pts_bad_why, nmx_pts_bad_idx, nmx_pts_bad_lvl;
static u64 nmx_pts_h2m, nmx_pts_h64, nmx_pts_h1g, nmx_pts_hbad, nmx_pts_hnull;	/* lnl-0046 */
static u32 nmx_pts_hbad_k;
int nmx_pa_state(u64 pa);
int nmx_ptscan(char *buf, unsigned int len);
extern int (*nmx_ptscan_hook)(char *buf, unsigned int len);

static void nmx_pts_add(struct xe_pt *pt)
{
	struct nmx_pts *w = kmalloc(sizeof(*w), GFP_KERNEL);

	if (!w)
		return;
	w->bo = pt->bo;
	w->level = pt->level;
	spin_lock(&nmx_pts_lock);
	list_add_tail(&w->link, &nmx_pts_list);
	nmx_pts_live++;
	spin_unlock(&nmx_pts_lock);
	pt->nmx_scan = w;
	nmx_ptscan_hook = nmx_ptscan;
}

static void nmx_pts_del(struct xe_pt *pt)
{
	struct nmx_pts *w = pt->nmx_scan;

	if (!w)
		return;
	spin_lock(&nmx_pts_lock);
	if (nmx_pts_cur == w)
		nmx_pts_cur = list_is_last(&w->link, &nmx_pts_list) ? NULL : list_next_entry(w, link);
	list_del(&w->link);
	nmx_pts_live--;
	spin_unlock(&nmx_pts_lock);
	pt->nmx_scan = NULL;
	kfree(w);
}

/* event-log writer, every 250 ms: scan up to 32 live page tables, then report
   " pts=<live>/<entries checked>/F<free>/U<unknown>/P<unpinned>" (+ " PTBAD=<pa>/<why>/<index>/<level>/<entry>") */
int nmx_ptscan(char *buf, unsigned int len)
{
	int out;

	/*
	 * No references (v1 took one and panicked; a PT BO shares its VM's resv and holds no VM reference, so even a
	 * correct last put from here could outlive the VM). Each PT is read while nmx_pts_lock is held; xe_pt_destroy
	 * unlists it under the same lock before unpinning/putting the BO, so it cannot go away mid-read.
	 */
	for (unsigned int k = 0; k < 16; k++) {
		struct nmx_pts *w;
		const u64 *e = NULL;

		spin_lock(&nmx_pts_lock);
		if (list_empty(&nmx_pts_list)) {
			spin_unlock(&nmx_pts_lock);
			break;
		}
		if (!nmx_pts_cur)
			nmx_pts_cur = list_first_entry(&nmx_pts_list, struct nmx_pts, link);
		w = nmx_pts_cur;
		nmx_pts_cur = list_is_last(&w->link, &nmx_pts_list) ? NULL : list_next_entry(w, link);
		if (!iosys_map_is_null(&w->bo->vmap) && !w->bo->vmap.is_iomem)
			e = w->bo->vmap.vaddr;
		{	/* lnl-0048 */
			unsigned int nfree_ = 0, fidx_ = 0;
			u64 fraw_ = 0;
			for (unsigned int j = 0; e && j < XE_PDES; j++) {
				u64 v = READ_ONCE(e[j]);
				if ((v & XE_PAGE_PRESENT) && !(v & XE_PTE_NULL) && nmx_pa_state(v) == 2) {
					if (!nfree_) {
						fidx_ = j;
						fraw_ = v;
					}
					nfree_++;
				}
			}
			for (unsigned int k = 0; k < nmx_sm_n; k++)
				if (nmx_sm[k].pt == w->bo && !nmx_sm[k].ended) {
					if (nfree_)
						nmx_sm[k].scans++;
					else {
						nmx_sm[k].ended = 1;
						printk("NullMoth: stale mapping %u ended after %u scans (pt %p)\n", k, nmx_sm[k].scans, w->bo);
					}
					nfree_ = 0;	/* already tracked */
				}
			if (nfree_ && nmx_sm_n < 8) {
				struct nmx_sm *s = &nmx_sm[nmx_sm_n];
				s->pt = w->bo;
				s->vm = w->bo->vm;
				s->level = w->level;
				s->idx = fidx_;
				s->nfree = nfree_;
				s->raw = fraw_;
				s->pa = fraw_ & 0x0000fffffffff000ULL;
				s->scans = 1;
				s->ended = 0;
				s->first_ms = ktime_to_ms(ktime_get());
				if (!nmx_pa_free_info(s->pa, &s->age_us, &s->ra0, &s->ra1))
					s->age_us = s->ra0 = s->ra1 = 0;
				printk("NullMoth: stale mapping %u: pt %p vm %p level %u first idx %u, %u free PTEs, raw 0x%llx, "
				       "page freed %llu us ago by 0x%llx <- 0x%llx (pa_state ref 0x%llx)\n", nmx_sm_n, s->pt, s->vm,
				       s->level, s->idx, s->nfree, (unsigned long long)s->raw, (unsigned long long)s->age_us,
				       (unsigned long long)s->ra0, (unsigned long long)s->ra1,
				       (unsigned long long)(uintptr_t)nmx_pa_state);
				nmx_sm_n++;
			}
		}
		for (unsigned int j = 0; e && j < XE_PDES; j++) {
			u64 v = READ_ONCE(e[j]);
			int why;

			if (!(v & XE_PAGE_PRESENT))
				continue;
			nmx_pts_entries++;
			why = nmx_pa_state(v);
			{
				/* lnl-0046: a 2 MB (level 1, PS) or 64 KB (level 0, PS64) entry maps a whole physical range;
				   every page of it must be ours, not just the first */
				unsigned int span = 0;
				if (v & XE_PTE_NULL) {
					nmx_pts_hnull++;	/* sparse/NULL mapping: no backing by design, not checked */
				} else if (w->level == 1 && (v & XE_PDE_PS_2M)) {
					span = 512;
					nmx_pts_h2m++;
				} else if (w->level == 0 && (v & XE_PTE_PS64)) {
					span = 16;
					nmx_pts_h64++;
				} else if (w->level == 2 && (v & XE_PDPE_PS_1G)) {
					nmx_pts_h1g++;
				}
				for (unsigned int k = 1; k < span && why < 2; k++) {
					int w2 = nmx_pa_state((v & 0x0000fffffffff000ULL) + (u64)k * 4096);
					if (w2 >= 2) {
						why = w2;
						nmx_pts_hbad++;
						nmx_pts_hbad_k = k;
					}
				}
			}
			if (why >= 2) {
				nmx_pts_bad[why]++;
				nmx_pts_bad_pa = v & 0x0000fffffffff000ULL;
				nmx_pts_bad_e = v;
				nmx_pts_bad_why = why;
				nmx_pts_bad_idx = j;
				nmx_pts_bad_lvl = w->level;
			}
		}
		if (e)
			nmx_pts_passes_pt++;
		spin_unlock(&nmx_pts_lock);
	}
	out = snprintf(buf, len, " pts=%u/%llu/F%llu/U%llu/P%llu", nmx_pts_live,
		       (unsigned long long)nmx_pts_entries, (unsigned long long)nmx_pts_bad[2],
		       (unsigned long long)nmx_pts_bad[3], (unsigned long long)nmx_pts_bad[4]);
	if (out > 0 && (unsigned int)out < len)
		out += snprintf(buf + out, len - out, " hp=%llu/%llu/%llu/B%llu/N%llu", (unsigned long long)nmx_pts_h2m,
				(unsigned long long)nmx_pts_h64, (unsigned long long)nmx_pts_h1g,
				(unsigned long long)nmx_pts_hbad, (unsigned long long)nmx_pts_hnull);
	if (nmx_pts_hbad && out > 0 && (unsigned int)out < len)
		out += snprintf(buf + out, len - out, " HBAD@%u", nmx_pts_hbad_k);
	if (nmx_sm_n && out > 0 && (unsigned int)out < len)	/* lnl-0048 */
		out += snprintf(buf + out, len - out, " SM=%u:%u/%u/%lluus/%u%s", nmx_sm_n, nmx_sm[0].level,
				nmx_sm[0].nfree, (unsigned long long)nmx_sm[0].age_us, nmx_sm[0].scans,
				nmx_sm[nmx_sm_n - 1].ended ? "e" : "");
	if (out > 0 && (unsigned int)out < len)	/* lnl-0047 */
		out += snprintf(buf + out, len - out, " ccs=%llx/%llu", (unsigned long long)nmx_ccs_base,
				(unsigned long long)nmx_pts_inccs);
	if (nmx_pts_inccs && out > 0 && (unsigned int)out < len)
		out += snprintf(buf + out, len - out, " INCCS=%llx", (unsigned long long)nmx_pts_inccs_pa);
	if (nmx_pts_bad_why && out > 0 && (unsigned int)out < len)
		out += snprintf(buf + out, len - out, " PTBAD=%llx/%u/%u/%u/%llx",
				(unsigned long long)nmx_pts_bad_pa, nmx_pts_bad_why, nmx_pts_bad_idx,
				nmx_pts_bad_lvl, (unsigned long long)nmx_pts_bad_e);
	return out;
}

struct xe_pt *xe_pt_create(struct xe_vm *vm, struct xe_tile *tile,
'''
edit("xe_pt.c", [
    ("struct xe_pt *xe_pt_create(struct xe_vm *vm, struct xe_tile *tile,\n", _pts, 1),
    ("\tpt->bo = bo;\n\tpt->base.children = level ? as_xe_pt_dir(pt)->children : NULL;\n",
     "\tpt->bo = bo;\n\tnmx_pts_add(pt);\t/* NullMoth lnl-0042 */\n\tpt->base.children = level ? as_xe_pt_dir(pt)->children : NULL;\n", 1),
    ("\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n\txe_bo_unpin(pt->bo);\n",
     "\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n\tnmx_pts_del(pt);\t/* NullMoth lnl-0042 */\n\txe_bo_unpin(pt->bo);\n", 1),
])
print("GPU page-table scanner (lnl-0042) applied")

# lnl-0045: GPU TLB invalidation accounting. Every 9350 freeze ends inside a ~60/s cycle that unmaps a 2 MB BO,
# frees its page table, maps a new 2 MB BO at the SAME GPU VA (0xeffeff400000) and submits to the copy engine.
# A missing or late TLB invalidation would let the BCS write through the old translation. Count, per GT: sends,
# sends that failed (whose fence is signalled immediately, i.e. the unmap proceeds with no invalidation), G2H
# done messages, timeouts, the max send->done latency and the number in flight; and the pid behind each VM bind.
_tlb = r'''
/* NullMoth lnl-0045 (fork_xe.py): see there */
static unsigned int nmx_tlb_sent[2], nmx_tlb_fail[2], nmx_tlb_done[2], nmx_tlb_tmo[2], nmx_tlb_inflight[2];
static s64 nmx_tlb_max_us[2];
int nmx_tlb_state(char *buf, unsigned int len);
extern int (*nmx_tlb_state_hook)(char *buf, unsigned int len);
int nmx_tlb_state(char *buf, unsigned int len)
{
	extern int nmx_last_bind_pid;
	return snprintf(buf, len, " tlb=%u/%u/%u/%u/%u/%lld:%u/%u/%u/%u/%u/%lld bp=%d",
			nmx_tlb_sent[0], nmx_tlb_fail[0], nmx_tlb_done[0], nmx_tlb_tmo[0], nmx_tlb_inflight[0],
			(long long)nmx_tlb_max_us[0], nmx_tlb_sent[1], nmx_tlb_fail[1], nmx_tlb_done[1], nmx_tlb_tmo[1],
			nmx_tlb_inflight[1], (long long)nmx_tlb_max_us[1], nmx_last_bind_pid);
}

static void
__invalidation_fence_signal(struct xe_device *xe, struct xe_gt_tlb_invalidation_fence *fence)
'''
edit("xe_gt_tlb_invalidation.c", [
    ("static void\n__invalidation_fence_signal(struct xe_device *xe, struct xe_gt_tlb_invalidation_fence *fence)\n", _tlb, 1),
    # send: count success / failure (a failed send signals the fence at once: no invalidation happened)
    ("\tif (!ret) {\n\t\tspin_lock_irq(&gt->tlb_invalidation.pending_lock);\n",
     "\tnmx_tlb_state_hook = nmx_tlb_state;\n\tif (ret)\n\t\tnmx_tlb_fail[gt->info.id & 1]++;\n"
     "\telse\n\t\tnmx_tlb_sent[gt->info.id & 1]++;\n"
     "\tif (!ret) {\n\t\tspin_lock_irq(&gt->tlb_invalidation.pending_lock);\n", 1),
    ("\t\t\tfence->invalidation_time = ktime_get();\n\t\t\tlist_add_tail(&fence->link,\n",
     "\t\t\tfence->invalidation_time = ktime_get();\n\t\t\tnmx_tlb_inflight[gt->info.id & 1]++;\n\t\t\tlist_add_tail(&fence->link,\n", 1),
    # done: count messages, completed fences and their latency
    ("\tWRITE_ONCE(gt->tlb_invalidation.seqno_recv, msg[0]);\n",
     "\tWRITE_ONCE(gt->tlb_invalidation.seqno_recv, msg[0]);\n\tnmx_tlb_done[gt->info.id & 1]++;\n", 1),
    ("\t\tif (!tlb_invalidation_seqno_past(gt, fence->seqno))\n\t\t\tbreak;\n\n\t\tinvalidation_fence_signal(xe, fence);\n",
     "\t\tif (!tlb_invalidation_seqno_past(gt, fence->seqno))\n\t\t\tbreak;\n\n"
     "\t\t{ s64 us_ = ktime_us_delta(ktime_get(), fence->invalidation_time);\n"
     "\t\t  if (us_ > nmx_tlb_max_us[gt->info.id & 1])\n\t\t\tnmx_tlb_max_us[gt->info.id & 1] = us_;\n"
     "\t\t  if (nmx_tlb_inflight[gt->info.id & 1])\n\t\t\tnmx_tlb_inflight[gt->info.id & 1]--; }\n"
     "\t\tinvalidation_fence_signal(xe, fence);\n", 1),
    ("\t\tfence->base.error = -ETIME;\n\t\tinvalidation_fence_signal(xe, fence);\n",
     "\t\tfence->base.error = -ETIME;\n\t\tnmx_tlb_tmo[gt->info.id & 1]++;\n"
     "\t\tif (nmx_tlb_inflight[gt->info.id & 1])\n\t\t\tnmx_tlb_inflight[gt->info.id & 1]--;\n"
     "\t\tinvalidation_fence_signal(xe, fence);\n", 1),
])
edit("xe_vm.c", [
    ("\t\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('B', (op & 0xff) | ((flags & 0xff) << 8) | (obj << 16), addr, range); }\n",
     "\t\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('B', (op & 0xff) | ((flags & 0xff) << 8) | (obj << 16), addr, range); }\n"
     "\t\t{ extern int proc_selfpid(void); extern int nmx_last_bind_pid; nmx_last_bind_pid = proc_selfpid(); }\t/* NullMoth lnl-0045 */\n", 1),
])
print("TLB invalidation accounting (lnl-0045) applied")

# lnl-0047: where is the Xe2 flat-CCS carve-out? Each frame WindowServer's new 2 MB BO gets an xe_migrate_clear
# (CCS_DATA only) on the BCS, which writes compression metadata into the firmware's flat-CCS area. If xnu uses
# any of that area as ordinary RAM, every clear corrupts it. Log the registers once at probe, and count GPU PTEs
# that point into [ccs_base, ccs_base + 256 MB) in the PT scanner.
edit("xe_device.c", [
    ("\treg = xe_gt_mcr_unicast_read_any(gt, XE2_FLAT_CCS_BASE_RANGE_LOWER);\n\txe->info.has_flat_ccs = (reg & XE2_FLAT_CCS_ENABLE);\n",
     "\treg = xe_gt_mcr_unicast_read_any(gt, XE2_FLAT_CCS_BASE_RANGE_LOWER);\n\txe->info.has_flat_ccs = (reg & XE2_FLAT_CCS_ENABLE);\n"
     "\t{\t/* NullMoth lnl-0047 */\n"
     "\t\textern u64 nmx_ccs_base, nmx_dsm_base;\n"
     "\t\tu32 hi_ = xe_gt_mcr_unicast_read_any(gt, XE2_FLAT_CCS_BASE_RANGE_UPPER);\n"
     "\t\tu64 dsm_ = xe_mmio_read64_2x32(xe_root_tile_mmio(xe), DSMBASE);\n"
     "\t\tu64 gsm_ = xe_mmio_read64_2x32(xe_root_tile_mmio(xe), GSMBASE);\n"
     "\t\tu32 res_ = xe_mmio_read32(xe_root_tile_mmio(xe), STOLEN_RESERVED);\n"
     "\t\tnmx_ccs_base = ((u64)REG_FIELD_GET(XE2_FLAT_CCS_BASE_UPPER_ADDR_MASK, hi_) << 32) |\n"
     "\t\t\t((u64)REG_FIELD_GET(XE2_FLAT_CCS_BASE_LOWER_ADDR_MASK, reg) << 6);\n"
     "\t\tnmx_dsm_base = dsm_ & BDSM_MASK;\n"
     "\t\tprintk(\"NullMoth: flat CCS lo=0x%08x hi=0x%08x -> base 0x%llx; DSMBASE 0x%llx (base 0x%llx) GSMBASE 0x%llx STOLEN_RESERVED 0x%08x\\n\",\n"
     "\t\t       reg, hi_, (unsigned long long)nmx_ccs_base, (unsigned long long)dsm_,\n"
     "\t\t       (unsigned long long)nmx_dsm_base, (unsigned long long)gsm_, res_);\n"
     "\t}\n", 1),
    ('#include "xe_device.h"\n', '#include "xe_device.h"\n#include "regs/xe_regs.h"\n', 1),
])
_ccs_glob = '''u64 nmx_ccs_base, nmx_dsm_base;\t/* lnl-0047, set in xe_device.c probe_has_flat_ccs */
static u64 nmx_pts_inccs, nmx_pts_inccs_pa;
/* lnl-0048: stale-mapping incidents (a live PT entry mapping a page already freed to the pool) */
int nmx_pa_free_info(u64 pa, u64 *age_us, u64 *ra0, u64 *ra1);
struct nmx_sm {
	const void *pt;		/* PT BO */
	const void *vm;
	u64 pa, raw, age_us, ra0, ra1, first_ms;
	u32 level, idx, nfree, scans, ended;
};
static struct nmx_sm nmx_sm[8];
static unsigned int nmx_sm_n;
'''
edit("xe_pt.c", [
    ("static u64 nmx_pts_h2m, nmx_pts_h64, nmx_pts_h1g, nmx_pts_hbad, nmx_pts_hnull;\t/* lnl-0046 */\n",
     "static u64 nmx_pts_h2m, nmx_pts_h64, nmx_pts_h1g, nmx_pts_hbad, nmx_pts_hnull;\t/* lnl-0046 */\n" + _ccs_glob, 1),
    ("\t\t\tnmx_pts_entries++;\n\t\t\twhy = nmx_pa_state(v);\n",
     "\t\t\tnmx_pts_entries++;\n\t\t\twhy = nmx_pa_state(v);\n"
     "\t\t\tif (nmx_ccs_base && !(v & XE_PTE_NULL)) {\t/* lnl-0047 */\n"
     "\t\t\t\tu64 pa_ = v & 0x0000fffffffff000ULL;\n"
     "\t\t\t\t/* lnl-0047b: exactly the firmware-reserved block holding the flat CCS (9350 EFI memmap 0x100000000-0x1026fffff Reserved) */\n"
     "\t\t\t\tif (pa_ >= 0x100000000ULL && pa_ < 0x102700000ULL) {\n"
     "\t\t\t\t\tnmx_pts_inccs++;\n\t\t\t\t\tnmx_pts_inccs_pa = pa_;\n\t\t\t\t}\n\t\t\t}\n", 1),
])
print("flat-CCS location + PTE-in-CCS check (lnl-0047) applied")

# lnl-0055: publish per-GT TLB invalidation seqnos (last sent, last received) for the deferred page reuse in
# drm-kmod ttm_pool.c: a page freed from a GPU mapping is held until every invalidation sent before its free has
# been acknowledged by the GuC (seqno_recv past the stamped seqno). Counters live in bsdcompat nmx_page.c.
edit("xe_gt_tlb_invalidation.c", [
    ("/* NullMoth lnl-0045 (fork_xe.py): see there */\n",
     "/* NullMoth lnl-0045 (fork_xe.py): see there */\n"
     "extern volatile unsigned int nmx_tlbq_sent_seq[2], nmx_tlbq_recv_seq[2], nmx_tlbq_valid[2];\t/* lnl-0055 */\n"
     "extern volatile unsigned long long nmx_tlbq_sends;\n", 1),
    ("\telse\n\t\tnmx_tlb_sent[gt->info.id & 1]++;\n",
     "\telse {\n\t\tnmx_tlb_sent[gt->info.id & 1]++;\n"
     "\t\tnmx_tlbq_sent_seq[gt->info.id & 1] = (unsigned int)seqno;\t/* lnl-0055 */\n"
     "\t\tnmx_tlbq_valid[gt->info.id & 1] = 1;\n"
     "\t\t__atomic_fetch_add(&nmx_tlbq_sends, 1ULL, __ATOMIC_RELAXED);\n\t}\n", 1),
    ("\tWRITE_ONCE(gt->tlb_invalidation.seqno_recv, msg[0]);\n\tnmx_tlb_done[gt->info.id & 1]++;\n",
     "\tWRITE_ONCE(gt->tlb_invalidation.seqno_recv, msg[0]);\n\tnmx_tlb_done[gt->info.id & 1]++;\n"
     "\tnmx_tlbq_recv_seq[gt->info.id & 1] = (unsigned int)msg[0];\t/* lnl-0055 */\n", 1),
    ("\t\tfence->base.error = -ETIME;\n\t\tnmx_tlb_tmo[gt->info.id & 1]++;\n",
     "\t\tfence->base.error = -ETIME;\n\t\tnmx_tlb_tmo[gt->info.id & 1]++;\n"
     "\t\tnmx_tlbq_recv_seq[gt->info.id & 1] = (unsigned int)fence->seqno;\t/* lnl-0055: timed out = given up */\n", 1),
])
print("TLB seqno publication for deferred page reuse (lnl-0055) applied")

# lnl-0061 (jkbuha): copy-engine (BCS) A/B switch, boot-arg nmxnobcs (default 1 in this test build; nmxnobcs=0 stock).
# Hard SoC freezes kept ending right after GPU unmaps followed by copy-engine submissions (kernel migrate queue and
# the VM bind queues are both BCS on LNL). With nmxnobcs=1: (a) no CCS-only GPU clear of new system BOs (their pages
# are zeroed by the TTM pool as with flat CCS off, lnl-0050); (b) GPU page-table updates are replaced by CPU updates
# after waiting (msleep 1 ms steps, max 50 ms) for the dependencies that made the CPU path decline; (c) everything
# else is counted: migrate clear/copy jobs, BCS submits by kind (kernel/migrate, VM bind, user), user copy queues.
_bcs_glob = '''
/* lnl-0061: copy-engine A/B */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
extern int (*nmx_bcs_state_hook)(char *buf, unsigned int len);
static int nmx_bcs_mode = -1;
volatile unsigned long long nmx_bcs_mig, nmx_bcs_skip, nmx_bcs_cpupt, nmx_bcs_gpupt, nmx_bcs_waits, nmx_bcs_userq,
	nmx_bcs_sub_k, nmx_bcs_sub_v, nmx_bcs_sub_u;
int nmx_nobcs_on(void);
int nmx_nobcs_on(void)
{
	if (nmx_bcs_mode < 0) {
		int v = 1;

		if (PE_parse_boot_argn("nmxnobcs", &v, sizeof(v)) && v == 0)
			nmx_bcs_mode = 0;
		else
			nmx_bcs_mode = 1;
	}
	return nmx_bcs_mode;
}
static int nmx_bcs_state(char *buf, unsigned int len)
{
	return snprintf(buf, len, " bcs=%d/%llu/%llu/%llu/%llu/%llu/%llu/k%llu/v%llu/w%llu", nmx_nobcs_on(),
	    nmx_bcs_mig, nmx_bcs_skip, nmx_bcs_cpupt, nmx_bcs_gpupt, nmx_bcs_userq, nmx_bcs_sub_u,
	    nmx_bcs_sub_k, nmx_bcs_sub_v, nmx_bcs_waits);
}
void nmx_bcs_submit(u32 cls, u32 qflags);
void nmx_bcs_submit(u32 cls, u32 qflags)
{
	if (cls != XE_ENGINE_CLASS_COPY)
		return;
	if (qflags & EXEC_QUEUE_FLAG_KERNEL)
		nmx_bcs_sub_k++;
	else if (qflags & (EXEC_QUEUE_FLAG_VM | EXEC_QUEUE_FLAG_BIND_ENGINE_CHILD))
		nmx_bcs_sub_v++;
	else
		nmx_bcs_sub_u++;
}
'''
edit("xe_migrate.c", [
    ("struct xe_migrate *xe_migrate_init(struct xe_tile *tile)\n{\n",
     _bcs_glob + "\nstruct xe_migrate *xe_migrate_init(struct xe_tile *tile)\n{\n"
     "\tnmx_bcs_state_hook = nmx_bcs_state;\t/* lnl-0061 */\n", 1),
    ("\tfence =  xe_migrate_update_pgtables_cpu(m, pt_update);\n\n"
     "\t/* -ETIME indicates a job is needed, anything else is legit error */\n"
     "\tif (!IS_ERR(fence) || PTR_ERR(fence) != -ETIME)\n\t\treturn fence;\n\n"
     "\treturn __xe_migrate_update_pgtables(m, pt_update, pt_update_ops);\n",
     "\tfence =  xe_migrate_update_pgtables_cpu(m, pt_update);\n"
     "\tif (nmx_nobcs_on()) {\t/* lnl-0061: wait for the dependencies instead of a GPU (BCS) page-table job */\n"
     "\t\tint t_;\n\n"
     "\t\tfor (t_ = 0; t_ < 50 && IS_ERR(fence) && PTR_ERR(fence) == -ETIME; t_++) {\n"
     "\t\t\tnmx_bcs_waits++;\n\t\t\tmsleep(1);\n"
     "\t\t\tfence = xe_migrate_update_pgtables_cpu(m, pt_update);\n\t\t}\n\t}\n\n"
     "\t/* -ETIME indicates a job is needed, anything else is legit error */\n"
     "\tif (!IS_ERR(fence) || PTR_ERR(fence) != -ETIME) {\n"
     "\t\tif (!IS_ERR(fence))\n\t\t\tnmx_bcs_cpupt++;\n\t\treturn fence;\n\t}\n\n"
     "\tnmx_bcs_gpupt++;\n"
     "\treturn __xe_migrate_update_pgtables(m, pt_update, pt_update_ops);\n", 1),
    ("#include <linux/sizes.h>\n", "#include <linux/sizes.h>\n#include <linux/delay.h>\n", 1),
])
edit("xe_bo.c", [
    ("\tint ret = 0;\n\n\t/* Bo creation path, moving to system or TT. */\n",
     "\tint ret = 0;\n\n"
     "\t{\t/* lnl-0061: no CCS-only BCS clear of system BOs with nmxnobcs (pages come zeroed from the TTM pool) */\n"
     "\t\textern int nmx_nobcs_on(void);\n\t\textern volatile unsigned long long nmx_bcs_skip;\n\n"
     "\t\tif (handle_system_ccs && nmx_nobcs_on()) {\n\t\t\thandle_system_ccs = false;\n\t\t\tnmx_bcs_skip++;\n\t\t}\n\t}\n\n"
     "\t/* Bo creation path, moving to system or TT. */\n", 1),
    ("\t\t\tfence = xe_migrate_clear(migrate, bo, new_mem, flags);\n",
     "\t\t\t{ extern volatile unsigned long long nmx_bcs_mig; nmx_bcs_mig++; }\t/* lnl-0061 */\n"
     "\t\t\tfence = xe_migrate_clear(migrate, bo, new_mem, flags);\n", 1),
    ("\t\t\tfence = xe_migrate_copy(migrate, bo, bo, old_mem,\n",
     "\t\t\t{ extern volatile unsigned long long nmx_bcs_mig; nmx_bcs_mig++; }\t/* lnl-0061 */\n"
     "\t\t\tfence = xe_migrate_copy(migrate, bo, bo, old_mem,\n", 1),
])
edit("xe_guc_submit.c", [
    ("\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('S', q->guc->id, lrc->ring.tail, q->class); }\n",
     "\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('S', q->guc->id, lrc->ring.tail, q->class); }\n"
     "\t{ extern void nmx_bcs_submit(u32, u32); nmx_bcs_submit(q->class, q->flags); }\t/* lnl-0061 */\n", 1),
])
edit("xe_exec_queue.c", [
    ("\tq->class = hwe->class;\n",
     "\tq->class = hwe->class;\n"
     "\tif (hwe->class == XE_ENGINE_CLASS_COPY &&\n"
     "\t    !(flags & (EXEC_QUEUE_FLAG_KERNEL | EXEC_QUEUE_FLAG_VM | EXEC_QUEUE_FLAG_BIND_ENGINE_CHILD))) {\n"
     "\t\textern volatile unsigned long long nmx_bcs_userq;\t/* lnl-0061: user copy queue (counted, not refused) */\n\n"
     "\t\tnmx_bcs_userq++;\n\t}\n", 1),
])
print("copy-engine A/B nmxnobcs (lnl-0061) applied")

# lnl-0067 (jkbuha): page-table park experiment, boot-arg nmxptkeep (default 1 in this test build; nmxptkeep=0 = stock).
# Every 9350 hard freeze ends inside WindowServer's ~60 Hz loop at a fixed GPU VA: unmap -> level-0 page-table BO freed
# (F 31c2 0x1000) -> 2 MB BO freed -> map at the same VA with a freshly allocated level-0 page table. xe_pt_destroy
# (from an unbind/replace commit, deferred list) parks the level-0 page table with its BO pinned and mapped;
# xe_pt_update_ops_fini stamps the parked entries with each GT's last *sent* TLB-invalidation seqno (lnl-0055
# nmx_tlbq_sent_seq) and the time; xe_pt_create(level 0) reuses a parked page table of the same VM and tile once every
# GT's *received* seqno has reached the stamp (xe's wrap rule, TLB_INVALIDATION_SEQNO_MAX) and it is at least 2 ms old,
# scanning the whole park. With nmxnobcs=1 the page-table update is done by the CPU, its fence is already signalled when
# invalidation_fence_init runs, so the unbind's invalidation is sent before the stamp: stamp acknowledged => this
# unbind's invalidation acknowledged. (With nmxnobcs=0 the invalidation may be sent after the stamp; the 2 ms age is
# then the only guard.) lnl-0066 used a dma_resv singleton snapshot: a dma_fence_array never sets its SIGNALED bit
# without enable_signaling, so reuse almost never happened (pk 266 parked / 4 reused / 40293 busy).
# Tree logic (kill/replace/populate/PDE writes) unchanged. Cap 4096. VM teardown frees the VM's parked page tables.
# UDP pts field: pk=on/parked/reused/new/age/seq/full/flushed/cur (age/seq = refusals while scanning).
_pk_code = r'''
/* lnl-0067: nmxptkeep - parked level-0 page tables (see fork_xe.py) */
#define NMX_PK_MAX 4096
#define NMX_PK_MIN_AGE_NS 2000000ULL
extern volatile unsigned int nmx_tlbq_sent_seq[2], nmx_tlbq_recv_seq[2], nmx_tlbq_valid[2];	/* lnl-0055 */
static struct nmx_pk_ent { struct xe_pt *pt; struct xe_vm *vm; struct xe_tile *tile; u64 t; unsigned int s[2]; int st; } nmx_pk[NMX_PK_MAX];
static DEFINE_SPINLOCK(nmx_pk_lock);
int nmx_pk_on = -1;
unsigned long long nmx_pk_parked, nmx_pk_reused, nmx_pk_new, nmx_pk_age, nmx_pk_seq, nmx_pk_full, nmx_pk_flushed;
unsigned int nmx_pk_cur;
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);

static bool nmx_ptkeep(void)
{
	if (nmx_pk_on < 0) {
		int v = 1;

		if (!PE_parse_boot_argn("nmxptkeep", &v, sizeof(v)))
			v = 1;
		nmx_pk_on = v ? 1 : 0;
		printf("NullMoth xe: lnl-0067 nmxptkeep=%d: %s\n", nmx_pk_on, nmx_pk_on ?
		       "emptied level-0 page tables are parked and reused after their TLB invalidation" : "stock page-table freeing");
	}
	return nmx_pk_on;
}

/* has GT g received the invalidation seqno s (xe's tlb_invalidation_seqno_past rule)? */
static bool nmx_pk_seq_past(int g, unsigned int s)
{
	int seqno = (int)s, recv = (int)nmx_tlbq_recv_seq[g];

	if (!nmx_tlbq_valid[g])
		return true;
	if (seqno - recv < -(TLB_INVALIDATION_SEQNO_MAX / 2))
		return false;
	if (seqno - recv > (TLB_INVALIDATION_SEQNO_MAX / 2))
		return true;
	return recv >= seqno;
}

/* xe_pt_destroy from a commit: park a level-0 page table (BO stays pinned and mapped). false = full, free it. */
static bool nmx_pk_park(struct xe_pt *pt)
{
	struct xe_vm *vm = pt->bo->vm;
	int i;

	if (!vm)
		return false;
	spin_lock(&nmx_pk_lock);
	for (i = 0; i < NMX_PK_MAX; i++)
		if (!nmx_pk[i].st)
			break;
	if (i == NMX_PK_MAX) {
		nmx_pk_full++;
		spin_unlock(&nmx_pk_lock);
		return false;
	}
	nmx_pk[i].pt = pt;
	nmx_pk[i].vm = vm;
	nmx_pk[i].tile = pt->bo->tile;
	nmx_pk[i].st = 1;
	nmx_pk_parked++;
	nmx_pk_cur++;
	spin_unlock(&nmx_pk_lock);
	return true;
}

/* xe_pt_update_ops_fini (after the update's invalidations were issued): stamp this VM's freshly parked entries */
void nmx_pk_seal(struct xe_vm *vm);
void nmx_pk_seal(struct xe_vm *vm)
{
	unsigned int s0, s1;
	u64 now;
	int i;

	if (nmx_pk_on != 1)
		return;
	s0 = nmx_tlbq_sent_seq[0];
	s1 = nmx_tlbq_sent_seq[1];
	now = ktime_get_ns();
	spin_lock(&nmx_pk_lock);
	for (i = 0; i < NMX_PK_MAX; i++)
		if (nmx_pk[i].st == 1 && nmx_pk[i].vm == vm) {
			nmx_pk[i].s[0] = s0;
			nmx_pk[i].s[1] = s1;
			nmx_pk[i].t = now;
			nmx_pk[i].st = 2;
		}
	spin_unlock(&nmx_pk_lock);
}

/* xe_pt_create(level 0): any parked page table of this VM and tile whose invalidation is acknowledged, reset like new */
static struct xe_pt *nmx_pk_take(struct xe_vm *vm, struct xe_tile *tile)
{
	struct xe_pt *pt = NULL;
	struct xe_bo *bo;
	u64 now = ktime_get_ns();
	int i;

	spin_lock(&nmx_pk_lock);
	for (i = 0; i < NMX_PK_MAX; i++) {
		if (nmx_pk[i].st != 2 || nmx_pk[i].vm != vm || nmx_pk[i].tile != tile)
			continue;
		if (now - nmx_pk[i].t < NMX_PK_MIN_AGE_NS) {
			nmx_pk_age++;
			continue;
		}
		if (!nmx_pk_seq_past(0, nmx_pk[i].s[0]) || !nmx_pk_seq_past(1, nmx_pk[i].s[1])) {
			nmx_pk_seq++;
			continue;
		}
		pt = nmx_pk[i].pt;
		nmx_pk[i].pt = NULL;
		nmx_pk[i].vm = NULL;
		nmx_pk[i].tile = NULL;
		nmx_pk[i].st = 0;
		nmx_pk_cur--;
		nmx_pk_reused++;
		break;
	}
	spin_unlock(&nmx_pk_lock);
	if (!pt)
		return NULL;
	bo = pt->bo;
	memset(pt, 0, sizeof(*pt));
	pt->bo = bo;
	pt->level = 0;
	nmx_pts_add(pt);	/* back on the lnl-0042 scanner's list */
	return pt;
}

/* xe_vm.c, VM teardown (VM locked, before the page-table tree is destroyed): free this VM's parked page tables */
void nmx_pk_flush_vm(struct xe_vm *vm);
void nmx_pk_flush_vm(struct xe_vm *vm)
{
	int i;

	for (;;) {
		struct xe_pt *pt = NULL;

		spin_lock(&nmx_pk_lock);
		for (i = 0; i < NMX_PK_MAX; i++)
			if (nmx_pk[i].st && nmx_pk[i].vm == vm) {
				pt = nmx_pk[i].pt;
				nmx_pk[i].pt = NULL;
				nmx_pk[i].vm = NULL;
				nmx_pk[i].tile = NULL;
				nmx_pk[i].st = 0;
				nmx_pk_cur--;
				nmx_pk_flushed++;
				break;
			}
		spin_unlock(&nmx_pk_lock);
		if (!pt)
			return;
		xe_bo_unpin(pt->bo);
		xe_bo_put(pt->bo);
		xe_pt_free(pt);
	}
}

'''
_pk_scan = r'''	{	/* lnl-0067 */
		extern int nmx_pk_on;
		extern unsigned long long nmx_pk_parked, nmx_pk_reused, nmx_pk_new, nmx_pk_age, nmx_pk_seq, nmx_pk_full,
			nmx_pk_flushed;
		extern unsigned int nmx_pk_cur;

		if (out > 0 && (unsigned int)out < len)
			out += snprintf(buf + out, len - out, " pk=%d/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%u", nmx_pk_on,
					nmx_pk_parked, nmx_pk_reused, nmx_pk_new, nmx_pk_age, nmx_pk_seq, nmx_pk_full,
					nmx_pk_flushed, nmx_pk_cur);
	}
'''
_hdr = ("struct xe_pt *xe_pt_create(struct xe_vm *vm, struct xe_tile *tile,\n"
        "\t\t\t   unsigned int level)\n{\n\tstruct xe_pt *pt;\n\tstruct xe_bo *bo;\n\tint err;\n\n")
edit("xe_pt.c", [
    ("\treturn out;\n}\n\n" + _hdr,
     _pk_scan + "\treturn out;\n}\n" + _pk_code + _hdr +
     "\tif (!level && nmx_ptkeep()) {\t/* lnl-0067 */\n"
     "\t\tpt = nmx_pk_take(vm, tile);\n\t\tif (pt)\n\t\t\treturn pt;\n\t\tnmx_pk_new++;\n\t}\n", 1),
    ("\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n\tnmx_pts_del(pt);\t/* NullMoth lnl-0042 */\n",
     "\tXE_WARN_ON(!list_empty(&pt->bo->ttm.base.gpuva.list));\n"
     "\tif (!pt->level && deferred && nmx_ptkeep() && nmx_pk_park(pt)) {\t/* lnl-0067: parked, not freed */\n"
     "\t\tnmx_pts_del(pt);\n\t\treturn;\n\t}\n"
     "\tnmx_pts_del(pt);\t/* NullMoth lnl-0042 */\n", 1),
    ("\txe_bo_put_commit(&vops->pt_update_ops[tile->id].deferred);\n}\n",
     "\tnmx_pk_seal(vops->vm);\t/* lnl-0067 */\n"
     "\txe_bo_put_commit(&vops->pt_update_ops[tile->id].deferred);\n}\n", 1),
])
edit("xe_vm.c", [
    ("\txe_vm_free_scratch(vm);\n\n\tfor_each_tile(tile, xe, id) {\n\t\tif (vm->pt_root[id]) {\n"
     "\t\t\txe_pt_destroy(vm->pt_root[id], vm->flags, NULL);\n",
     "\txe_vm_free_scratch(vm);\n"
     "\t{\t/* lnl-0067: parked level-0 page tables of this VM (xe_pt.c) */\n"
     "\t\textern void nmx_pk_flush_vm(struct xe_vm *vm);\n\n\t\tnmx_pk_flush_vm(vm);\n\t}\n\n"
     "\tfor_each_tile(tile, xe, id) {\n\t\tif (vm->pt_root[id]) {\n"
     "\t\t\txe_pt_destroy(vm->pt_root[id], vm->flags, NULL);\n", 1),
])
print("page-table park nmxptkeep (lnl-0067) applied")

# lnl-0068 (jkbuha): backports of three upstream xe fixes that are missing from 6.14 and touch the paths every hard
# freeze ends in (2 MB user BO create/bind/unbind/free churn at ~30 Hz from WindowServer; all CPU-side probes clean):
#  (1) 3033b0b24ed0 "drm/xe/wopcm: fix WOPCM size for LNL+" (Fixes: LNL drop force_probe, Cc stable): on LNL the WOPCM
#      is 8 MB, so GGTT [0, 8 MB) can be inaccessible from GuC/HuC; 6.14 uses 2 MB on LNL and hands [2 MB, 8 MB) to
#      the GGTT allocator (best fit -> GuC objects, LRCs, ...). Boot-arg nmxwopcm (default 1 = 8 MB; 0 = 6.14 2 MB).
#  (2) 17593a69b75f "drm/xe: rework PDE PAT index selection": 6.14 encodes the leaf's user pat_index (& 3) into PDEs,
#      i.e. a random PAT 0..3 for the page walker. With page tables written WC by the CPU, PAT 0 (L3 WB, non
#      coherent) lets the walker use stale GPU-cached lines of a recycled page as PTEs. Upstream: XE_CACHE_WB if the
#      PT BO is host-cached, else XE_CACHE_NONE (idx 3 on Xe2). Boot-arg nmxpdepat (default 1 = upstream; 0 = 6.14).
#  (3) e6f2d0b757c4 "drm/xe: Fix PTE index in xe_vm_populate_pgtable() for chunked binds" (Cc stable): GPU bind path
#      (write_pgtable, 510-qword chunks) re-read pt_entries from 0 for every chunk after the first -> PTEs 510/511 of
#      a 512-entry (2 MB as 4K) update mapped the wrong pages. Always on (pure bug fix; CPU path unaffected).
# Diagnostics: printk of the WOPCM layout, the first 32 GGTT node placements, every distinct old PDE pat_index seen.
_l68_glob = r'''
/* lnl-0068: upstream WOPCM / PDE PAT backports (see fork_xe.py) */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
static int nmx_l68_arg(const char *name, int *cache)
{
	if (*cache < 0) {
		int v = 1;

		if (!PE_parse_boot_argn(name, &v, sizeof(v)))
			v = 1;
		*cache = v ? 1 : 0;
	}
	return *cache;
}
'''
edit("xe_wopcm.c", [
    ("u32 xe_wopcm_size(struct xe_device *xe)\n{\n\treturn IS_DGFX(xe) ? DGFX_WOPCM_SIZE :\n",
     _l68_glob +
     "static int nmx_wopcm_mode = -1;\n"
     "u32 xe_wopcm_size(struct xe_device *xe)\n{\n"
     "\tif (xe->info.platform >= XE_LUNARLAKE && !IS_DGFX(xe) && nmx_l68_arg(\"nmxwopcm\", &nmx_wopcm_mode)) {\n"
     "\t\tstatic int said;\n\n"
     "\t\tif (!said++)\n"
     "\t\t\tprintk(\"NullMoth xe: lnl-0068 nmxwopcm=1: WOPCM 8 MB (upstream 3033b0b24ed0), GGTT starts at 8 MB\\n\");\n"
     "\t\treturn SZ_8M;\n\t}\n"
     "\treturn IS_DGFX(xe) ? DGFX_WOPCM_SIZE :\n", 1),
    ("check:\n\tif (__check_layout(xe, wopcm->size, guc_wopcm_base, guc_wopcm_size,\n",
     "check:\n\tprintk(\"NullMoth xe: lnl-0068 WOPCM size %uK, GuC WOPCM [%uK +%uK) %s, nmxwopcm=%d\\n\", wopcm->size / SZ_1K,\n"
     "\t       guc_wopcm_base / SZ_1K, guc_wopcm_size / SZ_1K, locked ? \"locked\" : \"computed\", nmx_wopcm_mode);\n"
     "\tif (__check_layout(xe, wopcm->size, guc_wopcm_base, guc_wopcm_size,\n", 1),
])
edit("xe_ggtt.c", [
    ("\t\tnmx_trace(\"__xe_ggtt_insert_bo_at: xe_ggtt_map_bo\", 0);\n",
     "\t\t{\t/* lnl-0068: GGTT placement log (first 32, plus any below 8 MB) */\n"
     "\t\t\tstatic int nmx_l68_n, nmx_l68_low;\n"
     "\t\t\tu64 st = bo->ggtt_node[tile_id]->base.start;\n\n"
     "\t\t\tif (nmx_l68_n < 32 || (st < SZ_8M && nmx_l68_low < 64)) {\n"
     "\t\t\t\tif (st < SZ_8M)\n\t\t\t\t\tnmx_l68_low++;\n"
     "\t\t\t\tprintk(\"NullMoth xe: lnl-0068 ggtt #%d 0x%llx +0x%llx bo flags 0x%x%s\\n\", nmx_l68_n,\n"
     "\t\t\t\t       (unsigned long long)st, (unsigned long long)bo->size, (unsigned)bo->flags,\n"
     "\t\t\t\t       st < SZ_8M ? \" BELOW 8MB (GuC-inaccessible on LNL)\" : \"\");\n"
     "\t\t\t}\n\t\t\tnmx_l68_n++;\n\t\t}\n"
     "\t\tnmx_trace(\"__xe_ggtt_insert_bo_at: xe_ggtt_map_bo\", 0);\n", 1),
])
edit("xe_vm.c", [
    ("static u64 xelp_pde_encode_bo(struct xe_bo *bo, u64 bo_offset,\n",
     _l68_glob.replace("nmx_l68_arg", "nmx_l68_arg_vm") +
     "static int nmx_pdepat_mode = -1;\n"
     "static u16 nmx_pde_pat_index(struct xe_bo *bo, u16 user_pat)\n{\n"
     "\tstruct xe_device *xe = xe_bo_device(bo);\n"
     "\tstatic unsigned int seen;\n"
     "\tu16 pat;\n\n"
     "\tif (user_pat < 32 && !(seen & (1u << user_pat))) {\n"
     "\t\tseen |= 1u << user_pat;\n"
     "\t\tprintk(\"NullMoth xe: lnl-0068 PDE for user pat_index %u (6.14 would encode PAT %u)\\n\", user_pat, user_pat & 3);\n"
     "\t}\n"
     "\tif (!nmx_l68_arg_vm(\"nmxpdepat\", &nmx_pdepat_mode))\n\t\treturn user_pat;\n"
     "\tif (!xe_bo_is_vram(bo) && bo->ttm.ttm && bo->ttm.ttm->caching == ttm_cached)\n"
     "\t\tpat = xe->pat.idx[XE_CACHE_WB];\n\telse\n\t\tpat = xe->pat.idx[XE_CACHE_NONE];\n"
     "\tif (pat > 3)\n\t\tpat = user_pat;\n"
     "\treturn pat;\n}\n\n"
     "static u64 xelp_pde_encode_bo(struct xe_bo *bo, u64 bo_offset,\n", 1),
    ("\tpde |= pde_encode_pat_index(pat_index);\n\n\treturn pde;\n",
     "\tpde |= pde_encode_pat_index(nmx_pde_pat_index(bo, pat_index));\t/* lnl-0068: upstream 17593a69b75f */\n\n\treturn pde;\n", 1),
])
edit("xe_pt.c", [
    ("\tfor (i = 0; i < num_qwords; i++) {\n\t\tif (map)\n\t\t\txe_map_wr(tile_to_xe(tile), map, (qword_ofs + i) *\n"
     "\t\t\t\t  sizeof(u64), u64, ptes[i].pte);\n\t\telse\n\t\t\tptr[i] = ptes[i].pte;\n\t}\n",
     "\tfor (i = 0; i < num_qwords; i++) {\n\t\tu32 idx = qword_ofs - update->ofs + i;\t/* lnl-0068: upstream e6f2d0b757c4 */\n\n"
     "\t\tif (map)\n\t\t\txe_map_wr(tile_to_xe(tile), map, (qword_ofs + i) *\n"
     "\t\t\t\t  sizeof(u64), u64, ptes[idx].pte);\n\t\telse\n\t\t\tptr[i] = ptes[idx].pte;\n\t}\n", 1),
])
print("upstream WOPCM 8M / PDE PAT / chunked-populate backports (lnl-0068) applied")

# lnl-0069 (jkbuha): REUSE WindowServer's per-frame 2 MB user BOs instead of create/free at 30 Hz. Every 9350 hard
# freeze ends in that loop (gem_create 2 MB USER|SYSTEM -> MAP -> 3x exec -> UNMAP -> close/free) and the machine never
# freezes without acceleration. Experiment: keep an extra reference on eligible BOs (2 MB, no create flags, system
# placement only); a later gem_create from the same file with the same VM/caching takes back one that only we still
# hold (closed, unbound, unmapped: gem refcount 1), clears it with the CPU (kmap + memset + clflush) and returns a new
# handle. Removes TTM allocation, the CCS clear job and the free; MAP/UNMAP still happen. Up to 16 BOs (32 MB) held;
# per-file entries dropped at file close. Boot-arg nmxbopool: 1 (default) = reuse + clear, 2 = reuse without the clear,
# 0 = off (6.14 behaviour). printk stats every 4096 eligible creates.
_l69_glob = r'''
/* lnl-0069: 2 MB user BO reuse (see fork_xe.py) */
#include <drm/drm_cache.h>
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
#define NMX_BP_N 48	/* lnl-0072: 48 slots, any size 64K..128M, idle bytes capped at 512 MB */
#define NMX_BP_IDLE_CAP (512ull << 20)
static struct { struct xe_file *xef; struct xe_bo *bo; } nmx_bp[NMX_BP_N];
static DEFINE_MUTEX(nmx_bp_lock);
static int nmx_bp_mode = -1;
static u64 nmx_bp_n_elig, nmx_bp_n_reuse, nmx_bp_n_new, nmx_bp_n_full, nmx_bp_n_evict, nmx_bp_n_clrfail;
static int nmx_bp_on(void)
{
	if (nmx_bp_mode < 0) {
		int v = 1;

		if (!PE_parse_boot_argn("nmxbopool", &v, sizeof(v)))
			v = 1;
		nmx_bp_mode = v;
		printk("NullMoth xe: lnl-0072 nmxbopool=%d (user BO reuse 64K..128M %s)\n", v,
		       v == 1 ? "on, CPU clear" : v == 2 ? "on, no clear" : "off");
	}
	return nmx_bp_mode;
}
#define NMX_BP_FMASK (XE_BO_FLAG_SYSTEM | XE_BO_FLAG_VRAM_MASK | XE_BO_FLAG_SCANOUT | XE_BO_FLAG_DEFER_BACKING)
static bool nmx_bp_eligible(u64 size, u32 cflags, u32 bo_flags)
{
	return size >= SZ_64K && size <= SZ_128M && !cflags && (bo_flags & XE_BO_FLAG_SYSTEM) &&
	       !(bo_flags & XE_BO_FLAG_VRAM_MASK);
}
/* returns a BO carrying the pool's former reference, or NULL */
static struct xe_bo *nmx_bp_take(struct xe_file *xef, struct xe_vm *vm, u16 caching, u32 bo_flags, u64 size)
{
	struct xe_bo *bo = NULL;
	int i;

	mutex_lock(&nmx_bp_lock);
	for (i = 0; i < NMX_BP_N; i++) {
		struct xe_bo *b = nmx_bp[i].bo;

		if (!b || nmx_bp[i].xef != xef || b->vm != vm || b->cpu_caching != caching || b->size != size ||
		    (b->flags & NMX_BP_FMASK) != (bo_flags & NMX_BP_FMASK) || kref_read(&b->ttm.base.refcount) != 1)
			continue;
		bo = b;
		nmx_bp[i].bo = NULL;
		nmx_bp[i].xef = NULL;
		break;
	}
	mutex_unlock(&nmx_bp_lock);
	return bo;
}
/* the BO's resv must be held (the VM's for a VM-private BO) */
static int nmx_bp_clear(struct xe_bo *bo)
{
	struct ttm_bo_kmap_obj km;
	bool io;
	void *v;
	int err;

	err = ttm_bo_kmap(&bo->ttm, 0, bo->size >> PAGE_SHIFT, &km);
	if (err)
		return err;
	v = ttm_kmap_obj_virtual(&km, &io);
	if (io)
		memset_io((void __iomem *)v, 0, bo->size);
	else {
		memset(v, 0, bo->size);
		drm_clflush_virt_range(v, bo->size);
	}
	ttm_bo_kunmap(&km);
	return 0;
}
static void nmx_bp_track(struct xe_file *xef, struct xe_bo *bo)
{
	struct xe_bo *old = NULL, *drop[NMX_BP_N];
	int i, slot = -1, n_drop = 0;

	mutex_lock(&nmx_bp_lock);
	for (i = 0; i < NMX_BP_N && slot < 0; i++)
		if (!nmx_bp[i].bo)
			slot = i;
	for (i = 0; i < NMX_BP_N && slot < 0; i++)
		if (kref_read(&nmx_bp[i].bo->ttm.base.refcount) == 1) {
			old = nmx_bp[i].bo;
			slot = i;
			nmx_bp_n_evict++;
		}
	if (slot < 0) {
		/* lnl-0069b: all 16 hold live BOs (long-lived ones fill the pool first): round-robin replace the
		 * oldest tracked entry. Only our extra reference is dropped; the owner still holds the BO. */
		static unsigned int rr;

		slot = rr++ % NMX_BP_N;
		old = nmx_bp[slot].bo;
		nmx_bp_n_full++;
	}
	nmx_bp[slot].xef = xef;
	nmx_bp[slot].bo = xe_bo_get(bo);
	{	/* lnl-0070: idle (closed, only our reference) pooled bytes stay under NMX_BP_IDLE_CAP */
		u64 idle = 0;

		for (i = 0; i < NMX_BP_N; i++)
			if (nmx_bp[i].bo && kref_read(&nmx_bp[i].bo->ttm.base.refcount) == 1)
				idle += nmx_bp[i].bo->size;
		for (i = 0; i < NMX_BP_N && idle > NMX_BP_IDLE_CAP; i++)
			if (i != slot && nmx_bp[i].bo && kref_read(&nmx_bp[i].bo->ttm.base.refcount) == 1) {
				idle -= nmx_bp[i].bo->size;
				drop[n_drop++] = nmx_bp[i].bo;
				nmx_bp[i].bo = NULL;
				nmx_bp[i].xef = NULL;
				nmx_bp_n_evict++;
			}
	}
	mutex_unlock(&nmx_bp_lock);
	if (old)
		xe_bo_put(old);
	for (i = 0; i < n_drop; i++)
		xe_bo_put(drop[i]);
}
void nmx_bp_file_close(struct xe_file *xef)
{
	struct xe_bo *put[NMX_BP_N];
	int i, n = 0;

	mutex_lock(&nmx_bp_lock);
	for (i = 0; i < NMX_BP_N; i++)
		if (nmx_bp[i].bo && nmx_bp[i].xef == xef) {
			put[n++] = nmx_bp[i].bo;
			nmx_bp[i].bo = NULL;
			nmx_bp[i].xef = NULL;
		}
	mutex_unlock(&nmx_bp_lock);
	for (i = 0; i < n; i++)
		xe_bo_put(put[i]);
}
'''
edit("xe_bo.c", [
    ("int xe_gem_create_ioctl(struct drm_device *dev, void *data,\n\t\t\tstruct drm_file *file)\n{\n",
     _l69_glob + "int xe_gem_create_ioctl(struct drm_device *dev, void *data,\n\t\t\tstruct drm_file *file)\n{\n"
     "\tstruct xe_bo *nmx_bp_bad = NULL;\t/* lnl-0069 */\n\tbool nmx_bp_elig = false;\n", 1),
    ("\tbo = xe_bo_create_user(xe, NULL, vm, args->size, args->cpu_caching,\n\t\t\t       bo_flags);\n\n\tif (vm)\n\t\txe_vm_unlock(vm);\n",
     "\tbo = NULL;\n"
     "\tif (nmx_bp_on() && nmx_bp_eligible(args->size, args->flags, bo_flags)) {\t/* lnl-0069 */\n"
     "\t\tnmx_bp_elig = true;\n"
     "\t\tnmx_bp_n_elig++;\n"
     "\t\tbo = nmx_bp_take(xef, vm, args->cpu_caching, bo_flags, args->size);\n"
     "\t\tif (bo && nmx_bp_mode == 1) {\n"
     "\t\t\tint cerr;\n\n"
     "\t\t\tif (!vm)\n\t\t\t\txe_bo_lock(bo, false);\n"
     "\t\t\tcerr = nmx_bp_clear(bo);\n"
     "\t\t\tif (!vm)\n\t\t\t\txe_bo_unlock(bo);\n"
     "\t\t\tif (cerr) {\n\t\t\t\tnmx_bp_n_clrfail++;\n\t\t\t\tnmx_bp_bad = bo;\n\t\t\t\tbo = NULL;\n\t\t\t}\n"
     "\t\t}\n"
     "\t\tif (bo)\n\t\t\tnmx_bp_n_reuse++;\n\t\telse\n\t\t\tnmx_bp_n_new++;\n"
     "\t\tif (!(nmx_bp_n_elig & 4095))\n"
     "\t\t\tprintk(\"NullMoth xe: lnl-0072 bopool eligible %llu reused %llu new %llu full %llu evict %llu clrfail %llu\\n\",\n"
     "\t\t\t       nmx_bp_n_elig, nmx_bp_n_reuse, nmx_bp_n_new, nmx_bp_n_full, nmx_bp_n_evict, nmx_bp_n_clrfail);\n"
     "\t}\n"
     "\tif (!bo)\n"
     "\t\tbo = xe_bo_create_user(xe, NULL, vm, args->size, args->cpu_caching,\n\t\t\t\t       bo_flags);\n\n"
     "\tif (vm)\n\t\txe_vm_unlock(vm);\n"
     "\tif (nmx_bp_bad)\n\t\txe_bo_put(nmx_bp_bad);\n"
     "\tif (nmx_bp_elig && !IS_ERR(bo))\n\t\tnmx_bp_track(xef, bo);\n", 1),
])
edit("xe_device.c", [
    ("\txe_pm_runtime_get(xe);\n\n\t/*\n\t * No need for exec_queue.lock here as there is no contention for it\n",
     "\txe_pm_runtime_get(xe);\n\n"
     "\t{\t/* lnl-0069: drop this file's pooled 2 MB BOs (xe_bo.c) before its VMs close */\n"
     "\t\textern void nmx_bp_file_close(struct xe_file *xef);\n\n\t\tnmx_bp_file_close(xef);\n\t}\n\n"
     "\t/*\n\t * No need for exec_queue.lock here as there is no contention for it\n", 1),
])
print("2 MB user BO reuse nmxbopool (lnl-0069) applied")

# lnl-0076: framebuffer GGTT mapping reuse (boot-arg nmxfbreuse, default 1; 0 = 6.14 behaviour). 6.14 gives every
# plane pin of a framebuffer a fresh GGTT node and writes all its PTEs (~5000 per flip on the 9350's panel); upstream
# 6.15 ("drm/xe/display: Re-use display vmas when possible") only reuses the old plane state's vma when the SAME fb
# stays on the plane, which does not help two alternating scanout buffers and needs a new intel_plane_pin_fb()
# signature in the shared display code. Narrow equivalent here: the first normal-view GGTT pin of a BO that has no
# GGTT node of its own keeps its node as bo->ggtt_node[tile]. Later pins take the existing branch for BOs with a GGTT
# node (no PTE writes); __xe_unpin_fb_vma already leaves a node that is bo->ggtt_node alone; xe_ttm_bo_destroy removes
# it with the BO (xe_ggtt_remove_bo). Nothing else uses bo->ggtt_node for BOs without XE_BO_FLAG_GGTT. Because the
# BO is not pinned between flips, each reuse re-reads the first and last GGTT PTE and rewrites the whole mapping if
# either no longer encodes the BO's current page (moved/swapped BO, GGTT lost across suspend).
edit("display/xe_fb_pin.c", [
    ("static int __xe_pin_fb_vma_ggtt(const struct intel_framebuffer *fb,\n",
     "/* lnl-0076: GGTT mapping reuse (see fork_xe.py) */\n"
     "extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);\n"
     "static int nmx_fbreuse_mode = -1;\n"
     "static u64 nmx_fbreuse_hit, nmx_fbreuse_new, nmx_fbreuse_fix;\n"
     "static bool nmx_fbreuse_on(void)\n{\n"
     "\tif (nmx_fbreuse_mode < 0) {\n\t\tint v = 1;\n\n"
     "\t\tif (!PE_parse_boot_argn(\"nmxfbreuse\", &v, sizeof(v)))\n\t\t\tv = 1;\n"
     "\t\tnmx_fbreuse_mode = v ? 1 : 0;\n"
     "\t\tprintk(\"NullMoth xe: lnl-0076 nmxfbreuse=%d (%s)\\n\", nmx_fbreuse_mode,\n"
     "\t\t       nmx_fbreuse_mode ? \"framebuffer GGTT mappings kept on the BO and reused\" : \"GGTT PTEs written at every pin\");\n"
     "\t}\n\treturn nmx_fbreuse_mode;\n}\n\n"
     "static void nmx_fb_write_ggtt(struct xe_ggtt *ggtt, struct xe_bo *bo, u64 start, u32 size)\n{\n"
     "\tstruct xe_device *xe = tile_to_xe(ggtt->tile);\n\tu32 x;\n\n"
     "\tfor (x = 0; x < size; x += XE_PAGE_SIZE)\n"
     "\t\tggtt->pt_ops->ggtt_set_pte(ggtt, start + x,\n"
     "\t\t\t\t\t    ggtt->pt_ops->pte_encode_bo(bo, x, xe->pat.idx[XE_CACHE_NONE]));\n}\n\n"
     "/* a reused node still maps this BO's current pages (first and last page checked) */\n"
     "static bool nmx_fb_ggtt_current(struct xe_ggtt *ggtt, struct xe_bo *bo, u64 start, u32 size)\n{\n"
     "\tstruct xe_device *xe = tile_to_xe(ggtt->tile);\n"
     "\tu64 last = size - XE_PAGE_SIZE;\n\n"
     "\treturn readq(&ggtt->gsm[start >> XE_PTE_SHIFT]) ==\n"
     "\t\tggtt->pt_ops->pte_encode_bo(bo, 0, xe->pat.idx[XE_CACHE_NONE]) &&\n"
     "\t       readq(&ggtt->gsm[(start + last) >> XE_PTE_SHIFT]) ==\n"
     "\t\tggtt->pt_ops->pte_encode_bo(bo, last, xe->pat.idx[XE_CACHE_NONE]);\n}\n\n"
     "static int __xe_pin_fb_vma_ggtt(const struct intel_framebuffer *fb,\n", 1),
    ("\tif (bo->ggtt_node[ggtt->tile->id] && view->type == I915_GTT_VIEW_NORMAL) {\n"
     "\t\tvma->node = bo->ggtt_node[ggtt->tile->id];\n"
     "\t} else if (view->type == I915_GTT_VIEW_NORMAL) {\n",
     "\tif (bo->ggtt_node[ggtt->tile->id] && view->type == I915_GTT_VIEW_NORMAL) {\n"
     "\t\tvma->node = bo->ggtt_node[ggtt->tile->id];\n"
     "\t\tif (!(bo->flags & XE_BO_FLAG_GGTT)) {\t/* lnl-0076: our cached framebuffer mapping */\n"
     "\t\t\tnmx_fbreuse_hit++;\n"
     "\t\t\tif (!nmx_fb_ggtt_current(ggtt, bo, vma->node->base.start, (u32)bo->size)) {\n"
     "\t\t\t\tnmx_fb_write_ggtt(ggtt, bo, vma->node->base.start, (u32)bo->size);\n"
     "\t\t\t\tif (nmx_fbreuse_fix++ < 16)\n"
     "\t\t\t\t\tprintk(\"NullMoth xe: lnl-0076 reused GGTT mapping of fb BO (%zu bytes) was stale: rewritten (%llu)\\n\",\n"
     "\t\t\t\t\t       bo->size, nmx_fbreuse_fix);\n"
     "\t\t\t}\n"
     "\t\t\tif (!((nmx_fbreuse_hit + nmx_fbreuse_new) & 65535))\n"
     "\t\t\t\tprintk(\"NullMoth xe: lnl-0076 fb GGTT reuse %llu new %llu rewritten %llu\\n\",\n"
     "\t\t\t\t       nmx_fbreuse_hit, nmx_fbreuse_new, nmx_fbreuse_fix);\n"
     "\t\t}\n"
     "\t} else if (view->type == I915_GTT_VIEW_NORMAL) {\n", 1),
    ("\t\t\tggtt->pt_ops->ggtt_set_pte(ggtt, vma->node->base.start + x, pte);\n\t\t}\n",
     "\t\t\tggtt->pt_ops->ggtt_set_pte(ggtt, vma->node->base.start + x, pte);\n\t\t}\n"
     "\t\tif (nmx_fbreuse_on() && !(bo->flags & XE_BO_FLAG_GGTT) && !bo->ggtt_node[ggtt->tile->id] &&\n"
     "\t\t    size == bo->size) {\t/* lnl-0076: keep it for the next pin; removed with the BO */\n"
     "\t\t\tbo->ggtt_node[ggtt->tile->id] = vma->node;\n"
     "\t\t\tnmx_fbreuse_new++;\n"
     "\t\t}\n", 1),
])
print("framebuffer GGTT mapping reuse nmxfbreuse (lnl-0076) applied")

# lnl-0077: kept framebuffer GGTT nodes across system sleep / hibernation. The GGTT lives in stolen memory (GSM),
# which a hibernation image (hibernatemode 25) does not contain, and lnl-0076's kept nodes of unpinned framebuffer
# BOs were also rewritten by nmx_display_restore_fb_ggtt at resume with xe_ggtt_map_bo on unpinned BOs; the 9350
# froze ~0.2 s after a hibernation resume with nmxfbreuse=1 and resumed fine with nmxfbreuse=0. Now every kept node
# is listed (nmx_fbkeep: bo, node, pin users, epoch; all under the root tile's ggtt->lock). xe_pm_suspend (the
# path of every IOKit power-off: NMXGPU::setPowerState(0) -> nmx_port_power -> device_suspend ->
# linux_pci_suspend -> xe_pci_suspend, S3 and S4 alike), after the display has unpinned its planes, removes every
# kept node no plane holds and clears bo->ggtt_node, so the first pin after resume maps fresh. xe_pm_resume bumps an
# epoch: a node still kept (one a plane held at suspend) gets its WHOLE mapping rewritten at its first reuse. The
# resume restore skips non-XE_BO_FLAG_GGTT BOs again (pre-0076 behaviour: they never had a bo->ggtt_node).
# xe_ttm_bo_destroy unlists the BO first. nmxfbreuse=0: nothing is ever listed (all hooks no-ops).
edit("display/xe_fb_pin.c", [
    ("static int __xe_pin_fb_vma_ggtt(const struct intel_framebuffer *fb,\n",
     "/* lnl-0077: list of kept framebuffer GGTT nodes (see fork_xe.py); protected by the root tile's ggtt->lock */\n"
     "struct nmx_fbkeep {\n\tstruct list_head link;\n\tstruct xe_ggtt *ggtt;\n\tstruct xe_bo *bo;\n"
     "\tstruct xe_ggtt_node *node;\n\tu32 users;\n\tu32 epoch;\n};\n"
     "static LIST_HEAD(nmx_fbkeep_list);\n"
     "static u32 nmx_fbkeep_epoch;\n"
     "static u64 nmx_fbkeep_resume_fix;\n\n"
     "static struct nmx_fbkeep *nmx_fbkeep_find(struct xe_bo *bo)\n{\n"
     "\tstruct nmx_fbkeep *e;\n\n"
     "\tlist_for_each_entry(e, &nmx_fbkeep_list, link)\n\t\tif (e->bo == bo)\n\t\t\treturn e;\n"
     "\treturn NULL;\n}\n\n"
     "/* ggtt->lock held: a new kept node (pinned once by the caller's vma) */\n"
     "static bool nmx_fbkeep_add(struct xe_ggtt *ggtt, struct xe_bo *bo, struct xe_ggtt_node *node)\n{\n"
     "\tstruct nmx_fbkeep *e = kzalloc(sizeof(*e), GFP_KERNEL);\n\n"
     "\tif (!e)\n\t\treturn false;\n"
     "\te->ggtt = ggtt;\n\te->bo = bo;\n\te->node = node;\n\te->users = 1;\n\te->epoch = nmx_fbkeep_epoch;\n"
     "\tlist_add_tail(&e->link, &nmx_fbkeep_list);\n\treturn true;\n}\n\n"
     "/* ggtt->lock held: a pin reuses a kept node; true = whole mapping rewritten (first reuse after a resume) */\n"
     "static void nmx_fb_write_ggtt(struct xe_ggtt *ggtt, struct xe_bo *bo, u64 start, u32 size);\n"
     "static bool nmx_fbkeep_use(struct xe_ggtt *ggtt, struct xe_bo *bo, struct xe_ggtt_node *node)\n{\n"
     "\tstruct nmx_fbkeep *e = nmx_fbkeep_find(bo);\n\n"
     "\tif (!e || e->node != node)\n\t\treturn false;\n"
     "\te->users++;\n"
     "\tif (e->epoch == nmx_fbkeep_epoch)\n\t\treturn false;\n"
     "\tnmx_fb_write_ggtt(ggtt, bo, node->base.start, (u32)bo->size);\n"
     "\te->epoch = nmx_fbkeep_epoch;\n"
     "\tif (nmx_fbkeep_resume_fix++ < 16)\n"
     "\t\tprintk(\"NullMoth xe: lnl-0077 fb GGTT reuse: kept node of fb BO (%zu bytes) first used after resume: whole mapping rewritten (%llu)\\n\",\n"
     "\t\t       bo->size, nmx_fbkeep_resume_fix);\n"
     "\treturn true;\n}\n\n"
     "/* a plane's vma that used a kept node is unpinned */\n"
     "static void nmx_fbkeep_unpin(struct xe_bo *bo, struct xe_ggtt_node *node)\n{\n"
     "\tstruct xe_ggtt *ggtt = node->ggtt;\n\tstruct nmx_fbkeep *e;\n\n"
     "\tif (!ggtt)\n\t\treturn;\n"
     "\tmutex_lock(&ggtt->lock);\n"
     "\te = nmx_fbkeep_find(bo);\n"
     "\tif (e && e->node == node && e->users)\n\t\te->users--;\n"
     "\tmutex_unlock(&ggtt->lock);\n}\n\n"
     "/* xe_ttm_bo_destroy, before it removes bo->ggtt_node: unlist (the node stays the BO's and goes with it) */\n"
     "void nmx_fbreuse_bo_destroy(struct xe_bo *bo);\n"
     "void nmx_fbreuse_bo_destroy(struct xe_bo *bo)\n{\n"
     "\tstruct xe_ggtt *ggtt;\n\tstruct nmx_fbkeep *e;\n\n"
     "\tif ((bo->flags & XE_BO_FLAG_GGTT) || !bo->ggtt_node[0] || list_empty(&nmx_fbkeep_list))\n\t\treturn;\n"
     "\tggtt = xe_device_get_root_tile(xe_bo_device(bo))->mem.ggtt;\n"
     "\tmutex_lock(&ggtt->lock);\n"
     "\te = nmx_fbkeep_find(bo);\n"
     "\tif (e)\n\t\tlist_del(&e->link);\n"
     "\tmutex_unlock(&ggtt->lock);\n"
     "\tkfree(e);\n}\n\n"
     "/* xe_pm_suspend after xe_display_pm_suspend (planes unpinned): drop every kept node no vma holds */\n"
     "void nmx_fbreuse_suspend(struct xe_device *xe);\n"
     "void nmx_fbreuse_suspend(struct xe_device *xe)\n{\n"
     "\tstruct xe_ggtt *ggtt = xe_device_get_root_tile(xe)->mem.ggtt;\n"
     "\tstruct nmx_fbkeep *e, *n;\n\tLIST_HEAD(drop);\n\tu32 dropped = 0, busy = 0;\n\n"
     "\tif (!ggtt)\n\t\treturn;\n"
     "\tmutex_lock(&ggtt->lock);\n"
     "\tlist_for_each_entry_safe(e, n, &nmx_fbkeep_list, link) {\n"
     "\t\tif (e->ggtt != ggtt)\n\t\t\tcontinue;\n"
     "\t\tif (e->users) {\n\t\t\tbusy++;\t/* a plane still scans it out: kept, rewritten whole at its first reuse after resume */\n\t\t\tcontinue;\n\t\t}\n"
     "\t\tif (e->bo->ggtt_node[ggtt->tile->id] == e->node)\n"
     "\t\t\te->bo->ggtt_node[ggtt->tile->id] = NULL;\t/* the next pin maps fresh */\n"
     "\t\tlist_move_tail(&e->link, &drop);\n"
     "\t\tdropped++;\n"
     "\t}\n"
     "\tmutex_unlock(&ggtt->lock);\n"
     "\tlist_for_each_entry_safe(e, n, &drop, link) {\n"
     "\t\tlist_del(&e->link);\n"
     "\t\txe_ggtt_node_remove(e->node, false);\n"
     "\t\tkfree(e);\n"
     "\t}\n"
     "\tif (nmx_fbreuse_mode > 0 || dropped || busy)\n"
     "\t\tprintk(\"NullMoth xe: lnl-0077 fb GGTT reuse: dropped %u kept nodes at suspend (%u still in use kept)\\n\",\n"
     "\t\t       dropped, busy);\n}\n\n"
     "/* xe_pm_resume after xe_bo_restore_kernel: every node still kept is invalid until its whole mapping is rewritten */\n"
     "void nmx_fbreuse_resume(struct xe_device *xe);\n"
     "void nmx_fbreuse_resume(struct xe_device *xe)\n{\n"
     "\tstruct xe_ggtt *ggtt = xe_device_get_root_tile(xe)->mem.ggtt;\n"
     "\tstruct nmx_fbkeep *e;\n\tu32 n = 0;\n\n"
     "\tif (!ggtt)\n\t\treturn;\n"
     "\tmutex_lock(&ggtt->lock);\n"
     "\tnmx_fbkeep_epoch++;\n"
     "\tlist_for_each_entry(e, &nmx_fbkeep_list, link)\n\t\tif (e->ggtt == ggtt)\n\t\t\tn++;\n"
     "\tmutex_unlock(&ggtt->lock);\n"
     "\tif (nmx_fbreuse_mode > 0 || n)\n"
     "\t\tprintk(\"NullMoth xe: lnl-0077 fb GGTT reuse: resume invalidated %u kept nodes (epoch %u)\\n\", n, nmx_fbkeep_epoch);\n}\n\n"
     "static int __xe_pin_fb_vma_ggtt(const struct intel_framebuffer *fb,\n", 1),
    ("\t\t\tnmx_fbreuse_hit++;\n"
     "\t\t\tif (!nmx_fb_ggtt_current(ggtt, bo, vma->node->base.start, (u32)bo->size)) {\n",
     "\t\t\tnmx_fbreuse_hit++;\n"
     "\t\t\tif (nmx_fbkeep_use(ggtt, bo, vma->node)) {\n"
     "\t\t\t\t;\t/* lnl-0077: first reuse after a resume, whole mapping rewritten */\n"
     "\t\t\t} else if (!nmx_fb_ggtt_current(ggtt, bo, vma->node->base.start, (u32)bo->size)) {\n", 1),
    ("\t\t\tbo->ggtt_node[ggtt->tile->id] = vma->node;\n\t\t\tnmx_fbreuse_new++;\n",
     "\t\t\tif (nmx_fbkeep_add(ggtt, bo, vma->node)) {\t/* lnl-0077: listed, dropped at suspend */\n"
     "\t\t\t\tbo->ggtt_node[ggtt->tile->id] = vma->node;\n\t\t\t\tnmx_fbreuse_new++;\n\t\t\t}\n", 1),
    ("\telse if (!xe_ggtt_node_allocated(vma->bo->ggtt_node[tile_id]) ||\n"
     "\t\t vma->bo->ggtt_node[tile_id]->base.start != vma->node->base.start)\n"
     "\t\txe_ggtt_node_remove(vma->node, false);\n",
     "\telse if (!xe_ggtt_node_allocated(vma->bo->ggtt_node[tile_id]) ||\n"
     "\t\t vma->bo->ggtt_node[tile_id]->base.start != vma->node->base.start)\n"
     "\t\txe_ggtt_node_remove(vma->node, false);\n"
     "\telse if (!(vma->bo->flags & XE_BO_FLAG_GGTT))\n"
     "\t\tnmx_fbkeep_unpin(vma->bo, vma->node);\t/* lnl-0077 */\n", 1),
])
edit("xe_pm.c", [
    ("\txe_display_pm_suspend(xe);\n\n\t/* FIXME: Super racey... */\n",
     "\txe_display_pm_suspend(xe);\n\n"
     "\t{ extern void nmx_fbreuse_suspend(struct xe_device *xe); nmx_fbreuse_suspend(xe); }\t/* lnl-0077 */\n\n"
     "\t/* FIXME: Super racey... */\n", 1),
    ("\terr = xe_bo_restore_kernel(xe);\n\tif (err)\n\t\tgoto err;\n\n\txe_irq_resume(xe);\n",
     "\terr = xe_bo_restore_kernel(xe);\n\tif (err)\n\t\tgoto err;\n\n"
     "\t{ extern void nmx_fbreuse_resume(struct xe_device *xe); nmx_fbreuse_resume(xe); }\t/* lnl-0077 */\n\n"
     "\txe_irq_resume(xe);\n", 1),
])
edit("xe_bo.c", [
    ("\tfor_each_tile(tile, xe, id)\n\t\tif (bo->ggtt_node[id] && bo->ggtt_node[id]->base.size)\n\t\t\txe_ggtt_remove_bo(tile->mem.ggtt, bo);\n",
     "\t{ extern void nmx_fbreuse_bo_destroy(struct xe_bo *bo); nmx_fbreuse_bo_destroy(bo); }\t/* lnl-0077 */\n"
     "\tfor_each_tile(tile, xe, id)\n\t\tif (bo->ggtt_node[id] && bo->ggtt_node[id]->base.size)\n\t\t\txe_ggtt_remove_bo(tile->mem.ggtt, bo);\n", 1),
])
edit("display/xe_display.c", [
    ("\t\tif (!xe_ggtt_node_allocated(bo->ggtt_node[ggtt->tile->id]))\n\t\t\tcontinue;\n\t\txe_ggtt_map_bo(ggtt, bo);\n",
     "\t\tif (!xe_ggtt_node_allocated(bo->ggtt_node[ggtt->tile->id]))\n\t\t\tcontinue;\n"
     "\t\tif (!(bo->flags & XE_BO_FLAG_GGTT))\n\t\t\tcontinue;\t/* lnl-0077: a kept fb node (unpinned BO) is handled by nmx_fbreuse_resume */\n"
     "\t\txe_ggtt_map_bo(ggtt, bo);\n", 1),
])
print("framebuffer GGTT reuse suspend drop / resume invalidate (lnl-0077) applied")
# lnl-0097 (jkbuha): WHO OWNS THE GPU MEMORY. 2026-12-09 18:35 the 9350's wired memory rose 1.7 GB in 6 s with a burst
# of 20-61 MB binds, and killing the busiest GPU client (mediaanalysisd) gave back only 75 MB: the events had no pid.
# Each user BO now records the pid that created it (xe_gem_create_ioctl runs on the caller's thread, also through the
# IOKit DRM client), in padding after xe_bo.flags (no layout change). 'C' event = create (a handle, b size, c pid);
# 'F' c = the creator's pid (0 = kernel BO); override/xe/nmx_xe_debug.c keeps live bytes per pid for the heartbeat
# (" own=pid:MB/n ..."). A pooled BO (lnl-0069) handed to another file moves to the new pid.
edit("xe_bo_types.h", [("\t/** @flags: flags for this buffer object */\n\tu32 flags;\n",
    "\t/** @flags: flags for this buffer object */\n\tu32 flags;\n\tint nmx_pid;\t/* lnl-0097: pid of the creating ioctl, 0 kernel */\n", 1)])
edit("xe_bo.c", [
    ("\t{ extern void nmx_ev(char, u32, u64, u64); nmx_ev('F', bo->flags, bo->size, 0); }\n",
     "\t{ extern void nmx_ev(char, u32, u64, u64); extern void nmx_own_add(int, s64); nmx_ev('F', bo->flags, bo->size, (u64)bo->nmx_pid);\n"
     "\t  if (bo->nmx_pid) nmx_own_add(bo->nmx_pid, -(s64)bo->size); }\t/* lnl-0097 */\n", 1),
    ("\terr = drm_gem_handle_create(file, &bo->ttm.base, &handle);\n\tif (err)\n\t\tgoto out_bulk;\n\n\targs->handle = handle;\n",
     "\terr = drm_gem_handle_create(file, &bo->ttm.base, &handle);\n\tif (err)\n\t\tgoto out_bulk;\n\n\targs->handle = handle;\n"
     "\t{\t/* lnl-0097 */\n"
     "\t\textern void nmx_ev(char, u32, u64, u64); extern void nmx_own_add(int, s64); extern int proc_selfpid(void);\n"
     "\t\tint pid = proc_selfpid();\n"
     "\t\tif (pid > 0 && bo->nmx_pid != pid) {\n"
     "\t\t\tif (bo->nmx_pid)\n\t\t\t\tnmx_own_add(bo->nmx_pid, -(s64)bo->size);\n"
     "\t\t\tbo->nmx_pid = pid;\n\t\t\tnmx_own_add(pid, (s64)bo->size);\n\t\t}\n"
     "\t\tnmx_ev('C', handle, bo->size, (u64)pid);\n"
     "\t}\n", 1),
])
print("BO owner pid + per-pid live bytes (lnl-0097) applied")
