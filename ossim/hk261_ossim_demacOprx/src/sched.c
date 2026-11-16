/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 */

/* LamiaAtrium release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 */

#include "queue.h"
#include "sched.h"
#include <pthread.h>

#include <stdlib.h>
#include <stdio.h>
static struct queue_t ready_queue;
static struct queue_t run_queue;
static pthread_mutex_t queue_lock;

static struct queue_t running_list;
#ifdef MLQ_SCHED
static struct queue_t mlq_ready_queue[MAX_PRIO];
static int slot[MAX_PRIO];
/* how many time slots the current priority level already consumed */
static int mlq_used[MAX_PRIO];
#endif

/* krnl_find_proc - resolve a pid to its PCB through the kernel lists.
 * Kernel code (syscall handlers) must use this instead of trusting a
 * user-mode PCB pointer.
 */
struct pcb_t *krnl_find_proc(struct krnl_t *krnl, uint32_t pid)
{
	struct pcb_t *found = NULL;
	int i;
#ifdef MLQ_SCHED
	int j;
#endif

	if (krnl == NULL)
		return NULL;

	/* The lists are changed by the other CPUs (enqueue / dequeue / purge shift
	 * the arrays), so the scan must hold the same lock or it can skip an entry
	 * and report a running process as "unknown". */
	pthread_mutex_lock(&queue_lock);

	if (krnl->running_list != NULL) {
		for (i = 0; i < krnl->running_list->size && found == NULL; i++)
			if (krnl->running_list->proc[i] &&
			    krnl->running_list->proc[i]->pid == pid)
				found = krnl->running_list->proc[i];
	}
#ifdef MLQ_SCHED
	if (found == NULL && krnl->mlq_ready_queue != NULL) {
		for (j = 0; j < MAX_PRIO && found == NULL; j++) {
			struct queue_t *q = &krnl->mlq_ready_queue[j];
			for (i = 0; i < q->size && found == NULL; i++)
				if (q->proc[i] && q->proc[i]->pid == pid)
					found = q->proc[i];
		}
	}
#endif
	if (found == NULL && krnl->ready_queue != NULL) {
		for (i = 0; i < krnl->ready_queue->size && found == NULL; i++)
			if (krnl->ready_queue->proc[i] &&
			    krnl->ready_queue->proc[i]->pid == pid)
				found = krnl->ready_queue->proc[i];
	}

	pthread_mutex_unlock(&queue_lock);
	return found;
}

/* purge_running_proc - a process that finished must leave running_list,
 * otherwise a later pid lookup would reach a freed PCB.
 */
void purge_running_proc(struct pcb_t *proc)
{
	if (proc == NULL)
		return;
	pthread_mutex_lock(&queue_lock);
	purgequeue(&running_list, proc);
	pthread_mutex_unlock(&queue_lock);
}

int queue_empty(void) {
#ifdef MLQ_SCHED
	unsigned long prio;
	for (prio = 0; prio < MAX_PRIO; prio++)
		if(!empty(&mlq_ready_queue[prio]))
			return -1;
#endif
	return (empty(&ready_queue) && empty(&run_queue));
}

void init_scheduler(void) {
#ifdef MLQ_SCHED
    int i ;

	for (i = 0; i < MAX_PRIO; i ++) {
		mlq_ready_queue[i].size = 0;
		slot[i] = MAX_PRIO - i;
		mlq_used[i] = 0;
	}
#endif
	ready_queue.size = 0;
	run_queue.size = 0;
	running_list.size = 0;
	pthread_mutex_init(&queue_lock, NULL);
}

#ifdef MLQ_SCHED
/*
 *  Stateful design for routine calling
 *  based on the priority and our MLQ policy
 *  We implement stateful here using transition technique
 *  State representation   prio = 0 .. MAX_PRIO, curr_slot = 0..(MAX_PRIO - prio)
 */
struct pcb_t * get_mlq_proc(void) {
	struct pcb_t * proc = NULL;
	int p, cand = -1;

	pthread_mutex_lock(&queue_lock);
	/* Pick the ready queue with the highest priority (smallest prio index)
	 * that still owns a time slot in its current quantum.
	 * slot[prio] = MAX_PRIO - prio  => higher priority runs longer.
	 */
	for (p = 0; p < MAX_PRIO; p++) {
		if (empty(&mlq_ready_queue[p])) {
			mlq_used[p] = 0;   /* level became empty -> refund its slots */
			continue;
		}
		if (mlq_used[p] >= slot[p])
			continue;          /* this level already exhausted its quota */
		cand = p;
		break;
	}

	if (cand < 0) {
		/* Every non-empty level used up its quota (or no process at all). */
		for (p = 0; p < MAX_PRIO; p++)
			if (!empty(&mlq_ready_queue[p]))
				mlq_used[p] = 0;
		for (p = 0; p < MAX_PRIO; p++)
			if (!empty(&mlq_ready_queue[p])) {
				cand = p;
				break;
			}
	}

	if (cand >= 0) {
		proc = dequeue(&mlq_ready_queue[cand]);
		if (proc != NULL)
			mlq_used[cand]++;
	}

	if (proc != NULL)
		enqueue(&running_list, proc);
	pthread_mutex_unlock(&queue_lock);
	return proc;
}

void put_mlq_proc(struct pcb_t * proc) {
	pthread_mutex_lock(&queue_lock);
	proc->krnl->ready_queue = &ready_queue;
	proc->krnl->mlq_ready_queue = mlq_ready_queue;
	proc->krnl->running_list = &running_list;
	/* the process left the CPU: it is no longer running */
	if (purgequeue(&running_list, proc) == NULL) {
		/* not tracked in running list, nothing to remove */
	}
	if (proc->prio < MAX_PRIO)
		enqueue(&mlq_ready_queue[proc->prio], proc);
	else
		enqueue(&mlq_ready_queue[MAX_PRIO - 1], proc);
	pthread_mutex_unlock(&queue_lock);
}

void add_mlq_proc(struct pcb_t * proc) {
	pthread_mutex_lock(&queue_lock);
	proc->krnl->ready_queue = &ready_queue;
	proc->krnl->mlq_ready_queue = mlq_ready_queue;
	proc->krnl->running_list = &running_list;
	if (proc->prio < MAX_PRIO)
		enqueue(&mlq_ready_queue[proc->prio], proc);
	else
		enqueue(&mlq_ready_queue[MAX_PRIO - 1], proc);
	pthread_mutex_unlock(&queue_lock);
}

struct pcb_t * get_proc(void) {
	return get_mlq_proc();
}

void put_proc(struct pcb_t * proc) {
	put_mlq_proc(proc);
}

void add_proc(struct pcb_t * proc) {
	add_mlq_proc(proc);
}
#else
struct pcb_t * get_proc(void) {
	struct pcb_t * proc = NULL;

	pthread_mutex_lock(&queue_lock);
	proc = dequeue(&ready_queue);
	if (proc != NULL)
		enqueue(&running_list, proc);
	pthread_mutex_unlock(&queue_lock);

	return proc;
}

void put_proc(struct pcb_t * proc) {
	pthread_mutex_lock(&queue_lock);
	proc->krnl->ready_queue = &ready_queue;
	proc->krnl->running_list = &running_list;
	purgequeue(&running_list, proc);
	enqueue(&run_queue, proc);
	pthread_mutex_unlock(&queue_lock);
}

void add_proc(struct pcb_t * proc) {
	pthread_mutex_lock(&queue_lock);
	proc->krnl->ready_queue = &ready_queue;
	proc->krnl->running_list = &running_list;
	enqueue(&ready_queue, proc);
	pthread_mutex_unlock(&queue_lock);
}
#endif
