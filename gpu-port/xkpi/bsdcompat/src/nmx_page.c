/*
 * FreeBSD's physical-page API (vm_page) on xnu, for LinuxKPI's alloc_pages/page_address/get_page/put_page.
 *
 * xnu gives kexts no page array and no direct map, so every page handed out is a struct vm_page this file creates:
 *   - single pages come from 2 MB chunks of wired kernel memory (nmx_xnu_mem_alloc), carved page by page and
 *     recycled through a free list; a chunk is returned to the system when all its pages are free again;
 *   - multi-page, 32-bit-DMA, or explicitly contiguous requests get one physically contiguous run of their own.
 * Every page is registered by physical page number, so PHYS_TO_VM_PAGE and PHYS_TO_DMAP work for all of them.
 * Pages start wired once (ref_count 1); the last unwire frees them, which is LinuxKPI's put_page/__free_page rule.
 * A physical address the port never allocated (kmalloc memory reached through virt_to_page, GPU BAR pages) gets a
 * "fictitious" record on demand; those carry no backing allocation and are never freed to a pool.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/lock.h>
#include <sys/mutex.h>
#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_object.h>
#include <vm/vm_pager.h>
#include <vm/pmap.h>

int nmx_malloc_note_contig(void *addr, size_t size, struct malloc_type *type);
void nmx_malloc_forget_contig(void *addr);
#include <vm/vm_extern.h>
#include <machine/cpufunc.h>
#include "nmx_xnu.h"

MALLOC_DEFINE(M_NMXPAGE, "nmxpage", "page records");

#define CHUNK_PAGES 512                    /* 2 MB of 4 KB pages */
#define REG_BUCKETS 65536                  /* page registry hash: page frame number -> struct vm_page */
#define DMA32_LIMIT 0xffffffffULL

enum backing_kind { BK_CHUNK = 1, BK_RUN = 2, BK_FICTITIOUS = 3 };

struct backing {
    int kind;
    void *handle;                          /* nmx_xnu_mem_alloc handle */
    void *kva;
    size_t npages;
    u_int live;                            /* pages handed out and not yet freed */
    u_int nfree;                           /* lnl-0100: BK_CHUNK pages on the free list (not handed out, not quarantined) */
    TAILQ_HEAD(, vm_page) fq;              /* lnl-0101: this chunk's free pages (through plinks.q) */
    struct backing *next;                  /* chunk list */
    struct vm_page pages[];                /* BK_CHUNK / BK_RUN: one record per page */
};

struct reg_entry {
    vm_paddr_t pfn;
    struct vm_page *m;
    struct reg_entry *next;
};

static struct reg_entry **reg_table;
static lck_spin_t *pg_lock;               /* registry, chunk list and free list */
static struct backing *chunks;
/* free single pages. lnl-0100: a TAILQ through plinks.q; the quarantine FIFO still links through plinks.s.ss, and a
 * page is on one list or the other, never both.
 * lnl-0101: one free list per chunk (backing.fq) instead of one global list. The global LIFO handed out the most
 * recently freed page wherever it was, so live pages ended up spread over every chunk: on the 9350 ~300 MB of free
 * pages sat in chunks that each still held a few live pages, and none could be returned (lnl-0100 only returns a
 * chunk whose 512 pages are all free). Pages now come from one chunk at a time (cur_chunk), and when it runs out the
 * next is the FULLEST chunk that still has a free page. Mostly-free chunks are taken last, so they drain to empty and
 * the trim can return them. */
static u_int free_count;                  /* free pages over all chunks */
static struct backing *cur_chunk;         /* lnl-0101: the chunk single pages come from (pg_lock) */
u_int nmx_pg_nchunks;                     /* lnl-0101: BK_CHUNK chunks held, for the heartbeat */
/* lnl-0100: chunk trim (pg_trim_run, below) */
typedef struct thread_call *nmx_thread_call_t;
extern nmx_thread_call_t thread_call_allocate(void (*func)(void *, void *), void *param0);
extern int thread_call_enter_delayed(nmx_thread_call_t call, uint64_t deadline);
extern int thread_call_cancel(nmx_thread_call_t call);
extern void IOSleep(unsigned int milliseconds);
extern int thread_call_free(nmx_thread_call_t call);
extern void clock_interval_to_deadline(uint32_t interval, uint32_t scale_factor, uint64_t *result);
#define NMX_PG_TRIM_BATCH 32               /* chunks (64 MB) released per pass; the next pass follows 50 ms later */
static nmx_thread_call_t pg_trim_tc;
static int pg_trim_armed;                  /* under pg_lock */
static u_int pg_keep;                      /* free pages kept as a reserve; 0 = never trim */
uint64_t nmx_pg_trim_chunks, nmx_pg_trim_passes;   /* for the heartbeat */
static void pg_trim_run(void *p0, void *p1);
static void q_poison(void *kva);
static struct vm_page *q_head, *q_tail;
extern u_int nmx_q_count;
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
int64_t nmx_pg_backing_pages;   /* lnl-0017: pages of wired memory the page pool holds */
u_int nmx_pg_free_count(void);
u_int nmx_pg_free_count(void) { return free_count; }
int64_t nmx_pg_fict, nmx_pin_live, nmx_pin_pages;   /* lnl-0019: fictitious records, live user pins, pinned pages */
static uint64_t pages_live;                /* pages currently handed out (all kinds) */

static unsigned reg_bucket(vm_paddr_t pfn)
{
    return (unsigned)((pfn ^ (pfn >> 16)) & (REG_BUCKETS - 1));
}

static void reg_insert_locked(struct vm_page *m, struct reg_entry *e)
{
    vm_paddr_t pfn = m->phys_addr >> PAGE_SHIFT;
    unsigned b = reg_bucket(pfn);
    e->pfn = pfn;
    e->m = m;
    e->next = reg_table[b];
    reg_table[b] = e;
}

static struct reg_entry *reg_remove_locked(vm_paddr_t pfn)
{
    unsigned b = reg_bucket(pfn);
    for (struct reg_entry **pp = &reg_table[b]; *pp; pp = &(*pp)->next) {
        if ((*pp)->pfn == pfn) {
            struct reg_entry *e = *pp;
            *pp = e->next;
            return e;
        }
    }
    return NULL;
}

static struct vm_page *reg_find_locked(vm_paddr_t pfn)
{
    for (struct reg_entry *e = reg_table[reg_bucket(pfn)]; e; e = e->next)
        if (e->pfn == pfn)
            return e->m;
    return NULL;
}

int nmx_page_init(void)
{
    pg_lock = lck_spin_alloc_init(nmx_lck_grp, LCK_ATTR_NULL);
    reg_table = malloc(sizeof(*reg_table) * REG_BUCKETS, M_NMXPAGE, M_WAITOK | M_ZERO);
    {   /* lnl-0100 */
        extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
        int mb = 64;
        (void)PE_parse_boot_argn("nmxpgkeep", &mb, sizeof(mb));
        pg_keep = mb > 0 ? (u_int)mb * 256u : 0;   /* 256 pages per MB */
        if (pg_keep)
            pg_trim_tc = thread_call_allocate(pg_trim_run, NULL);
        printf("NullMoth xkpi: page pool returns free 2 MB chunks above a %d MB reserve%s\n", mb > 0 ? mb : 0,
               pg_keep ? "" : " (off: nmxpgkeep=0)");
    }
    return (pg_lock && reg_table) ? 0 : ENOMEM;
}

static void page_record_init(struct vm_page *m, struct backing *bk, vm_paddr_t pa, void *kva)
{
    bzero(m, sizeof(*m));
    m->phys_addr = pa;
    m->nmx_kva = kva;
    m->nmx_alloc = bk;
    m->oflags = VPO_UNMANAGED;
    m->md.pat_mode = VM_MEMATTR_WRITE_BACK;
}

/* registers every page of a new backing; the registry entries are allocated before taking the spin lock */
static int backing_register(struct backing *bk)
{
    struct reg_entry *ents = malloc(sizeof(*ents) * bk->npages, M_NMXPAGE, M_WAITOK);
    if (ents == NULL)
        return ENOMEM;
    lck_spin_lock(pg_lock);
    for (size_t i = 0; i < bk->npages; i++)
        reg_insert_locked(&bk->pages[i], &ents[i]);
    lck_spin_unlock(pg_lock);
    return 0;
}

/* removes a backing's pages from the registry (lock held); returns the registry entry array for freeing */
static struct reg_entry *backing_unregister_locked(struct backing *bk)
{
    struct reg_entry *first = NULL;
    for (size_t i = 0; i < bk->npages; i++) {
        struct reg_entry *e = reg_remove_locked(bk->pages[i].phys_addr >> PAGE_SHIFT);
        if (i == 0)
            first = e;
    }
    return first;   /* entries were allocated as one array whose first element maps page 0 */
}

static struct backing *backing_alloc(int kind, size_t npages, int contiguous, uint64_t max_phys, size_t align)
{
    struct backing *bk = malloc(sizeof(*bk) + sizeof(struct vm_page) * npages, M_NMXPAGE, M_WAITOK | M_ZERO);
    if (bk == NULL)
        return NULL;
    bk->kind = kind;
    bk->npages = npages;
    extern void nmx_note_slow_alloc(const char *what, uint64_t t0, size_t size, int nowait, void *ra);
    uint64_t t0 = mach_absolute_time();
    bk->kva = nmx_xnu_mem_alloc(npages * PAGE_SIZE, contiguous, max_phys, align, &bk->handle);
    nmx_note_slow_alloc(contiguous ? "page run" : "page chunk", t0, npages * PAGE_SIZE, 0, __builtin_return_address(0));   /* lnl-0094 */
    if (bk->kva == NULL) {
        free(bk, M_NMXPAGE);
        return NULL;
    }
    for (size_t i = 0; i < npages; i++) {
        void *kva = (char *)bk->kva + i * PAGE_SIZE;
        page_record_init(&bk->pages[i], bk, nmx_xnu_kva_to_phys(kva), kva);
    }
    if (backing_register(bk) != 0) {
        nmx_xnu_mem_free(bk->handle);
        free(bk, M_NMXPAGE);
        return NULL;
    }
    __atomic_fetch_add(&nmx_pg_backing_pages, (int64_t)npages, __ATOMIC_RELAXED);
    return bk;
}

static void backing_release(struct backing *bk)
{
    __atomic_fetch_sub(&nmx_pg_backing_pages, (int64_t)bk->npages, __ATOMIC_RELAXED);
    lck_spin_lock(pg_lock);
    struct reg_entry *ents = backing_unregister_locked(bk);
    lck_spin_unlock(pg_lock);
    free(ents, M_NMXPAGE);
    nmx_xnu_mem_free(bk->handle);
    free(bk, M_NMXPAGE);
}

/* ---- allocation --------------------------------------------------------------------------------------------------- */

/*
 * lnl-0022 free quarantine + poison: a freed pool page is filled with 0x5a and flushed to memory, then waits
 * NMX_Q_NS before reuse. When it leaves the quarantine its cache lines are flushed and it is compared with the
 * poison: any difference was written after the page was freed (the GPU through a stale mapping, or a CPU bug).
 */
#define NMX_Q_NS 2000000000ULL
extern uint64_t mach_absolute_time(void);
extern void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
static struct vm_page *q_head, *q_tail;
u_int nmx_q_count;
uint64_t nmx_uaf_count, nmx_uaf_pa, nmx_uaf_val;
uint32_t nmx_uaf_off;

static void q_flush(void *kva)
{
    for (size_t o = 0; o < PAGE_SIZE; o += 64)
        __builtin_ia32_clflush((char *)kva + o);
    __builtin_ia32_mfence();
}

static void q_poison(void *kva)
{
    memset(kva, 0x5a, PAGE_SIZE);
    q_flush(kva);
}

/* pg_lock held: moves up to 64 pages whose quarantine is over to the free list, checking the poison */
static void q_release_locked(void)
{
    uint64_t now = mach_absolute_time();
    for (int n = 0; n < 64 && q_head && now - q_head->nmx_freed_at >= NMX_Q_NS; n++) {
        struct vm_page *m = q_head;
        q_head = (struct vm_page *)(uintptr_t)m->plinks.s.ss.sle_next;
        if (q_head == NULL)
            q_tail = NULL;
        nmx_q_count--;
        if (m->nmx_kva) {
            q_flush(m->nmx_kva);
            const uint64_t *w = m->nmx_kva;
            for (size_t i = 0; i < PAGE_SIZE / 8; i++)
                if (w[i] != 0x5a5a5a5a5a5a5a5aULL) {
                    nmx_uaf_count++;
                    nmx_uaf_pa = m->phys_addr;
                    nmx_uaf_off = (uint32_t)(i * 8);
                    nmx_uaf_val = w[i];
                    break;
                }
        }
        struct backing *b = m->nmx_alloc;
        TAILQ_INSERT_HEAD(&b->fq, m, plinks.q);
        free_count++;
        b->nfree++;
    }
}

/* lnl-0101, pg_lock held: the fullest chunk with at least PICK_MIN free pages, else the fullest with any, else NULL.
 * O(chunks), run only when the current chunk runs dry; PICK_MIN keeps that to at most once per PICK_MIN pages while
 * chunks with a page or two free remain (they still fill up once nothing roomier is left). */
#define PICK_MIN 32
static struct backing *pick_chunk_locked(void)
{
    struct backing *best = NULL, *any = NULL;
    for (struct backing *b = chunks; b; b = b->next) {
        if (b->kind != BK_CHUNK || b->nfree == 0)
            continue;
        if (b->nfree >= PICK_MIN && (best == NULL || b->nfree < best->nfree))
            best = b;
        if (any == NULL || b->nfree < any->nfree)
            any = b;
    }
    return best ? best : any;
}

static struct vm_page *single_alloc(void)
{
    for (;;) {
        lck_spin_lock(pg_lock);
        q_release_locked();
        struct backing *b = cur_chunk;
        if (b == NULL || b->nfree == 0)
            b = cur_chunk = pick_chunk_locked();
        struct vm_page *m = b ? TAILQ_FIRST(&b->fq) : NULL;
        if (m) {
            TAILQ_REMOVE(&b->fq, m, plinks.q);
            free_count--;
            b->nfree--;
            b->live++;
            pages_live++;
            lck_spin_unlock(pg_lock);
            m->plinks.s.ss.sle_next = NULL;
            return m;
        }
        lck_spin_unlock(pg_lock);

        struct backing *bk = backing_alloc(BK_CHUNK, CHUNK_PAGES, 0, 0, PAGE_SIZE);
        if (bk == NULL)
            return NULL;
        lck_spin_lock(pg_lock);
        bk->next = chunks;
        chunks = bk;
        TAILQ_INIT(&bk->fq);
        for (size_t i = 0; i < bk->npages; i++) {
            TAILQ_INSERT_TAIL(&bk->fq, &bk->pages[i], plinks.q);   /* lnl-0101: hand out in address order */
            free_count++;
        }
        bk->nfree = (u_int)bk->npages;
        nmx_pg_nchunks++;
        if (cur_chunk == NULL || cur_chunk->nfree == 0)
            cur_chunk = bk;
        lck_spin_unlock(pg_lock);
    }
}

static void page_prepare(struct vm_page *m, int req)
{
    m->ref_count = 1;               /* every page starts wired once; LinuxKPI always asks for wired pages */
    m->flags = 0;
    m->md.pat_mode = VM_MEMATTR_WRITE_BACK;
    if (req & VM_ALLOC_ZERO)
        bzero(m->nmx_kva, PAGE_SIZE);
}

vm_page_t vm_page_alloc_noobj(int req)
{
    struct vm_page *m = single_alloc();
    if (m)
        page_prepare(m, req);
    return m;
}

vm_page_t vm_page_alloc_noobj_contig(int req, u_long npages, vm_paddr_t low, vm_paddr_t high, u_long alignment,
                                     vm_paddr_t boundary, vm_memattr_t memattr)
{
    /* a single page with no address limit can come from the chunk pool; any limit needs its own placed run */
    if (npages == 1 && high >= BUS_SPACE_MAXADDR && alignment <= PAGE_SIZE)
        return vm_page_alloc_noobj(req);
    struct backing *bk = backing_alloc(BK_RUN, npages, 1, high, alignment > PAGE_SIZE ? alignment : PAGE_SIZE);
    if (bk == NULL)
        return NULL;
    lck_spin_lock(pg_lock);
    bk->live = (u_int)npages;
    pages_live += npages;
    lck_spin_unlock(pg_lock);
    for (u_long i = 0; i < npages; i++) {
        page_prepare(&bk->pages[i], req);
        bk->pages[i].md.pat_mode = memattr;
    }
    return &bk->pages[0];
}

/*
 * lnl-0025: a page freed while it is already free (in the quarantine or on the free list, flag 0x8000) is a double
 * free: counted, the page address and the two callers above us kept for the heartbeat, and the free refused, so
 * live counts stay right. A free of a page that was freed and then handed out again cannot be told apart here.
 */
uint64_t nmx_df_count, nmx_df_pa, nmx_df_ra0, nmx_df_ra1;
uint32_t nmx_df_kind;

/*
 * lnl-0100: give fully free 2 MB chunks back to the system. Until now a chunk was only released at unload, so every
 * burst of GPU allocations (mediaanalysisd took 1.15 GB in a few seconds on 2026-12-09) left its pages wired in the
 * free list for the rest of the boot: 1.9 GB free-but-wired the morning after. A freed pool page now schedules
 * pg_trim_run (a thread call, may block) once the quarantine has had time to expire; it moves expired quarantine
 * pages to the free list in batches of 64 (lock dropped between batches: the poison check reads each page), then
 * unlinks chunks whose 512 pages are all on the free list, keeping a reserve of pg_keep free pages, and releases them
 * outside the lock. The 2 s quarantine and its poison check are unchanged: a page is only ever returned after it.
 * Boot argument nmxpgkeep=<MB> sets the reserve (default 64); nmxpgkeep=0 turns trimming off (lnl-0099 behaviour).
 */

static void pg_trim_arm_ms(uint32_t ms)
{
    uint64_t dl;
    clock_interval_to_deadline(ms, 1000000, &dl);   /* ms in ns */
    thread_call_enter_delayed(pg_trim_tc, dl);
}

static void pg_trim_run(void *p0, void *p1)
{
    (void)p0; (void)p1;
    for (int i = 0; i < 65536; i++) {      /* expired quarantine -> free list, 64 pages per lock hold */
        lck_spin_lock(pg_lock);
        u_int before = nmx_q_count;
        q_release_locked();
        u_int after = nmx_q_count;
        lck_spin_unlock(pg_lock);
        if (after == before)
            break;
    }
    struct backing *rel = NULL;
    u_int nrel = 0;
    lck_spin_lock(pg_lock);
    pg_trim_armed = 0;
    for (struct backing **pp = &chunks; *pp && nrel < NMX_PG_TRIM_BATCH; ) {
        struct backing *bk = *pp;
        if (free_count < pg_keep + bk->npages)
            break;
        if (bk->kind == BK_CHUNK && bk->live == 0 && bk->nfree == bk->npages) {
            *pp = bk->next;
            TAILQ_INIT(&bk->fq);           /* lnl-0101: every page on it belongs to this chunk */
            free_count -= (u_int)bk->npages;
            bk->nfree = 0;
            if (cur_chunk == bk)
                cur_chunk = NULL;
            nmx_pg_nchunks--;
            bk->next = rel;
            rel = bk;
            nrel++;
        } else {
            pp = &bk->next;
        }
    }
    /* more to do: a full batch went (there may be more free chunks), or pages are still waiting in the quarantine */
    int again = (nrel == NMX_PG_TRIM_BATCH || (nmx_q_count > 0 && free_count + nmx_q_count >= pg_keep + CHUNK_PAGES));
    if (again)
        pg_trim_armed = 1;
    lck_spin_unlock(pg_lock);
    while (rel) {
        struct backing *n = rel->next;
        backing_release(rel);
        rel = n;
    }
    __atomic_fetch_add(&nmx_pg_trim_chunks, nrel, __ATOMIC_RELAXED);
    __atomic_fetch_add(&nmx_pg_trim_passes, 1, __ATOMIC_RELAXED);
    if (again)
        pg_trim_arm_ms(nrel == NMX_PG_TRIM_BATCH ? 50 : 2500);
}

/* returns one page to its backing; the backing is released when its last page comes back */
void vm_page_free(vm_page_t m)
{
    struct backing *bk = m->nmx_alloc;
    if (bk == NULL || bk->kind == BK_FICTITIOUS)
        return;
    lck_spin_lock(pg_lock);
    if (!(m->flags & 0x8000)) {     /* lnl-0048: record the release for the stale-mapping diagnostic */
        m->nmx_free_at = mach_absolute_time();
        m->nmx_free_ra[0] = (uint64_t)__builtin_return_address(0);
        m->nmx_free_ra[1] = (uint64_t)__builtin_return_address(1);
    }
    if (m->flags & 0x8000) {
        nmx_df_count++;
        nmx_df_pa = m->phys_addr;
        nmx_df_kind = (uint32_t)bk->kind;
        nmx_df_ra0 = (uint64_t)__builtin_return_address(0);
        nmx_df_ra1 = (uint64_t)__builtin_return_address(1);   /* Darwin keeps frame pointers */
        lck_spin_unlock(pg_lock);
        return;
    }
    m->flags |= 0x8000;         /* lnl-0020: free (page_prepare clears flags); lnl-0025: also BK_RUN pages */
    pages_live--;
    bk->live--;
    if (bk->kind == BK_CHUNK) {
        lck_spin_unlock(pg_lock);
        if (m->nmx_kva != NULL)
            q_poison(m->nmx_kva);   /* lnl-0022: outside the lock */
        lck_spin_lock(pg_lock);
        /* lnl-0022: freed pages wait NMX_Q_NS in a FIFO before they can be handed out again */
        m->nmx_freed_at = mach_absolute_time();
        m->plinks.s.ss.sle_next = NULL;
        if (q_tail)
            q_tail->plinks.s.ss.sle_next = m;
        else
            q_head = m;
        q_tail = m;
        nmx_q_count++;
        int arm = 0;       /* lnl-0100: a trim once the quarantine has expired, if a chunk's worth is above the reserve */
        if (pg_keep && pg_trim_tc && !pg_trim_armed && free_count + nmx_q_count >= pg_keep + CHUNK_PAGES) {
            pg_trim_armed = 1;
            arm = 1;
        }
        lck_spin_unlock(pg_lock);
        if (arm)
            pg_trim_arm_ms(2500);
        return;
    }
    int last = bk->live == 0;
    lck_spin_unlock(pg_lock);
    if (last)
        backing_release(bk);
}

void vm_page_free_contig(vm_page_t m, u_long npages)
{
    for (u_long i = 0; i < npages; i++)
        vm_page_free(m + i);
}

void vm_page_wire(vm_page_t m)
{
    __atomic_fetch_add(&m->ref_count, 1, __ATOMIC_SEQ_CST);
}

/*
 * drops one wiring; true when it was the last and the page belongs to no object, so the caller frees it. A page in
 * an object stays with the object at zero wirings, as in FreeBSD; the object frees it.
 */
/*
 * ---- a process's pages pinned for a device (Linux get_user_pages) -------------------------------------------------------
 * xnu wires a user range through an IOMemoryDescriptor on the process's task (nmx_xnu_user_wire), one descriptor per
 * request. Each page of the request gets the port's page record (a fictitious one: the memory is the process's) and
 * one extra wiring, plus an entry on the record's pin list naming the request. Linux drops a pin with put_page; here
 * the matching unwire pops one entry from that page's list and, when every page of a request has been put, the
 * descriptor is released and xnu unwires the range. A page pinned by several requests carries one entry per pin,
 * and any of them may be popped: each request is only released after as many puts as it has pages, and a page's
 * entries are only consumed by puts of that page, so no page is unwired while one of its pins is still held.
 * The release can block (xnu unwires the range), so put_page on a pinned user page must come from thread context,
 * which is where Linux drivers release userptr pages.
 */
struct user_pin {
    void *handle;                          /* nmx_xnu_user_wire handle */
    volatile u_int remaining;              /* page puts still to come */
    u_int npages;                          /* lnl-0019 */
    uint64_t t_first_put;                  /* lnl-0074: mach time of the first put (unpin start) */
    int pid;                               /* lnl-0075: the process that pinned (ioctl caller) */
};
struct pin_ref {
    struct user_pin *pin;
    struct pin_ref *next;
};

/*
 * lnl-0094: page records for pinned user pages are freed again. Before, nmx_phys_to_page made one fictitious record
 * per physical page a pin ever touched and kept it for good: 1.56 million records (~445 MB of wired kernel memory)
 * after 2 h 19 on the 9350, growing for as long as the GPU pinned new pages. Records made by the pin path carry
 * PG_NMX_PINREC; the pin path takes its wiring on the record under pg_lock (pinrec_get), and when the last pin and
 * wiring are gone (ref_count back to the record's base 1, no pin entries, no LinuxKPI private data) the record leaves
 * the registry and is freed (pinrec_put). Lookups that hand out such a record take their wiring under the same lock, so a
 * record cannot be freed between a lookup and its use by a pin. The PTE scanner now sees a stale GPU mapping of such a
 * page as "unknown address" (U) instead of "fictitious, unpinned" (P).
 */
#define PG_NMX_PINREC 0x4000
int64_t nmx_pinrec_freed;   /* lnl-0094: records freed so far (heartbeat " fict=<live>/-<freed>") */

static vm_page_t pinrec_get(vm_paddr_t pa)
{
    vm_paddr_t pfn = pa >> PAGE_SHIFT;
    struct backing *bk = NULL;
    struct reg_entry *e = NULL;
    for (;;) {
        lck_spin_lock(pg_lock);
        struct vm_page *m = reg_find_locked(pfn);
        if (m == NULL && bk != NULL) {
            reg_insert_locked(&bk->pages[0], e);
            __atomic_fetch_add(&nmx_pg_fict, 1, __ATOMIC_RELAXED);
            m = &bk->pages[0];
            bk = NULL;
            e = NULL;
        }
        if (m != NULL) {
            __atomic_fetch_add(&m->ref_count, 1, __ATOMIC_SEQ_CST);   /* the pin's wiring, taken under the lock */
            lck_spin_unlock(pg_lock);
            free(bk, M_NMXPAGE);
            free(e, M_NMXPAGE);
            return m;
        }
        lck_spin_unlock(pg_lock);
        bk = malloc(sizeof(*bk) + sizeof(struct vm_page), M_NMXPAGE, M_WAITOK | M_ZERO);
        e = malloc(sizeof(*e), M_NMXPAGE, M_WAITOK);
        if (bk == NULL || e == NULL) {
            free(bk, M_NMXPAGE);
            free(e, M_NMXPAGE);
            return NULL;
        }
        bk->kind = BK_FICTITIOUS;
        bk->npages = 1;
        page_record_init(&bk->pages[0], bk, pfn << PAGE_SHIFT, NULL);
        bk->pages[0].flags = PG_FICTITIOUS | PG_NMX_PINREC;
        bk->pages[0].ref_count = 1;
    }
}

/* drops one wiring of a page; a pin-made record with nothing left on it is freed */
static void pinrec_put(vm_page_t m)
{
    struct reg_entry *e = NULL;
    lck_spin_lock(pg_lock);
    u_int ref = __atomic_sub_fetch(&m->ref_count, 1, __ATOMIC_SEQ_CST);
    if ((m->flags & PG_NMX_PINREC) && ref == 1 && m->nmx_pins == NULL && m->nmx_lkpi == NULL) {
        e = reg_remove_locked(m->phys_addr >> PAGE_SHIFT);
        if (e != NULL && e->m != m) {   /* not this record's entry: put it back, keep the record */
            reg_insert_locked(e->m, e);
            e = NULL;
        }
    }
    lck_spin_unlock(pg_lock);
    if (e != NULL) {
        __atomic_fetch_sub(&nmx_pg_fict, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nmx_pinrec_freed, 1, __ATOMIC_RELAXED);
        free(e, M_NMXPAGE);
        free(m->nmx_alloc, M_NMXPAGE);   /* the backing holding the record */
    }
}

static void pin_put(struct user_pin *pin)
{
    if (__atomic_sub_fetch(&pin->remaining, 1, __ATOMIC_SEQ_CST) == 0) {
        __atomic_fetch_sub(&nmx_pin_live, 1, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&nmx_pin_pages, (int64_t)pin->npages, __ATOMIC_RELAXED);
        nmx_xnu_user_unwire(pin->handle, pin->t_first_put);
        free(pin, M_NMXPAGE);
    }
}

/* takes one pin entry off a page, if it has any; the request it named, or NULL */
static struct user_pin *page_pop_pin(vm_page_t m)
{
    struct pin_ref *r;
    lck_spin_lock(pg_lock);
    r = m->nmx_pins;
    if (r != NULL)
        m->nmx_pins = r->next;
    lck_spin_unlock(pg_lock);
    if (r == NULL)
        return NULL;
    struct user_pin *pin = r->pin;
    free(r, M_NMXPAGE);
    return pin;
}

/*
 * lnl-0073: what a pin found, for the userptr diagnostics (nmx_xe_hmm.c) and the UDP line (nmx_gup_state):
 * physical range and runs, pages outside RAM (9350 map), pages whose record belongs to the port's own pool ("alias":
 * Linux refuses GUP on such memory, a GEM BO mmap being VM_PFNMAP), pages another pin already holds, and whether xnu
 * could only wire the range for reading. Boot-arg nmxgupstrict=1 refuses a pin that holds any port-owned page (-EFAULT).
 */
struct nmx_gup_info {
    uint64_t pa_min, pa_max;
    uint32_t runs, nonram, alias, shared, ro;
};
extern int PE_parse_boot_argn(const char *arg_string, void *arg_ptr, int max_arg);
uint64_t nmx_gup_pins, nmx_gup_ro, nmx_gup_nonram, nmx_gup_alias_pins, nmx_gup_alias_pages, nmx_gup_shared,
         nmx_gup_refused;
/*
 * lnl-0075: boot-arg nmxgupnoshare=1 refuses (-EBUSY) a pin when any of its pages is already pinned by ANOTHER process,
 * so a second VM never maps pages a first VM's GPU work uses (the importer falls back to its CPU path). Default 0.
 */
uint64_t nmx_gup_noshare_refused;
extern int proc_selfpid(void);
static int gup_noshare = -1;
static int nmx_gup_noshare(void)
{
    if (gup_noshare < 0) {
        int v = 0;
        if (!PE_parse_boot_argn("nmxgupnoshare", &v, sizeof(v)))
            v = 0;
        gup_noshare = v ? 1 : 0;
        printf("NullMoth xkpi: lnl-0075 nmxgupnoshare=%d (%s)\n", gup_noshare,
               gup_noshare ? "pins of pages another process holds refused with EBUSY" : "pages shared between processes as before");
    }
    return gup_noshare;
}
static int gup_strict = -1;
static int nmx_gup_strict(void)
{
    if (gup_strict < 0) {
        int v = 0;
        if (!PE_parse_boot_argn("nmxgupstrict", &v, sizeof(v)))
            v = 0;
        gup_strict = v ? 1 : 0;
        printf("NullMoth xkpi: lnl-0073 nmxgupstrict=%d (%s)\n", gup_strict,
               gup_strict ? "pins of port-owned pages refused with EFAULT" : "port-owned pages pinned as before");
    }
    return gup_strict;
}

/*
 * Not plain RAM on the 9350 (16 GB): below 1 MB, [GSM base 0x68000000, 4 GB) = stolen memory + the MMIO hole
 * (incl. the MSI window 0xfee00000), the firmware-reserved block 0x100000000-0x1026fffff, and anything above
 * 0x4a0000000 (RAM ends near 0x49a700000).
 */
static int nmx_pa_nonram(uint64_t pa)
{
    return pa < 0x100000ULL || (pa >= 0x68000000ULL && pa < 0x102700000ULL) || pa >= 0x4a0000000ULL;
}

int nmx_gup_state(char *buf, unsigned len);
int nmx_gup_state(char *buf, unsigned len)
{
    if (len == 0)
        return 0;
    int n = snprintf(buf, len, " gup=%llu/%llu/%llu/%llu/%llu/%llu/%llu/s%d/n%d:%llu",
                     (unsigned long long)nmx_gup_pins, (unsigned long long)nmx_gup_ro,
                     (unsigned long long)nmx_gup_nonram, (unsigned long long)nmx_gup_alias_pins,
                     (unsigned long long)nmx_gup_alias_pages, (unsigned long long)nmx_gup_shared,
                     (unsigned long long)nmx_gup_refused, gup_strict, gup_noshare,
                     (unsigned long long)nmx_gup_noshare_refused);
    return n < 0 ? 0 : (n >= (int)len ? (int)len - 1 : n);
}

int nmx_user_pages_pin_info(void *mm, uintptr_t start, int npages, int write, vm_page_t *pages,
                            struct nmx_gup_info *gi);
int nmx_user_pages_pin(void *mm, uintptr_t start, int npages, int write, vm_page_t *pages)
{
    return nmx_user_pages_pin_info(mm, start, npages, write, pages, NULL);
}

int nmx_user_pages_pin_info(void *mm, uintptr_t start, int npages, int write, vm_page_t *pages,
                            struct nmx_gup_info *gi)
{
    struct nmx_gup_info local;
    if (gi == NULL)
        gi = &local;
    bzero(gi, sizeof(*gi));
    if (npages <= 0)
        return 0;
    (void)nmx_gup_strict();
    (void)nmx_gup_noshare();
    const int me = proc_selfpid();
    uint64_t *phys = malloc(sizeof(uint64_t) * (size_t)npages, M_NMXPAGE, M_WAITOK);
    struct user_pin *pin = malloc(sizeof(*pin), M_NMXPAGE, M_WAITOK | M_ZERO);
    struct pin_ref **refs = malloc(sizeof(*refs) * (size_t)npages, M_NMXPAGE, M_WAITOK | M_ZERO);
    int err = ENOMEM, i, ro = 0;
    if (phys == NULL || pin == NULL || refs == NULL)
        goto fail;
    for (i = 0; i < npages; i++)
        if ((refs[i] = malloc(sizeof(struct pin_ref), M_NMXPAGE, M_WAITOK)) == NULL)
            goto fail;
    err = nmx_xnu_user_wire(mm, start, (size_t)npages, write, phys, &pin->handle, &ro);
    if (err != 0)
        goto fail;
    for (i = 0; i < npages; i++) {
        pages[i] = pinrec_get(phys[i]);   /* lnl-0094: takes the page's wiring */
        if (pages[i] == NULL) {
            /* no record could be made: drop the wirings taken so far (no pin entries were placed yet), then xnu's */
            for (int k = 0; k < i; k++) {
                pinrec_put(pages[k]);
                pages[k] = NULL;
            }
            nmx_xnu_user_unwire(pin->handle, 0);
            free(pin, M_NMXPAGE);
            pin = NULL;
            for (int k = i; k < npages; k++)
                free(refs[k], M_NMXPAGE);
            free(refs, M_NMXPAGE);
            free(phys, M_NMXPAGE);
            return -ENOMEM;
        }
    }
    /* lnl-0073: classify what was wired */
    {
        uint64_t first_alias = 0;
        u_int other = 0;           /* lnl-0075: pages another process has pinned */
        int other_pid = 0;
        gi->ro = (uint32_t)ro;
        gi->pa_min = ~0ULL;
        lck_spin_lock(pg_lock);
        for (i = 0; i < npages; i++) {
            uint64_t pa = phys[i];
            if (pa < gi->pa_min)
                gi->pa_min = pa;
            if (pa > gi->pa_max)
                gi->pa_max = pa;
            if (i == 0 || pa != phys[i - 1] + PAGE_SIZE)
                gi->runs++;
            if (nmx_pa_nonram(pa))
                gi->nonram++;
            if (!(pages[i]->flags & PG_FICTITIOUS)) {
                if (gi->alias++ == 0)
                    first_alias = pa;
            } else if (pages[i]->nmx_pins != NULL) {
                gi->shared++;
                for (struct pin_ref *r = pages[i]->nmx_pins; r != NULL; r = r->next)
                    if (r->pin != NULL && r->pin->pid != me) {
                        if (other++ == 0)
                            other_pid = r->pin->pid;
                        break;
                    }
            }
        }
        lck_spin_unlock(pg_lock);
        __atomic_fetch_add(&nmx_gup_pins, 1, __ATOMIC_RELAXED);
        if (ro)
            __atomic_fetch_add(&nmx_gup_ro, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nmx_gup_nonram, (uint64_t)gi->nonram, __ATOMIC_RELAXED);
        __atomic_fetch_add(&nmx_gup_shared, (uint64_t)gi->shared, __ATOMIC_RELAXED);
        if (gi->nonram != 0) {
            static u_int said_nonram;
            if (__atomic_fetch_add(&said_nonram, 1, __ATOMIC_RELAXED) < 16)
                printf("NullMoth xkpi: lnl-0073 user pin 0x%llx + %d pages: %u page(s) outside RAM, pa 0x%llx..0x%llx\n",
                       (unsigned long long)start, npages, gi->nonram, (unsigned long long)gi->pa_min,
                       (unsigned long long)gi->pa_max);
        }
        if (gi->alias != 0) {
            static u_int said_alias;
            __atomic_fetch_add(&nmx_gup_alias_pins, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&nmx_gup_alias_pages, (uint64_t)gi->alias, __ATOMIC_RELAXED);
            if (gup_strict || __atomic_fetch_add(&said_alias, 1, __ATOMIC_RELAXED) < 16)
                printf("NullMoth xkpi: lnl-0073 user pin 0x%llx + %d pages (%s): %u port-owned page(s), first pa 0x%llx%s\n",
                       (unsigned long long)start, npages, write ? "write" : "read", gi->alias,
                       (unsigned long long)first_alias, gup_strict ? " -> REFUSED (nmxgupstrict=1)" : "");
            if (gup_strict) {
                /* nothing placed on the records yet: release the wiring and the bookkeeping only */
                __atomic_fetch_add(&nmx_gup_refused, 1, __ATOMIC_RELAXED);
                nmx_xnu_user_unwire(pin->handle, 0);
                for (i = 0; i < npages; i++) {
                    free(refs[i], M_NMXPAGE);
                    pinrec_put(pages[i]);   /* lnl-0094 */
                    pages[i] = NULL;
                }
                free(refs, M_NMXPAGE);
                free(pin, M_NMXPAGE);
                free(phys, M_NMXPAGE);
                return -EFAULT;
            }
        }
        if (other != 0 && gup_noshare) {   /* lnl-0075 */
            static u_int said_noshare;
            uint64_t k = __atomic_add_fetch(&nmx_gup_noshare_refused, 1, __ATOMIC_RELAXED);
            if (__atomic_fetch_add(&said_noshare, 1, __ATOMIC_RELAXED) < 16 || k % 1000 == 0)
                printf("NullMoth xkpi: lnl-0075 user pin 0x%llx + %d pages by pid %d: %u page(s) pinned by pid %d -> REFUSED "
                       "(nmxgupnoshare=1, %llu so far)\n", (unsigned long long)start, npages, me, other, other_pid,
                       (unsigned long long)k);
            nmx_xnu_user_unwire(pin->handle, 0);
            for (i = 0; i < npages; i++) {
                free(refs[i], M_NMXPAGE);
                pinrec_put(pages[i]);   /* lnl-0094 */
                pages[i] = NULL;
            }
            free(refs, M_NMXPAGE);
            free(pin, M_NMXPAGE);
            free(phys, M_NMXPAGE);
            return -EBUSY;
        }
    }
    pin->remaining = (u_int)npages;
    pin->npages = (u_int)npages;
    pin->pid = me;
    __atomic_fetch_add(&nmx_pin_live, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&nmx_pin_pages, (int64_t)npages, __ATOMIC_RELAXED);
    for (i = 0; i < npages; i++) {
        refs[i]->pin = pin;
        lck_spin_lock(pg_lock);
        refs[i]->next = pages[i]->nmx_pins;
        pages[i]->nmx_pins = refs[i];
        lck_spin_unlock(pg_lock);   /* lnl-0094: the wiring was taken by pinrec_get */
    }
    free(refs, M_NMXPAGE);
    free(phys, M_NMXPAGE);
    return npages;
fail:
    if (refs != NULL)
        for (i = 0; i < npages; i++)
            free(refs[i], M_NMXPAGE);
    free(refs, M_NMXPAGE);
    free(pin, M_NMXPAGE);
    free(phys, M_NMXPAGE);
    return -err;
}

bool vm_page_unwire_noq(vm_page_t m)
{
    /* a pinned user page: this put releases one pin (see nmx_user_pages_pin) */
    if ((m->flags & PG_FICTITIOUS) != 0 && m->nmx_pins != NULL) {
        struct user_pin *pin = page_pop_pin(m);
        if (pin != NULL) {
            if (pin->t_first_put == 0)
                pin->t_first_put = mach_absolute_time();   /* lnl-0074 */
            pin_put(pin);
        }
    }
    if (m->flags & PG_NMX_PINREC) {   /* lnl-0094: a pin-made record: dropped (and freed when idle) under pg_lock */
        pinrec_put(m);
        return false;
    }
    return __atomic_sub_fetch(&m->ref_count, 1, __ATOMIC_SEQ_CST) == 0 && m->object == NULL;
}

void vm_page_unwire(vm_page_t m, uint8_t queue)
{
    if (vm_page_unwire_noq(m))
        vm_page_free(m);
}

/*
 * ---- VM objects: anonymous page containers (LinuxKPI shmem files, which TTM swaps buffers out to) ----------------------
 * A page array indexed by page number, filled on demand with zeroed pages. There is no pager behind it: the pages
 * stay in memory for the object's life. The object lock (VM_OBJECT_WLOCK) guards the array.
 */
vm_object_t vm_object_allocate(objtype_t type, vm_pindex_t size)
{
    struct vm_object *o = malloc(sizeof(*o), M_NMXPAGE, M_WAITOK | M_ZERO);
    if (o == NULL)
        return NULL;
    if (size > 0) {
        o->nmx_pages = malloc(sizeof(vm_page_t) * (size_t)size, M_NMXPAGE, M_WAITOK | M_ZERO);
        if (o->nmx_pages == NULL) {
            free(o, M_NMXPAGE);
            return NULL;
        }
    }
    mtx_init(&o->lock, "vm object", NULL, MTX_DEF);
    o->type = type;
    o->size = size;
    o->ref_count = 1;
    return o;
}

vm_object_t vm_pager_allocate(objtype_t type, void *handle, vm_ooffset_t size, vm_prot_t prot, vm_ooffset_t off,
                              struct ucred *cred)
{
    return vm_object_allocate(type, atop(round_page(size)));
}

void vm_object_reference(vm_object_t o)
{
    if (o != NULL)
        __atomic_fetch_add(&o->ref_count, 1, __ATOMIC_SEQ_CST);
}

/* detaches the page at i; frees it unless someone still holds a wiring (they free it at their last unwire) */
static void object_drop_page_locked(vm_object_t o, vm_pindex_t i)
{
    vm_page_t *pages = o->nmx_pages;
    vm_page_t m = pages[i];
    if (m == NULL)
        return;
    pages[i] = NULL;
    o->resident_page_count--;
    m->object = NULL;
    if (__atomic_load_n(&m->ref_count, __ATOMIC_SEQ_CST) == 0)
        vm_page_free(m);
}

void vm_object_deallocate(vm_object_t o)
{
    if (o == NULL || __atomic_sub_fetch(&o->ref_count, 1, __ATOMIC_SEQ_CST) != 0)
        return;
    VM_OBJECT_WLOCK(o);
    for (vm_pindex_t i = 0; i < o->size; i++)
        object_drop_page_locked(o, i);
    VM_OBJECT_WUNLOCK(o);
    mtx_destroy(&o->lock);
    free(o->nmx_pages, M_NMXPAGE);
    free(o, M_NMXPAGE);
}

vm_page_t vm_page_lookup(vm_object_t o, vm_pindex_t pindex)
{
    if (o == NULL || pindex >= o->size)
        return NULL;
    return ((vm_page_t *)o->nmx_pages)[pindex];
}

vm_page_t vm_page_grab(vm_object_t o, vm_pindex_t pindex, int allocflags)
{
    if (o == NULL || pindex >= o->size)
        return NULL;
    vm_page_t *pages = o->nmx_pages;
    vm_page_t m = pages[pindex];
    if (m == NULL) {
        if (allocflags & VM_ALLOC_NOCREAT)
            return NULL;
        m = vm_page_alloc_noobj(VM_ALLOC_ZERO);         /* comes back with one wiring */
        if (m == NULL)
            return NULL;
        m->object = o;
        m->pindex = pindex;
        pages[pindex] = m;
        o->resident_page_count++;
        if (!(allocflags & VM_ALLOC_WIRED))
            __atomic_fetch_sub(&m->ref_count, 1, __ATOMIC_SEQ_CST);  /* the object owns it unwired */
        return m;
    }
    if (allocflags & VM_ALLOC_WIRED)
        vm_page_wire(m);
    return m;
}

int vm_page_grab_valid(vm_page_t *mp, vm_object_t o, vm_pindex_t pindex, int allocflags)
{
    *mp = vm_page_grab(o, pindex, allocflags & ~VM_ALLOC_NOCREAT);
    return *mp ? VM_PAGER_OK : VM_PAGER_FAIL;
}

int vm_page_grab_valid_unlocked(vm_page_t *mp, vm_object_t o, vm_pindex_t pindex, int allocflags)
{
    VM_OBJECT_WLOCK(o);
    int r = vm_page_grab_valid(mp, o, pindex, allocflags);
    VM_OBJECT_WUNLOCK(o);
    return r;
}

/*
 * Removes pages [start, end) (end 0 = to the end). OBJPR_CLEANONLY asks for clean pages only; with no record of
 * which pages were written, every page is treated as dirty and kept, so no data is ever dropped.
 */
void vm_object_page_remove(vm_object_t o, vm_pindex_t start, vm_pindex_t end, int options)
{
    if (o == NULL || (options & OBJPR_CLEANONLY))
        return;
    if (end == 0 || end > o->size)
        end = o->size;
    for (vm_pindex_t i = start; i < end; i++)
        object_drop_page_locked(o, i);
}

/* ---- physical <-> page <-> kernel address ------------------------------------------------------------------------- */

vm_page_t nmx_phys_to_page(vm_paddr_t pa)
{
    vm_paddr_t pfn = pa >> PAGE_SHIFT;
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pfn);
    lck_spin_unlock(pg_lock);
    if (m)
        return m;

    /* not one of ours: a fictitious record (GPU BAR page, or memory reached through virt_to_page) */
    struct backing *bk = malloc(sizeof(*bk) + sizeof(struct vm_page), M_NMXPAGE, M_WAITOK | M_ZERO);
    struct reg_entry *e = malloc(sizeof(*e), M_NMXPAGE, M_WAITOK);
    if (bk == NULL || e == NULL) {
        free(bk, M_NMXPAGE);
        free(e, M_NMXPAGE);
        return NULL;
    }
    bk->kind = BK_FICTITIOUS;
    bk->npages = 1;
    page_record_init(&bk->pages[0], bk, pfn << PAGE_SHIFT, NULL);
    bk->pages[0].flags = PG_FICTITIOUS;
    bk->pages[0].ref_count = 1;
    lck_spin_lock(pg_lock);
    m = reg_find_locked(pfn);
    if (m == NULL) {
        reg_insert_locked(&bk->pages[0], e);
        __atomic_fetch_add(&nmx_pg_fict, 1, __ATOMIC_RELAXED);
        m = &bk->pages[0];
        bk = NULL;
        e = NULL;
    }
    lck_spin_unlock(pg_lock);
    free(bk, M_NMXPAGE);
    free(e, M_NMXPAGE);
    return m;
}

/* the page record for a kernel address, remembering that address so page_address() returns it */
vm_page_t nmx_kva_to_page(const void *va)
{
    vm_paddr_t pa = nmx_xnu_kva_to_phys(va);
    if (pa == 0)
        return NULL;
    vm_page_t m = nmx_phys_to_page(pa);
    if (m && m->nmx_kva == NULL)
        m->nmx_kva = (void *)trunc_page((uintptr_t)va);
    return m;
}

bool nmx_phys_in_dmap(vm_paddr_t pa)
{
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);
    bool in = m && m->nmx_kva;
    lck_spin_unlock(pg_lock);
    return in;
}

void *nmx_phys_to_kva(vm_paddr_t pa)
{
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);
    void *kva = (m && m->nmx_kva) ? (char *)m->nmx_kva + (pa & PAGE_MASK) : NULL;
    lck_spin_unlock(pg_lock);
    return kva;
}

vm_paddr_t nmx_kva_to_phys(const void *va)
{
    return nmx_xnu_kva_to_phys(va);
}

vm_paddr_t pmap_kextract(vm_offset_t va)
{
    return nmx_xnu_kva_to_phys((const void *)va);
}

/* ---- kernel memory (kmem) and device mappings (pmap) -------------------------------------------------------------- */

void *kmem_alloc_contig(vm_size_t size, int flags, vm_paddr_t low, vm_paddr_t high, u_long alignment,
                        vm_paddr_t boundary, vm_memattr_t memattr)
{
    vm_page_t m = vm_page_alloc_noobj_contig(VM_ALLOC_WIRED | ((flags & M_ZERO) ? VM_ALLOC_ZERO : 0),
                                             atop(round_page(size)), low, high, alignment, boundary, memattr);
    return m ? m->nmx_kva : NULL;
}

void *kmem_alloc_attr(vm_size_t size, int flags, vm_paddr_t low, vm_paddr_t high, vm_memattr_t memattr)
{
    return kmem_alloc_contig(size, flags, low, high, PAGE_SIZE, 0, memattr);
}

void *kmem_malloc(vm_size_t size, int flags)
{
    return kmem_alloc_contig(size, flags, 0, ~(vm_paddr_t)0, PAGE_SIZE, 0, VM_MEMATTR_DEFAULT);
}

void kmem_free(void *addr, vm_size_t size)
{
    if (addr == NULL)
        return;
    vm_page_t m = nmx_phys_to_page(nmx_xnu_kva_to_phys(addr));
    if (m)
        vm_page_free_contig(m, atop(round_page(size)));
}

void *contigmalloc(unsigned long size, struct malloc_type *type, int flags, vm_paddr_t low, vm_paddr_t high,
                   unsigned long alignment, vm_paddr_t boundary)
{
    void *p = kmem_alloc_contig(size, flags, low, high, alignment, boundary, VM_MEMATTR_DEFAULT);
    /* recorded so free() takes it back as FreeBSD's does (LinuxKPI kfree of a kmalloc above a page) */
    if (p != NULL && nmx_malloc_note_contig(p, size, type) != 0) {
        kmem_free(p, size);
        return NULL;
    }
    return p;
}

void contigfree(void *addr, unsigned long size, struct malloc_type *type)
{
    if (addr == NULL)
        return;
    nmx_malloc_forget_contig(addr);
    kmem_free(addr, size);
}

/* device mappings, tracked by address so pmap_unmapdev can release them */
struct devmap { void *va; void *handle; struct devmap *next; };
static struct devmap *devmaps;
static struct mtx devmap_mtx;
MTX_SYSINIT(nmx_devmap, &devmap_mtx, "device mappings", MTX_DEF);

void *pmap_mapdev_attr(vm_paddr_t pa, vm_size_t size, int mode)
{
    struct devmap *d = malloc(sizeof(*d), M_NMXPAGE, M_WAITOK);
    if (d == NULL)
        return NULL;
    d->va = nmx_xnu_map_phys(pa, size, mode, &d->handle);
    if (d->va == NULL) {
        free(d, M_NMXPAGE);
        return NULL;
    }
    mtx_lock(&devmap_mtx);
    d->next = devmaps;
    devmaps = d;
    mtx_unlock(&devmap_mtx);
    return d->va;
}

void pmap_unmapdev(void *va, vm_size_t size)
{
    mtx_lock(&devmap_mtx);
    for (struct devmap **pp = &devmaps; *pp; pp = &(*pp)->next) {
        if ((*pp)->va == va) {
            struct devmap *d = *pp;
            *pp = d->next;
            mtx_unlock(&devmap_mtx);
            nmx_xnu_unmap(d->handle);
            free(d, M_NMXPAGE);
            return;
        }
    }
    mtx_unlock(&devmap_mtx);
}

/*
 * Cache attributes: a kext cannot change the cache type of an existing kernel mapping on macOS. The attribute is
 * recorded on the page and applied when the page is mapped (vmap, user mappings); system memory stays cached in
 * the kernel's own view, which is coherent for a discrete GPU because PCIe accesses to system RAM snoop the CPU
 * caches (an integrated NPU's need not: see pmap_page_set_memattr).
 */
int pmap_change_attr(void *va, vm_size_t size, int mode)
{
    return 0;
}

/*
 * A page leaving write-back is written out of the CPU caches first, as FreeBSD's pmap and Linux's set_pages_array_wc
 * do. "PCIe snoops" above holds for a discrete GPU, not for the NPU: an integrated NPU reads write-combined and
 * uncached buffers without snooping, so a line still in the cache (the page was zeroed through the cached view) is
 * invisible to it and can later be written back over what was written through the WC view. The first Arrow Lake NPU
 * firmware boot never answered, its firmware and log buffers being exactly such pages.
 */
void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva);
void pmap_page_set_memattr(vm_page_t m, vm_memattr_t ma)
{
    if (ma != VM_MEMATTR_WRITE_BACK && m->md.pat_mode != ma && m->nmx_kva)
        pmap_invalidate_cache_range((vm_offset_t)m->nmx_kva, (vm_offset_t)m->nmx_kva + PAGE_SIZE);
    m->md.pat_mode = ma;
}

void pmap_page_set_memattr_noflush(vm_page_t m, vm_memattr_t ma)
{
    m->md.pat_mode = ma;
}

static void wbinvd_action(void *arg)
{
    wbinvd();
}

void pmap_invalidate_cache(void)
{
    extern void smp_rendezvous(void (*)(void *), void (*)(void *), void (*)(void *), void *);
    smp_rendezvous(NULL, wbinvd_action, NULL, NULL);
}

void pmap_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva)
{
    for (vm_offset_t va = sva & ~(vm_offset_t)63; va < eva; va += 64)
        clflush(va);
    mfence();
}

void pmap_force_invalidate_cache_range(vm_offset_t sva, vm_offset_t eva)
{
    pmap_invalidate_cache_range(sva, eva);
}

void pmap_invalidate_cache_pages(vm_page_t *pages, int count)
{
    for (int i = 0; i < count; i++)
        if (pages[i]->nmx_kva)
            pmap_invalidate_cache_range((vm_offset_t)pages[i]->nmx_kva, (vm_offset_t)pages[i]->nmx_kva + PAGE_SIZE);
}

/*
 * lnl-0043: write a non-write-back page's lines out after writing it through the kernel's (always write-back) view,
 * as nmx_clear_page does. TTM's ttm_pool_type_give zeroes every page it returns to a write-combined/uncached pool
 * with pmap_zero_page; on Linux that page's direct map is itself WC (set_pages_wc), here it is not, so the zeroes
 * stayed as dirty lines in the CPU cache. Pages taken back from such a pool skip the WB->WC transition (and its
 * flush), so those lines were written back over the page's next contents (GPU page tables, scanout, WC user
 * buffers) whenever the cache evicted them. nmx_zw_nonwb counts how often a non-write-back page came through here.
 */
volatile uint64_t nmx_zw_nonwb;
volatile uint64_t nmx_pool_young, nmx_pool_reused;   /* lnl-0044: TTM pool takes refused (page resting) / reused */
/* lnl-0055: per-GT GPU TLB invalidation seqnos (written by xe_gt_tlb_invalidation.c, read by ttm_pool.c's deferred
 * page reuse) and the deferred-reuse state hook (set by ttm_pool.c, read by the evlog slot header / UDP sender) */
volatile unsigned int nmx_tlbq_sent_seq[2], nmx_tlbq_recv_seq[2], nmx_tlbq_valid[2];
volatile unsigned long long nmx_tlbq_sends;
int (*nmx_dq_state_hook)(char *buf, unsigned int len);
void pmap_copy_page(vm_page_t src, vm_page_t dst)
{
    memcpy(dst->nmx_kva, src->nmx_kva, PAGE_SIZE);
    if (dst->md.pat_mode != VM_MEMATTR_WRITE_BACK) {
        __atomic_fetch_add(&nmx_zw_nonwb, 1, __ATOMIC_RELAXED);
        pmap_invalidate_cache_range((vm_offset_t)dst->nmx_kva, (vm_offset_t)dst->nmx_kva + PAGE_SIZE);
    }
}

void pmap_zero_page(vm_page_t m)
{
    bzero(m->nmx_kva, PAGE_SIZE);
    if (m->md.pat_mode != VM_MEMATTR_WRITE_BACK) {
        __atomic_fetch_add(&nmx_zw_nonwb, 1, __ATOMIC_RELAXED);
        pmap_invalidate_cache_range((vm_offset_t)m->nmx_kva, (vm_offset_t)m->nmx_kva + PAGE_SIZE);
    }
}

/* LinuxKPI's clear_page (override/include/linux/page.h): zero, then write a non-write-back page's lines out */
struct vm_page *nmx_kva_to_page(const void *va);
void nmx_clear_page(void *va)
{
    bzero(va, PAGE_SIZE);
    vm_page_t m = nmx_kva_to_page(va);
    if (m != NULL && m->md.pat_mode != VM_MEMATTR_WRITE_BACK)
        pmap_invalidate_cache_range((vm_offset_t)va & ~(vm_offset_t)PAGE_MASK,
                                    ((vm_offset_t)va & ~(vm_offset_t)PAGE_MASK) + PAGE_SIZE);
}

/* ---- accounting --------------------------------------------------------------------------------------------------- */

uint64_t nmx_physmem_pages(void)
{
    extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
    uint64_t bytes = 0;
    size_t len = sizeof(bytes);
    if (sysctlbyname("hw.memsize", &bytes, &len, NULL, 0) != 0)
        return 0;
    return bytes >> PAGE_SHIFT;
}

uint64_t nmx_free_pages(void)
{
    extern int sysctlbyname(const char *, void *, size_t *, void *, size_t);
    uint32_t n = 0;
    size_t len = sizeof(n);
    if (sysctlbyname("vm.page_free_count", &n, &len, NULL, 0) != 0)
        return 0;
    return n;
}

uint64_t nmx_pages_live(void)
{
    return pages_live;
}

void nmx_page_fini(void)
{
    if (pg_lock == NULL)
        return;
    if (pg_trim_tc) {      /* lnl-0100 */
        pg_keep = 0;
        /* thread_call_cancel_wait is not exported to kexts: cancel, then free once no invocation is running */
        for (int i = 0; i < 500; i++) {
            thread_call_cancel(pg_trim_tc);
            if (thread_call_free(pg_trim_tc))
                break;
            IOSleep(10);
        }
        pg_trim_tc = NULL;
    }
    if (pages_live)
        printf("NullMoth xkpi: %llu page(s) still held at unload\n", (unsigned long long)pages_live);
    /* fully free chunks go back; a chunk with pages still held is leaked deliberately rather than freed under them */
    struct backing *bk = chunks;
    chunks = NULL;
    while (bk) {
        struct backing *n = bk->next;
        if (bk->live == 0)
            backing_release(bk);
        bk = n;
    }
    free(reg_table, M_NMXPAGE);
    reg_table = NULL;
    lck_spin_free(pg_lock, nmx_lck_grp);
    pg_lock = NULL;
}

/*
 * lnl-0020: GPU page-table entry check. Every address xe puts into a PPGTT or GGTT entry is looked up here before
 * the GPU can use it: one of the port's live pages (ok), a pool page that is currently FREE (use after free),
 * or an address the port never handed out (unknown: stolen memory / BAR are legitimate there, anything else is a
 * wild address that can wedge the SoC with the IOMMU off). Counters plus the last anomalies for the heartbeat.
 */
uint64_t nmx_ptec_n[5];                /* 0 null, 1 ok, 2 free, 3 unknown, 4 fictitious unpinned */
struct nmx_ptec_rec { uint64_t addr; uint32_t kind, level, why, ref; };
struct nmx_ptec_rec nmx_ptec_last[8];
uint32_t nmx_ptec_head;
/* lnl-0042: the PTE check's classification of one physical address, for the page-table scanner (xe_pt.c):
   0 null, 1 ok (live page, or IOMMU on), 2 FREE pool page, 3 unknown address, 4 fictitious page no longer pinned */
/* lnl-0048: for a FREE page, how long ago (us) and who released it; 0 if not a free registered page */
int nmx_pa_free_info(uint64_t pa, uint64_t *age_us, uint64_t *ra0, uint64_t *ra1);
int nmx_pa_free_info(uint64_t pa, uint64_t *age_us, uint64_t *ra0, uint64_t *ra1)
{
    int ok = 0;
    pa &= 0x0000fffffffff000ULL;
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);
    if (m != NULL && (m->flags & 0x8000) && m->nmx_free_at) {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time() - m->nmx_free_at, &ns);
        *age_us = ns / 1000;
        *ra0 = m->nmx_free_ra[0];
        *ra1 = m->nmx_free_ra[1];
        ok = 1;
    }
    lck_spin_unlock(pg_lock);
    return ok;
}

int nmx_pa_state(uint64_t pa);
int nmx_pa_state(uint64_t pa)
{
    extern int nmx_xnu_iommu_active(void);
    pa &= 0x0000fffffffff000ULL;
    if (pa == 0)
        return 0;
    if (nmx_xnu_iommu_active())
        return 1;
    int why;
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);
    if (m == NULL)
        why = 3;
    else if (m->flags & 0x8000)
        why = 2;
    else if ((m->flags & PG_FICTITIOUS) && m->nmx_pins == NULL && m->ref_count <= 1)
        why = 4;
    else
        why = 1;
    lck_spin_unlock(pg_lock);
    return why;
}

/*
 * lnl-0076: GGTT PTEs (kind 4) are written for every page of a framebuffer at each pin (~5000 per flip), each check
 * taking the global page lock: ~21% of a core in kernel_task. They are skipped (counted) unless boot-arg nmxptecfull=1.
 */
uint64_t nmx_ptec_ggtt_skipped;
static int ptec_full = -1;
void nmx_pte_check(uint64_t addr, int kind, int level);
void nmx_pte_check(uint64_t addr, int kind, int level)
{
    uint64_t pa = addr & 0x0000fffffffff000ULL;
    uint32_t why, ref = 0;
    if (kind == 4) {
        if (ptec_full < 0) {
            int v = 0;
            if (!PE_parse_boot_argn("nmxptecfull", &v, sizeof(v)))
                v = 0;
            ptec_full = v ? 1 : 0;
            printf("NullMoth xkpi: lnl-0076 nmxptecfull=%d (GGTT PTE checks %s)\n", ptec_full, ptec_full ? "on" : "skipped");
        }
        if (!ptec_full) {
            __atomic_fetch_add(&nmx_ptec_ggtt_skipped, 1, __ATOMIC_RELAXED);
            return;
        }
    }
    if (pa == 0) {
        __atomic_fetch_add(&nmx_ptec_n[0], 1, __ATOMIC_RELAXED);
        return;
    }
    {   /* lnl-0021: with VT-d on, PTEs hold IOMMU addresses, not physical ones: the IOMMU checks them instead */
        extern int nmx_xnu_iommu_active(void);
        if (nmx_xnu_iommu_active()) {
            __atomic_fetch_add(&nmx_ptec_n[1], 1, __ATOMIC_RELAXED);
            return;
        }
    }
    lck_spin_lock(pg_lock);
    struct vm_page *m = reg_find_locked(pa >> PAGE_SHIFT);
    if (m == NULL)
        why = 3;
    else {
        ref = m->ref_count;
        if (m->flags & 0x8000)
            why = 2;
        else if ((m->flags & PG_FICTITIOUS) && m->nmx_pins == NULL && ref <= 1)
            why = 4;
        else
            why = 1;
    }
    lck_spin_unlock(pg_lock);
    __atomic_fetch_add(&nmx_ptec_n[why], 1, __ATOMIC_RELAXED);
    if (why >= 2) {
        uint32_t i = __atomic_fetch_add(&nmx_ptec_head, 1, __ATOMIC_RELAXED) & 7;
        nmx_ptec_last[i].addr = pa;
        nmx_ptec_last[i].kind = (uint32_t)kind;
        nmx_ptec_last[i].level = (uint32_t)level;
        nmx_ptec_last[i].why = why;
        nmx_ptec_last[i].ref = ref;
    }
}
