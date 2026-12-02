/*
 * System Library - Memory Module libmem.c
 * User side fills a register block and traps with SYSCALL 17 (sys_memmap)
 * passing its PID; the kernel handler resolves the PCB itself.
 */

#include "string.h"
#include "mm64.h"
#include "syscall.h"
#include "libmem.h"
#include "dma.h"
#include "dpi_rtl.h"
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <pthread.h>

/* ------------------------------------------------------------------ locking
 * ONE recursive lock serialises every memory operation (alloc, free, read,
 * write, kmalloc, copies, DMA translation, process exit). The physical frame
 * pool, the swap device, the page tables of every process and the victim lists
 * are shared by all CPU threads, and since a page replacement may now take a
 * frame away from ANOTHER process, "translate + access" must be atomic with
 * respect to it. The lock is recursive because the public entry points call
 * each other (__write -> pg_setval -> pg_getpage ...).
 * Lock order: memory lock -> queue lock (krnl_find_proc) -> table pool lock.
 */
static pthread_mutex_t mm_big_lock;
static pthread_once_t  mm_big_lock_once = PTHREAD_ONCE_INIT;

static void mm_big_lock_init(void)
{
  pthread_mutexattr_t attr;

  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&mm_big_lock, &attr);
  pthread_mutexattr_destroy(&attr);
}

static void mm_lock(void)
{
  pthread_once(&mm_big_lock_once, mm_big_lock_init);
  pthread_mutex_lock(&mm_big_lock);
}

static void mm_unlock(void)
{
  pthread_mutex_unlock(&mm_big_lock);
}

/* ------------------------------------------------ replacement victim lists
 * Every address space keeps a FIFO list of its resident pages (mm->fifo_pgn,
 * newest first). A process whose own list is empty (all its pages are in swap
 * or it has not got a frame yet) may take the oldest page of another process:
 * without this a tiny RAM made "no free frame and no victim" a permanent error
 * for every process but the first one that touched memory.
 */
struct vict_node {
  struct mm_struct *mm;
  struct vict_node *next;
};

static struct vict_node *vict_list = NULL;   /* protected by the memory lock */

/* A page that must not be evicted right now: the source page of a DMA
 * descriptor while the destination page is being faulted in. */
static struct mm_struct *pin_mm  = NULL;
static addr_t            pin_pgn = 0;

static void vict_register(struct mm_struct *mm)
{
  struct vict_node *n, **pp;

  if (mm == NULL || mm->vict_registered)
    return;
  n = (struct vict_node *)malloc(sizeof(*n));
  if (n == NULL)
    return;
  n->mm = mm;
  n->next = NULL;
  for (pp = &vict_list; *pp != NULL; pp = &(*pp)->next)
    ;
  *pp = n;                        /* oldest address space is asked first */
  mm->vict_registered = 1;
}

static void vict_unregister(struct mm_struct *mm)
{
  struct vict_node **pp;

  for (pp = &vict_list; *pp != NULL; pp = &(*pp)->next) {
    if ((*pp)->mm == mm) {
      struct vict_node *dead = *pp;
      *pp = dead->next;
      free(dead);
      break;
    }
  }
  if (mm != NULL)
    mm->vict_registered = 0;
}

/* a FIFO entry is usable only while the page is really resident in RAM */
static int page_resident(struct mm_struct *mm, addr_t pgn)
{
  addr_t pte = pte_get_entry(mm, pgn, NULL);

  return PAGING_PAGE_PRESENT(pte) && !(pte & PAGING_PTE_SWAPPED_MASK);
}

/* take the OLDEST evictable page of [mm] out of its FIFO list */
static int fifo_take_oldest(struct mm_struct *mm, addr_t *retpgn)
{
  if (mm == NULL)
    return -1;

  for (;;) {
    struct pgn_t *pg, *prev = NULL, *cand = NULL, *cand_prev = NULL;

    /* the list is newest-first: the LAST usable node is the oldest page */
    for (pg = mm->fifo_pgn; pg != NULL; prev = pg, pg = pg->pg_next) {
      if (mm == pin_mm && pg->pgn == pin_pgn)
        continue;
      cand = pg;
      cand_prev = prev;
    }
    if (cand == NULL)
      return -1;

    if (cand_prev != NULL)
      cand_prev->pg_next = cand->pg_next;
    else
      mm->fifo_pgn = cand->pg_next;
    *retpgn = cand->pgn;
    free(cand);

    if (page_resident(mm, *retpgn))
      return 0;
    /* stale entry (page no longer resident): forget it, try the next one */
  }
}

/* give a page back as the OLDEST entry (undo of fifo_take_oldest) */
static void fifo_put_oldest(struct mm_struct *mm, addr_t pgn)
{
  struct pgn_t *node = (struct pgn_t *)malloc(sizeof(*node));
  struct pgn_t **pp;

  if (node == NULL)
    return;
  node->pgn = pgn;
  node->pg_next = NULL;
  for (pp = &mm->fifo_pgn; *pp != NULL; pp = &(*pp)->pg_next)
    ;
  *pp = node;
}

static void fifo_free_all(struct mm_struct *mm)
{
  struct pgn_t *pg = mm->fifo_pgn, *nx;

  while (pg != NULL) {
    nx = pg->pg_next;
    free(pg);
    pg = nx;
  }
  mm->fifo_pgn = NULL;
}

/* victim selection: own oldest page first, otherwise another process's */
static int pick_victim(struct mm_struct *mm, struct mm_struct **vmm, addr_t *vpgn)
{
  struct vict_node *n;

  if (fifo_take_oldest(mm, vpgn) == 0) {
    *vmm = mm;
    return 0;
  }
  for (n = vict_list; n != NULL; n = n->next) {
    if (n->mm != mm && fifo_take_oldest(n->mm, vpgn) == 0) {
      *vmm = n->mm;
      return 0;
    }
  }
  return -1;
}

#define LM_PAGESZ PAGING64_PAGESZ
#define KMEM_RG_MAX PAGING_MAX_SYMTBL_SZ

static addr_t lm_pgn(addr_t a) { return a / LM_PAGESZ; }
static addr_t lm_off(addr_t a) { return a % LM_PAGESZ; }

static int lm_align_pages(addr_t size)
{
  int n = (int)((size + LM_PAGESZ - 1) / LM_PAGESZ);
  return (n <= 0) ? 1 : n;
}

static void pte_mark_dirty(struct mm_struct *mm, addr_t pgn, struct pcb_t *c)
{
  addr_t *pte = mm64_pte_slot(mm, pgn, 0);
  (void)c;
  if (pte != NULL)
    SETBIT(*pte, PAGING_PTE_DIRTY_MASK);
}

/* ---------------------------------------------------------------- regions */

int enlist_vm_freerg_list(struct mm_struct *mm, struct vm_rg_struct *rg_elmt)
{
  struct vm_rg_struct *rg_node;

  if (mm == NULL || mm->mmap == NULL || rg_elmt == NULL)
    return -1;
  if (rg_elmt->rg_start >= rg_elmt->rg_end)
    return -1;

  rg_node = mm->mmap->vm_freerg_list;
  if (rg_node != NULL)
    rg_elmt->rg_next = rg_node;
  mm->mmap->vm_freerg_list = rg_elmt;
  return 0;
}

struct vm_rg_struct *get_symrg_byid(struct mm_struct *mm, int rgid)
{
  if (mm == NULL || rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return NULL;
  return &mm->symrgtbl[rgid];
}

/* ------------------------------------------------- privilege enforcement */

int mm_access_check(addr_t va, int mode_bit)
{
#ifdef MM64
  if (!mm64_is_canonical(va))
    return -1;
#endif
  if (mode_bit == RG_MODE_KERNEL)
    return 0;                       /* kernel access to canonical VA: allowed */
  if (mode_bit != RG_MODE_USER)
    return -1;                      /* invalid privilege mode */
  if (va >= kernel_base_addr)       /* user access crossing into kernel VA range */
    return -1;
  return 0;
}


/* ---------------------------------------------------------------- frames */

/* how many physical frames are still in the free pool of this memory device */
static int mm_free_frame_count(struct memphy_struct *mp)
{
  struct framephy_struct *fp;
  int n = 0;

  if (mp == NULL)
    return 0;
  for (fp = mp->free_fp_list; fp != NULL; fp = fp->fp_next)
    n++;
  return n;
}

/* frames the swap devices can absorb (a page that is swapped out frees one
 * frame, so swap capacity is what makes an over-committed VMA survivable) */
static int mm_swap_capacity(struct krnl_t *krnl)
{
  /* krnl->mswp is the raw device array handed over by main(), not a table of
   * pointers, so inspect only the active device through krnl->active_mswp. */
  if (krnl == NULL || krnl->active_mswp == NULL || krnl->active_mswp->maxsz == 0)
    return 0;
  return (int)(krnl->active_mswp->maxsz / (addr_t)PAGING64_PAGESZ);
}


/* ----------------------------------------------------------------- alloc */

int __alloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  struct vm_rg_struct rgnode;
  struct vm_area_struct *cur_vma;
  int inc_sz, rc, npg;
  addr_t old_sbrk;

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL)
    return -1;
  if (rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return -1;

  mm_lock();

  cur_vma = get_vma_by_num(caller->mm, vmaid);
  if (cur_vma == NULL) {
    mm_unlock();
    return -1;
  }

  /* 1. a freed region can satisfy the request */
  if (get_free_vmrg_area(caller, vmaid, (int)size, &rgnode) == 0) {
    caller->mm->symrgtbl[rgid].vmaid    = vmaid;
    caller->mm->symrgtbl[rgid].mode_bit = RG_MODE_USER;
    caller->mm->symrgtbl[rgid].rg_start = rgnode.rg_start;
    caller->mm->symrgtbl[rgid].rg_end   = rgnode.rg_end;
    *alloc_addr = rgnode.rg_start;
    mm_unlock();
    return 0;
  }

  /* 2. grow the break through SYSCALL 17 and CHECK the result */
  npg      = lm_align_pages(size);

  /* 2a. capacity check: refuse the request up front when neither the free
   * frame pool nor the swap devices can ever back the new pages. Without this
   * check liballoc returned a valid address that could never be mapped. */
  {
    int freef = mm_free_frame_count(caller->krnl->mram);
    int swpcap = mm_swap_capacity(caller->krnl);
    if (freef + swpcap < npg) {
      printf("[liballoc] pid=%u FAILED: need %d frame(s) for %ld byte(s) but only %d free frame(s) + %d swap page(s)\n",
             caller->pid, npg, (long)size, freef, swpcap);
      mm_unlock();
      return -1;
    }
  }
  inc_sz   = npg * (int)LM_PAGESZ;
  old_sbrk = cur_vma->sbrk;
  {
    struct sc_regs regs;
    memset(&regs, 0, sizeof(regs));
    regs.a1 = SYSMEM_INC_OP;
    regs.a2 = vmaid;
    regs.a3 = (arg_t)inc_sz;
    rc = _syscall(caller->krnl, caller->pid, 17, &regs);
  }

  if (rc != 0) {
    printf("[liballoc] pid=%u FAILED: cannot grow vma%d by %d bytes (RAM exhausted)\n",
           caller->pid, vmaid, inc_sz);
    mm_unlock();
    return -1;
  }

  if (!mm64_range_ready(caller->mm, old_sbrk, npg)) {
    printf("[liballoc] pid=%u FAILED: range 0x%lx has unmapped page(s)\n",
           caller->pid, (unsigned long)old_sbrk);
    mm_unlock();
    return -1;
  }

  caller->mm->symrgtbl[rgid].vmaid    = vmaid;
  caller->mm->symrgtbl[rgid].mode_bit = RG_MODE_USER;
  caller->mm->symrgtbl[rgid].rg_start = old_sbrk;
  caller->mm->symrgtbl[rgid].rg_end   = old_sbrk + size;
  *alloc_addr = old_sbrk;

  mm_unlock();
  return 0;
}

/* kfree_region - a kmalloc'ed block goes back to the physical frame pool and its
 * kernel-space mapping is cleared. It must never reach the USER free list: that
 * would hand out kernel addresses to a later liballoc(). */
static int kfree_region(struct pcb_t *caller, struct vm_rg_struct *rg)
{
  struct krnl_t *krnl = caller->krnl;
  addr_t pgn, npg, i;
  int released = 0;

  if (krnl == NULL || krnl->mm == NULL || krnl->mram == NULL)
    return -1;

  dma_wait_all();            /* the co-processor may still be using these frames */

  pgn = rg->rg_start / LM_PAGESZ;
  npg = (rg->rg_end - rg->rg_start + LM_PAGESZ - 1) / LM_PAGESZ;
  for (i = 0; i < npg; i++) {
    addr_t *pte = mm64_pte_slot(krnl->mm, pgn + i, 0);

    if (pte != NULL && PAGING_PAGE_PRESENT(*pte) && !(*pte & PAGING_PTE_SWAPPED_MASK)) {
      MEMPHY_put_freefp(krnl->mram, PAGING_PTE_FPN(*pte));
      *pte = 0;
      released++;
    }
  }

  rg->rg_start = rg->rg_end = 0;
  rg->mode_bit = RG_MODE_USER;
  rg->rg_next  = NULL;
  printf("[kfree] pid=%u returned %d kernel frame(s) to the free pool\n",
         caller->pid, released);
  return 0;
}

int __free(struct pcb_t *caller, int vmaid, int rgid)
{
  struct vm_rg_struct *rgnode;
  struct vm_rg_struct *freerg_node;

  mm_lock();

  if (rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ) {
    mm_unlock();
    return -1;
  }

  rgnode = get_symrg_byid(caller->mm, rgid);
  if (rgnode == NULL || (rgnode->rg_start == 0 && rgnode->rg_end == 0)) {
    mm_unlock();
    return -1;
  }

  if (rgnode->mode_bit == RG_MODE_KERNEL) {
    int rc = kfree_region(caller, rgnode);

    mm_unlock();
    return rc;
  }

  freerg_node = (struct vm_rg_struct *)malloc(sizeof(struct vm_rg_struct));
  if (freerg_node != NULL) {
    freerg_node->vmaid    = vmaid;
    freerg_node->mode_bit = RG_MODE_USER;
    freerg_node->rg_start = rgnode->rg_start;
    freerg_node->rg_end   = rgnode->rg_end;
    freerg_node->rg_next  = NULL;
    enlist_vm_freerg_list(caller->mm, freerg_node);
  }

  rgnode->rg_start = rgnode->rg_end = 0;
  rgnode->rg_next  = NULL;

  mm_unlock();
  return 0;
}

int liballoc(struct pcb_t *proc, addr_t size, uint32_t reg_index)
{
  addr_t addr = 0;
  int val = __alloc(proc, 0, reg_index, size, &addr);

  if (val != 0)
    return -1;

  if (reg_index < NUM_REGS)   /* [TV5] symrgtbl has 30 slots, regs only 10 */
    proc->regs[reg_index] = addr;

#ifdef IODUMP
  printf("[liballoc] pid=%u rgid=%u size=%lu -> va=0x%lx\n",
         proc->pid, reg_index, (unsigned long)size, (unsigned long)addr);
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1);
#endif
#endif
  return 0;
}

int libfree(struct pcb_t *proc, uint32_t reg_index)
{
  int val = __free(proc, 0, reg_index);

  if (val != 0)
    return -1;

#ifdef IODUMP
  printf("[libfree] pid=%u rgid=%u\n", proc->pid, reg_index);
#ifdef PAGETBL_DUMP
  print_pgtbl(proc, 0, -1);
#endif
#endif
  return 0;
}

/* ------------------------------------------------------------- page fault */

/* evict_one_page - RAM is full: copy the oldest evictable page to swap and hand
 * its frame over. The victim may belong to another process (see pick_victim). */
static int evict_one_page(struct mm_struct *mm, struct pcb_t *caller, addr_t va,
                          addr_t *outfpn)
{
  struct krnl_t *krnl = caller->krnl;
  struct mm_struct *vmm = NULL;
  addr_t vpgn = 0, pte_vic, vfpn, swpfpn = 0;

  if (pick_victim(mm, &vmm, &vpgn) != 0) {
    printf("[FAULT] pid=%u no free frame and no victim for va=0x%lx\n",
           caller->pid, (unsigned long)va);
    return -1;
  }

  /* a frame the co-processor is still reading or writing must not be recycled */
  dma_wait_all();

  pte_vic = pte_get_entry(vmm, vpgn, caller);
  vfpn = PAGING_PTE_FPN(pte_vic);

  if (MEMPHY_get_freefp(krnl->active_mswp, &swpfpn) != 0) {
    printf("[FAULT] pid=%u no free swap page (device full or not configured), cannot evict va=0x%lx\n",
           caller->pid, (unsigned long)(vpgn * LM_PAGESZ));
    fifo_put_oldest(vmm, vpgn);
    return -1;
  }
  if (__swap_cp_page(krnl->mram, vfpn, krnl->active_mswp, swpfpn) != 0) {
    MEMPHY_put_freefp(krnl->active_mswp, swpfpn);
    fifo_put_oldest(vmm, vpgn);
    return -1;
  }
  pte_set_swap(vmm, vpgn, krnl->active_mswp_id, swpfpn);

  if (vmm == mm)
    printf("[SWP] pid=%u swap-out va=0x%lx fpn=%lu -> swp#%lu\n",
           caller->pid, (unsigned long)(vpgn * LM_PAGESZ),
           (unsigned long)vfpn, (unsigned long)swpfpn);
  else
    printf("[SWP] pid=%u swap-out va=0x%lx fpn=%lu -> swp#%lu (frame needed by pid %u)\n",
           vmm->owner_pid, (unsigned long)(vpgn * LM_PAGESZ),
           (unsigned long)vfpn, (unsigned long)swpfpn, caller->pid);

  *outfpn = vfpn;
  return 0;
}

/* pg_getpage - demand-paging fault handler: bind a frame to [addr]
 *   1. resident  -> hit
 *   2. free frame available -> take it
 *   3. otherwise -> FIFO victim (own page first, else another process's),
 *      swap it out, reuse its frame
 *   4. if the target page was earlier swapped out, copy it back in
 */
int pg_getpage(struct mm_struct *mm, addr_t addr, int *fpn, struct pcb_t *caller)
{
  addr_t pgn = lm_pgn(addr);
  addr_t pte, swpoff = 0, newfpn = 0;
  struct krnl_t *krnl;
  int rc = -1;

  if (mm == NULL || caller == NULL || caller->krnl == NULL)
    return -1;
  krnl = caller->krnl;

  mm_lock();

  pte = pte_get_entry(mm, pgn, caller);
  if (!(pte & PAGING_PTE_RESERVE_MASK) && !PAGING_PAGE_PRESENT(pte)) {
    printf("[FAULT] pid=%u va=0x%lx was never allocated\n",
           caller->pid, (unsigned long)addr);
    goto out;
  }

  if (PAGING_PAGE_PRESENT(pte) && !(pte & PAGING_PTE_SWAPPED_MASK)) {
    *fpn = (int)PAGING_PTE_FPN(pte);
    rc = 0;
    goto out;
  }

  /* ---- need a physical frame ---------------------------------------- */
  if (MEMPHY_get_freefp(krnl->mram, &newfpn) != 0) {
    if (evict_one_page(mm, caller, addr, &newfpn) != 0)
      goto out;
  }

  /* ---- if the target itself lives in swap, bring the data back ------ */
  if (PAGING_PAGE_PRESENT(pte) && (pte & PAGING_PTE_SWAPPED_MASK)) {
    swpoff = PAGING_SWP(pte);
    if (__swap_cp_page(krnl->active_mswp, swpoff, krnl->mram, newfpn) != 0) {
      MEMPHY_put_freefp(krnl->mram, newfpn);
      goto out;
    }
    MEMPHY_put_freefp(krnl->active_mswp, swpoff);
    printf("[SWP] pid=%u swap-in  va=0x%lx swp#%lu -> fpn=%lu data restored\n",
           caller->pid, (unsigned long)(pgn * LM_PAGESZ),
           (unsigned long)swpoff, (unsigned long)newfpn);
  }

  pte_set_fpn(mm, pgn, newfpn, caller);
  enlist_pgn_node(&mm->fifo_pgn, pgn);
  if (caller->mm == mm)
    vict_register(mm);                 /* a user space: its pages can be victims */
  *fpn = (int)newfpn;
  rc = 0;

out:
  mm_unlock();
  return rc;
}

int pg_getval(struct mm_struct *mm, addr_t addr, BYTE *data, struct pcb_t *caller)
{
  int fpn = 0, rc = -1;
  int mode;
  addr_t phyaddr;
  struct sc_regs regs;

  mode = (caller != NULL && caller->krnl != NULL && mm == caller->krnl->mm)
         ? RG_MODE_KERNEL : RG_MODE_USER;
  if (mm_access_check(addr, mode) != 0)
    return -1;

  /* translation and access are one atomic step: another process must not be
   * able to steal the frame in between */
  mm_lock();
  if (pg_getpage(mm, addr, &fpn, caller) == 0) {
    phyaddr = (addr_t)fpn * LM_PAGESZ + lm_off(addr);
    memset(&regs, 0, sizeof(regs));
    regs.a1 = SYSMEM_IO_READ;
    regs.a2 = phyaddr;
    _syscall(caller->krnl, caller->pid, 17, &regs);
    *data = (BYTE)(regs.a3 & 0xFF);
    rc = 0;
  }
  mm_unlock();
  return rc;
}

int pg_setval(struct mm_struct *mm, addr_t addr, BYTE value, struct pcb_t *caller)
{
  int fpn = 0, rc = -1;
  int mode;
  addr_t phyaddr;
  struct sc_regs regs;

  mode = (caller != NULL && caller->krnl != NULL && mm == caller->krnl->mm)
         ? RG_MODE_KERNEL : RG_MODE_USER;
  if (mm_access_check(addr, mode) != 0)
    return -1;

  mm_lock();
  if (pg_getpage(mm, addr, &fpn, caller) == 0) {
    pte_mark_dirty(mm, lm_pgn(addr), caller);
    phyaddr = (addr_t)fpn * LM_PAGESZ + lm_off(addr);

    memset(&regs, 0, sizeof(regs));
    regs.a1 = SYSMEM_IO_WRITE;
    regs.a2 = phyaddr;
    regs.a3 = (arg_t)(unsigned char)value;
    _syscall(caller->krnl, caller->pid, 17, &regs);
    rc = 0;
  }
  mm_unlock();
  return rc;
}

/* ------------------------------------------------------------ user access */

int __read(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE *data)
{
  struct vm_rg_struct *currg;
  addr_t va;
  struct mm_struct *target;
  int rc = -1;

  (void)vmaid;

  mm_lock();

  currg = get_symrg_byid(caller->mm, rgid);
  if (currg == NULL || (currg->rg_start == 0 && currg->rg_end == 0))
    goto out;
  if (currg->rg_start + offset >= currg->rg_end)
    goto out;

  va = currg->rg_start + offset;
  if (currg->mode_bit == RG_MODE_KERNEL || mm_access_check(va, RG_MODE_USER) != 0) {
    printf("[FAULT] pid=%u READ denied at kernel va=0x%lx (region mode=%s, mode_bit=%d)\n",
           caller->pid, (unsigned long)va,
           currg->mode_bit == RG_MODE_KERNEL ? "kernel" : "user",
           currg->mode_bit);
    goto out;
  }

  target = (currg->mode_bit == RG_MODE_KERNEL) ? caller->krnl->mm : caller->mm;
  rc = pg_getval(target, va, data, caller);

out:
  mm_unlock();
  return rc;
}

int libread(struct pcb_t *proc, uint32_t source, addr_t offset, uint32_t *destination)
{
  BYTE data = 0;
  int val;

  /* keep the MMU consistent with any in-flight DMA */
  dma_wait_all();
  val = __read(proc, 0, source, offset, &data);

  if (val == 0)
    *destination = (uint32_t)(unsigned char)data;

#ifdef IODUMP
  printf("[libread] pid=%u rgid=%u off=%lu -> %s%u\n",
         proc->pid, source, (unsigned long)offset,
         val == 0 ? "data=" : "FAILED val=", *destination);
#endif
  return val;
}

int __write(struct pcb_t *caller, int vmaid, int rgid, addr_t offset, BYTE value)
{
  struct vm_rg_struct *currg;
  struct mm_struct *target;
  addr_t va;

  mm_lock();

  currg = get_symrg_byid(caller->mm, rgid);
  if (currg == NULL) {
    mm_unlock();
    return -1;
  }
  if (currg->rg_start == 0 && currg->rg_end == 0) {
    mm_unlock();
    return -1;
  }
  if (currg->rg_start + offset >= currg->rg_end) {
    mm_unlock();
    return -1;
  }

  va = currg->rg_start + offset;
  if (currg->mode_bit == RG_MODE_KERNEL || mm_access_check(va, RG_MODE_USER) != 0) {
    printf("[FAULT] pid=%u WRITE denied at kernel va=0x%lx (region mode=%s, mode_bit=%d)\n",
           caller->pid, (unsigned long)va,
           currg->mode_bit == RG_MODE_KERNEL ? "kernel" : "user",
           currg->mode_bit);
    mm_unlock();
    return -1;
  }

  target = (currg->mode_bit == RG_MODE_KERNEL) ? caller->krnl->mm : caller->mm;
  if (pg_setval(target, va, value, caller) != 0) {
    mm_unlock();
    return -1;
  }

  mm_unlock();
  return 0;
}

int libwrite(struct pcb_t *proc, BYTE data, uint32_t destination, addr_t offset)
{
  int val;

  dma_wait_all();
  val = __write(proc, 0, destination, offset, data);

#ifdef IODUMP
  printf("[libwrite] pid=%u rgid=%u data=%u off=%lu %s\n",
         proc->pid, destination, (unsigned)data, (unsigned long)offset,
         val == 0 ? "ok" : "FAILED");
#endif
  return val;
}

/* ------------------------------------------------------- kernel memory API */

/* kmalloc_take_frames - kmalloc needs ONE physically contiguous run of frames.
 * Take it as a whole or not at all (a non contiguous fallback would silently
 * break the "physically contiguous" contract of KMALLOC). */
static int kmalloc_take_frames(struct krnl_t *krnl, int npg, struct framephy_struct **frames)
{
  struct framephy_struct *head = NULL, *tail = NULL;
  addr_t *run;
  int i;

  *frames = NULL;
  if (krnl == NULL || krnl->mram == NULL || npg <= 0)
    return -1;

  run = (addr_t *)malloc(sizeof(addr_t) * (size_t)npg);
  if (run == NULL)
    return -1;
  if (MEMPHY_get_contig_freefp(krnl->mram, npg, run) != 0) {
    free(run);
    return -1;
  }

  for (i = 0; i < npg; i++) {
    struct framephy_struct *node = (struct framephy_struct *)malloc(sizeof(*node));

    if (node == NULL) {
      /* give everything back */
      struct framephy_struct *it = head, *nx;
      int k;

      for (; it != NULL; it = nx) {
        nx = it->fp_next;
        free(it);
      }
      for (k = 0; k < npg; k++)
        MEMPHY_put_freefp(krnl->mram, run[k]);
      free(run);
      return -1;
    }
    node->fpn = run[i];
    node->owner = NULL;
    node->fp_next = NULL;
    if (head == NULL) head = tail = node;
    else { tail->fp_next = node; tail = node; }
  }

  free(run);
  *frames = head;
  return 0;
}

static void kmalloc_give_back(struct krnl_t *krnl, struct framephy_struct *frames)
{
  struct framephy_struct *it = frames, *nx;

  for (; it != NULL; it = nx) {
    nx = it->fp_next;
    MEMPHY_put_freefp(krnl->mram, it->fpn);
    free(it);
  }
}

/* kmalloc carves a physically contiguous block out of MEMRAM and maps it in
 * the KERNEL address space (krnl->mm), never in the user space. */
addr_t __kmalloc(struct pcb_t *caller, int vmaid, int rgid, addr_t size, addr_t *alloc_addr)
{
  struct krnl_t *krnl;
  struct framephy_struct *frames = NULL, *it;
  struct pcb_t kctx;
  addr_t va, first_fpn = 0, mapped;
  int npg;

  (void)vmaid;

  if (caller == NULL || caller->krnl == NULL)
    return (addr_t)-1;
  if (size == 0 || rgid < 0 || rgid >= PAGING_MAX_SYMTBL_SZ)
    return (addr_t)-1;

  krnl = caller->krnl;
  if (krnl->mm == NULL)
    return (addr_t)-1;

  npg = lm_align_pages(size);
  if (kmalloc_take_frames(krnl, npg, &frames) != 0) {
    printf("[kmalloc] pid=%u FAILED: %d contiguous frame(s) unavailable\n",
           caller->pid, npg);
    return (addr_t)-1;
  }
  first_fpn = frames->fpn;

  va = krnl->kmem_sbrk;
  if (va < kernel_base_addr)
    va = kernel_base_addr;
  va = (va + LM_PAGESZ - 1) & ~(LM_PAGESZ - 1);
#ifdef MM64
  if (!mm64_is_canonical(va) ||
      !mm64_is_canonical(va + (addr_t)npg * LM_PAGESZ - 1)) {
    printf("[kmalloc] pid=%u FAILED: non-canonical kernel va=0x%lx\n",
           caller->pid, (unsigned long)va);
    kmalloc_give_back(krnl, frames);
    return (addr_t)-1;
  }
#endif

  /* map them in the kernel page table */
  kctx = *caller;
  kctx.mm = krnl->mm;
  mapped = vmap_page_range(&kctx, va, npg, frames, NULL);
  if (mapped != (addr_t)npg) {
    addr_t i;

    printf("[kmalloc] pid=%u FAILED: cannot map kernel range at 0x%lx\n",
           caller->pid, (unsigned long)va);
    if (mapped == (addr_t)-1)
      mapped = 0;
    for (i = 0; i < mapped; i++) {
      addr_t *pte = mm64_pte_slot(krnl->mm, va / LM_PAGESZ + i, 0);
      if (pte != NULL)
        *pte = 0;
    }
    kmalloc_give_back(krnl, frames);
    return (addr_t)-1;
  }

  /* the frame list was only a carrier: the PTEs now hold the frame numbers */
  for (it = frames; it != NULL; ) {
    struct framephy_struct *nx = it->fp_next;
    free(it);
    it = nx;
  }

  /* record the kernel region in the process symbol table as kernel-owned */
  caller->mm->symrgtbl[rgid].vmaid    = 0;
  caller->mm->symrgtbl[rgid].mode_bit = RG_MODE_KERNEL;
  caller->mm->symrgtbl[rgid].rg_start = va;
  caller->mm->symrgtbl[rgid].rg_end   = va + (addr_t)npg * LM_PAGESZ;

  krnl->kmem_sbrk = va + (addr_t)npg * LM_PAGESZ;
  if (alloc_addr != NULL)
    *alloc_addr = va;

  printf("[kmalloc] pid=%u rgid=%d size=%lu -> %d frame(s) @ fpn=%lu.. contig, kva=0x%lx\n",
         caller->pid, rgid, (unsigned long)size, npg,
         (unsigned long)first_fpn, (unsigned long)va);
  return va;
}

int libkmem_malloc(struct pcb_t *caller, uint32_t size, uint32_t reg_index)
{
  addr_t addr;

  mm_lock();
  addr = __kmalloc(caller, 0, (int)reg_index, (addr_t)size, NULL);
  mm_unlock();

  if (addr == (addr_t)-1)
    return -1;

  if (reg_index < NUM_REGS)   /* [TV5] symrgtbl has 30 slots, regs only 10 */
    caller->regs[reg_index] = addr;   /* the register points at kernel VA */
  return 0;
}

/* ------------------------------------------------------------ copy helpers */

int libkmem_copy_from_user(struct pcb_t *caller, uint32_t source, uint32_t destination,
                           uint32_t offset, uint32_t size)
{
  struct vm_rg_struct *kdst, *usrc;
  BYTE data;
  uint32_t i;
  int rc = -1;

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mm == NULL)
    return -1;

  dma_wait_all();                  /* user data may be the target of a DMA in flight */

  mm_lock();

  usrc = get_symrg_byid(caller->mm, (int)source);
  kdst = get_symrg_byid(caller->mm, (int)destination);
  if (usrc == NULL || kdst == NULL ||
      usrc->rg_end <= usrc->rg_start || kdst->rg_end <= kdst->rg_start) {
    printf("[copy_from_user] FAILED: invalid source/destination region\n");
    goto out;
  }
  if (usrc->mode_bit != RG_MODE_USER) {
    printf("[copy_from_user] FAILED: rgid=%u is not a user buffer (mode_bit=%d)\n",
           source, usrc->mode_bit);
    goto out;
  }
  if (kdst->mode_bit != RG_MODE_KERNEL) {
    printf("[copy_from_user] FAILED: rgid=%u is not a kernel buffer (mode_bit=%d)\n",
           destination, kdst->mode_bit);
    goto out;
  }
  if ((uint64_t)offset + (uint64_t)size > (uint64_t)(usrc->rg_end - usrc->rg_start)) {
    printf("[copy_from_user] FAILED: user read out of bounds (off=%u size=%u len=%lu)\n",
           offset, size, (unsigned long)(usrc->rg_end - usrc->rg_start));
    goto out;
  }
  if ((uint64_t)size > (uint64_t)(kdst->rg_end - kdst->rg_start)) {
    printf("[copy_from_user] FAILED: kernel write out of bounds (size=%u len=%lu)\n",
           size, (unsigned long)(kdst->rg_end - kdst->rg_start));
    goto out;
  }
  if (size > 0) {
    addr_t ustart = usrc->rg_start + (addr_t)offset;
    addr_t uend   = ustart + (addr_t)size - 1;
    addr_t kstart = kdst->rg_start;
    addr_t kend   = kstart + (addr_t)size - 1;

    if (mm_access_check(ustart, RG_MODE_USER) != 0 ||
        mm_access_check(uend, RG_MODE_USER) != 0) {
      printf("[copy_from_user] FAILED: user range 0x%lx..0x%lx violates user access/canonical check\n",
             (unsigned long)ustart, (unsigned long)uend);
      goto out;
    }
    if (mm_access_check(kstart, RG_MODE_KERNEL) != 0 ||
        mm_access_check(kend, RG_MODE_KERNEL) != 0) {
      printf("[copy_from_user] FAILED: kernel range 0x%lx..0x%lx violates canonical check\n",
             (unsigned long)kstart, (unsigned long)kend);
      goto out;
    }
  }

  rc = 0;
  for (i = 0; i < size; i++) {
    if (__read(caller, 0, (int)source, (addr_t)(offset + i), &data) != 0) {
      printf("[copy_from_user] FAILED reading user byte %u\n", offset + i);
      rc = -1;
      break;
    }
    if (pg_setval(caller->krnl->mm, kdst->rg_start + i, data, caller) != 0) {
      printf("[copy_from_user] FAILED writing kernel byte %u\n", i);
      rc = -1;
      break;
    }
  }

out:
  mm_unlock();
  printf("[copy_from_user] pid=%u user_rgid=%u -> kern_rgid=%u off=%u size=%u %s\n",
         caller->pid, source, destination, offset, size, rc == 0 ? "ok" : "FAILED");
  return rc;
}

int libkmem_copy_to_user(struct pcb_t *caller, uint32_t source, uint32_t destination,
                         uint32_t offset, uint32_t size)
{
  struct vm_rg_struct *ksrc, *udst;
  BYTE data;
  uint32_t i;
  int rc = -1;

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL ||
      caller->krnl->mm == NULL)
    return -1;

  dma_wait_all();                  /* kernel data may be the target of a DMA in flight */

  mm_lock();

  ksrc = get_symrg_byid(caller->mm, (int)source);
  udst = get_symrg_byid(caller->mm, (int)destination);
  if (ksrc == NULL || udst == NULL ||
      ksrc->rg_end <= ksrc->rg_start || udst->rg_end <= udst->rg_start) {
    printf("[copy_to_user] FAILED: invalid source/destination region\n");
    goto out;
  }
  if (ksrc->mode_bit != RG_MODE_KERNEL) {
    printf("[copy_to_user] FAILED: rgid=%u is not a kernel buffer (mode_bit=%d)\n",
           source, ksrc->mode_bit);
    goto out;
  }
  if (udst->mode_bit != RG_MODE_USER) {
    printf("[copy_to_user] FAILED: rgid=%u is not a user buffer (mode_bit=%d)\n",
           destination, udst->mode_bit);
    goto out;
  }
  if ((uint64_t)size > (uint64_t)(ksrc->rg_end - ksrc->rg_start)) {
    printf("[copy_to_user] FAILED: kernel read out of bounds (size=%u len=%lu)\n",
           size, (unsigned long)(ksrc->rg_end - ksrc->rg_start));
    goto out;
  }
  if ((uint64_t)offset + (uint64_t)size > (uint64_t)(udst->rg_end - udst->rg_start)) {
    printf("[copy_to_user] FAILED: user write out of bounds (off=%u size=%u len=%lu)\n",
           offset, size, (unsigned long)(udst->rg_end - udst->rg_start));
    goto out;
  }
  if (size > 0) {
    addr_t kstart = ksrc->rg_start;
    addr_t kend   = kstart + (addr_t)size - 1;
    addr_t ustart = udst->rg_start + (addr_t)offset;
    addr_t uend   = ustart + (addr_t)size - 1;

    if (mm_access_check(kstart, RG_MODE_KERNEL) != 0 ||
        mm_access_check(kend, RG_MODE_KERNEL) != 0) {
      printf("[copy_to_user] FAILED: kernel range 0x%lx..0x%lx violates canonical check\n",
             (unsigned long)kstart, (unsigned long)kend);
      goto out;
    }
    if (mm_access_check(ustart, RG_MODE_USER) != 0 ||
        mm_access_check(uend, RG_MODE_USER) != 0) {
      printf("[copy_to_user] FAILED: user range 0x%lx..0x%lx violates user access/canonical check\n",
             (unsigned long)ustart, (unsigned long)uend);
      goto out;
    }
  }

  rc = 0;
  for (i = 0; i < size; i++) {
    if (pg_getval(caller->krnl->mm, ksrc->rg_start + i, &data, caller) != 0) {
      printf("[copy_to_user] FAILED reading kernel byte %u\n", i);
      rc = -1;
      break;
    }
    if (__write(caller, 0, (int)destination, (addr_t)(offset + i), data) != 0) {
      printf("[copy_to_user] FAILED writing user byte %u\n", offset + i);
      rc = -1;
      break;
    }
  }

out:
  mm_unlock();
  printf("[copy_to_user] pid=%u kern_rgid=%u -> user_rgid=%u off=%u size=%u %s\n",
         caller->pid, source, destination, offset, size, rc == 0 ? "ok" : "FAILED");
  return rc;
}

/* -------------------------------------------------------------------- DMA */

/*
 * libmem_dma_memcpy - copy [size] bytes from region [src] to region [dst], both
 * starting at [offset], with the co-processor.
 *
 * The CPU side translates virtual -> physical addresses through the MMU and the
 * co-processor then moves the bytes by PHYSICAL (bus) address, so:
 *   - both ranges must lie inside their regions (a transfer cannot spill over
 *     into a neighbouring region or into another process's frames);
 *   - the virtual range is cut at page boundaries: consecutive pages are NOT
 *     consecutive frames, so every page-sized piece is its own descriptor;
 *   - the source page is pinned while the destination page is faulted in, so
 *     the second translation cannot evict the frame the first one returned.
 * The descriptors are only queued: the CPU does not wait for them.
 */
int libmem_dma_memcpy(struct pcb_t *caller, uint32_t src, uint32_t dst,
                      uint32_t offset, uint32_t size)
{
  struct vm_rg_struct *srg, *drg;
  struct mm_struct *sm, *dm;
  uint64_t slen, dlen;
  uint32_t done = 0;
  addr_t first_sva = 0, first_spa = 0, first_dva = 0, first_dpa = 0;
  int chunks = 0, rc = 0;

  if (caller == NULL || caller->mm == NULL)
    return -1;

  mm_lock();

  srg = get_symrg_byid(caller->mm, (int)src);
  drg = get_symrg_byid(caller->mm, (int)dst);
  if (srg == NULL || drg == NULL || srg->rg_end <= srg->rg_start ||
      drg->rg_end <= drg->rg_start) {
    printf("[dma_memcpy] pid=%u FAILED: rgid %u or %u is not an allocated region\n",
           caller->pid, src, dst);
    rc = -1;
    goto out;
  }

  slen = srg->rg_end - srg->rg_start;
  dlen = drg->rg_end - drg->rg_start;
  if ((uint64_t)offset + size > slen || (uint64_t)offset + size > dlen) {
    printf("[dma_memcpy] pid=%u FAILED: offset %u + size %u exceeds a region "
           "(source %lu byte(s), destination %lu byte(s))\n",
           caller->pid, offset, size, (unsigned long)slen, (unsigned long)dlen);
    rc = -1;
    goto out;
  }

  sm = (srg->mode_bit == RG_MODE_KERNEL) ? caller->krnl->mm : caller->mm;
  dm = (drg->mode_bit == RG_MODE_KERNEL) ? caller->krnl->mm : caller->mm;

  while (done < size) {
    addr_t sva = srg->rg_start + offset + done;
    addr_t dva = drg->rg_start + offset + done;
    addr_t spa, dpa;
    uint32_t chunk = size - done;
    int sfpn = 0, dfpn = 0;

    if (chunk > LM_PAGESZ - lm_off(sva)) chunk = (uint32_t)(LM_PAGESZ - lm_off(sva));
    if (chunk > LM_PAGESZ - lm_off(dva)) chunk = (uint32_t)(LM_PAGESZ - lm_off(dva));

    /* CPU side: two MMU translations, VA -> PA */
    if (pg_getpage(sm, sva, &sfpn, caller) != 0) {
      rc = -1;
      break;
    }
    pin_mm = sm;
    pin_pgn = lm_pgn(sva);
    rc = pg_getpage(dm, dva, &dfpn, caller);
    pin_mm = NULL;
    if (rc != 0) {
      printf("[dma_memcpy] pid=%u FAILED: no frame for the destination page while "
             "the source page is pinned (source and destination need 2 frames)\n",
             caller->pid);
      break;
    }
    spa = (addr_t)sfpn * LM_PAGESZ + lm_off(sva);
    dpa = (addr_t)dfpn * LM_PAGESZ + lm_off(dva);

    /* hand physical addresses to the co-processor: asynchronous submit */
    rc = do_dma(caller, spa, dpa, chunk);
    if (rc != 0)
      break;

    if (chunks == 0) {
      first_sva = sva; first_spa = spa;
      first_dva = dva; first_dpa = dpa;
    }
    chunks++;
    done += chunk;
  }

  if (rc == 0 && chunks > 0) {
    printf("[dma_memcpy] t=%8lluus pid=%u rgid %u->%u va=0x%lx->pa=0x%lx  va=0x%lx->pa=0x%lx len=%u rc=%d (queued",
           (unsigned long long)bus_clock_us(), caller->pid, src, dst,
           (unsigned long)first_sva, (unsigned long)first_spa,
           (unsigned long)first_dva, (unsigned long)first_dpa, size, rc);
    if (chunks > 1)
      printf(" as %d page-sized descriptors", chunks);
    printf(", CPU continues)\n");
  } else if (rc != 0 && chunks > 0) {
    printf("[dma_memcpy] pid=%u FAILED after %u of %u byte(s) were queued\n",
           caller->pid, done, size);
  }

out:
  mm_unlock();
  return rc;
}

int free_pcb_memph(struct pcb_t *caller)
{
  int released, i;

  if (caller == NULL || caller->mm == NULL)
    return 0;

  /* the co-processor must be finished with this process's frames before they
   * are recycled: otherwise a late transfer would write into a frame that has
   * already been handed to another process */
  dma_wait_all();

  mm_lock();

  /* [TV5] read the walk counters under the lock: another CPU may be walking
   * this mm while it scans the FIFO victim lists (TSan data race) */
  mm64_print_stats(caller->mm, "exit");

  /* kmalloc'ed blocks belong to the kernel but live and die with the process
   * that asked for them: give their frames back too */
  for (i = 0; i < PAGING_MAX_SYMTBL_SZ; i++) {
    struct vm_rg_struct *rg = &caller->mm->symrgtbl[i];

    if (rg->mode_bit == RG_MODE_KERNEL && rg->rg_end > rg->rg_start)
      kfree_region(caller, rg);
  }

  released = mm64_release_frames(caller->krnl, caller->mm);
  vict_unregister(caller->mm);
  fifo_free_all(caller->mm);

  mm_unlock();
  return released;
}

/* --------------------------------------------------------------- region fit */

/* FIFO replacement: the oldest resident page of [mm] */
int find_victim_page(struct mm_struct *mm, addr_t *retpgn)
{
  int rc;

  if (mm == NULL || retpgn == NULL)
    return -1;
  mm_lock();
  rc = fifo_take_oldest(mm, retpgn);
  mm_unlock();
  return rc;
}

int get_free_vmrg_area(struct pcb_t *caller, int vmaid, int size, struct vm_rg_struct *newrg)
{
  struct vm_area_struct *cur_vma = get_vma_by_num(caller->mm, vmaid);
  struct vm_rg_struct *rgit;

  if (cur_vma == NULL || newrg == NULL)
    return -1;

  rgit = cur_vma->vm_freerg_list;
  if (rgit == NULL)
    return -1;

  newrg->rg_start = (addr_t)-1;
  newrg->rg_end   = (addr_t)-1;
  newrg->vmaid    = vmaid;
  newrg->mode_bit = RG_MODE_USER;

  while (rgit != NULL) {
    if (rgit->rg_end > rgit->rg_start &&
        rgit->rg_start + (addr_t)size <= rgit->rg_end) {
      newrg->rg_start = rgit->rg_start;
      newrg->rg_end   = rgit->rg_start + (addr_t)size;

      if (rgit->rg_start + (addr_t)size < rgit->rg_end) {
        rgit->rg_start += (addr_t)size;
      } else {
        struct vm_rg_struct *nextrg = rgit->rg_next;
        if (nextrg != NULL) {
          rgit->rg_start = nextrg->rg_start;
          rgit->rg_end   = nextrg->rg_end;
          rgit->rg_next  = nextrg->rg_next;
          free(nextrg);
        } else {
          rgit->rg_start = rgit->rg_end;
          rgit->rg_next  = NULL;
        }
      }
      break;
    }
    rgit = rgit->rg_next;
  }

  if (newrg->rg_start == (addr_t)-1)
    return -1;
  return 0;
}
