#include <stdio.h>
#include <stdlib.h>
#include "queue.h"

int empty(struct queue_t *q)
{
        if (q == NULL)
                return 1;
        return (q->size == 0);
}

void enqueue(struct queue_t *q, struct pcb_t *proc)
{
        /* put a new process to queue [q] at the tail (FIFO) */
        if (q == NULL || proc == NULL)
                return;
        if (q->size >= MAX_QUEUE_SIZE)
                return;
        q->proc[q->size] = proc;
        q->size++;
}

struct pcb_t *dequeue(struct queue_t *q)
{
        /* return the pcb whose priority is the highest (smallest prio value)
         * and remove it from q. Ties are broken FIFO to keep the schedule
         * deterministic. */
        int i, idx = -1;

        if (q == NULL || q->size == 0)
                return NULL;

        for (i = 0; i < q->size; i++) {
                if (idx == -1) {
                        idx = i;
                        continue;
                }
#ifdef MLQ_SCHED
                if (q->proc[i]->prio < q->proc[idx]->prio)
                        idx = i;
#else
                if (q->proc[i]->priority < q->proc[idx]->priority)
                        idx = i;
#endif
        }

        struct pcb_t *proc = q->proc[idx];

        /* compact the array to keep FIFO order of the remaining items */
        for (i = idx; i < q->size - 1; i++)
                q->proc[i] = q->proc[i + 1];
        q->size--;
        q->proc[q->size] = NULL;

        return proc;
}

struct pcb_t *purgequeue(struct queue_t *q, struct pcb_t *proc)
{
        /* remove a specific item from queue, return it if found */
        int i, j;

        if (q == NULL || proc == NULL)
                return NULL;

        for (i = 0; i < q->size; i++) {
                if (q->proc[i] == proc) {
                        for (j = i; j < q->size - 1; j++)
                                q->proc[j] = q->proc[j + 1];
                        q->size--;
                        q->proc[q->size] = NULL;
                        return proc;
                }
        }
        return NULL;
}
