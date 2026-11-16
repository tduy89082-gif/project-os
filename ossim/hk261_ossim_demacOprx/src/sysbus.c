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


#ifdef __cplusplus
extern "C" {
#endif

/**
 * DPI Callback: Called from RTL when DMA read access
 */
int dpi_bank_read32_legacy(long long offset) {
    uint8_t data[4] = {0};
    uint8_t *base;
    size_t size, n;

    if (!bus_window(&base, &size) || offset < 0 || (size_t)offset >= size)
        return 0;

    /* never read past the end of the memory: a 32-bit word that straddles the
     * end is completed with zeros */
    n = size - (size_t)offset;
    if (n > 4) n = 4;
    memcpy(data, base + offset, n);

    return (int)(*((uint32_t*)data));
}

/**
 * DPI Callback: Called from RTL when DMA write access
 */
int dpi_bank_write32_legacy(long long offset, int value) {
    uint8_t bytes[4];
    uint8_t *base;
    size_t size;
    int i;

    if (!bus_window(&base, &size) || offset < 0 || (size_t)offset >= size)
        return -1;

    memcpy(bytes, &value, 4);
    for (i = 0; i < 4; i++) {
        uint64_t a = (uint64_t)offset + (uint64_t)i;
        if (a >= size)
            break;                                  /* beyond the memory */
        if (g_wr_win && (a < g_wr_lo || a >= g_wr_hi))
            continue;                               /* byte lane not enabled */
        base[a] = bytes[i];
    }
    return 0;
}


/**
 * DPI Callback: Called from RTL when DMA transfer completes
 */
void dma_done_callback(void)
{
    printf("[COPROC] DMA completed (interrupt raised to the CPU)\n");
    fflush(stdout);   // keep ordering vs. printf_IMPORTANT output
}

#ifdef __cplusplus
}
#endif

