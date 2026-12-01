/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * system bus - Only for dma_testbech simulation access
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>
#include "sysbus.h"

// Maximum number of memory banks supported
#define MAX_MEMORY_BANKS 8

// Memory bank structure
typedef struct {
    uint8_t* data;
    size_t size;
    int initialized;
} memory_bank_t_struct;

// Array of memory banks
static memory_bank_t_struct g_banks[MAX_MEMORY_BANKS] = {0};
static int g_bank_count = 0;

// Bind the DMA bus window onto an existing storage (the OS MEMRAM)
static uint8_t *g_bound = NULL;
static size_t   g_bound_sz = 0;

void memory_bank_bind_storage(void *storage, size_t size_bytes) {
    g_bound = (uint8_t *)storage;
    g_bound_sz = size_bytes;
    printf("[BUS] DMA bus bound to OS physical memory (%zu bytes at %p)\n",
           size_bytes, storage);
}

// Initialize a memory bank with given size in bytes
memory_bank_t memory_bank_init(size_t size_bytes) {
    // Find first free slot
    int free_slot = -1;
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (!g_banks[i].initialized) {
            free_slot = i;
            break;
        }
    }

    if (free_slot == -1) {
        printf("Maximum number of memory banks (%d) reached\n", MAX_MEMORY_BANKS);
        return MEMORY_BANK_INVALID;
    }

    if (size_bytes == 0) {
        printf("Invalid bank size: 0\n");
        return MEMORY_BANK_INVALID;
    }

    uint8_t* data = (uint8_t*)malloc(size_bytes);
    if (!data) {
        printf("Failed to allocate memory bank of %zu bytes\n", size_bytes);
        return MEMORY_BANK_INVALID;
    }

    memset(data, 0, size_bytes);
    g_banks[free_slot].data = data;
    g_banks[free_slot].size = size_bytes;
    g_banks[free_slot].initialized = 1;
    g_bank_count++;

    printf("Memory bank [%d] initialized: %zu bytes at address %p\n", free_slot, size_bytes, (void*)data);
    return free_slot;
}

// Cleanup memory bank
void memory_bank_cleanup(void) {
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            if (g_banks[i].data) {
                free(g_banks[i].data);
                g_banks[i].data = NULL;
            }
            g_banks[i].size = 0;
            g_banks[i].initialized = 0;
            g_bank_count--;
            printf("Memory bank [%d] cleaned up\n", i);
        }
    }
}

int memory_bank_is_available(void) {
    if (g_bound != NULL) return 1;
    for (int i = 0; i < MAX_MEMORY_BANKS; i++) {
        if (g_banks[i].initialized) {
            return 1;
        }
    }
    return 0;
}

/* Base address and size of the memory the bus currently sees. */
static int bus_window(uint8_t **base, size_t *size) {
    if (g_bound != NULL) {
        *base = g_bound;
        *size = g_bound_sz;
        return 1;
    }
    if (g_banks[0].initialized) {
        *base = g_banks[0].data;
        *size = g_banks[0].size;
        return 1;
    }
    return 0;
}

/* The write window is only touched by the thread that drives the RTL engine
 * (the DMA worker, or main() of the stand-alone testbench), so it needs no lock. */
static int      g_wr_win = 0;
static uint64_t g_wr_lo = 0, g_wr_hi = 0;

void memory_bank_set_write_window(uint64_t offset, uint64_t length) {
    g_wr_lo  = offset;
    g_wr_hi  = offset + length;
    g_wr_win = 1;
}

void memory_bank_clear_write_window(void) {
    g_wr_win = 0;
}

int memory_bank_in_range(uint64_t offset, uint64_t length) {
    uint8_t *base;
    size_t size;

    if (!bus_window(&base, &size))
        return 0;
    if (offset > size || length > size - offset)
        return 0;
    return 1;
}

// Get pointer to locate data at offset
void* memory_bank_get_ptr(uint64_t offset) {
    /* When the OS bound its MEMRAM here, the co-processor sees exactly the
     * same physical bytes the CPU's MMU translates to. */
    if (g_bound != NULL) {
        if (offset >= g_bound_sz) return NULL;
        return g_bound + offset;
    }
    if (!g_banks[0].initialized) return NULL;
    if (offset >= g_banks[0].size) return NULL;
    return g_banks[0].data + offset;
}

// Get bank size in bytes
size_t memory_bank_get_size() {
    return g_banks[0].size;
}


/* ---------------------------------------------------------------- time base */

static pthread_once_t g_clock_once = PTHREAD_ONCE_INIT;
static struct timespec g_t0;
static uint64_t (*g_slot_fn)(void) = NULL;

static void clock_init(void) {
    clock_gettime(CLOCK_MONOTONIC, &g_t0);
}

uint64_t bus_clock_us(void) {
    struct timespec now;

    pthread_once(&g_clock_once, clock_init);
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)(now.tv_sec - g_t0.tv_sec) * 1000000ULL +
           (uint64_t)((now.tv_nsec - g_t0.tv_nsec) / 1000);
}

void bus_set_slot_hook(uint64_t (*fn)(void)) {
    g_slot_fn = fn;
}

uint64_t bus_slot(void) {
    return g_slot_fn ? g_slot_fn() : 0;
}

/* --------------------------------------------------------------- bus traffic */

static struct bus_stats_t g_stats;      /* updated with atomic adds: the RTL
                                         * thread writes, any thread may read */

#define STAT_ADD(field, n) __atomic_fetch_add(&g_stats.field, (uint64_t)(n), __ATOMIC_RELAXED)
#define STAT_GET(field)    __atomic_load_n(&g_stats.field, __ATOMIC_RELAXED)

void bus_get_stats(struct bus_stats_t *out) {
    out->rd_access = STAT_GET(rd_access);
    out->wr_access = STAT_GET(wr_access);
}

void bus_reset_stats(void) {
    __atomic_store_n(&g_stats.rd_access, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_stats.wr_access, 0, __ATOMIC_RELAXED);
}

/* ---------------------------------------------------- interrupt controller */

#define IRQ_RING 256   /* far more than the 64 descriptors the ring can hold */

static pthread_mutex_t g_irq_lock = PTHREAD_MUTEX_INITIALIZER;
static struct dma_irq_t g_irq_q[IRQ_RING];
static unsigned long g_irq_head = 0;        /* next one to hand out        */
static unsigned long g_irq_raised = 0;      /* total raised                */
static unsigned long g_irq_serviced = 0;    /* total handed to a handler   */
static unsigned g_irq_cur_desc = 0;         /* descriptor the RTL is running */

void dma_irq_set_current(unsigned desc_id) {
    pthread_mutex_lock(&g_irq_lock);
    g_irq_cur_desc = desc_id;
    pthread_mutex_unlock(&g_irq_lock);
}

int dma_irq_take(struct dma_irq_t *irq) {
    int got = 0;

    pthread_mutex_lock(&g_irq_lock);
    if (g_irq_head < g_irq_raised) {
        if (irq != NULL)
            *irq = g_irq_q[g_irq_head % IRQ_RING];
        g_irq_head++;
        g_irq_serviced++;
        got = 1;
    }
    pthread_mutex_unlock(&g_irq_lock);
    return got;
}

unsigned long dma_irq_raised(void) {
    unsigned long n;
    pthread_mutex_lock(&g_irq_lock);
    n = g_irq_raised;
    pthread_mutex_unlock(&g_irq_lock);
    return n;
}

unsigned long dma_irq_serviced(void) {
    unsigned long n;
    pthread_mutex_lock(&g_irq_lock);
    n = g_irq_serviced;
    pthread_mutex_unlock(&g_irq_lock);
    return n;
}

unsigned long dma_irq_pending(void) {
    unsigned long n;
    pthread_mutex_lock(&g_irq_lock);
    n = g_irq_raised - g_irq_head;
    pthread_mutex_unlock(&g_irq_lock);
    return n;
}

#ifdef __cplusplus
extern "C" {
#endif

/**
 * DPI Callback: Called from RTL when DMA read access.
 * The engine always asks for a whole 32-bit word; the word is assembled byte by
 * byte (little endian) so the result does not depend on host alignment/endianness.
 */
int dpi_bank_read32_legacy(long long offset) {
    uint8_t *base;
    size_t size, n, i;
    uint32_t word = 0;

    if (!bus_window(&base, &size) || offset < 0 || (size_t)offset >= size)
        return 0;

    /* never read past the end of the memory: a 32-bit word that straddles the
     * end is completed with zeros */
    n = size - (size_t)offset;
    if (n > 4) n = 4;
    for (i = 0; i < n; i++)
        word |= (uint32_t)base[(size_t)offset + i] << (8 * i);

    STAT_ADD(rd_access, 1);
    return (int)word;
}

/**
 * DPI Callback: Called from RTL when DMA write access.
 * Only the byte lanes that are enabled (inside the active write window and inside
 * the memory) are stored: this is the byte-enable behaviour of a real bus.
 */
int dpi_bank_write32_legacy(long long offset, int value) {
    uint8_t *base;
    size_t size;
    uint32_t word = (uint32_t)value;
    int i;

    if (!bus_window(&base, &size) || offset < 0 || (size_t)offset >= size)
        return -1;

    for (i = 0; i < 4; i++) {
        uint64_t a = (uint64_t)offset + (uint64_t)i;
        if (a >= size)
            break;                                  /* beyond the memory */
        if (g_wr_win && (a < g_wr_lo || a >= g_wr_hi))
            continue;                               /* byte lane not enabled */
        base[a] = (uint8_t)(word >> (8 * i));
    }
    STAT_ADD(wr_access, 1);
    return 0;
}


/**
 * DPI Callback: Called from RTL when DMA transfer completes.
 * This is the interrupt line of the co-processor: it only LATCHES the interrupt
 * (and logs it). A CPU services it later, between two instructions, through
 * dma_irq_take() - the RTL thread never runs kernel code.
 */
void dma_done_callback(void)
{
    uint64_t t = bus_clock_us();
    struct dma_irq_t irq;

    pthread_mutex_lock(&g_irq_lock);
    irq.seq = ++g_irq_raised;
    irq.desc = g_irq_cur_desc;
    irq.raised_us = t;
    g_irq_q[(g_irq_raised - 1) % IRQ_RING] = irq;
    if (g_irq_raised - g_irq_head > IRQ_RING)       /* coalesce: drop the oldest */
        g_irq_head = g_irq_raised - IRQ_RING;
    pthread_mutex_unlock(&g_irq_lock);

    printf("[COPROC] t=%8lluus DMA completed -> IRQ#%lu raised to the CPU (desc#%u)\n",
           (unsigned long long)t, irq.seq, irq.desc);
    fflush(stdout);   // keep ordering vs. printf_IMPORTANT output
}

#ifdef __cplusplus
}
#endif
