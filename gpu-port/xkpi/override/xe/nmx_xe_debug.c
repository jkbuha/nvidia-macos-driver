// SPDX-License-Identifier: MIT
/*
 * The xe half of debug.nmxgpu_dump (xnu/nmx_diag.cpp): prints what Linux would show in debugfs - GuC CT state, every
 * exec queue with its scheduler entity (queued jobs, the fence it waits on), the GuC's own queue print, each engine's
 * pending hardware fences and the memory-based interrupt page - to the kernel log, on demand.
 */
#include <linux/xarray.h>
#include <drm/drm_print.h>
#include <drm/drm_vblank.h>	/* lnl-0080: struct drm_vblank_crtc for the D line vb= field */
#include <drm/gpu_scheduler.h>
#include <drm/spsc_queue.h>

#include "xe_device.h"
#include "xe_exec_queue_types.h"
#include "xe_force_wake.h"
#include "xe_gt.h"
#include "xe_guc_ct.h"
#include "xe_guc_exec_queue_types.h"
#include "xe_guc_submit.h"
#include "xe_hw_engine_types.h"
#include "xe_hw_fence_types.h"
#include "xe_lrc.h"
#include "xe_mmio.h"
#include "regs/xe_reg_defs.h"
#include "nmx_xnu.h"

void nmx_xe_debug_register(struct xe_device *xe);

static struct xe_device *nmx_xe;

/* drm_info_printer goes through dev_printk's "%pV", which LinuxKPI's printk does not expand: format here instead */
static void dump_printfn(struct drm_printer *p, struct va_format *vaf)
{
	char buf[512];
	va_list ap;

	va_copy(ap, *vaf->va);
	vsnprintf(buf, sizeof(buf), vaf->fmt, ap);
	va_end(ap);
	printf("xe dump: %s", buf);
}

static void dump_puts(struct drm_printer *p, const char *str)
{
	printf("xe dump: %s", str);
}

static void dump_fence(struct drm_printer *p, const char *what, struct dma_fence *f)
{
	if (f == NULL) {
		drm_printf(p, "    %s: none\n", what);
		return;
	}
	drm_printf(p, "    %s: %s/%s seqno %llu flags 0x%lx signaled %d error %d\n", what,
		   f->ops->get_driver_name(f), f->ops->get_timeline_name(f), (unsigned long long)f->seqno,
		   f->flags, dma_fence_is_signaled(f), f->error);
}

static void dump_queue(struct drm_printer *p, struct xe_exec_queue *q)
{
	struct drm_gpu_scheduler *s = &q->guc->sched.base;
	struct drm_sched_entity *e = q->entity;
	struct drm_sched_job *j;
	int pending = 0;
	struct xe_lrc *lrc = q->lrc[0];

	list_for_each_entry(j, &s->pending_list, list)
		pending++;
	drm_printf(p, "  queue guc_id %u class %d flags 0x%lx state 0x%x | sched ready %d pause_submit %d credits %d/%u pending %d\n",
		   q->guc->id, q->class, (unsigned long)q->flags, atomic_read(&q->guc->state), s->ready, s->pause_submit,
		   atomic_read(&s->credit_count), s->credit_limit, pending);
	drm_printf(p, "    entity: queued %d stopped %d | lrc seqno %d start %d head %u tail %u\n",
		   spsc_queue_count(&e->job_queue), e->stopped, xe_lrc_seqno(lrc), xe_lrc_start_seqno(lrc),
		   xe_lrc_ring_head(lrc), lrc->ring.tail);
	dump_fence(p, "entity waits on", e->dependency);
	dump_fence(p, "last fence", q->last_fence);
}

static void nmx_xe_dump(void)
{
	struct xe_device *xe = nmx_xe;
	struct drm_printer p;
	struct xe_gt *gt;
	struct xe_tile *tile;
	u8 id;

	if (xe == NULL)
		return;
	p = (struct drm_printer){ .printfn = dump_printfn, .puts = dump_puts };
	for_each_tile(tile, xe, id) {
		if (tile->memirq.bo != NULL) {
			const u8 *src = tile->memirq.source.vaddr;
			char buf[256];
			int k = 0;

			for (int i = 0; i < 64 && k < 230; i++)
				if (src[i])
					k += snprintf(buf + k, sizeof(buf) - k, " %d=%02x", i, src[i]);
			buf[k] = 0;
			drm_printf(&p, "tile %u memirq source:%s\n", id, k ? buf : " all zero");
		}
	}
	for_each_gt(gt, xe, id) {
		struct xe_guc *guc = &gt->uc.guc;
		struct xe_hw_engine *hwe;
		enum xe_hw_engine_id hid;
		struct xe_exec_queue *q;
		unsigned long index;

		drm_printf(&p, "GT%u: irq enabled %d, submission stopped %d enabled %d\n", id,
			   atomic_read(&xe->irq.enabled), atomic_read(&guc->submission_state.stopped),
			   guc->submission_state.enabled);
		xe_guc_ct_print(&guc->ct, &p, false);
		mutex_lock(&guc->submission_state.lock);
		xa_for_each(&guc->submission_state.exec_queue_lookup, index, q)
			if (q->guc->id == index)
				dump_queue(&p, q);
		mutex_unlock(&guc->submission_state.lock);
		xe_guc_submit_print(guc, &p);
		for_each_hw_engine(hwe, gt, hid) {
			struct xe_hw_fence_irq *irq = hwe->fence_irq;
			struct list_head *l;
			int n = 0;

			if (irq == NULL)
				continue;
			spin_lock_irq(&irq->lock);
			list_for_each(l, &irq->pending)
				n++;
			spin_unlock_irq(&irq->lock);
			drm_printf(&p, "  engine %s: irq_offset %u, fence irq enabled %d, %d fences pending\n", hwe->name,
				   hwe->irq_offset, irq->enabled, n);
		}
	}
}

/*
 * For the nmxtrace heartbeat (xnu/nmx_pci.cpp): the interrupt registers, read without side effects, so a start whose
 * GPU interrupts stop shows whether the master unit is left disabled or a source is pending/masked. Display: pipe A
 * (ISR/IMR/IIR/IER at 0x44400), hot-plug (0x44470), GU misc IIR (0x444f8), display interrupt control (0x44200).
 */
extern int (*nmx_irq_state_hook)(char *buf, unsigned len);

static int nmx_xe_irq_state(char *buf, unsigned len)
{
	struct xe_device *xe = nmx_xe;
	struct xe_mmio *m;

	if (xe == NULL)
		return 0;
	m = xe_root_tile_mmio(xe);
#define R(off) xe_mmio_read32(m, XE_REG(off))
	return snprintf(buf, len, "tile 0x%08x gfx 0x%08x on %d | pipeA isr 0x%x imr 0x%x iir 0x%x ier 0x%x | "
			"hpd isr 0x%x imr 0x%x iir 0x%x ier 0x%x | gu_misc iir 0x%x | disp_ctl 0x%08x",
			R(0x190008), R(0x190010), atomic_read(&xe->irq.enabled),
			R(0x44400), R(0x44404), R(0x44408), R(0x4440c),
			R(0x44470), R(0x44474), R(0x44478), R(0x4447c), R(0x444f8), R(0x44200));
#undef R
}

/*
 * lnl-0011/0013 GT power heartbeat (boot argument nmxgthb=<seconds>, xnu/nmx_pci.cpp): per GT the C-state, the
 * RC6/MC6 residency counter and FORCEWAKE_ACK_GT (0x130044), read the way xe's own gtidle sysfs reads them.
 * Kept in NVRAM each tick so the start after a freeze shows whether a GT was entering or sitting in RC6.
 */
extern int (*nmx_gt_state_hook)(char *buf, unsigned len);

/*
 * lnl-0027: a lock-free ring of the last 1024 GPU events, filled from the xe paths fork_xe.py marks:
 * X exec ioctl (a = class | width<<8 | logical mask<<16, b = batch address, c = num batch), B vm-bind op (a = op | flags<<8
 * | handle<<16, b = GPU address, c = range), S GuC submit (a = guc id, b = ring tail, c = class), F BO destroy
 * (a = BO flags, b = size). Writers never block; a reader may see one slot mid-update.
 */
struct nmx_ev { u64 t, b, c; u32 a; char type; };
#define NMX_EV_N 4096u	/* lnl-0095: was 1024 (a VM teardown burst overflowed it) */
static struct nmx_ev nmx_ev_ring[NMX_EV_N];
static u64 nmx_ev_seq, nmx_ev_dumped;
extern uint64_t mach_absolute_time(void);
void nmx_ev(char type, u32 a, u64 b, u64 c);
/*
 * lnl-0095: no event is lost to a burst any more. When more events are pending than fit in a 250 ms slot, the older
 * ones go to /Users/Shared/nmx-evburst.txt and the evlog slot says "skipped <k> -> burst <n>". Every 1024 pending
 * events also kick a burst write at once (nmx_ev_kick_hook, a thread call in xnu/nmx_pci.cpp), so a burst that ends in
 * a freeze is on disk up to its last ~1000 events instead of losing the final 250 ms.
 * lnl-0096: normal use overflows a slot too (190-780 events, ~1.3 bursts/s), and 0095 wrote every burst as a full
 * space-padded 256 KiB slot (~330 KB/s of synced writes for ~15 KB of events each). Bursts are now packed back to back
 * in an 8 MiB ring, only the bytes used: "#b=<n> cal=<s.ms> up=<ms> seq=<first>-<last>", one event per line as in
 * nmx-evlog.txt, then "#e=<n>". Wrapping overwrites the oldest; a burst cut by a wrap has no header and is skipped by
 * reading header to "#e". The file is copied to .prev/.prev2 at boot (xnu/nmx_flight.cpp, per path since 0096).
 */
extern void (*nmx_ev_kick_hook)(void);	/* xnu/nmx_pci.cpp */
static int nmx_ev_dump_busy;
static u64 nmx_burst_n, nmx_burst_off, nmx_burst_bytes;
#define NMX_BURST_BUF (256u * 1024u)	/* NMX_EV_N events always fit (~45 bytes each) */
#define NMX_BURST_FILE (8ull << 20)
static char nmx_burst_buf[NMX_BURST_BUF];
void nmx_file_write_at(const char *path, long long off, const char *buf, size_t len);
static unsigned nmx_ev_fmt(char *buf, unsigned len, u64 s);
extern void clock_get_calendar_microtime(unsigned long *secs, unsigned int *microsecs);

/* dump_busy held: events [from, to) appended to the burst ring; returns the burst number */
static u64 nmx_ev_burst_locked(u64 from, u64 to)
{
	u64 b = nmx_burst_n++;
	unsigned long cs = 0;
	unsigned int cus = 0;
	clock_get_calendar_microtime(&cs, &cus);
	unsigned n = (unsigned)snprintf(nmx_burst_buf, NMX_BURST_BUF, "#b=%llu cal=%lu.%03u up=%llu seq=%llu-%llu\n",
					(unsigned long long)b, cs, cus / 1000u,
					(unsigned long long)(mach_absolute_time() / 1000000ull), (unsigned long long)from,
					(unsigned long long)to);
	for (u64 s = from; s < to && n + 96 < NMX_BURST_BUF; s++)
		n += nmx_ev_fmt(nmx_burst_buf + n, NMX_BURST_BUF - n, s);
	n += (unsigned)snprintf(nmx_burst_buf + n, NMX_BURST_BUF - n, "#e=%llu\n", (unsigned long long)b);
	if (nmx_burst_off + n > NMX_BURST_FILE)
		nmx_burst_off = 0;
	nmx_file_write_at("/Users/Shared/nmx-evburst.txt", (long long)nmx_burst_off, nmx_burst_buf, n);
	nmx_burst_off += n;
	nmx_burst_bytes += n;
	return b;
}

/*
 * lnl-0097: live user-BO bytes per creating pid (fork_xe.py: xe_gem_create_ioctl adds, xe_ttm_bo_destroy subtracts).
 * 64 slots; a slot frees itself when its pid holds nothing. Full table: the add is counted in nmx_own_lost.
 */
struct nmx_own { int pid; u32 n; s64 bytes; };
#define NMX_OWN_N 64
static struct nmx_own nmx_own_tab[NMX_OWN_N];
static DEFINE_SPINLOCK(nmx_own_lock);
static u64 nmx_own_lost;

void nmx_own_add(int pid, s64 delta)
{
	unsigned long fl;
	int i, freei = -1;

	spin_lock_irqsave(&nmx_own_lock, fl);
	for (i = 0; i < NMX_OWN_N; i++) {
		if (nmx_own_tab[i].pid == pid)
			break;
		if (freei < 0 && nmx_own_tab[i].pid == 0)
			freei = i;
	}
	if (i == NMX_OWN_N && delta > 0 && freei >= 0) {
		i = freei;
		nmx_own_tab[i].pid = pid;
		nmx_own_tab[i].n = 0;
		nmx_own_tab[i].bytes = 0;
	}
	if (i < NMX_OWN_N) {
		nmx_own_tab[i].bytes += delta;
		nmx_own_tab[i].n += delta > 0 ? 1 : -1;
		if (nmx_own_tab[i].n == 0 && nmx_own_tab[i].bytes == 0)
			nmx_own_tab[i].pid = 0;
	} else {
		nmx_own_lost++;
	}
	spin_unlock_irqrestore(&nmx_own_lock, fl);
}

/* the 8 largest holders, " own=pid:MB/n,... +rest MB lost=k" */
static int nmx_own_fmt(char *buf, unsigned len)
{
	struct nmx_own t[NMX_OWN_N];
	unsigned long fl;
	unsigned n = 0;
	s64 rest = 0;
	int i, j;
	u64 lost;

	spin_lock_irqsave(&nmx_own_lock, fl);
	memcpy(t, nmx_own_tab, sizeof(t));
	lost = nmx_own_lost;
	spin_unlock_irqrestore(&nmx_own_lock, fl);
	for (i = 0; i < NMX_OWN_N; i++)	/* selection sort by bytes, largest first */
		for (j = i + 1; j < NMX_OWN_N; j++)
			if (t[j].pid && (!t[i].pid || t[j].bytes > t[i].bytes)) {
				struct nmx_own x = t[i]; t[i] = t[j]; t[j] = x;
			}
	n += snprintf(buf + n, len - n, " own=");
	for (i = 0; i < NMX_OWN_N && t[i].pid && n < len; i++) {
		if (i < 8)
			n += snprintf(buf + n, len - n, "%s%d:%lld/%u", i ? "," : "", t[i].pid,
				      (long long)(t[i].bytes >> 20), t[i].n);
		else
			rest += t[i].bytes;
	}
	if (n < len)
		n += snprintf(buf + n, len - n, " +%lldM lost=%llu", (long long)(rest >> 20), (unsigned long long)lost);
	return (int)(n < len ? n : len);
}

/* the kick's thread call: every pending event to a burst slot */
static void nmx_ev_burst_now(void)
{
	if (__atomic_exchange_n(&nmx_ev_dump_busy, 1, __ATOMIC_ACQUIRE))
		return;
	u64 end = __atomic_load_n(&nmx_ev_seq, __ATOMIC_ACQUIRE), from = nmx_ev_dumped;
	if (end - from > NMX_EV_N)
		from = end - NMX_EV_N;
	if (end > from) {
		nmx_ev_burst_locked(from, end);
		nmx_ev_dumped = end;
	}
	__atomic_store_n(&nmx_ev_dump_busy, 0, __ATOMIC_RELEASE);
}

void nmx_ev(char type, u32 a, u64 b, u64 c)
{
	u64 s = __atomic_fetch_add(&nmx_ev_seq, 1, __ATOMIC_RELAXED);
	if (((s + 1 - __atomic_load_n(&nmx_ev_dumped, __ATOMIC_RELAXED)) & 1023) == 0 && nmx_ev_kick_hook)
		nmx_ev_kick_hook();	/* lnl-0095 */
	struct nmx_ev *e = &nmx_ev_ring[s % NMX_EV_N];
	e->type = 0;
	e->t = mach_absolute_time();
	e->a = a;
	e->b = b;
	e->c = c;
	__atomic_store_n(&e->type, type, __ATOMIC_RELEASE);
}

/* the newest events since the last dump (at most what fits), oldest first: "<seq> <ms> <T> a b c" */
static unsigned nmx_ev_fmt(char *buf, unsigned len, u64 s)
{
	struct nmx_ev *e = &nmx_ev_ring[s % NMX_EV_N];
	char t = __atomic_load_n(&e->type, __ATOMIC_ACQUIRE);
	int k = snprintf(buf, len, "%llu %llu %c %x %llx %llx\n", (unsigned long long)s,
			 (unsigned long long)(e->t / 1000000ull), t ? t : '?', e->a, (unsigned long long)e->b,
			 (unsigned long long)e->c);
	return k < 0 ? 0 : (k >= (int)len ? len - 1 : (unsigned)k);
}

static int nmx_xe_ev_dump(char *buf, unsigned len)
{
	if (__atomic_exchange_n(&nmx_ev_dump_busy, 1, __ATOMIC_ACQUIRE))
		return snprintf(buf, len, "dump busy (burst write)\n");	/* lnl-0095: events stay pending */
	u64 end = __atomic_load_n(&nmx_ev_seq, __ATOMIC_ACQUIRE), from = nmx_ev_dumped, s = from;
	unsigned n = 0, fit = len / 48;
	if (end - from > NMX_EV_N)
		from = end - NMX_EV_N;
	if (end - from > fit) {
		u64 to = end - fit + 1;
		u64 b = nmx_ev_burst_locked(from, to);	/* lnl-0095: the older ones to the burst file */

		n += snprintf(buf + n, len - n, "skipped %llu -> burst %llu\n", (unsigned long long)(to - from),
			      (unsigned long long)b);
		from = to;
	}
	for (s = from; s < end && n + 48 < len; s++)
		n += nmx_ev_fmt(buf + n, len - n, s);
	nmx_ev_dumped = s;
	__atomic_store_n(&nmx_ev_dump_busy, 0, __ATOMIC_RELEASE);
	return (int)n;
}

/* lnl-0052: the newest events from a caller-owned cursor, at most max of them; does not move nmx_ev_dumped */
static int nmx_xe_ev_peek(char *buf, unsigned len, u64 *cursor, unsigned max)
{
	u64 end = __atomic_load_n(&nmx_ev_seq, __ATOMIC_ACQUIRE), from = *cursor, s;
	unsigned n = 0;
	if (len == 0)
		return 0;
	buf[0] = 0;
	if (end - from > NMX_EV_N)
		from = end - NMX_EV_N;
	if (end - from > max) {
		n += snprintf(buf + n, len - n, "skip %llu\n", (unsigned long long)(end - max - from));
		from = end - max;
	}
	for (s = from; s < end && n + 48 < len; s++) {
		struct nmx_ev *e = &nmx_ev_ring[s % NMX_EV_N];
		char t = __atomic_load_n(&e->type, __ATOMIC_ACQUIRE);
		n += snprintf(buf + n, len - n, "%llu %llu %c %x %llx %llx\n", (unsigned long long)s,
			      (unsigned long long)(e->t / 1000000ull), t ? t : '?', e->a, (unsigned long long)e->b,
			      (unsigned long long)e->c);
	}
	*cursor = s;
	return (int)n;
}

static int nmx_xe_gt_state(char *buf, unsigned len)
{
	struct xe_device *xe = nmx_xe;
	struct xe_gt *gt;
	unsigned n = 0;
	u8 id;

	if (xe == NULL || len == 0)
		return 0;
	buf[0] = 0;
	for_each_gt(gt, xe, id) {
		if (n >= len)
			break;
		/* Xe2 (as xe_guc_pc_c_status): C-state from MTL_MIRROR_TARGET_WP1 (0xc60, per-GT, MTL_CC_MASK bits 12:9: 0 C0,
		 * 3 C6); residency GT_GFX_RC6 (0x138108) for render, MTL_MEDIA_MC6 (0x138048) for media */
		u32 wp1 = xe_mmio_read32(&gt->mmio, XE_REG(0xc60));
		n += snprintf(buf + n, len - n, "|%u:%x %x %x", id, (wp1 >> 9) & 0xf,
			      xe_mmio_read32(&gt->mmio, XE_REG(xe_gt_is_media_type(gt) ? 0x138048 : 0x138108)),
			      xe_mmio_read32(&gt->mmio, XE_REG(0x130044)));
		/* lnl-0026: actual GT frequency in MHz (MTL_MIRROR_TARGET_WP1 CAGF 8:0, x50/3), GuC status (GUC_STATUS
		 * 0xc000), and for each engine of this GT that the heartbeat names: ring head/tail/ACTHD. A ring whose
		 * head and ACTHD stop moving while its tail is ahead is an engine that stopped executing. */
		n += snprintf(buf + n, len - n, " f%u g%x", (wp1 & 0x1ff) * 50 / 3,
			      xe_mmio_read32(&gt->mmio, XE_REG(0xc000)));
		{	/* lnl-0027: engine registers read 0 while their power well sleeps; hold forcewake for the reads */
			unsigned int fw_ref = xe_force_wake_get(gt_to_fw(gt), XE_FORCEWAKE_ALL);
			static const u32 rcs[] = {0x2000, 0x1a000, 0x22000}, media[] = {0x1c0000, 0x1c8000, 0x1d0000};
			const u32 *b = xe_gt_is_media_type(gt) ? media : rcs;
			for (int e = 0; e < 3 && n < len; e++)
				n += snprintf(buf + n, len - n, " %c%x/%x/%x", "rcbvwe"[(xe_gt_is_media_type(gt) ? 3 : 0) + e],
					      xe_mmio_read32(&gt->mmio, XE_REG(b[e] + 0x34)) & 0x1ffffc,
					      xe_mmio_read32(&gt->mmio, XE_REG(b[e] + 0x30)) & 0x1ffff8,
					      xe_mmio_read32(&gt->mmio, XE_REG(b[e] + 0x74)));
			if (n < len)
				n += snprintf(buf + n, len - n, " fw%x", fw_ref);
			xe_force_wake_put(gt_to_fw(gt), fw_ref);
		}
	}
	/* lnl-0026: display power: DC_STATE_EN (0x45504) and power well status (PWR_WELL_CTL2 0x45404) */
	if (n < len)
		n += snprintf(buf + n, len - n, "|dc%x pw%x", xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x45504)),
			      xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x45404)));
	/* pipe A frame counter (PIPE_FRMCOUNT 0x70040): still counting means the display kept scanning out */
	if (n < len)
		n += snprintf(buf + n, len - n, "|f%x", xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x70040)));
	/* lnl-0030: pipe A plane 1: PLANE_CTL (0x70180), PLANE_SURF (0x7019c), PLANE_SURFLIVE (0x701ac) - which buffer the
	   panel scans after a resume */
	if (n < len)
		n += snprintf(buf + n, len - n, "|pc%x ps%x pl%x", xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x70180)),
			      xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x7019c)),
			      xe_mmio_read32(xe_root_tile_mmio(xe), XE_REG(0x701ac)));
	return (int)n;
}


/* lnl-0015: the interrupt source counters kept by dg1_irq_handler (fork_xe.py), cumulative, nonzero only:
 * a=all n=none(spurious) d=display g=gu_misc M<bit>=master_ctl D<bit>=DE ctl P<bit>=pipe A IIR
 * e<class>.<inst>=count/vec-or po=DE port IIR or mo=DE misc IIR or */
extern unsigned int nmx_ic_all, nmx_ic_none, nmx_ic_disp, nmx_ic_gu, nmx_ic_mst[32], nmx_ic_de[32], nmx_ic_pa[32];
extern unsigned int nmx_ic_eng[8][16], nmx_ic_vec[8][16], nmx_ic_port_or, nmx_ic_misc_or;
extern int (*nmx_irq_src_hook)(char *buf, unsigned len);

static int nmx_xe_irq_src(char *buf, unsigned len)
{
	unsigned n = 0;
	int b, c, i;

#define P(...) do { if (n < len) n += snprintf(buf + n, len - n, __VA_ARGS__); } while (0)
	P("irq a=%u n=%u d=%u g=%u", nmx_ic_all, nmx_ic_none, nmx_ic_disp, nmx_ic_gu);
	for (b = 0; b < 32; b++)
		if (nmx_ic_mst[b])
			P(" M%d=%u", b, nmx_ic_mst[b]);
	for (b = 0; b < 32; b++)
		if (nmx_ic_de[b])
			P(" D%d=%u", b, nmx_ic_de[b]);
	for (b = 0; b < 32; b++)
		if (nmx_ic_pa[b])
			P(" P%d=%u", b, nmx_ic_pa[b]);
	for (c = 0; c < 8; c++)
		for (i = 0; i < 16; i++)
			if (nmx_ic_eng[c][i])
				P(" e%d.%d=%u/%x", c, i, nmx_ic_eng[c][i], nmx_ic_vec[c][i]);
	P(" po=%x mo=%x", nmx_ic_port_or, nmx_ic_misc_or);
	{	/* lnl-0017: memory, in MB: k=kmalloc/malloc pg=page-pool backing pf=page-pool free pages tp=TTM pool pages bo=live BOs/MB */
		extern int64_t nmx_malloc_bytes, nmx_pg_backing_pages;
		extern long nmx_bo_live, nmx_bo_bytes;
		extern unsigned int nmx_pg_free_count(void);
		extern unsigned long nmx_ttm_pool_pages(void);
		P(" mem k=%lld pg=%lld pf=%u tp=%lu bo=%ld/%ld", (long long)(nmx_malloc_bytes >> 20), (long long)(nmx_pg_backing_pages >> 8),
		  nmx_pg_free_count(), nmx_ttm_pool_pages(), nmx_bo_live, nmx_bo_bytes >> 20);
	}
	{	/* lnl-0020: GPU PTE address check: null/ok/FREE/UNKNOWN/unpinned-user, then the last anomalies */
		extern uint64_t nmx_ptec_n[5];
		struct nmx_ptec_rec { uint64_t addr; uint32_t kind, level, why, ref; };
		extern struct nmx_ptec_rec nmx_ptec_last[8];
		extern uint32_t nmx_ptec_head;
		uint32_t h = nmx_ptec_head, q;
		P(" ptec %llu/%llu/F%llu/U%llu/P%llu", nmx_ptec_n[0], nmx_ptec_n[1], nmx_ptec_n[2], nmx_ptec_n[3], nmx_ptec_n[4]);
		for (q = 0; q < 3 && q < h; q++) {
			struct nmx_ptec_rec *r = &nmx_ptec_last[(h - 1 - q) & 7];
			P(" [%u:%llx k%u l%u r%u]", r->why, r->addr, r->kind, r->level, r->ref);
		}
	}
	{	/* lnl-0022: free quarantine pages, use-after-free hits (poison changed) and the last one */
		extern unsigned int nmx_q_count;
		extern uint64_t nmx_uaf_count, nmx_uaf_pa, nmx_uaf_val;
		extern uint32_t nmx_uaf_off;
		P(" q=%u uaf=%llu", nmx_q_count, nmx_uaf_count);
		{	extern uint64_t nmx_pg_trim_chunks, nmx_pg_trim_passes;	/* lnl-0100: chunks returned / trim passes */
			{ extern unsigned int nmx_pg_nchunks; P(" pgtrim=%lluM/%llu ch=%u", nmx_pg_trim_chunks * 2, nmx_pg_trim_passes, nmx_pg_nchunks); } }
		extern uint64_t nmx_df_count, nmx_df_pa, nmx_df_ra0, nmx_df_ra1;
		extern uint32_t nmx_df_kind;
		P(" df=%llu", nmx_df_count);
		if (nmx_df_count)
			P(" [df pa=%llx k=%u ra=%llx/%llx]", nmx_df_pa, nmx_df_kind, nmx_df_ra0, nmx_df_ra1);
		if (nmx_uaf_count)
			P(" [uaf pa=%llx off=%x val=%llx]", nmx_uaf_pa, nmx_uaf_off, nmx_uaf_val);
	}
	{	/* lnl-0019: fictitious page records, live user pins / pinned pages */
		extern int64_t nmx_pg_fict, nmx_pin_live, nmx_pin_pages;
		P(" fict=%lld pin=%lld/%lld", (long long)nmx_pg_fict, (long long)nmx_pin_live, (long long)nmx_pin_pages);
	}
	{	/* lnl-0095: closing-VM userptr waits before unpin: count / pins kept / longest wait us */
		extern u64 nmx_uclose_waits, nmx_uclose_kept, nmx_uclose_max_us;
		P(" uclose=%llu/%llu/%llu", (unsigned long long)nmx_uclose_waits, (unsigned long long)nmx_uclose_kept,
		  (unsigned long long)nmx_uclose_max_us);
		if (n < len)
			n += nmx_own_fmt(buf + n, len - n);	/* lnl-0097 */
		/* lnl-0096: bursts written / KiB written to nmx-evburst.txt */
		P(" bst=%llu/%lluK", (unsigned long long)nmx_burst_n, (unsigned long long)(nmx_burst_bytes >> 10));
	}
	{	/* lnl-0094: system memory state, page records freed, slow allocations */
		extern int nmx_vm_state(char *buf, unsigned len);
		char vs[160];

		if (nmx_vm_state(vs, sizeof(vs)) > 0)
			P("%s", vs);
	}
	{	/* lnl-0018: the 5 malloc types holding the most, in KB */
		struct nmx_mt { struct nmx_mt *ks_next; unsigned long ks_version; const char *ks_shortdesc; volatile unsigned long long ks_inuse; };
		extern struct nmx_mt *nmx_malloc_types;
		struct nmx_mt *top[5] = { 0 }, *t;
		int k, j;
		for (t = nmx_malloc_types; t; t = t->ks_next)
			for (k = 0; k < 5; k++)
				if (!top[k] || (long long)t->ks_inuse > (long long)top[k]->ks_inuse) {
					for (j = 4; j > k; j--)
						top[j] = top[j - 1];
					top[k] = t;
					break;
				}
		for (k = 0; k < 5 && top[k]; k++)
			P(" %s=%lld", top[k]->ks_shortdesc, (long long)top[k]->ks_inuse >> 10);
	}
	{	/* lnl-0016: GuC-to-host messages per GT: h<gt> r=responses f=fast-path then action=count (0x1xxxx = fast path) */
		extern unsigned int nmx_g2h_act[2][10], nmx_g2h_cnt[2][10], nmx_g2h_resp[2], nmx_g2h_fast[2];
		for (c = 0; c < 2; c++) {
			P(" h%d r=%u f=%u", c, nmx_g2h_resp[c], nmx_g2h_fast[c]);
			for (i = 0; i < 10; i++)
				if (nmx_g2h_cnt[c][i])
					P(" %x=%u", nmx_g2h_act[c][i], nmx_g2h_cnt[c][i]);
		}
	}
#undef P
	return (int)(n < len ? n : len - 1);
}

/*
 * lnl-0033: display/backlight state every 250 ms in the event log (nmx_pci.cpp ev_writer). Start-up freezes: the
 * picture freezes, ~1 s later the backlight jumps to full, then the machine hangs - full brightness means the PWM
 * block lost its programming. Backlight PWM (BXT_BLC_PWM_CTL/FREQ/DUTY 0xc8250/4/8), panel power (PP_STATUS/
 * PP_CONTROL 0xc7200/4), DC state (0x45504), power wells (0x45404), pipe A transcoder conf (0x70008), frame counter
 * (0x70040), plane 1 live surface (0x701ac), DE pipe A / misc IIR (0x44408 / 0x44468).
 */
/*
 * lnl-0081: boot-arg nmxdisppoll = how much display MMIO the 250 ms D line may read (our own reads can wake the
 * display out of DC5/DC6/PSR 4 times a second):
 *   1 (default, absent) = as lnl-0080: ~20 display registers per line
 *   0 = no display register at all: "D poll=off" + software fields only (ps= vb=<enabled>/<refcount> fl= dd= vbget= pwget=)
 *   2 = only EDP_PSR_STATUS (one register): "D poll=psr psr=<status>" + the same software fields
 * Read once; printed once at register time ("lnl-0081 nmxdisppoll=").
 */
static int nmx_disppoll = 1;

static void nmx_disppoll_init(struct xe_device *xe)
{
	extern int PE_parse_boot_argn(const char *, void *, int);
	int v = 1;
	bool has = PE_parse_boot_argn("nmxdisppoll", &v, sizeof(v));

	if (!has || v < 0 || v > 2)
		v = 1;
	nmx_disppoll = v;
	drm_info(&xe->drm, "lnl-0081 nmxdisppoll=%d%s: evlog D line reads %s\n", v, has ? " (boot-arg)" : "",
		 v == 0 ? "NO display registers (software counters only)" :
		 v == 2 ? "only EDP_PSR_STATUS" : "all its display registers (lnl-0080 behaviour)");
}

/*
 * lnl-0081: the vblank / DC_off call-site table of drm_vblank.c (nmx_cs_note), printed with drm_info at most every
 * 30 s and only when something was recorded since the previous print. Software only. Return addresses are printed
 * raw and as a signed delta from nmx_cs_note's run-time address (ref=): file address = nm address of _nmx_cs_note in
 * the built NMXGPU + delta, then atos -o NMXGPU -arch x86_64 <file address> (the kext's __TEXT vmaddr is 0).
 */
struct nmx_cs_ent {
	unsigned int state, kind;
	void *ra0, *ra1;
	unsigned int count, extra;
	unsigned long long last_ms;
};
#define NMX_CS_N 32
extern struct nmx_cs_ent nmx_cs_tab[NMX_CS_N];
extern unsigned int nmx_cs_total[4], nmx_cs_lost, nmx_cs_gen;
void nmx_cs_note(unsigned int kind, void *ra0, void *ra1, int extra);

static void nmx_cs_print(struct xe_device *xe)
{
	static unsigned int last_gen;
	static u64 last_ns;
	u64 now = ktime_get_ns();
	unsigned int gen = READ_ONCE(nmx_cs_gen);
	uintptr_t ref = (uintptr_t)&nmx_cs_note;
	static const char *const kn[3] = { "vblank_get", "dcoff_grab", "vblank_on" };
	int i;

	if (last_ns && now - last_ns < 30000000000ull)
		return;
	last_ns = now;
	if (gen == last_gen)
		return;
	last_gen = gen;
	drm_info(&xe->drm, "lnl-0081 cs: up=%llums vbget=%u vben=%u pwget=%u dcx=%u lost=%u ref=%lx (= _nmx_cs_note)\n",
		 (unsigned long long)(now / 1000000ull), nmx_cs_total[0], nmx_cs_total[1], nmx_cs_total[2],
		 nmx_cs_total[3], nmx_cs_lost, (unsigned long)ref);
	for (i = 0; i < NMX_CS_N; i++) {
		struct nmx_cs_ent *e = &nmx_cs_tab[i];
		uintptr_t a0, a1;

		if (READ_ONCE(e->state) != 2)
			continue;
		a0 = (uintptr_t)e->ra0;
		a1 = (uintptr_t)e->ra1;
		drm_info(&xe->drm, "lnl-0081 cs[%d] %s n=%u x=%u last=%llums ra0=%lx d0=%c%lx ra1=%lx d1=%c%lx\n", i,
			 e->kind < 3 ? kn[e->kind] : "?", READ_ONCE(e->count), READ_ONCE(e->extra),
			 READ_ONCE(e->last_ms), (unsigned long)a0, a0 >= ref ? '+' : '-',
			 (unsigned long)(a0 >= ref ? a0 - ref : ref - a0), (unsigned long)a1, a1 >= ref ? '+' : '-',
			 (unsigned long)(a1 >= ref ? a1 - ref : ref - a1));
	}
}

/* lnl-0081: the D line fields that need no register read (ps= vb=<en>/<ref> fl= dd= vbget= pwget=), for nmxdisppoll 0/2 */
static int nmx_xe_disp_sw(struct xe_device *xe, char *buf, unsigned len, int n)
{
	extern unsigned int nmx_psr_cnt[8];
	extern int nmx_fb_dd_state(char *buf, int len);
	static unsigned int last_fl;
	static u64 last_t;
	u64 now = ktime_get_ns();
	unsigned int fl = nmx_psr_cnt[6], rate = 0;
	int ven = -1, vref = -1;

	if (n > 0 && n < (int)len)
		n += snprintf(buf + n, len - n, " ps=a%u/f%u/e%u/d%u/i%u/l%u/x%u sw=%u", nmx_psr_cnt[0], nmx_psr_cnt[2],
			      nmx_psr_cnt[3], nmx_psr_cnt[4], nmx_psr_cnt[5], nmx_psr_cnt[6], nmx_psr_cnt[7],
			      nmx_psr_cnt[1]);
	if (last_t && now > last_t)
		rate = (unsigned int)div64_u64((u64)(fl - last_fl) * 1000000000ull, now - last_t);
	last_fl = fl;
	last_t = now;
	if (xe->drm.vblank != NULL && xe->drm.num_crtcs > 0) {
		ven = READ_ONCE(xe->drm.vblank[0].enabled) ? 1 : 0;
		vref = atomic_read(&xe->drm.vblank[0].refcount);
	}
	if (n > 0 && n < (int)len)
		n += snprintf(buf + n, len - n, " vb=%d/%d fl=%u", ven, vref, rate);
	if (n > 0 && n < (int)len)
		n += nmx_fb_dd_state(buf + n, (int)len - n);
	return n;
}

static int nmx_xe_disp(char *buf, unsigned len)
{
	struct xe_device *xe = nmx_xe;
	struct xe_mmio *m;
	int n;

	if (xe == NULL)
		return 0;
	nmx_cs_print(xe);	/* lnl-0081: software only */
	m = xe_root_tile_mmio(xe);
#define R(a) xe_mmio_read32(m, XE_REG(a))
	if (nmx_disppoll != 1) {	/* lnl-0081: no display MMIO (0) or EDP_PSR_STATUS only (2) */
		extern unsigned int nmx_psr_trans;
		u32 o = nmx_psr_trans <= 3 ? nmx_psr_trans * 0x1000 : 0;

		if (nmx_disppoll == 2)
			n = snprintf(buf, len, "D poll=psr psr=%x", R(0x60840 + o));
		else
			n = snprintf(buf, len, "D poll=off");
		n = nmx_xe_disp_sw(xe, buf, len, n);
		goto cs;
	}
	n = snprintf(buf, len, "D bl=%x/%x/%x pp=%x/%x dc=%x pw=%x tc=%x fc=%x sl=%x iir=%x/%x",
		     R(0xc8250), R(0xc8254), R(0xc8258), R(0xc7200), R(0xc7204), R(0x45504), R(0x45404),
		     R(0x70008), R(0x70040), R(0x701ac), R(0x44408), R(0x44468));
	/*
	 * lnl-0079: PSR state of the transcoder PSR was last enabled on (A until then; eDP is on A on LNL), raw
	 * reads like the fields above (display 20 has no EDP transcoder; TGL+ registers are per transcoder at
	 * 0x60000 + 0x1000 * trans): psr=EDP_PSR_STATUS(0x60840)/EDP_PSR_CTL(0x60800)/SW exits (intel_psr_exit),
	 * p2=EDP_PSR2_STATUS(0x60940)/EDP_PSR2_CTL(0x60900), pe=PSR_EVENT(0x60848, sticky exit reasons, never
	 * cleared by us), pc=EDP_PSR_PERF_CNT(0x60844) & 0xffffff, ps=intel_psr.c counters a(ctivate) f(orced
	 * hw-tracking exit) e(nable) d(isable) i(nvalidate) l(flush) x(aux error irq).
	 */
	if (n > 0 && n < (int)len) {
		extern unsigned int nmx_psr_cnt[8], nmx_psr_trans;
		u32 o = nmx_psr_trans <= 3 ? nmx_psr_trans * 0x1000 : 0;
		n += snprintf(buf + n, len - n, " psr=%x/%x/%u p2=%x/%x pe=%x pc=%x ps=a%u/f%u/e%u/d%u/i%u/l%u/x%u",
			      R(0x60840 + o), R(0x60800 + o), nmx_psr_cnt[1], R(0x60940 + o), R(0x60900 + o),
			      R(0x60848 + o), R(0x60844 + o) & 0xffffff, nmx_psr_cnt[0], nmx_psr_cnt[2], nmx_psr_cnt[3],
			      nmx_psr_cnt[4], nmx_psr_cnt[5], nmx_psr_cnt[6], nmx_psr_cnt[7]);
	}
	/*
	 * lnl-0080: vb=<DRM vblank enabled on CRTC 0>/<its vblank refcount>/<pipe A vblank irq unmasked: DE pipe A IMR
	 * (0x44404) bit 0 clear>, fl=<intel_psr_flush calls per second since the previous D line>, then the bridge's
	 * duplicate-frame drop state dd= (override/src/nmx_fb_bridge.c, boot-arg nmxpsrfix). Appended after the lnl-0079
	 * fields, which keep their format.
	 */
	if (n > 0 && n < (int)len) {
		extern unsigned int nmx_psr_cnt[8];
		extern int nmx_fb_dd_state(char *buf, int len);
		static unsigned int last_fl;
		static u64 last_t;
		u64 now = ktime_get_ns();
		unsigned int fl = nmx_psr_cnt[6], rate = 0;
		int ven = -1, vref = -1;

		if (last_t && now > last_t)
			rate = (unsigned int)div64_u64((u64)(fl - last_fl) * 1000000000ull, now - last_t);
		last_fl = fl;
		last_t = now;
		if (xe->drm.vblank != NULL && xe->drm.num_crtcs > 0) {
			ven = READ_ONCE(xe->drm.vblank[0].enabled) ? 1 : 0;
			vref = atomic_read(&xe->drm.vblank[0].refcount);
		}
		n += snprintf(buf + n, len - n, " vb=%d/%d/%d fl=%u", ven, vref, (R(0x44404) & 1) ? 0 : 1, rate);
		if (n > 0 && n < (int)len)
			n += nmx_fb_dd_state(buf + n, (int)len - n);
	}
cs:
	/* lnl-0081: vblank gets/0->1 enables, DC_off grabs/DC_off 0->1 (drm_vblank.c nmx_cs_note), software counters */
	if (n > 0 && n < (int)len)
		n += snprintf(buf + n, len - n, " vbget=%u/%u pwget=%u/%u", nmx_cs_total[0], nmx_cs_total[1],
			      nmx_cs_total[2], nmx_cs_total[3]);
	if (n >= 0 && n < (int)len - 1)
		n += snprintf(buf + n, len - n, "\n");
#undef R
	return n < (int)len ? n : (int)len - 1;
}

/* lnl-0060: pipe A display interrupt state for the flip-stall log: DE pipe A IIR/IMR/IER (0x44408/0x44404/0x4440c),
 * frame counter (0x70040), transcoder conf (0x70008), plane 1 live surface (0x701ac). Display registers, read-only,
 * no forcewake (outside the GT forcewake domains), no locks. */
static int nmx_xe_de(char *buf, unsigned len)
{
	struct xe_device *xe = nmx_xe;
	struct xe_mmio *m;
	int n;

	if (xe == NULL || len == 0)
		return 0;
	m = xe_root_tile_mmio(xe);
#define R(a) xe_mmio_read32(m, XE_REG(a))
	n = snprintf(buf, len, " de iir=%x imr=%x ier=%x frm=%x conf=%x surf=%x",
		     R(0x44408), R(0x44404), R(0x4440c), R(0x70040), R(0x70008), R(0x701ac));
#undef R
	return n < (int)len ? n : (int)len - 1;
}

/* lnl-0054: per-GT actual frequency (MTL_MIRROR_TARGET_WP1 0xc60 CAGF 8:0 x50/3 MHz, as xe_guc_pc_get_act_freq on
 * Xe2 - no forcewake) and the raw RC6/MC6 residency counter (GT_GFX_RC6 0x138108 render, MTL_MEDIA_MC6 0x138048 media;
 * 1.28 us units) for the UDP power line: " gt<id>=<MHz>/<rc6 raw hex>". Register reads only, no locks. */
static int nmx_xe_pwr(char *buf, unsigned len)
{
	struct xe_device *xe = nmx_xe;
	struct xe_gt *gt;
	unsigned n = 0;
	u8 id;

	if (xe == NULL || len == 0)
		return 0;
	buf[0] = 0;
	for_each_gt(gt, xe, id) {
		if (n + 32 >= len)
			break;
		u32 wp1 = xe_mmio_read32(&gt->mmio, XE_REG(0xc60));
		u32 rc6 = xe_mmio_read32(&gt->mmio, XE_REG(xe_gt_is_media_type(gt) ? 0x138048 : 0x138108));
		n += snprintf(buf + n, len - n, " gt%u=%u/%x", id, (wp1 & 0x1ff) * 50 / 3, rc6);
	}
	return n < len ? (int)n : (int)len - 1;
}

void nmx_xe_debug_register(struct xe_device *xe)
{
	nmx_xe = xe;
	nmx_disppoll_init(xe);	/* lnl-0081 */
	nmx_irq_state_hook = nmx_xe_irq_state;
	nmx_gt_state_hook = nmx_xe_gt_state;
	{ extern int (*nmx_ev_dump_hook)(char *, unsigned); nmx_ev_dump_hook = nmx_xe_ev_dump; }   /* lnl-0027 */
	{ extern int (*nmx_ev_peek_hook)(char *, unsigned, u64 *, unsigned); nmx_ev_peek_hook = nmx_xe_ev_peek; }   /* lnl-0052 */
	{ extern void (*nmx_ev_burst_hook)(void); nmx_ev_burst_hook = nmx_ev_burst_now; }   /* lnl-0095 */
	{ extern void (*nmx_ev_hook)(char, u32, u64, u64); nmx_ev_hook = nmx_ev; }   /* lnl-0074: evlog for xnu/nmx_mm.cpp */
	{ extern int (*nmx_pwr_hook)(char *, unsigned); nmx_pwr_hook = nmx_xe_pwr; }   /* lnl-0054 */
	{ extern int (*nmx_disp_hook)(char *, unsigned); nmx_disp_hook = nmx_xe_disp; }   /* lnl-0033 */
	{ extern int (*nmx_xe_de_hook)(char *, unsigned); nmx_xe_de_hook = nmx_xe_de; }   /* lnl-0060 */
	nmx_irq_src_hook = nmx_xe_irq_src;
	nmx_xnu_set_dump_hook(nmx_xe_dump);
}
