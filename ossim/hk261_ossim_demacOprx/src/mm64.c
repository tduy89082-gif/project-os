/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * PAGING based Memory Management - REAL 5-level hierarchical page table
 *
 * Address split (57-bit virtual bus):
 *   PGD 56:48 | P4D 47:39 | PUD 38:30 | PMD 29:21 | PT 20:12 | offset 11:0
 *
 * Every level is a genuine 512-entry table allocated on demand, therefore one
 * translation costs exactly 5 memory reads (4 directories + 1 PTE) and the
 * hierarchy size is measurable. mm_struct holds the counters the report needs:
 *   pg_walks        number of translations performed
 *   pg_mem_accesses pg_walks * 5 memory reads
 *   pg_tbl_pages    number of 4KB tables allocated for this address space
 */

#include "mm64.h"
#include "mm.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

#if defined(MM64)

#define PGTBL_NENT   PAGING64_PGTBL_NENT
#define PGTBL_NBYTES ((unsigned long)PGTBL_NENT * sizeof(addr_t))
#define PGTBL_LEVELS PAGING64_PGTBL_LEVELS

/* table pool: a 0 entry means "absent", entry (i+1) points at tbl_pool[i].
 * The pool is shared by every address space and grows with realloc(), while the
 * loader thread creates new address spaces concurrently with the CPU threads that
 * walk the tables: tbl_lock keeps the array itself consistent. (The contents of a
 * table are protected by the global memory lock of libmem.c.) */
static addr_t **tbl_pool = NULL;
static int tbl_n = 0;
static int tbl_cap = 0;
static pthread_mutex_t tbl_lock = PTHREAD_MUTEX_INITIALIZER;

static addr_t *tbl_get(int idx)
{
  addr_t *t = NULL;

  pthread_mutex_lock(&tbl_lock);
  if (idx >= 0 && idx < tbl_n)
    t = tbl_pool[idx];
  pthread_mutex_unlock(&tbl_lock);
  return t;
}

static void tbl_free(int idx)
{
  pthread_mutex_lock(&tbl_lock);
  if (idx >= 0 && idx < tbl_n && tbl_pool[idx] != NULL) {
    free(tbl_pool[idx]);
    tbl_pool[idx] = NULL;
  }
  pthread_mutex_unlock(&tbl_lock);
}

static const int lvl_shift[PGTBL_LEVELS] = { 48, 39, 30, 21, 12 };

static int new_table(struct mm_struct *mm)
{
  int idx;

  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock khi cập nhật pg_tbl_pages */
  pthread_mutex_lock(&tbl_lock);
  if (tbl_n == tbl_cap) {
    int ncap = tbl_cap ? tbl_cap * 2 : 64;
    addr_t **np = (addr_t **)realloc(tbl_pool, (size_t)ncap * sizeof(addr_t *));
    if (np == NULL) {
      pthread_mutex_unlock(&tbl_lock);
      return -1;
    }
    tbl_pool = np;
    tbl_cap = ncap;
  }

  tbl_pool[tbl_n] = (addr_t *)calloc(PGTBL_NENT, sizeof(addr_t));
  if (tbl_pool[tbl_n] == NULL) {
    pthread_mutex_unlock(&tbl_lock);
    return -1;
  }
  idx = tbl_n++;
  pthread_mutex_unlock(&tbl_lock);

  if (mm != NULL)
    mm->pg_tbl_pages++;
  return idx;
}

/*
 * mm64_is_canonical - check 57-bit canonical address sign-extension
 * Bits 63..57 must match bit 56:
 *   - 0x0000000000000000 .. 0x00ffffffffffffff (user space, upper == 0x00)
 *   - 0xff00000000000000 .. 0xffffffffffffffff (kernel space, upper == 0xff)
 */
int mm64_is_canonical(addr_t addr)
{
  uint64_t upper = (uint64_t)addr >> PAGING64_CANONICAL_SHIFT;
  return (upper == 0x00ULL || upper == 0xffULL);
}

/*
 * init_pte - build a PTE value
 */
int init_pte(addr_t *pte, int pre, addr_t fpn, int drt,
             int swp, int swptyp, addr_t swpoff)
{
  if (pre != 0) {
    if (swp == 0) {
      if (fpn == 0)
        return -1;
      SETBIT(*pte, PAGING_PTE_PRESENT_MASK);
      CLRBIT(*pte, PAGING_PTE_SWAPPED_MASK);
      CLRBIT(*pte, PAGING_PTE_DIRTY_MASK);
      SETVAL(*pte, fpn, PAGING_PTE_FPN_MASK, PAGING_PTE_FPN_LOBIT);
    } else {
      SETBIT(*pte, PAGING_PTE_PRESENT_MASK);
      SETBIT(*pte, PAGING_PTE_SWAPPED_MASK);
      CLRBIT(*pte, PAGING_PTE_DIRTY_MASK);
      SETVAL(*pte, swptyp, PAGING_PTE_SWPTYP_MASK, PAGING_PTE_SWPTYP_LOBIT);
      SETVAL(*pte, swpoff, PAGING_PTE_SWPOFF_MASK, PAGING_PTE_SWPOFF_LOBIT);
    }
  }
  return 0;
}

/*
 * get_pd_from_address - split a canonical 64-bit virtual address into 5 table indices
 */
int get_pd_from_address(addr_t addr, addr_t *pgd, addr_t *p4d, addr_t *pud,
                        addr_t *pmd, addr_t *pt)
{
  *pgd = PAGING64_ADDR_PGD(addr);
  *p4d = PAGING64_ADDR_P4D(addr);
  *pud = PAGING64_ADDR_PUD(addr);
  *pmd = PAGING64_ADDR_PMD(addr);
  *pt  = PAGING64_ADDR_PT(addr);

  if (!mm64_is_canonical(addr))
    return -1;              /* non-canonical address (hole between 57-bit halves) */
  return 0;
}

int get_pd_from_pagenum(addr_t pgn, addr_t *pgd, addr_t *p4d, addr_t *pud,
                        addr_t *pmd, addr_t *pt)
{
  return get_pd_from_address(pgn * PAGING64_PAGESZ, pgd, p4d, pud, pmd, pt);
}

/*
 * mm64_walk - descend the 5 levels, return the PTE slot of [addr]
 * @create 1 -> allocate the missing intermediate tables on demand
 * Counts the translation walks and per-level memory reads on [mm].
 */
addr_t *mm64_walk(struct mm_struct *mm, addr_t addr, int create)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock khi duyệt/cấp phát bảng trang */
  addr_t idx[PGTBL_LEVELS];
  addr_t *cur;
  int lvl;

  if (mm == NULL || mm->pgd == NULL)
    return NULL;
  if (get_pd_from_address(addr, &idx[0], &idx[1], &idx[2], &idx[3], &idx[4]) != 0)
    return NULL;

  mm->pg_walks++;

  cur = mm->pgd;                            /* level 0: PGD */
  for (lvl = 0; lvl < PGTBL_LEVELS - 1; lvl++) {
    addr_t ent;
    addr_t *next;

    mm->pg_mem_accesses++;                  /* read directory entry at level lvl */
    ent = cur[idx[lvl]];

    if (ent == 0) {
      int ni;
      if (!create)
        return NULL;
      ni = new_table(mm);
      if (ni < 0)
        return NULL;
      cur[idx[lvl]] = (addr_t)(ni + 1);
      next = tbl_get(ni);
    } else {
      next = tbl_get((int)(ent - 1));
    }
    if (next == NULL)
      return NULL;
    cur = next;                             /* descend to level lvl+1 */
  }
  mm->pg_mem_accesses++;                    /* read leaf PTE entry at PT (level 1) */
  return &cur[idx[4]];
}

addr_t *mm64_pte_slot(struct mm_struct *mm, addr_t pgn, int create)
{
  return mm64_walk(mm, pgn * PAGING64_PAGESZ, create);
}

/* ---- PTE accessors ---------------------------------------------------- */

int pte_set_swap(struct mm_struct *mm, addr_t pgn, int swptyp, addr_t swpoff)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  addr_t *pte = mm64_pte_slot(mm, pgn, 0);
  if (pte == NULL)
    return -1;
  SETBIT(*pte, PAGING_PTE_PRESENT_MASK);
  SETBIT(*pte, PAGING_PTE_SWAPPED_MASK);    /* present but data is in swap */
  CLRBIT(*pte, PAGING_PTE_RESERVE_MASK);
  SETVAL(*pte, swptyp, PAGING_PTE_SWPTYP_MASK, PAGING_PTE_SWPTYP_LOBIT);
  SETVAL(*pte, swpoff, PAGING_PTE_SWPOFF_MASK, PAGING_PTE_SWPOFF_LOBIT);
  return 0;
}

int pte_set_fpn(struct mm_struct *mm, addr_t pgn, addr_t fpn, struct pcb_t *caller)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  addr_t *pte = mm64_walk(mm, (addr_t)pgn * PAGING64_PAGESZ, 1);
  (void)caller;
  if (pte == NULL)
    return -1;
  SETBIT(*pte, PAGING_PTE_PRESENT_MASK);
  CLRBIT(*pte, PAGING_PTE_SWAPPED_MASK);
  CLRBIT(*pte, PAGING_PTE_RESERVE_MASK);
  SETVAL(*pte, fpn, PAGING_PTE_FPN_MASK, PAGING_PTE_FPN_LOBIT);
  return 0;
}

addr_t pte_get_entry(struct mm_struct *mm, addr_t pgn, struct pcb_t *caller)
{
  addr_t *pte;
  (void)caller;
  if (mm == NULL)
    return 0;
  pte = mm64_walk(mm, (addr_t)pgn * PAGING64_PAGESZ, 0);
  if (pte == NULL)
    return 0;
  return *pte;
}

int pte_set_entry(struct mm_struct *mm, addr_t pgn, uint64_t pte_val, struct pcb_t *caller)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  addr_t *pte = mm64_walk(mm, (addr_t)pgn * PAGING64_PAGESZ, 1);
  (void)caller;
  if (pte == NULL)
    return -1;
  *pte = (addr_t)pte_val;
  return 0;
}

addr_t pte_get(struct mm_struct *mm, addr_t pgn)
{
  return pte_get_entry(mm, pgn, NULL);
}

int pte_set(struct mm_struct *mm, addr_t pgn, addr_t pte_val)
{
  return pte_set_entry(mm, pgn, (uint64_t)pte_val, NULL);
}

int mm64_va_to_pa(struct mm_struct *mm, addr_t va, addr_t *pa)
{
  addr_t *pte;

  if (mm == NULL || pa == NULL || !mm64_is_canonical(va))
    return -1;

  pte = mm64_walk(mm, va, 0);
  if (pte == NULL)
    return -1;
  if (!PAGING_PAGE_PRESENT(*pte) || (*pte & PAGING_PTE_SWAPPED_MASK))
    return -1;

  *pa = PAGING_PTE_FPN(*pte) * PAGING64_PAGESZ + PAGING64_ADDR_OFFST(va);
  return 0;
}

/* reserve a VA range: the hierarchy exists but no frame is resident yet */
int mm64_reserve_range(struct mm_struct *mm, addr_t addr, int pgnum)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  int i;
  addr_t pgn = addr / PAGING64_PAGESZ;

  if (mm == NULL || pgnum <= 0 || !mm64_is_canonical(addr))
    return -1;

  for (i = 0; i < pgnum; i++) {
    addr_t *pte = mm64_walk(mm, (pgn + (addr_t)i) * PAGING64_PAGESZ, 1);
    if (pte == NULL)
      return -1;
    SETBIT(*pte, PAGING_PTE_RESERVE_MASK);
  }
  return 0;
}

int mm64_range_ready(struct mm_struct *mm, addr_t addr, int pgnum)
{
  int i;
  addr_t pgn = addr / PAGING64_PAGESZ;

  if (mm == NULL)
    return 0;
  for (i = 0; i < pgnum; i++) {
    addr_t *pte = mm64_walk(mm, (pgn + (addr_t)i) * PAGING64_PAGESZ, 0);
    if (pte == NULL)
      return 0;
    if (!(*pte & PAGING_PTE_RESERVE_MASK) && !PAGING_PAGE_PRESENT(*pte))
      return 0;
  }
  return 1;
}

int vmap_pgd_memset(struct pcb_t *caller, addr_t addr, int pgnum)
{
  if (caller == NULL || caller->mm == NULL)
    return -1;
  return mm64_reserve_range(caller->mm, addr, pgnum);
}

/* ---- frame allocation ------------------------------------------------ */

addr_t alloc_pages_range(struct pcb_t *caller, int req_pgnum, struct framephy_struct **frm_lst)
{
  struct framephy_struct *head = NULL, *tail = NULL;
  struct memphy_struct *mram;
  int i;

  *frm_lst = NULL;
  if (caller == NULL || caller->krnl == NULL || req_pgnum <= 0)
    return (addr_t)-1;
  mram = caller->krnl->mram;
  if (mram == NULL)
    return (addr_t)-1;

  /* prefer one physically contiguous run (kmalloc needs a contiguous block) */
  {
    addr_t *run = (addr_t *)malloc(sizeof(addr_t) * (size_t)req_pgnum);
    if (run != NULL && MEMPHY_get_freefp_range(mram, req_pgnum, run) == 0) {
      for (i = 0; i < req_pgnum; i++) {
        struct framephy_struct *node = (struct framephy_struct *)malloc(sizeof(struct framephy_struct));
        if (node == NULL) { free(run); return (addr_t)-3000; }
        node->fpn = run[i];
        node->owner = caller->mm;
        node->fp_next = NULL;
        if (head == NULL) head = tail = node;
        else { tail->fp_next = node; tail = node; }
      }
      free(run);
      *frm_lst = head;
      return 0;
    }
    free(run);
  }

  /* fallback: any free frame */
  for (i = 0; i < req_pgnum; i++) {
    addr_t fpn = 0;
    struct framephy_struct *node;

    if (MEMPHY_get_freefp(mram, &fpn) != 0) {
      *frm_lst = head;
      return (addr_t)-3000;      /* some frames obtained, not enough */
    }
    node = (struct framephy_struct *)malloc(sizeof(struct framephy_struct));
    if (node == NULL) { *frm_lst = head; return (addr_t)-3000; }
    node->fpn = fpn;
    node->owner = caller->mm;
    node->fp_next = NULL;
    if (head == NULL) head = tail = node;
    else { tail->fp_next = node; tail = node; }
  }

  *frm_lst = head;
  return 0;
}

addr_t vmap_page_range(struct pcb_t *caller, addr_t addr, int pgnum,
                       struct framephy_struct *frames, struct vm_rg_struct *ret_rg)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  struct framephy_struct *fpit = frames;
  addr_t pgn = addr / PAGING64_PAGESZ;
  int pgit;

  if (caller == NULL || caller->mm == NULL || !mm64_is_canonical(addr))
    return (addr_t)-1;

  for (pgit = 0; pgit < pgnum && fpit != NULL; pgit++) {
    if (pte_set_fpn(caller->mm, pgn + (addr_t)pgit, fpit->fpn, caller) != 0)
      break;
    fpit = fpit->fp_next;
  }

  if (ret_rg != NULL) {
    ret_rg->vmaid    = 0;
    ret_rg->mode_bit = RG_MODE_USER;
    ret_rg->rg_start = addr;
    ret_rg->rg_end   = addr + (addr_t)pgit * PAGING64_PAGESZ;
    ret_rg->rg_next  = NULL;
  }
  return (addr_t)pgit;
}

addr_t vm_map_ram(struct pcb_t *caller, addr_t astart, addr_t aend,
                  addr_t mapstart, int incpgnum, struct vm_rg_struct *ret_rg)
{
  struct framephy_struct *frm_lst = NULL;
  addr_t rc;

  (void)astart; (void)aend;
  rc = alloc_pages_range(caller, incpgnum, &frm_lst);
  if (rc != 0) {
    struct framephy_struct *it = frm_lst;
    while (it != NULL) {
      struct framephy_struct *nx = it->fp_next;
      if (caller != NULL && caller->krnl != NULL && caller->krnl->mram != NULL)
        MEMPHY_put_freefp(caller->krnl->mram, it->fpn);
      free(it);
      it = nx;
    }
    return (addr_t)-1;         /* NOT ENOUGH MEMORY: caller must see this */
  }

  return vmap_page_range(caller, mapstart, incpgnum, frm_lst, ret_rg);
}

int __swap_cp_page(struct memphy_struct *mpsrc, addr_t srcfpn,
                   struct memphy_struct *mpdst, addr_t dstfpn)
{
  int cellidx;

  if (mpsrc == NULL || mpdst == NULL)
    return -1;

  for (cellidx = 0; cellidx < PAGING64_PAGESZ; cellidx++) {
    BYTE data = 0;
    if (MEMPHY_read(mpsrc, srcfpn * PAGING64_PAGESZ + (addr_t)cellidx, &data) != 0)
      return -1;
    if (MEMPHY_write(mpdst, dstfpn * PAGING64_PAGESZ + (addr_t)cellidx, data) != 0)
      return -1;
  }
  return 0;
}

/* ---- teardown -------------------------------------------------------- */

static int release_level(struct krnl_t *krnl, addr_t *tbl, int level, int *released)
{
  int i;
  for (i = 0; i < PGTBL_NENT; i++) {
    addr_t e = tbl[i];
    if (e == 0)
      continue;
    if (level < PGTBL_LEVELS - 1) {
      addr_t *child = tbl_get((int)(e - 1));
      if (child != NULL)
        release_level(krnl, child, level + 1, released);
    } else {
      if (e & PAGING_PTE_SWAPPED_MASK) {
        MEMPHY_put_freefp(krnl->active_mswp, PAGING_SWP(e));
        (*released)++;
      } else if (e & PAGING_PTE_PRESENT_MASK) {
        MEMPHY_put_freefp(krnl->mram, PAGING_PTE_FPN(e));
        (*released)++;
      }
      tbl[i] = 0;
    }
  }
  return 0;
}

static void free_level_tables(struct mm_struct *mm, addr_t *tbl, int level)
{
  int i;

  if (tbl == NULL || level >= PGTBL_LEVELS - 1)
    return;

  for (i = 0; i < PGTBL_NENT; i++) {
    addr_t e = tbl[i];
    if (e == 0)
      continue;
    {
      int cidx = (int)(e - 1);
      addr_t *child = tbl_get(cidx);
      if (child != NULL && level + 1 < PGTBL_LEVELS - 1)
        free_level_tables(mm, child, level + 1);
      tbl_free(cidx);
      if (mm != NULL && mm->pg_tbl_pages > 0)
        mm->pg_tbl_pages--;
      tbl[i] = 0;
    }
  }
}

void free_mm64(struct mm_struct *mm)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  int k, found = 0;

  if (mm == NULL || mm->pgd == NULL)
    return;

  free_level_tables(mm, mm->pgd, 0);

  pthread_mutex_lock(&tbl_lock);
  for (k = 0; k < tbl_n; k++) {
    if (tbl_pool[k] == mm->pgd) {
      free(tbl_pool[k]);
      tbl_pool[k] = NULL;
      found = 1;
      break;
    }
  }
  pthread_mutex_unlock(&tbl_lock);

  if (!found)
    free(mm->pgd);

  mm->pgd = mm->p4d = mm->pud = mm->pmd = mm->pt = NULL;
  mm->pg_tbl_pages = 0;
}

int mm64_release_frames(struct krnl_t *krnl, struct mm_struct *mm)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock */
  int released = 0;

  if (krnl == NULL || mm == NULL || mm->pgd == NULL)
    return 0;

  release_level(krnl, mm->pgd, 0, &released);

  mm64_print_stats(mm, "released");
  printf("[MM] pid=%u returned %d frame(s) to the free pool\n", mm->owner_pid, released);
  free_mm64(mm);
  return released;
}

/* ---- constructors ---------------------------------------------------- */

int init_mm64(struct mm_struct *mm, struct pcb_t *caller)
{
  /* [TV1_LOCK_HOOK] cần khóa mmvm_lock / kmm_lock khi khởi tạo mm */
  struct vm_area_struct *vma0;
  struct vm_rg_struct *first_rg;
  addr_t base;
  int i, ni;

  if (mm == NULL)
    return -1;

  memset(mm, 0, sizeof(struct mm_struct));

  ni = new_table(mm);              /* level 0 = PGD of this address space (pg_tbl_pages = 1) */
  if (ni < 0)
    return -1;
  mm->pgd = tbl_get(ni);
  mm->p4d = mm->pud = mm->pmd = mm->pt = NULL;
  mm->fifo_pgn = NULL;
  mm->kcpooltbl = NULL;
  mm->owner_pid = (caller != NULL) ? caller->pid : 0;

  for (i = 0; i < PAGING_MAX_SYMTBL_SZ; i++) {
    mm->symrgtbl[i].vmaid    = 0;
    mm->symrgtbl[i].mode_bit = RG_MODE_USER;
    mm->symrgtbl[i].rg_start = 0;
    mm->symrgtbl[i].rg_end   = 0;
    mm->symrgtbl[i].rg_next  = NULL;
  }

  vma0 = (struct vm_area_struct *)malloc(sizeof(struct vm_area_struct));
  if (vma0 == NULL) {
    free_mm64(mm);
    return -1;
  }

  /* the kernel address space starts at kernel_base_addr, a user space at page 1 */
  base = (caller == NULL) ? kernel_base_addr : PAGING64_PAGESZ;

  vma0->vm_id   = 0;
  vma0->vm_start = base;
  vma0->vm_end   = base;
  vma0->sbrk     = base;
  vma0->vm_mm    = mm;
  vma0->vm_next  = NULL;
  vma0->vm_freerg_list = NULL;

  first_rg = init_vm_rg(base, base);
  if (first_rg != NULL)
    enlist_vm_rg_node(&vma0->vm_freerg_list, first_rg);

  mm->mmap = vma0;
  return 0;
}

int init_mm(struct mm_struct *mm, struct pcb_t *caller)
{
  return init_mm64(mm, caller);
}

struct vm_rg_struct *init_vm_rg(addr_t rg_start, addr_t rg_end)
{
  struct vm_rg_struct *rgnode = (struct vm_rg_struct *)malloc(sizeof(struct vm_rg_struct));
  if (rgnode == NULL)
    return NULL;
  rgnode->vmaid    = 0;
  rgnode->mode_bit = RG_MODE_USER;
  rgnode->rg_start = rg_start;
  rgnode->rg_end   = rg_end;
  rgnode->rg_next  = NULL;
  return rgnode;
}

int enlist_vm_rg_node(struct vm_rg_struct **rglist, struct vm_rg_struct *rgnode)
{
  if (rgnode == NULL)
    return -1;
  rgnode->rg_next = *rglist;
  *rglist = rgnode;
  return 0;
}

int enlist_pgn_node(struct pgn_t **plist, addr_t pgn)
{
  struct pgn_t *pnode = (struct pgn_t *)malloc(sizeof(struct pgn_t));
  if (pnode == NULL)
    return -1;
  pnode->pgn = pgn;
  pnode->pg_next = *plist;
  *plist = pnode;
  return 0;
}

int print_list_fp(struct framephy_struct *ifp)
{
  struct framephy_struct *fp = ifp;
  printf("print_list_fp: ");
  if (fp == NULL) { printf("NULL list\n"); return -1; }
  printf("\n");
  while (fp != NULL) { printf("fp[" FORMAT_ADDR "]\n", fp->fpn); fp = fp->fp_next; }
  printf("\n");
  return 0;
}

int print_list_rg(struct vm_rg_struct *irg)
{
  struct vm_rg_struct *rg = irg;
  printf("print_list_rg: ");
  if (rg == NULL) { printf("NULL list\n"); return -1; }
  printf("\n");
  while (rg != NULL) {
    printf("rg[" FORMAT_ADDR "->" FORMAT_ADDR "]\n", rg->rg_start, rg->rg_end);
    rg = rg->rg_next;
  }
  printf("\n");
  return 0;
}

int print_list_vma(struct vm_area_struct *ivma)
{
  struct vm_area_struct *vma = ivma;
  printf("print_list_vma: ");
  if (vma == NULL) { printf("NULL list\n"); return -1; }
  printf("\n");
  while (vma != NULL) {
    printf("va[" FORMAT_ADDR "->" FORMAT_ADDR "]\n", vma->vm_start, vma->vm_end);
    vma = vma->vm_next;
  }
  printf("\n");
  return 0;
}

int print_list_pgn(struct pgn_t *ip)
{
  printf("print_list_pgn: ");
  if (ip == NULL) { printf("NULL list\n"); return -1; }
  printf("\n");
  while (ip != NULL) { printf("va[" FORMAT_ADDR "]-\n", ip->pgn); ip = ip->pg_next; }
  printf("\n");
  return 0;
}

/* real recursive dump of all 5 levels */
static void dump_level(addr_t *tbl, int level, addr_t base, int *idx,
                       int *printed, int maxprint)
{
  int i;
  for (i = 0; i < PGTBL_NENT; i++) {
    addr_t e = tbl[i];
    if (e == 0)
      continue;
    if (*printed >= maxprint)
      return;
    idx[level] = i;
    if (level < PGTBL_LEVELS - 1) {
      addr_t *child = tbl_get((int)(e - 1));
      if (child != NULL) {
        addr_t child_base = base | ((addr_t)i << lvl_shift[level]);
        if (level == 0 && (i & 0x100))
          child_base |= 0xfe00000000000000ULL; /* sign-extend bit 56 into 63..57 */
        dump_level(child, level + 1, child_base, idx, printed, maxprint);
      }
    } else {
      const char *st = (e & PAGING_PTE_SWAPPED_MASK) ? "SWAPPED"
                     : ((e & PAGING_PTE_PRESENT_MASK) ? "PRESENT" : "RESERVED");
      printf("[PAGETBL] pgd[%d] p4d[%d] pud[%d] pmd[%d] pt[%d] va=0x%lx -> fpn=%lu pte=0x%lx %s\n",
             idx[0], idx[1], idx[2], idx[3], idx[4],
             (unsigned long)(base | ((addr_t)i << lvl_shift[4])),
             (unsigned long)PAGING_PTE_FPN(e), (unsigned long)e, st);
      (*printed)++;
    }
  }
}

int print_pgtbl(struct pcb_t *caller, addr_t start, addr_t end)
{
  int idx[PGTBL_LEVELS] = {0, 0, 0, 0, 0};
  int printed = 0;

  (void)start; (void)end;

  if (caller == NULL || caller->mm == NULL || caller->mm->pgd == NULL)
    return -1;

  printf("[PAGETBL] pid=%u pgd=%p levels=%d entries/level=%d\n",
         caller->pid, (void *)caller->mm->pgd, PGTBL_LEVELS, (int)PGTBL_NENT);
  dump_level(caller->mm->pgd, 0, 0, idx, &printed, 12);
  printf("[PAGETBL] %d leaf PTE(s) dumped\n", printed);
  mm64_print_stats(caller->mm, "pgtbl");
  return 0;
}

unsigned long mm64_table_bytes(const struct mm_struct *mm)
{
  if (mm == NULL)
    return 0UL;
  return mm->pg_tbl_pages * PGTBL_NBYTES;
}

/* the figures the report has to quote */
void mm64_print_stats(struct mm_struct *mm, const char *tag)
{
  double avg;

  if (mm == NULL)
    return;
  avg = (mm->pg_walks > 0) ? (double)mm->pg_mem_accesses / (double)mm->pg_walks : 0.0;
  printf("[PGSTAT] %-9s pid=%u walks=%lu reads=%lu avg_reads=%.2f tables=%lu table_bytes=%lu\n",
         tag, mm->owner_pid, mm->pg_walks, mm->pg_mem_accesses, avg,
         mm->pg_tbl_pages, mm64_table_bytes(mm));
}

#endif  /* MM64 */
