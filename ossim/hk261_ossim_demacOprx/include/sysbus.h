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

// DPI Callback: Called from RTL when DMA transfer completes.
// It is the interrupt line of the co-processor: it latches one pending IRQ that
// a CPU later picks up with dma_irq_take() (see "interrupt controller" below).
void dma_done_callback(void);

/* ------------------------------------------------------------------------
 * Time base shared by every log line of the co-processor path.
 * Wall-clock microseconds prove that the CPU is not blocked by a transfer;
 * the OS time slot (timer.c) is added through a hook so that this file does
 * not depend on the timer module (the stand-alone testbench links without it).
 * --------------------------------------------------------------------- */
uint64_t bus_clock_us(void);                      /* us since the first call   */
void     bus_set_slot_hook(uint64_t (*fn)(void)); /* e.g. current_time         */
uint64_t bus_slot(void);                          /* simulated slot, 0 if no hook */

/* ------------------------------------------------------------------------
 * Traffic seen on the system bus (what the co-processor really did).
 * An "access" is one clock cycle in which the RTL had a request asserted on the
 * bus. The engine holds every 32-bit read/write request for several cycles
 * (request + wait states) and reads the word back after each write, so the
 * number of accesses per word is a property of the engine, not of the data:
 * divide by the number of words moved to get the bus cost of one word.
 * --------------------------------------------------------------------- */
struct bus_stats_t {
    uint64_t rd_access;             /* read cycles  (incl. the read-back after a write) */
    uint64_t wr_access;             /* write cycles                                     */
};
void bus_get_stats(struct bus_stats_t *out);
void bus_reset_stats(void);

/* ------------------------------------------------------------------------
 * Interrupt controller of the co-processor (Figure 8 of the assignment):
 *   step 4: the engine raises an interrupt when a descriptor is complete
 *           -> dma_done_callback() latches it,
 *   step 5: the CPU, between two instructions, notices the pending interrupt
 *           and runs the handler -> dma_irq_take() hands it over,
 *   step 6: the CPU resumes the interrupted process.
 * --------------------------------------------------------------------- */
struct dma_irq_t {
    unsigned long seq;          /* IRQ number, 1-based                       */
    unsigned      desc;         /* id of the descriptor that finished        */
    uint64_t      raised_us;    /* bus_clock_us() when the line went high    */
};
void          dma_irq_set_current(unsigned desc_id);  /* descriptor now executing  */
int           dma_irq_take(struct dma_irq_t *irq);    /* 1 = got one, 0 = none     */
unsigned long dma_irq_raised(void);                   /* total raised              */
unsigned long dma_irq_serviced(void);                 /* total taken by a handler  */
unsigned long dma_irq_pending(void);                  /* raised - serviced         */

#ifdef __cplusplus
}
#endif

#endif // SYSTEM_BUS_H