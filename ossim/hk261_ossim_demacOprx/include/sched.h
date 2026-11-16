#ifndef SCHED_H
#define SCHED_H

#include "common.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifndef MLQ_SCHED
#define MLQ_SCHED
#endif

#define MAX_PRIO 140

int queue_empty(void);

void init_scheduler(void);
void finish_scheduler(void);

/* Get the next process from ready queue */
struct pcb_t * get_proc(void);

/* Put a process back to run queue */
void put_proc(struct pcb_t * proc);

/* Add a new process to ready queue */
void add_proc(struct pcb_t * proc);

/* remove a finished process from the running list */
void purge_running_proc(struct pcb_t * proc);

/* resolve a pid to its PCB through the kernel queues */
struct pcb_t *krnl_find_proc(struct krnl_t *krnl, uint32_t pid);

#ifdef __cplusplus
}
#endif

#endif
