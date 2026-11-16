/*
 * Copyright (C) 2026 pdnguyen of HCMC University of Technology VNU-HCM
 *
 * demacOprx release
 * Source Code License Grant: The authors hereby grant to Licensee
 * personal permission to use and modify the Licensed Source Code
 * for the sole purpose of studying while attending the course CO2018.
 *
 * system bus protoype header file
 */

#ifndef SYSTEM_BUS_H
#define SYSTEM_BUS_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// Maximum number of memory banks supported
#define MAX_MEMORY_BANKS 8

// Memory bank handle type
typedef int memory_bank_t;

// Invalid memory bank handle
#define MEMORY_BANK_INVALID (-1)

// Initialize a memory bank with given size in bytes
memory_bank_t memory_bank_init(size_t size_bytes);

// Cleanup all memory banks
void memory_bank_cleanup(void);

// Bind the bus onto the OS physical memory (MEMRAM) instead of a private bank
void memory_bank_bind_storage(void *storage, size_t size_bytes);

// Get pointer to locate data at offset
void* memory_bank_get_ptr(uint64_t offset);

// Get bank size in bytes
size_t memory_bank_get_size(void);

// 1 when [offset, offset+length) lies completely inside the memory seen by the bus
int memory_bank_in_range(uint64_t offset, uint64_t length);

// Byte-enable emulation. The RTL engine always moves whole 32-bit words, but a
// descriptor may cover a byte count that is not a multiple of 4. While a write
// window is active the bus only stores the bytes that fall inside it.
void memory_bank_set_write_window(uint64_t offset, uint64_t length);
void memory_bank_clear_write_window(void);

// Check if memory bank is initialized
int memory_bank_is_available(void);

// DPI Callback: Called from RTL when DMA read access
int dpi_bank_read32_legacy(long long offset);

// DPI Callback: Called from RTL when DMA write access
int dpi_bank_write32_legacy(long long offset, int value);

// DPI Callback: Called from RTL when DMA transfer completes
void dma_done_callback(void);
#ifdef __cplusplus
}
#endif

#endif // SYSTEM_BUS_H