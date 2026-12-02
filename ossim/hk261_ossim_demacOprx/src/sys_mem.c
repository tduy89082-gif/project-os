#include "os-mm.h"
#include "syscall.h"
#include "libmem.h"
#include "queue.h"
#include "sched.h"
#include "mm.h"
#ifdef MM64
#include "mm64.h"
#endif
#include <stdlib.h>
#include <string.h>

extern int __mm_swap_page (struct krnl_t *krnl, addr_t vicfpn, addr_t swpfpn);
extern int inc_vma_limit (struct pcb_t *caller, int vmaid, addr_t inc_sz);
extern int vmap_pgd_memset (struct pcb_t *caller, addr_t addr, int pgnum);

/* Memory-management system call (number 17).
   The kernel finds the calling process from PID; a user PCB pointer is
   never passed across the user/kernel boundary.  */
int
__sys_memmap (struct krnl_t *krnl, uint32_t pid, struct sc_regs *regs)
{
  int memop;
  BYTE value = 0;
  struct pcb_t *caller;
  int rc = 0;

  if (krnl == NULL || regs == NULL)
    return -1;
  memop = (int) regs->a1;

  caller = krnl_find_proc (krnl, pid);
  if (caller == NULL)
    {
      printf ("[sys_memmap] unknown pid %u for memop %d\n", pid, memop);
      return -1;
    }

  switch (memop)
    {
    case SYSMEM_MAP_OP:
      rc = vmap_pgd_memset (caller, regs->a2, (int) regs->a3);
      break;
    case SYSMEM_INC_OP:
      rc = inc_vma_limit (caller, (int) regs->a2, regs->a3);
      break;
    case SYSMEM_SWP_OP:
      rc = __mm_swap_page (krnl, regs->a2, regs->a3);
      break;
    case SYSMEM_IO_READ:
      rc = MEMPHY_read (krnl->mram, regs->a2, &value);
      regs->a3 = (arg_t) (unsigned char) value;
      break;
    case SYSMEM_IO_WRITE:
      rc = MEMPHY_write (krnl->mram, regs->a2, (BYTE) regs->a3);
      break;
    default:
      printf ("Memop code: %d\n", memop);
      rc = -1;
      break;
    }
  return rc;
}
