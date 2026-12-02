/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * System OS module
 */
#include "cpu.h"
#include "timer.h"
#include "sched.h"
#include "loader.h"
#include "mm.h"
#ifdef MM64
#include "mm64.h"
#include "libmem.h"
#endif

#ifndef PAGING64_PAGESZ
#define PAGING64_PAGESZ PAGING_PAGESZ  /* 32-bit build fallback */
#endif

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdbool.h>

#include "sysbus.h"
#include "dpi_rtl.h"

static int time_slot;
static int num_cpus;
/* [TV5] written by the loader, read by every CPU: use atomics, not volatile */
static int done = 0;
#define LOADER_DONE()     __atomic_load_n(&done, __ATOMIC_ACQUIRE)
#define SET_LOADER_DONE() __atomic_store_n(&done, 1, __ATOMIC_RELEASE)
static struct krnl_t os;
/* co-processor state shared with the DMA library layer */
int rtl_dma_ready = 0;
int os_dma_bus_ready = 0;

#ifdef MM_PAGING
static unsigned long memramsz;
static unsigned long memswpsz[PAGING_MAX_MMSWP];

struct mmpaging_ld_args {
	/* A dispatched argument struct to compact many-fields passing to loader */
	int vmemsz;
	struct memphy_struct *mram;
	struct memphy_struct **mswp;
	struct memphy_struct *active_mswp;
	int active_mswp_id;
	struct timer_id_t  *timer_id;
};
#endif

static struct ld_args{
	char ** path;
	unsigned long * start_time;
#ifdef MLQ_SCHED
	unsigned long * prio;
#endif
} ld_processes;
int num_processes;

struct cpu_args {
	struct timer_id_t * timer_id;
	int id;
};

/* ------------------------------------------------------------------------
 * CPU side of the co-processor protocol (assignment Figure 8).
 *
 * A transfer is only QUEUED by dma_memcpy; the engine runs on its own thread.
 * Between two instructions every CPU samples the interrupt line:
 *   - while the engine is busy it logs the instruction it just executed, which
 *     is the timestamped proof that the CPU is not blocked by the transfer;
 *   - if the engine raised an interrupt, the CPU runs the handler for it
 *     (the first CPU that looks gets it) and then resumes its process.
 * Nothing is printed when no DMA is involved, so non-DMA runs are unchanged.
 * --------------------------------------------------------------------- */
static const char * const opcode_name[] = {
	"calc", "alloc", "free", "read", "write", "kmalloc",
	"copy_from_user", "copy_to_user", "dma_memcpy", "syscall"
};

static __thread int tls_cpu_id = -1;   /* which CPU the calling thread is */

/* Interrupt handler: take every pending interrupt of the co-processor. */
static void cpu_service_irqs(int cpu_id, const char * where)
{
	struct dma_irq_t irq;

	while (dma_irq_take(&irq)) {
		unsigned long long now = bus_clock_us();

		printf("\tCPU %d: t=%8lluus slot=%-4lu ISR: serviced DMA IRQ#%lu (desc#%u, raised %lluus ago) %s\n",
		       cpu_id, now, (unsigned long)bus_slot(), irq.seq, irq.desc,
		       now - (unsigned long long)irq.raised_us, where);
	}
}

/* Registered with dma_set_isr(): runs on a CPU that stalls waiting for the engine. */
static void cpu_isr_while_stalled(void)
{
	cpu_service_irqs(tls_cpu_id, "(taken while the CPU waits for the engine)");
}

static void cpu_poll_coprocessor(int cpu_id, struct pcb_t * proc)
{
	unsigned long inflight = dma_inflight();

	if (inflight > 0 && proc != NULL && proc->code != NULL && proc->pc > 0) {
		unsigned op = (unsigned)proc->code->text[proc->pc - 1].opcode;

		printf("\tCPU %d: t=%8lluus slot=%-4lu pid=%u executed '%s' while DMA is busy "
		       "(%lu in flight)\n",
		       cpu_id, (unsigned long long)bus_clock_us(),
		       (unsigned long)bus_slot(), proc->pid,
		       op < sizeof(opcode_name) / sizeof(opcode_name[0]) ? opcode_name[op] : "?",
		       inflight);
	}
	cpu_service_irqs(cpu_id, "(taken between two instructions)");
}

static void * cpu_routine(void * args) {
	struct timer_id_t * timer_id = ((struct cpu_args*)args)->timer_id;
	int id = ((struct cpu_args*)args)->id;
	tls_cpu_id = id;
	/* Check for new process in ready queue */
	int time_left = 0;
	struct pcb_t * proc = NULL;
	while (1) {
		/* Check the status of current process */
		if (proc == NULL) {
			/* No process is running, the we load new process from
		 	* ready queue */
			proc = get_proc();
			if (proc == NULL) {
				/* Nothing to run: stop once the loader is done,
				 * otherwise wait for the next slot. Without this
				 * check the CPU spins forever when the last process
				 * ends before the loader sets 'done'. */
				if (LOADER_DONE()) {
					printf("\tCPU %d stopped\n", id);
					break;
				}
				next_slot(timer_id);
				continue;
			}
		}else if (proc->pc == proc->code->size) {
			/* The porcess has finish it job */
			printf("\tCPU %d: Processed %2d has finished\n",
				id ,proc->pid);
			purge_running_proc(proc);
#ifdef MM_PAGING
			/* give every physical frame of the process back to the pool */
			if (proc->mm != NULL) {
				free_pcb_memph(proc);   /* prints [PGSTAT] exit under the memory lock */
				free(proc->mm);
				proc->mm = NULL;
			}
#endif
			free(proc);
			proc = get_proc();
			time_left = 0;
		}else if (time_left == 0) {
			/* The process has done its job in current time slot */
			printf("\tCPU %d: Put process %2d to run queue\n",
				id, proc->pid);
			put_proc(proc);
			proc = get_proc();
		}
		
		/* Recheck process status after loading new process */
		if (proc == NULL && LOADER_DONE()) {
			/* No process to run, exit */
			printf("\tCPU %d stopped\n", id);
			break;
		}else if (proc == NULL) {
			/* There may be new processes to run in
			 * next time slots, just skip current slot */
			next_slot(timer_id);
			continue;
		}else if (time_left == 0) {
			printf("\tCPU %d: Dispatched process %2d\n",
				id, proc->pid);
			time_left = time_slot;
		}
		
		/* Run current process */
		run(proc);
		cpu_poll_coprocessor(id, proc);   /* interrupt check between two instructions */
		time_left--;
		next_slot(timer_id);
	}
	detach_event(timer_id);
	pthread_exit(NULL);
}


static void * co_processor(void *arg) {
    (void)arg;
    /* dma_worker_start() initialises the Verilator RTL simulation and starts the
     * worker that owns it. It is safe to race with a process that issues an early
     * dma_memcpy: whoever comes first does the start-up, the other one waits. */
    if (dma_worker_start() != 0) {
        printf("[COPROC] Cannot initialize RTL simulation\n");
        rtl_dma_ready = -1;
        return (void*)1;
    }
    rtl_dma_ready = 1;
    printf("[COPROC] RTL DMA engine ready (channels asynchronous w.r.t. CPU)\n");

    /* From now on the engine runs while the CPUs execute their time slots:
     * do_dma() queues one descriptor at a time and the RTL signals the end of
     * each transfer through dma_done_callback() (DPI -> C domain). */
    return NULL;
}

static void * ld_routine(void * args) {
#ifdef MM_PAGING
	struct memphy_struct* mram = ((struct mmpaging_ld_args *)args)->mram;
	struct memphy_struct** mswp = ((struct mmpaging_ld_args *)args)->mswp;
	struct memphy_struct* active_mswp = ((struct mmpaging_ld_args *)args)->active_mswp;
	struct timer_id_t * timer_id = ((struct mmpaging_ld_args *)args)->timer_id;
#else
	struct timer_id_t * timer_id = (struct timer_id_t*)args;
#endif
	int i = 0;
  /* The kernel page table lives in os.mm (init_mm below); the krnl_pgd/p4d/...
   * fields of struct krnl_t are not used by this design. */
#ifdef MM64
	os.krnl_pgd = NULL;
	os.krnl_p4d = NULL;
	os.krnl_pud = NULL;
	os.krnl_pmd = NULL;
	os.krnl_pt = NULL;
#else
	os.krnl_pgd = NULL;
#endif
	i=0;
	os.kmem_sbrk = PAGING64_PAGESZ;   /* kernel heap starts after the null page */
	printf("ld_routine\n");
	os.mram = mram;
	os.mswp = mswp;
	os.active_mswp = active_mswp;
	os.mm = (struct mm_struct*)malloc(sizeof(struct mm_struct));
	init_mm(os.mm, NULL);
	while (i < num_processes) {
		struct pcb_t * proc = load(ld_processes.path[i]);
		proc->krnl = &os;

#ifdef MLQ_SCHED
	proc->prio = ld_processes.prio[i];
#endif
	while (current_time() < ld_processes.start_time[i]) {
		next_slot(timer_id);
	}
#ifdef MM_PAGING
	proc->mm = (struct mm_struct*)malloc(sizeof(struct mm_struct));
	init_mm(proc->mm, proc);
#endif
		printf("\tLoaded a process at %s, PID: %d PRIO: %ld\n",
			ld_processes.path[i], proc->pid, ld_processes.prio[i]);
		add_proc(proc);
		free(ld_processes.path[i]);
		i++;
		next_slot(timer_id);
	}
	free(ld_processes.path);
	free(ld_processes.start_time);
	SET_LOADER_DONE();
	detach_event(timer_id);
	pthread_exit(NULL);
}

#ifdef MM_PAGING
/* [TV3_COORD_TV5] KERNEL_BASE_ADDR parsing for both fixed and dynamic memsz modes */
/* ----------------------------------------------------------------------------
 * Optional header lines of the configuration file (PDF section 2.2.5):
 *
 *   [time slice] [N = number of CPU] [M = number of processes]
 *   [KERNEL BASE ADDR]                            one number, decimal or 0x hex
 *   [RAM SZ] [SWP SZ 0] [SWP SZ 1] [SWP SZ 2] [SWP SZ 3]
 *   [time 0] [path 0] [priority 0] ...
 *
 * Both optional lines are recognised by their SHAPE, in either order:
 *   - exactly 1 number                   -> KERNEL BASE ADDR
 *   - 2, 4 or 5 numbers (spec: 5)        -> memory sizes
 *   - anything else (e.g. "0 p1s 0")     -> first process line, given back
 * so the layout written in the PDF, the shipped inputs (no kernel line) and the
 * older layout with the kernel line after the memory line all work.
 * ------------------------------------------------------------------------- */
#define CFG_MAXVAL 5

/* strtoull that understands "0x..." but never treats a leading 0 as octal */
static unsigned long long cfg_number(const char *q, char **end)
{
	if (q[0] == '0' && (q[1] == 'x' || q[1] == 'X'))
		return strtoull(q, end, 16);
	return strtoull(q, end, 10);
}

/* returns 0 = not a header line (nothing consumed), 1 = KERNEL BASE ADDR, 2 = memory sizes */
static int cfg_next_header(FILE *file, unsigned long long val[CFG_MAXVAL], int *nval)
{
	char buf[512];
	long pos;
	int n, numeric;
	char *q;

	for (;;) {
		pos = ftell(file);
		if (fgets(buf, sizeof(buf), file) == NULL)
			return 0;
		n = 0;
		numeric = 1;
		q = buf;
		while (numeric) {
			char *e;
			while (*q == ' ' || *q == '\t' || *q == '\r') q++;
			if (*q == '\0' || *q == '\n')
				break;
			if (n >= CFG_MAXVAL) { numeric = 0; break; }
			if (*q == '-') {
				/* [TV5] strtoull would turn "-5" into a huge size and the
				 * simulator crashed while allocating it */
				printf("[CFG] invalid value '%.*s': sizes and addresses must be non-negative\n",
				       (int)strcspn(q, " \t\r\n"), q);
				exit(1);
			}
			val[n] = cfg_number(q, &e);
			if (e == q || !(*e == '\0' || *e == ' ' || *e == '\t' ||
			                *e == '\n' || *e == '\r')) {
				numeric = 0;
				break;
			}
			n++;
			q = e;
		}
		if (numeric && n == 0)
			continue;                 /* blank line */
		break;
	}

	*nval = n;
	if (numeric && n == 1)
		return 1;
	if (numeric && (n == 2 || n == 4 || n == 5))
		return 2;
	fseek(file, pos, SEEK_SET);           /* a process line: give it back */
	return 0;
}

static void cfg_apply_kernel_base(unsigned long long val)
{
#ifdef MM64
	const unsigned long long pagesz = PAGING64_PAGESZ;
#else
	const unsigned long long pagesz = PAGING_PAGESZ;
#endif
	if (val == 0 || (val % pagesz) != 0) {
		printf("[CFG] KERNEL_BASE_ADDR 0x%llx ignored: it must be a non-zero "
		       "multiple of %llu, keeping 0x%lx\n", val, pagesz,
		       (unsigned long)kernel_base_addr);
		return;
	}
#ifdef MM64
	if (!mm64_is_canonical((addr_t)val)) {
		printf("[CFG] KERNEL_BASE_ADDR 0x%llx ignored: non-canonical 64-bit address, "
		       "keeping 0x%lx\n", val, (unsigned long)kernel_base_addr);
		return;
	}
#endif
	kernel_base_addr = (addr_t)val;
	printf("[CFG] KERNEL_BASE_ADDR = 0x%lx\n",
	       (unsigned long)kernel_base_addr);
}

#ifdef MM_FIXED_MEMSZ
static void cfg_read_optional_kernel_base(FILE *file)
{
	unsigned long long val[CFG_MAXVAL];
	int n = 0, kind, have_k = 0, have_m = 0;

	/* [TV5] Fixed-size mode must still parse the newer config files
	 * without shifting lines: accept an optional KERNEL_BASE_ADDR line
	 * and skip an optional memory-size line (sizes are fixed here).
	 * cfg_next_header() gives a process line back and returns 0. */
	while ((kind = cfg_next_header(file, val, &n)) != 0) {
		if (kind == 1 && !have_k) {
			have_k = 1;
			cfg_apply_kernel_base(val[0]);
		} else if (kind == 2 && !have_m) {
			have_m = 1;
			printf("[CFG] MM_FIXED_MEMSZ: ignoring memory-size line, using fixed sizes\n");
		} else {
			break;
		}
	}
}
#else
static void cfg_read_memory_lines(FILE *file)
{
	unsigned long long val[CFG_MAXVAL];
	int n = 0, kind, have_k = 0, have_m = 0, sit;

	while ((kind = cfg_next_header(file, val, &n)) != 0) {
		if (kind == 1 && !have_k) {
			have_k = 1;
			cfg_apply_kernel_base(val[0]);
		} else if (kind == 2 && !have_m) {
			have_m = 1;
			memramsz = (unsigned long)val[0];
			for (sit = 0; sit < PAGING_MAX_MMSWP; sit++)
				memswpsz[sit] = (1 + sit < n) ? (unsigned long)val[1 + sit] : 0;
		} else {
			printf("[CFG] duplicated header line ignored\n");
		}
	}

	if (!have_m) {
		/* legacy layout: fixed simulated memory */
		memramsz    = 0x4000000;
		memswpsz[0] = 0x1000000;
		for (sit = 1; sit < PAGING_MAX_MMSWP; sit++)
			memswpsz[sit] = 0;
	} else if (memramsz == 0) {
		printf("[CFG] RAM size is 0: the simulated machine needs a MEMRAM\n");
		exit(1);
	} else if (memswpsz[0] == 0 && memswpsz[1] == 0 &&
	           memswpsz[2] == 0 && memswpsz[3] == 0) {
		printf("[CFG] warning: no swap device configured, pages can never be swapped out\n");
	}
}
#endif
#endif

static void read_config(const char * path) {
	FILE * file;
	if ((file = fopen(path, "r")) == NULL) {
		printf("Cannot find configure file at %s\n", path);
		exit(1);
	}
	fscanf(file, "%d %d %d\n", &time_slot, &num_cpus, &num_processes);
	ld_processes.path = (char**)malloc(sizeof(char*) * num_processes);
	ld_processes.start_time = (unsigned long*)
		malloc(sizeof(unsigned long) * num_processes);
#ifdef MM_PAGING
#ifdef MM_FIXED_MEMSZ
	int sit;
	/* We provide here a back compatible with legacy OS simulatiom config file
         * In which, it have no addition config line for Mema, keep only one line
	 * for legacy info 
         *  [time slice] [N = Number of CPU] [M = Number of Processes to be run]
         */
        memramsz  =  0x100000000;
        memswpsz[0] = 0x1000000;
	for(sit = 1; sit < PAGING_MAX_MMSWP; sit++)
		memswpsz[sit] = 0;
	/* [TV3_COORD_TV5] still accept optional KERNEL_BASE_ADDR line in fixed mode */
	cfg_read_optional_kernel_base(file);
#else
	/* Read input config of memory size: MEMRAM and upto 4 MEMSWP (mem swap)
	 * Format: (size=0 result non-used memswap, must have RAM and at least 1 SWAP)
	 *        MEM_RAM_SZ MEM_SWP0_SZ MEM_SWP1_SZ MEM_SWP2_SZ MEM_SWP3_SZ
	*/
	cfg_read_memory_lines(file);
#endif
#endif

#ifdef MLQ_SCHED
	ld_processes.prio = (unsigned long*)
		malloc(sizeof(unsigned long) * num_processes);
#endif
	int i;
	for (i = 0; i < num_processes; i++) {
		ld_processes.path[i] = (char*)malloc(sizeof(char) * 128);
		ld_processes.path[i][0] = '\0';
		strcat(ld_processes.path[i], "input/proc/");
		char proc[100];
#ifdef MLQ_SCHED
		if (fscanf(file, "%lu %99s %lu", &ld_processes.start_time[i], proc, &ld_processes.prio[i]) != 3) {
			printf("Bad process line %d in configure file %s (expected: time path priority)\n", i + 1, path);
			exit(1);
		}
#else
		if (fscanf(file, "%lu %99s", &ld_processes.start_time[i], proc) != 2) {
			printf("Bad process line %d in configure file %s (expected: time path)\n", i + 1, path);
			exit(1);
		}
#endif
		strcat(ld_processes.path[i], proc);
	}
}

int main(int argc, char * argv[]) {
	/* Read config */
	if (argc != 2) {
		printf("Usage: os [path to configure file]\n");
		return 1;
	}
	char path[256];
	snprintf(path, sizeof(path), "input/%s", argv[1]);
	read_config(path);

	/* log lines of the co-processor path carry the simulated time slot too */
	bus_set_slot_hook(current_time);
	dma_set_isr(cpu_isr_while_stalled);

	pthread_t * cpu = (pthread_t*)malloc(num_cpus * sizeof(pthread_t));
	pthread_t * dma = (pthread_t*)malloc(sizeof(pthread_t));
	struct cpu_args * args =
		(struct cpu_args*)malloc(sizeof(struct cpu_args) * num_cpus);
	pthread_t ld;
	
	/* Init timer */
	int i;
	for (i = 0; i < num_cpus; i++) {
		args[i].timer_id = attach_event();
		args[i].id = i;
	}
	struct timer_id_t * ld_event = attach_event();
	start_timer();

#ifdef MM_PAGING
	/* Init all MEMPHY include 1 MEMRAM and n of MEMSWP */
	int rdmflag = 1; /* By default memphy is RANDOM ACCESS MEMORY */

	struct memphy_struct mram;
	struct memphy_struct mswp[PAGING_MAX_MMSWP];

	/* Create MEM RAM */
	init_memphy(&mram, memramsz, rdmflag);
#ifdef MM64
	/* The PTE of Figure 6 keeps the frame number in 13 bits, so frames above that
	 * cannot be mapped: keep them out of the free list instead of aliasing them. */
	{
		unsigned long total = (unsigned long)(mram.maxsz / PAGING64_PAGESZ);
		unsigned long limit = (unsigned long)PAGING_PTE_FPN_MASK + 1;
		if (total > limit && MEMPHY_limit_frames(&mram, (addr_t)limit) > 0)
			printf("[CFG] RAM has %lu frames but a PTE holds a %d-bit frame number: "
			       "only the first %lu frames (%lu KB) are used\n",
			       total, PAGING_PTE_FPN_HIBIT - PAGING_PTE_FPN_LOBIT + 1, limit,
			       limit * PAGING64_PAGESZ / 1024);
	}
#endif

        /* Create all MEM SWAP */ 
	int sit;
	for(sit = 0; sit < PAGING_MAX_MMSWP; sit++)
	       init_memphy(&mswp[sit], memswpsz[sit], rdmflag);

	/* In Paging mode, it needs passing the system mem to each PCB through loader*/
	struct mmpaging_ld_args *mm_ld_args = (struct mmpaging_ld_args*)malloc(sizeof(struct mmpaging_ld_args));

	mm_ld_args->timer_id = ld_event;
	mm_ld_args->mram = (struct memphy_struct *) &mram;
	mm_ld_args->mswp = (struct memphy_struct**) &mswp;
	mm_ld_args->active_mswp = (struct memphy_struct *) &mswp[0];
        mm_ld_args->active_mswp_id = 0;


#endif

	/* Init the system bus bank used by the DMA engine. The engine talks on
	 * physical (bus) addresses, so the bank is sized after MEMRAM. */
#ifdef MM_PAGING
	if (mram.storage != NULL) {
		/* the co-processor must see the very same physical bytes as the MMU */
		memory_bank_bind_storage(mram.storage, (size_t)mram.maxsz);
		os_dma_bus_ready = 1;
	}
#endif

	/* Init scheduler */
	init_scheduler();

	/* Run CPU and loader */
#ifdef MM_PAGING
	pthread_create(&ld, NULL, ld_routine, (void*)mm_ld_args);
#else
	pthread_create(&ld, NULL, ld_routine, (void*)ld_event);
#endif
	for (i = 0; i < num_cpus; i++) {
		pthread_create(&cpu[i], NULL,
			cpu_routine, (void*)&args[i]);
	}

	/* Run co-processor */
	pthread_create(dma, NULL, co_processor, NULL);

	/* Wait for CPU and loader finishing */
	for (i = 0; i < num_cpus; i++) {
		pthread_join(cpu[i], NULL);
	}
	pthread_join(ld, NULL);
	pthread_join(*dma, NULL);   /* co-processor thread */
	dma_worker_stop();          /* join the DMA engine worker, no deadlock at exit */

	/* Stop timer */
	stop_timer();

#ifdef MM_PAGING
	mm64_print_stats(os.mm, "kernel");
#endif
	{
		/* an interrupt raised after the last CPU stopped is serviced by the kernel itself */
		struct dma_irq_t irq;

		while (dma_irq_take(&irq))
			printf("[KERNEL] t=%8lluus no CPU left: serviced DMA IRQ#%lu (desc#%u) at shutdown\n",
			       (unsigned long long)bus_clock_us(), irq.seq, irq.desc);
	}
	if (dma_completed_count() > 0)
		dma_print_summary();

	return 0;

}



