/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * CPU and co-processor module
 */
#include "cpu.h"
#include "mem.h"
#include "mm.h"
#include "syscall.h"
#include "libmem.h"

int calc(struct pcb_t *proc)
{
	return ((unsigned long)proc & 0UL);
}

int alloc(struct pcb_t *proc, uint32_t size, uint32_t reg_index)
{
	addr_t addr = alloc_mem(size, proc);
	if (addr == 0)
	{
		return 1;
	}
	else
	{
		proc->regs[reg_index] = addr;
		return 0;
	}
}

int free_data(struct pcb_t *proc, uint32_t reg_index)
{
	return free_mem(proc->regs[reg_index], proc);
}

/* These two are the legacy (non-paging) instruction handlers. They are static on
 * purpose: a global read()/write() would shadow the libc functions of the same name
 * for the WHOLE executable, e.g. Verilator's VCD writer calls ::write(fd, buf, n) and
 * would land here (segmentation fault as soon as the trace buffer is flushed). */
static int __attribute__((unused)) read(
	struct pcb_t *proc, // Process executing the instruction
	uint32_t source,	// Index of source register
	uint32_t offset,	// Source address = [source] + [offset]
	uint32_t destination)
{ // Index of destination register

	BYTE data;
	if (read_mem(proc->regs[source] + offset, proc, &data))
	{
		proc->regs[destination] = data;
		return 0;
	}
	else
	{
		return 1;
	}
}

static int __attribute__((unused)) write(
	struct pcb_t *proc,	// Process executing the instruction
	BYTE data,		// Data to be wrttien into memory
	uint32_t destination, // Index of destination register
	uint32_t offset)
{ // Destination address =
	// [destination] + [offset]
	return write_mem(proc->regs[destination] + offset, proc, data);
}

int run(struct pcb_t *proc)
{
	/* Check if Program Counter point to the proper instruction */
	if (proc->pc >= proc->code->size)
	{
		return 1;
	}

	struct inst_t ins = proc->code->text[proc->pc];
	proc->pc++;
	int stat = 1;
switch (ins.opcode)
	{
	case CALC:
		stat = calc(proc);
		break;
	case ALLOC:
#ifdef MM_PAGING
		stat = liballoc(proc, ins.arg_0, ins.arg_1);
#else
		stat = alloc(proc, ins.arg_0, ins.arg_1);
#endif
		break;
#ifdef MM_PAGING		
	case KMALLOC:
		stat = libkmem_malloc(proc, ins.arg_0, ins.arg_1);
		break;
	case COPY_FROM_USER:
		stat = libkmem_copy_from_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	case COPY_TO_USER:
		stat = libkmem_copy_to_user(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	case DMA_MEMCPY:
		stat = libmem_dma_memcpy(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
#endif
	case FREE:
#ifdef MM_PAGING
		stat = libfree(proc, ins.arg_0);
#else
		stat = free_data(proc, ins.arg_0);
#endif
		break;
	case READ:
#ifdef MM_PAGING
	{
		uint32_t val = 0;
		stat = libread(proc, ins.arg_0, ins.arg_1, &val);
		if (stat == 0) {
			/* [TV5] sample programs use destinations >= NUM_REGS
			 * (e.g. "read 1 20 20"); writing regs[20] overflowed the
			 * PCB. Only real registers are updated. */
			if (ins.arg_2 < NUM_REGS)
				proc->regs[ins.arg_2] = val;   /* destination register */
#ifdef IODUMP
			printf("[CPU] pid=%u READ r%lu+%lu -> value=%u stored in regs[%lu]\n",
			       proc->pid, ins.arg_0, (unsigned long)ins.arg_1,
			       val, ins.arg_2);
#endif
		}
		break;
	}
#else
		stat = read(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case WRITE:
#ifdef MM_PAGING
		stat = libwrite(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#else
		stat = write(proc, ins.arg_0, ins.arg_1, ins.arg_2);
#endif
		break;
	case SYSCALL:
		stat = libsyscall(proc, ins.arg_0, ins.arg_1, ins.arg_2, ins.arg_3);
		break;
	default:
		stat = 1;
	}
	/* propagate the error status of the instruction to the scheduler log */
#ifdef IODUMP
	if (stat != 0)
		printf("\t[CPU] pid=%u instruction %u returned error %d\n",
		       proc->pid, proc->pc, stat);
#endif

	return stat;
}
