/*
 * DMA C Testbench - demacOprx
 *   DMA_MAIN=0 : library module, asynchronous submission via do_dma()
 *   DMA_MAIN=1 : standalone testbench (synchronous, single transfer)
 */
#ifndef DMA_MAIN
#define DMA_MAIN 0
#endif

#include "sysbus.h"
#include "dpi_rtl.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cstdbool>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>

/* Note: this file talks to the RTL engine only through dpi_rtl.h
 * (rtl_dma_init_simulation / dpi_rtl_dma_copy / rtl_dma_cleanup_simulation),
 * so it does not need the Verilator headers. */

#if DMA_MAIN == 1
extern "C" {
#include "common.h"
#include "os-mm.h"
}
#endif

/*
 * dpi_dma_copy - drive the RTL engine for one descriptor.
 * The source bytes are whatever the CPU already wrote through the MMU; this
 * routine never fabricates memory content.
 */
int dpi_dma_copy(struct pcb_t *caller, uint64_t src_offset, uint64_t dst_offset, uint64_t length)
{
    void *src = memory_bank_get_ptr(src_offset);
    void *dst = memory_bank_get_ptr(dst_offset);
    int result;
    uint64_t shown = length < 4 ? length : 4;

    (void)caller;

    if (src == NULL || dst == NULL ||
        !memory_bank_in_range(src_offset, length) ||
        !memory_bank_in_range(dst_offset, length)) {
        printf("[DMA] bus address out of range: src=%llu dst=%llu len=%llu\n",
               (unsigned long long)src_offset, (unsigned long long)dst_offset,
               (unsigned long long)length);
        return -1;
    }

    printf("[DMA] physical %llu -> %llu len=%llu | src=%02x %02x %02x %02x | dst_before=%02x %02x %02x %02x\n",
           (unsigned long long)src_offset, (unsigned long long)dst_offset,
           (unsigned long long)length,
           shown > 0 ? ((uint8_t*)src)[0] : 0, shown > 1 ? ((uint8_t*)src)[1] : 0,
           shown > 2 ? ((uint8_t*)src)[2] : 0, shown > 3 ? ((uint8_t*)src)[3] : 0,
           shown > 0 ? ((uint8_t*)dst)[0] : 0, shown > 1 ? ((uint8_t*)dst)[1] : 0,
           shown > 2 ? ((uint8_t*)dst)[2] : 0, shown > 3 ? ((uint8_t*)dst)[3] : 0);

    /* The RTL moves 32-bit words: only the bytes of the descriptor may change. */
    memory_bank_set_write_window(dst_offset, length);
    result = dpi_rtl_dma_copy(src_offset, dst_offset, length);
    memory_bank_clear_write_window();

    printf("[DMA] dst_after=%02x %02x %02x %02x\n",
           shown > 0 ? ((uint8_t*)dst)[0] : 0, shown > 1 ? ((uint8_t*)dst)[1] : 0,
           shown > 2 ? ((uint8_t*)dst)[2] : 0, shown > 3 ? ((uint8_t*)dst)[3] : 0);
    if (result != 0)
        printf("[DMA] RTL engine did not finish the transfer (rc=%d)\n", result);
    return result;
}

/* --------------------------------------------------------------------------
 * Asynchronous submission: do_dma() only enqueues a descriptor and returns;
 * the co-processor worker thread owns the RTL engine and signals completion.
 *
 * pending = descriptors waiting in the ring, busy = one descriptor is being
 * executed by the RTL right now. The engine is idle only when both are clear,
 * which is exactly what dma_wait_all() waits for.
 * ----------------------------------------------------------------------- */
#define DMA_RING 64

struct dma_req_t { struct pcb_t *caller; uint64_t src, dst, len; };

static std::thread             g_dma_worker;
static std::mutex              g_dma_lock;        /* protects everything below  */
static std::condition_variable g_dma_cv;          /* worker: a descriptor arrived / stop */
static std::condition_variable g_dma_idle_cv;     /* waiters: ring slot freed / engine idle */
static int                     g_pending = 0;
static bool                    g_busy = false;
static bool                    g_stop = false;
static dma_req_t               g_req[DMA_RING];
static int                     g_head = 0, g_tail = 0;
static std::atomic<unsigned long> g_completed{0};
static std::atomic<unsigned long> g_failed{0};

static std::once_flag          g_start_once;
static int                     g_start_rc = 0;
static bool                    g_rtl_up = false;

static void dma_worker_loop(void)
{
    for (;;) {
        dma_req_t req;
        {
            std::unique_lock<std::mutex> lk(g_dma_lock);
            g_dma_cv.wait(lk, [] { return g_pending > 0 || g_stop; });
            if (g_pending == 0 && g_stop)
                return;                     /* main asked the worker to stop */
            req = g_req[g_head];
            g_head = (g_head + 1) % DMA_RING;
            g_pending--;
            g_busy = true;                  /* still "in flight" until the copy ends */
        }
        g_dma_idle_cv.notify_all();         /* a ring slot is free again */

        /* The RTL raises its completion interrupt through dma_done_callback()
         * (DPI) at the end of this call, once per descriptor. */
        int rc = dpi_dma_copy(req.caller, req.src, req.dst, req.len);

        {
            std::lock_guard<std::mutex> lk(g_dma_lock);
            g_busy = false;
            g_completed++;
            if (rc != 0)
                g_failed++;
        }
        g_dma_idle_cv.notify_all();         /* the engine may be idle now */
    }
}

/* Bring the RTL engine and its worker up exactly once, whoever asks first:
 * the co-processor thread at start-up or a process issuing an early dma_memcpy. */
extern "C" int dma_worker_start(void)
{
    std::call_once(g_start_once, [] {
        if (rtl_dma_init_simulation() != 0) {
            printf("[COPROC] Cannot initialize RTL simulation\n");
            g_start_rc = -1;
            return;
        }
        g_rtl_up = true;
        g_dma_worker = std::thread(dma_worker_loop);
        printf("[COPROC] asynchronous DMA worker started\n");
    });
    return g_start_rc;
}

/* Stop the worker before the process exits: a detached thread still waiting
 * on g_dma_cv would make exit() deadlock in pthread_cond_destroy. The RTL
 * simulation is closed afterwards so the VCD trace is flushed. */
extern "C" void dma_worker_stop(void)
{
    {
        std::lock_guard<std::mutex> lk(g_dma_lock);
        g_stop = true;
    }
    g_dma_cv.notify_all();
    if (g_dma_worker.joinable())
        g_dma_worker.join();
    if (g_rtl_up) {
        rtl_dma_cleanup_simulation();
        g_rtl_up = false;
    }
}

/* Block until every submitted descriptor has been COMPLETELY executed:
 * nothing is waiting in the ring and nothing is running inside the RTL. */
extern "C" void dma_wait_all(void)
{
    std::unique_lock<std::mutex> lk(g_dma_lock);
    g_dma_idle_cv.wait(lk, [] { return g_pending == 0 && !g_busy; });
}

extern "C" unsigned long dma_completed_count(void) { return g_completed.load(); }

extern "C" int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length)
{
    if (length == 0)
        return 0;                          /* nothing to move */
    if (dma_worker_start() != 0)
        return -1;

    {
        std::unique_lock<std::mutex> lk(g_dma_lock);
        /* ring full: wait for a free slot (back-pressure) instead of dropping */
        g_dma_idle_cv.wait(lk, [] { return g_pending < DMA_RING; });
        g_req[g_tail].caller = caller;
        g_req[g_tail].src = source;
        g_req[g_tail].dst = destination;
        g_req[g_tail].len = length;
        g_tail = (g_tail + 1) % DMA_RING;
        g_pending++;
    }
    g_dma_cv.notify_one();
    return 0;                              /* the CPU does not wait here */
}

#if DMA_MAIN == 1
int main(int argc, char **argv)
{
    uint64_t source = 0x1000, destination = 0x2000, length = 512;

    if (argc >= 4) {
        source = strtoull(argv[1], NULL, 0);
        destination = strtoull(argv[2], NULL, 0);
        length = strtoull(argv[3], NULL, 0);
    }

    printf("Running dma_testbench source=0x%llx, destination=0x%llx, length=%llu\n",
           (unsigned long long)source, (unsigned long long)destination,
           (unsigned long long)length);

    memory_bank_init(1024 * 1024);
    if (rtl_dma_init_simulation() != 0) {
        printf("Cannot initialize RTL simulation\n");
        return 1;
    }

    /* seed the source region so the copy is observable */
    uint8_t *p = (uint8_t *)memory_bank_get_ptr(source);
    for (uint64_t i = 0; i < length; i++)
        p[i] = (uint8_t)(i + 1);

    struct pcb_t *caller = (struct pcb_t *)calloc(1, sizeof(struct pcb_t));
    caller->krnl = (struct krnl_t *)calloc(1, sizeof(struct krnl_t));

    int rc = dpi_dma_copy(caller, source, destination, length);
    printf("dma_testbench rc=%d\n", rc);

    rtl_dma_cleanup_simulation();
    return rc == 0 ? 0 : 1;
}
#endif
