// SPDX-License-Identifier: MIT
/*
 * xe userptr on macOS: the process's pages behind a userptr VMA, pinned and DMA-mapped for the GPU.
 *
 * Intel's xe_hmm.c faults the range in with Linux HMM (hmm_range_fault) and relies on MMU notifiers to learn when
 * the CPU mapping changes, holding no pin. xnu has neither, so this version pins the pages instead
 * (get_user_pages_remote -> the port's IOMemoryDescriptor wiring) and keeps them pinned until the sg table is freed:
 * the GPU can never see pages the process gave back. The port's notifier sequence never advances (see
 * linux/mmu_notifier.h), so a populated range stays valid until xe frees it, as it does when the VMA is destroyed.
 *
 * The sg table holds one page per entry: the port's records for a process's pages are separate objects, so the
 * entries must not be walked with page-pointer arithmetic as merged runs would be.
 */
#include <linux/mm.h>
#include <linux/scatterlist.h>
#include <linux/dma-mapping.h>
#include <linux/slab.h>
#include <linux/dma-resv.h>
#include <linux/jiffies.h>

#include "xe_hmm.h"
#include "xe_vm.h"
#include "xe_bo.h"
#include "xe_pat.h"
#include "xe_device.h"

/* lnl-0073: bsdcompat/src/nmx_page.c (same layout there) */
struct nmx_gup_info {
	u64 pa_min, pa_max;
	u32 runs, nonram, alias, shared, ro;
};
int nmx_user_pages_pin_info(void *mm, uintptr_t start, int npages, int write, struct page **pages,
			    struct nmx_gup_info *gi);
void nmx_ev(char type, u32 a, u64 b, u64 c);
extern int proc_selfpid(void);

/*
 * lnl-0075: boot-arg nmxguppat=<index> puts every userptr VMA's PTEs on that PAT index instead of the one userspace
 * asked for (ANV: 1 = 1-way coherent, L3 WB). Only an index with at least 1-way coherency is taken (userptr needs it):
 * on Xe2 e.g. 2 = 2-way WB, 4 = 1-way L3 UC/L4 WB, 5 = 1-way UC, 7 = 2-way L3 UC/L4 WB. Default -1 = unchanged.
 */
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
static int nmx_guppat = -2;
static void nmx_userptr_pat(struct xe_vma *vma, struct xe_device *xe)
{
	if (nmx_guppat == -2) {
		/* lnl-0076: Xe2 defaults to PAT 5 (1-way coherent, L3 UC, L4 UC): with ANV's PAT 1 (L3 WB) two VMs
		 * reading/writing the same userptr pages froze the 9350; PAT 5 ran clean. nmxguppat=-1 = userspace's index. */
		int v = GRAPHICS_VER(xe) >= 20 ? 5 : -1;

		if (!PE_parse_boot_argn("nmxguppat", &v, sizeof(v)))
			v = GRAPHICS_VER(xe) >= 20 ? 5 : -1;
		if (v >= 0 && (v >= xe->pat.n_entries || !xe_pat_index_get_coh_mode(xe, (u16)v))) {
			printk("NullMoth xe: lnl-0075 nmxguppat=%d refused (not a coherent PAT index), keeping userspace's\n", v);
			v = -1;
		}
		nmx_guppat = v;
		printk("NullMoth xe: lnl-0076 nmxguppat=%d (%s)\n", v, v >= 0 ? "userptr PTEs forced to this PAT index" : "userptr PAT as requested");
	}
	if (nmx_guppat >= 0)
		vma->pat_index = (u16)nmx_guppat;
}

static enum dma_data_direction userptr_dir(struct xe_vma *vma)
{
	return xe_vma_read_only(vma) ? DMA_TO_DEVICE : DMA_BIDIRECTIONAL;
}

void xe_hmm_userptr_unmap(struct xe_userptr_vma *uvma)
{
	struct xe_userptr *userptr = &uvma->userptr;
	struct xe_vma *vma = &uvma->vma;
	struct xe_device *xe = xe_vma_vm(vma)->xe;

	mutex_lock(&userptr->unmap_mutex);
	if (userptr->sg && userptr->mapped)
		dma_unmap_sgtable(xe->drm.dev, userptr->sg, userptr_dir(vma), 0);
	userptr->mapped = false;
	mutex_unlock(&userptr->unmap_mutex);
}

/* drops the pins: one put per page, one page per entry */
static void userptr_unpin(struct sg_table *st)
{
	struct scatterlist *sg;
	unsigned int i;

	for_each_sg(st->sgl, sg, st->orig_nents, i)
		if (sg_page(sg) != NULL)
			put_page(sg_page(sg));
}

/*
 * lnl-0095: a closing VM (process exit or device close) destroys its userptr VMAs with no fence (xe_vm_close_and_put
 * -> xe_vma_destroy(vma, NULL)): the pins used to be dropped at once, while the VM's page tables still mapped the
 * pages and the just-killed exec queues could still be running on the GPU. xnu hands an unwired page straight to its
 * next user, so a late GPU write landed in someone else's memory. On Linux the pages are not pinned, and the MMU
 * notifier that releases them first waits for the VM's GPU work (vma_userptr_invalidate: dma_resv_wait_timeout on
 * the VM's reservation, BOOKKEEP). Here the same wait runs before the unpin of a closed VM's userptr, up to 5 s.
 * Should it time out, the pins are kept for good (pages stay wired: a leak, never a stale write) and it is reported.
 * evlog 'Y': a = 0 waited / 1 timed out (pins kept) / 2 error, b = wait in us, c = pages.
 * Freezes of 2026-12-09: userspace stalled ~20-36 s by a live diskutil verify, then on resume a burst of hundreds of
 * page-table BO frees (a VM teardown) and the Mac stopped dead within 250 ms.
 */
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
u64 nmx_uclose_waits, nmx_uclose_kept, nmx_uclose_max_us;

void xe_hmm_userptr_free_sg(struct xe_userptr_vma *uvma)
{
	struct xe_userptr *userptr = &uvma->userptr;
	struct xe_vm *vm = xe_vma_vm(&uvma->vma);
	bool keep_pins = false;

	xe_assert(vm->xe, userptr->sg);
	if (xe_vm_is_closed(vm)) {
		const uint64_t t0 = mach_absolute_time();
		long t = dma_resv_wait_timeout(xe_vm_resv(vm), DMA_RESV_USAGE_BOOKKEEP, false, msecs_to_jiffies(5000));
		uint64_t ns;

		absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
		__atomic_add_fetch(&nmx_uclose_waits, 1, __ATOMIC_RELAXED);
		if (ns / 1000 > nmx_uclose_max_us)
			nmx_uclose_max_us = ns / 1000;
		nmx_ev('Y', t > 0 ? 0 : t == 0 ? 1 : 2, ns / 1000, userptr->sg->orig_nents);
		if (t <= 0) {
			keep_pins = true;
			if (__atomic_add_fetch(&nmx_uclose_kept, 1, __ATOMIC_RELAXED) <= 32)
				printf("lnl-0095: closing VM's userptr (%u pages): GPU still busy after %llu ms (%ld), pins kept\n",
				       userptr->sg->orig_nents, (unsigned long long)(ns / 1000000), t);
		} else if (ns > 100000000ULL) {
			printf("lnl-0095: closing VM's userptr (%u pages) waited %llu ms for the GPU before unpinning\n",
			       userptr->sg->orig_nents, (unsigned long long)(ns / 1000000));
		}
	}
	xe_hmm_userptr_unmap(uvma);
	if (!keep_pins)
		userptr_unpin(userptr->sg);
	sg_free_table(userptr->sg);
	userptr->sg = NULL;
}

int xe_hmm_userptr_populate_range(struct xe_userptr_vma *uvma, bool is_mm_mmap_locked)
{
	struct xe_userptr *userptr = &uvma->userptr;
	struct xe_vma *vma = &uvma->vma;
	struct xe_vm *vm = xe_vma_vm(vma);
	struct mm_struct *mm = userptr->notifier.mm;
	u64 start = xe_vma_userptr(vma);
	unsigned long npages = xe_vma_size(vma) >> PAGE_SHIFT;
	bool write = !xe_vma_read_only(vma);
	unsigned long seq;
	struct page **pages;
	struct scatterlist *sg;
	unsigned int i;
	long pinned;
	int ret;
	struct nmx_gup_info gi = {};

	if (vma->gpuva.flags & XE_VMA_DESTROYED)
		return 0;

	/* already populated for the current mapping */
	seq = mmu_interval_read_begin(&userptr->notifier);
	if (seq == userptr->notifier_seq)
		return 0;

	if (userptr->sg)
		xe_hmm_userptr_free_sg(uvma);

	pages = kvmalloc_array(npages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return -ENOMEM;

	if (!mmget_not_zero(mm)) {
		ret = -EFAULT;
		goto free_pages;
	}
	/* lnl-0073: the port's pin directly (what get_user_pages_remote calls), keeping what it found */
	pinned = nmx_user_pages_pin_info(mm, start, (int)npages, write, pages, &gi);
	mmput(mm);
	if (pinned >= 0)
		nmx_userptr_pat(vma, vm->xe);	/* lnl-0075: before any PTE of this VMA is written */
	{
		u16 pat = vma->pat_index;
		u64 c = (u64)npages | ((u64)pat << 32) | ((u64)xe_pat_index_get_coh_mode(vm->xe, pat) << 40) |
			((u64)gi.ro << 48) | ((u64)write << 52) | (pinned < 0 ? 1ULL << 56 : 0);

		/* P: a = pid, b = user address, c = npages | pat<<32 | coh<<40 | ro<<48 | write<<52 | failed<<56;
		 * p: a = physical runs, b = lowest PA, c = highest PA; q: a = pages outside RAM, b = port-owned pages
		 * (alias), c = pages already pinned elsewhere */
		nmx_ev('P', (u32)proc_selfpid(), start, c);
		/*
		 * lnl-0091: pins of the x86_64 shared region (dyld shared cache, [0x7ff800000000, user top)) are file-backed
		 * system code; a GPU write into them, or a stale GPU mapping after unpin, would explain the recurring decmpfs
		 * "Verification failed" in the OS cryptex. Also note write pins that fell back to read-only wiring (the GPU PTE
		 * stays writable). First 64 of each are printed; totals in "lnl-0091 pinwatch" every 1024 pins.
		 */
		{
			static u64 nmx_pin_all, nmx_pin_shr, nmx_pin_rofb;
			const u64 end = start + ((u64)npages << PAGE_SHIFT);
			const bool shr = end > 0x7ff800000000ULL && start < 0x7ffffffff000ULL;
			const bool rofb = write && gi.ro;
			u64 all = __atomic_add_fetch(&nmx_pin_all, 1, __ATOMIC_RELAXED);
			if (shr && __atomic_add_fetch(&nmx_pin_shr, 1, __ATOMIC_RELAXED) <= 64)
				printf("lnl-0091 pinwatch: SHARED-REGION pin pid %d 0x%llx + %lu pages write %d ro %u pinned %ld\n",
				       proc_selfpid(), (unsigned long long)start, npages, (int)write, gi.ro, pinned);
			if (rofb && __atomic_add_fetch(&nmx_pin_rofb, 1, __ATOMIC_RELAXED) <= 64)
				printf("lnl-0091 pinwatch: write pin wired READ-ONLY pid %d 0x%llx + %lu pages (GPU PTE writable)\n",
				       proc_selfpid(), (unsigned long long)start, npages);
			if ((all & 1023) == 0)
				printf("lnl-0091 pinwatch: %llu pins, %llu in the shared region, %llu write-pins wired read-only\n",
				       (unsigned long long)all, (unsigned long long)__atomic_load_n(&nmx_pin_shr, __ATOMIC_RELAXED),
				       (unsigned long long)__atomic_load_n(&nmx_pin_rofb, __ATOMIC_RELAXED));
		}
		if (pinned >= 0) {
			nmx_ev('p', gi.runs, gi.pa_min, gi.pa_max);
			nmx_ev('q', gi.nonram, gi.alias, gi.shared);
		} else {
			nmx_ev('q', gi.nonram, gi.alias, gi.shared);	/* refused (nmxgupstrict / nmxgupnoshare) or failed */
		}
	}
	if (pinned < 0 || (unsigned long)pinned != npages)
		printf("xe userptr: pinning 0x%llx + %lu pages (%s) failed: %ld\n", (unsigned long long)start, npages,
		       write ? "write" : "read", pinned);
	if (pinned < 0) {
		ret = pinned;
		goto free_pages;
	}
	if ((unsigned long)pinned != npages) {
		release_pages(pages, pinned);
		ret = -EFAULT;
		goto free_pages;
	}

	ret = sg_alloc_table(&userptr->sgt, npages, GFP_KERNEL);
	if (ret)
		goto unpin;
	for_each_sg(userptr->sgt.sgl, sg, npages, i)
		sg_set_page(sg, pages[i], PAGE_SIZE, 0);

	ret = dma_map_sgtable(vm->xe->drm.dev, &userptr->sgt, write ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE,
			      DMA_ATTR_SKIP_CPU_SYNC | DMA_ATTR_NO_KERNEL_MAPPING);
	if (ret)
		goto free_st;

	ret = down_read_interruptible(&vm->userptr.notifier_lock);
	if (ret)
		goto unmap;
	mutex_lock(&userptr->unmap_mutex);
	userptr->mapped = true;
	mutex_unlock(&userptr->unmap_mutex);
	userptr->sg = &userptr->sgt;
	userptr->notifier_seq = seq;
	up_read(&vm->userptr.notifier_lock);
	kvfree(pages);
	return 0;

unmap:
	dma_unmap_sgtable(vm->xe->drm.dev, &userptr->sgt, write ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE, 0);
free_st:
	sg_free_table(&userptr->sgt);
unpin:
	release_pages(pages, npages);
free_pages:
	kvfree(pages);
	return ret;
}
