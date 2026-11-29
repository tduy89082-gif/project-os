/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 */

/* Caitoa release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 */

#include "libmem.h"
#include "os-mm.h"
#include "queue.h"
#include "syscall.h"
#include <stdlib.h>

#ifdef MM64
#include "mm64.h"
#else
#include "mm.h"
#endif

// typedef char BYTE;

static struct pcb_t *find_proc_by_pid(struct krnl_t *krnl, uint32_t pid) {
  if (krnl == NULL)
    return NULL;

  if (krnl->running_list != NULL) {
    for (int i = 0; i < krnl->running_list->size; i++) {
      if (krnl->running_list->proc[i] != NULL &&
          krnl->running_list->proc[i]->pid == pid)
        return krnl->running_list->proc[i];
    }
  }
#ifdef MLQ_SCHED
  if (krnl->mlq_ready_queue != NULL) {
    for (int prio = 0; prio < MAX_PRIO; prio++) {
      for (int i = 0; i < krnl->mlq_ready_queue[prio].size; i++) {
        if (krnl->mlq_ready_queue[prio].proc[i] != NULL &&
            krnl->mlq_ready_queue[prio].proc[i]->pid == pid)
          return krnl->mlq_ready_queue[prio].proc[i];
      }
    }
  }
#else
  if (krnl->ready_queue != NULL) {
    for (int i = 0; i < krnl->ready_queue->size; i++) {
      if (krnl->ready_queue->proc[i] != NULL &&
          krnl->ready_queue->proc[i]->pid == pid)
        return krnl->ready_queue->proc[i];
    }
  }
#endif
  return NULL;
}

int __sys_memmap(struct krnl_t *krnl, uint32_t pid, struct sc_regs *regs) {
  int memop = regs->a1;
  BYTE value;
  struct pcb_t *caller = find_proc_by_pid(krnl, pid);

  switch (memop) {
  case SYSMEM_MAP_OP:
    if (caller == NULL)
      return -1;
    vmap_pgd_memset(caller, regs->a2, regs->a3);
    break;
  case SYSMEM_INC_OP:
    if (caller == NULL)
      return -1;
    return inc_vma_limit(caller, regs->a2, regs->a3);
  case SYSMEM_SWP_OP:
    if (caller == NULL)
      return -1;
    __mm_swap_page(caller, regs->a2, regs->a3);
    break;
  case SYSMEM_IO_READ:
    MEMPHY_read(krnl->mram, regs->a2, &value);
    regs->a3 = value;
    break;
  case SYSMEM_IO_WRITE:
    MEMPHY_write(krnl->mram, regs->a2, regs->a3);
    break;
  default:
    printf("Memop code: %d\n", memop);
    break;
  }

  return 0;
}