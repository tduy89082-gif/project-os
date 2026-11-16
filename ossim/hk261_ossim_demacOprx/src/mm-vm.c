#include "mm64.h"
#include "mm.h"
#include <stdlib.h>
#include <string.h>

#define VM_PAGESZ PAGING64_PAGESZ

addr_t kernel_base_addr = KERNEL_VA_BASE;

struct vm_area_struct *get_vma_by_num(struct mm_struct *mm, int vmaid)
{
  struct vm_area_struct *pvma;
  if (mm == NULL) return NULL;
  pvma = mm->mmap;
  while (pvma != NULL && (int)pvma->vm_id < vmaid)
    pvma = pvma->vm_next;
  return pvma;
}

int __mm_swap_page(struct krnl_t *krnl, addr_t vicfpn, addr_t swpfpn)
{
  if (krnl == NULL) return -1;
  return __swap_cp_page(krnl->mram, vicfpn, krnl->active_mswp, swpfpn);
}

struct vm_rg_struct *get_vm_area_node_at_brk(struct pcb_t *caller, int vmaid, addr_t size)
{
  struct vm_area_struct *cur = get_vma_by_num(caller->mm, vmaid);
  struct vm_rg_struct *rg;
  if (cur == NULL) return NULL;
  rg = (struct vm_rg_struct *)malloc(sizeof(struct vm_rg_struct));
  if (rg == NULL) return NULL;
  rg->vmaid    = vmaid;
  rg->mode_bit = (caller->krnl != NULL && caller->mm == caller->krnl->mm)
                 ? RG_MODE_KERNEL : RG_MODE_USER;
  rg->rg_start = cur->sbrk;
  rg->rg_end   = cur->sbrk + size;
  rg->rg_next  = NULL;
  return rg;
}

/* a user break must never grow into the kernel address range */
int validate_overlap_vm_area(struct krnl_t *krnl, int vmaid, addr_t vmastart, addr_t vmaend)
{
  struct vm_area_struct *cur, *vma;

  if (krnl == NULL || krnl->mm == NULL) return -1;
  cur = get_vma_by_num(krnl->mm, vmaid);
  if (cur == NULL) return -1;
  if (vmaend < vmastart) return -1;

  /* user space stops at the kernel base */
  if (krnl->mm->mmap != NULL && cur->vm_start < kernel_base_addr) {
    if (vmaend > kernel_base_addr) return -1;
  }

  for (vma = krnl->mm->mmap; vma != NULL; vma = vma->vm_next) {
    if (vma == cur) continue;
    if (OVERLAP(vmastart, vmaend, vma->vm_start, vma->vm_end)) return -1;
  }
  return 0;
}

int inc_vma_limit(struct pcb_t *caller, int vmaid, addr_t inc_sz)
{
  struct vm_area_struct *cur;
  struct vm_rg_struct ret_rg;
  addr_t brk_start, brk_end;
  int incpgnum;

  if (caller == NULL || caller->mm == NULL || caller->krnl == NULL) return -1;
  cur = get_vma_by_num(caller->mm, vmaid);
  if (cur == NULL) return -1;

  brk_start = cur->sbrk;
  brk_end   = brk_start + inc_sz;
  incpgnum  = (int)((brk_end - brk_start + VM_PAGESZ - 1) / VM_PAGESZ);
  if (incpgnum <= 0) incpgnum = 1;

  if (validate_overlap_vm_area(caller->krnl, vmaid, brk_start, brk_end) < 0) {
    printf("[inc_vma_limit] pid=%u rejected range 0x%lx-0x%lx\n",
           caller->pid, (unsigned long)brk_start, (unsigned long)brk_end);
    return -1;
  }

  /* Demand paging: only the virtual range is reserved here. The physical
   * frame is bound on the first touch (page fault in pg_getpage), which is
   * what makes page replacement reachable when MEMRAM is small. */
  memset(&ret_rg, 0, sizeof(ret_rg));
  if (mm64_reserve_range(caller->mm, brk_start, incpgnum) != 0) {
    printf("[inc_vma_limit] pid=%u cannot reserve %d virtual page(s)\n",
           caller->pid, incpgnum);
    return -1;
  }

  cur->sbrk   = brk_end;
  cur->vm_end = brk_end;
  return 0;
}
