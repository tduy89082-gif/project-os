/*
 * DMA C Testbench - demacOprx
 *   DMA_MAIN=0 : library module, asynchronous submission via do_dma()
 *   DMA_MAIN=1 : standalone testbench (verifies the copy, optional async demo)
 *
 * How the co-processor is driven (assignment 2.3, Figure 8):
 *
 *   CPU thread                      DMA worker thread (owns the RTL)
 *   ----------                      ---------------------------------
 *   do_dma(): put a descriptor      wait for a descriptor
 *     in the ring, return at once   run the RTL until ch_done
 *   ... keeps executing ...           -> RTL calls dma_done_callback()
 *   between two instructions:           (the interrupt line goes high)
 *   dma_irq_take() -> ISR runs      mark the descriptor completed
 *
 * Every line of the path carries a wall-clock timestamp (bus_clock_us), so the
 * log shows that the CPU kept executing instructions between SUBMIT and IRQ.
 *
 * Environment knobs (all optional):
 *   DMA_LATENCY_US=<n>   extra bus latency per descriptor, to make the overlap
 *                        between CPU and co-processor easy to see in a log
 *   DMA_VERIFY=0         skip the per-descriptor integrity check (default: on)
 *   DMA_TRACE=0          do not write rtl_trace.vcd (see dpi_rtl.cpp)
 */
#ifndef DMA_MAIN
#define DMA_MAIN 0
#endif

#include "sysbus.h"
#include "dpi_rtl.h"
#include "dma.h"
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <cstdbool>
#include <thread>
#include <chrono>
#include <atomic>
#include <mutex>
#include <condition_variable>

extern "C" {
#include "common.h"
#include "os-mm.h"
}

/* Note: this file talks to the RTL engine only through dpi_rtl.h
 * (rtl_dma_init_simulation / dpi_rtl_dma_copy / rtl_dma_cleanup_simulation),
 * so it does not need the Verilator headers. */

#define LLU(x) ((unsigned long long)(x))

/* Extra latency per descriptor (us), read once when the worker starts. */
static uint64_t g_latency_us = 0;

/* Self-check of every descriptor (DMA_VERIFY=0 turns it off): the source bytes are
 * snapshotted before the engine starts and the whole destination is compared with
 * the snapshot afterwards, so a corrupted byte anywhere in a transfer is reported
 * in the log instead of hiding between the few bytes a test program happens to read. */
static bool g_verify = true;

/* Statistics: every descriptor that goes through the RTL is counted here,
 * whether it came from the worker thread or from the stand-alone testbench. */
static std::atomic<unsigned long> g_completed{0};
static std::atomic<unsigned long> g_failed{0};
static std::atomic<uint64_t>   g_bytes_moved{0};
static std::atomic<uint64_t>   g_words_moved{0};
static std::atomic<uint64_t>   g_busy_us{0};

/*
 * dpi_dma_copy_desc - drive the RTL engine for one descriptor.
 * The source bytes are whatever the CPU already wrote through the MMU; this
 * routine never fabricates memory content.
 *
 * waited_us is how long the descriptor sat in the ring (0 when called directly).
 */
static int dpi_dma_copy_desc(uint64_t src_offset, uint64_t dst_offset, uint64_t length,
                             unsigned id, uint64_t waited_us)
{
    void *src = memory_bank_get_ptr(src_offset);
    void *dst = memory_bank_get_ptr(dst_offset);
    int result;
    uint64_t shown = length < 4 ? length : 4;
    uint64_t t_start, t_end;

    if (src == NULL || dst == NULL ||
        !memory_bank_in_range(src_offset, length) ||
        !memory_bank_in_range(dst_offset, length)) {
        printf("[DMA] t=%8lluus ERROR  desc#%u bus address out of range: src=0x%llx dst=0x%llx len=%llu\n",
               LLU(bus_clock_us()), id, LLU(src_offset), LLU(dst_offset), LLU(length));
        return -1;
    }

    /* The RTL walks both ranges forward one word at a time: a partial overlap
     * would read bytes it has already overwritten (memmove semantics are not
     * implemented by the engine). src == dst is harmless and allowed. */
    if (src_offset != dst_offset &&
        src_offset < dst_offset + length && dst_offset < src_offset + length) {
        printf("[DMA] t=%8lluus ERROR  desc#%u overlapping ranges src=0x%llx dst=0x%llx len=%llu are not supported\n",
               LLU(bus_clock_us()), id, LLU(src_offset), LLU(dst_offset), LLU(length));
        return -1;
    }

    t_start = bus_clock_us();
    printf("[DMA] t=%8lluus START  desc#%u pa 0x%llx -> 0x%llx len=%llu (waited %lluus in ring) "
           "| src=%02x %02x %02x %02x | dst_before=%02x %02x %02x %02x\n",
           LLU(t_start), id, LLU(src_offset), LLU(dst_offset), LLU(length), LLU(waited_us),
           shown > 0 ? ((uint8_t*)src)[0] : 0, shown > 1 ? ((uint8_t*)src)[1] : 0,
           shown > 2 ? ((uint8_t*)src)[2] : 0, shown > 3 ? ((uint8_t*)src)[3] : 0,
           shown > 0 ? ((uint8_t*)dst)[0] : 0, shown > 1 ? ((uint8_t*)dst)[1] : 0,
           shown > 2 ? ((uint8_t*)dst)[2] : 0, shown > 3 ? ((uint8_t*)dst)[3] : 0);

    /* Bus latency: the destination only changes once the engine is through. */
    if (g_latency_us > 0)
        std::this_thread::sleep_for(std::chrono::microseconds(g_latency_us));

    uint8_t *snapshot = NULL;
    if (g_verify) {
        snapshot = (uint8_t *)malloc(length);
        if (snapshot != NULL) {
            memcpy(snapshot, src, length);
            /* Poison the destination range with the inverted source bytes. The
             * descriptor overwrites every one of these bytes, so a byte the engine
             * fails to write can never pass as "already equal" (sparse test data is
             * mostly zero, and 0 == 0 would hide a skipped write). The CPU cannot
             * look at the destination before the transfer is complete (dma_wait_all). */
            if (src_offset != dst_offset)
                for (uint64_t k = 0; k < length; k++)
                    ((uint8_t *)dst)[k] = (uint8_t)~snapshot[k];
        }
    }

    /* The RTL moves 32-bit words: only the bytes of the descriptor may change. */
    dma_irq_set_current(id);            /* the interrupt will carry this id */
    memory_bank_set_write_window(dst_offset, length);
    result = dpi_rtl_dma_copy(src_offset, dst_offset, length);
    memory_bank_clear_write_window();
    t_end = bus_clock_us();

    const char *verdict = "off";
    if (snapshot != NULL && result == 0) {
        uint64_t bad = 0;
        while (bad < length && ((uint8_t *)dst)[bad] == snapshot[bad])
            bad++;
        if (bad == length) {
            verdict = "OK";
        } else {
            verdict = "MISMATCH";
            printf("[DMA] desc#%u: VERIFY FAILED at byte %llu: dst=0x%02x, src was 0x%02x\n",
                   id, LLU(bad), ((uint8_t *)dst)[bad], snapshot[bad]);
            result = -4;
        }
    }
    free(snapshot);

    printf("[DMA] t=%8lluus DONE   desc#%u rc=%d rtl_cycles=%llu busy=%lluus verify=%s "
           "| dst_after=%02x %02x %02x %02x\n",
           LLU(t_end), id, result, LLU(dpi_rtl_dma_last_cycles()), LLU(t_end - t_start), verdict,
           shown > 0 ? ((uint8_t*)dst)[0] : 0, shown > 1 ? ((uint8_t*)dst)[1] : 0,
           shown > 2 ? ((uint8_t*)dst)[2] : 0, shown > 3 ? ((uint8_t*)dst)[3] : 0);
    g_completed++;
    g_busy_us += (t_end - t_start);
    if (result != 0) {
        g_failed++;
        printf("[DMA] desc#%u: RTL engine did not finish the transfer (rc=%d)\n", id, result);
    } else {
        g_bytes_moved += length;
        g_words_moved += (length + 3) / 4;
    }
    return result;
}

int dpi_dma_copy(struct pcb_t *caller, uint64_t src_offset, uint64_t dst_offset, uint64_t length)
{
    (void)caller;
    return dpi_dma_copy_desc(src_offset, dst_offset, length, 0, 0);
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

struct dma_req_t {
    struct pcb_t *owner;
    uint64_t src, dst, len;
    unsigned id;
    uint64_t t_submit;
};

static std::thread             g_dma_worker;
static std::mutex              g_dma_lock;        /* protects everything below  */
static std::condition_variable g_dma_cv;          /* worker: a descriptor arrived / stop */
static std::condition_variable g_dma_idle_cv;     /* waiters: ring slot freed / engine idle */
static int                     g_pending = 0;
static bool                    g_busy = false;
static bool                    g_stop = false;
static dma_req_t               g_req[DMA_RING];
static int                     g_head = 0, g_tail = 0;
static unsigned                g_next_id = 1;     /* descriptor numbering        */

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
        (void)dpi_dma_copy_desc(req.src, req.dst, req.len, req.id,
                                bus_clock_us() - req.t_submit);

        {
            std::lock_guard<std::mutex> lk(g_dma_lock);
            g_busy = false;
        }
        g_dma_idle_cv.notify_all();         /* the engine may be idle now */
    }
}

/* Bring the RTL engine and its worker up exactly once, whoever asks first:
 * the co-processor thread at start-up or a process issuing an early dma_memcpy. */
extern "C" int dma_worker_start(void)
{
    std::call_once(g_start_once, [] {
        const char *lat = getenv("DMA_LATENCY_US");
        const char *ver = getenv("DMA_VERIFY");
        if (lat != NULL)
            g_latency_us = strtoull(lat, NULL, 0);
        if (ver != NULL && strcmp(ver, "0") == 0)
            g_verify = false;
        if (rtl_dma_init_simulation() != 0) {
            printf("[COPROC] Cannot initialize RTL simulation\n");
            g_start_rc = -1;
            return;
        }
        g_rtl_up = true;
        g_dma_worker = std::thread(dma_worker_loop);
        printf("[COPROC] t=%8lluus asynchronous DMA worker started\n", LLU(bus_clock_us()));
        if (g_latency_us)
            printf("[COPROC] DMA_LATENCY_US=%llu: every descriptor takes at least that long\n",
                   LLU(g_latency_us));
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

/* Interrupt handler of the caller's CPU, run while it stalls in dma_wait_all():
 * a CPU that waits for data must still take the interrupt, not sleep through it. */
static void (*g_isr)(void) = NULL;

extern "C" void dma_set_isr(void (*fn)(void)) { g_isr = fn; }

/* Block until every submitted descriptor has been COMPLETELY executed:
 * nothing is waiting in the ring and nothing is running inside the RTL.
 * While it waits, the stalled CPU keeps sampling the interrupt line. */
extern "C" void dma_wait_all(void)
{
    std::unique_lock<std::mutex> lk(g_dma_lock);
    while (g_pending != 0 || g_busy) {
        if (g_isr != NULL && dma_irq_pending() > 0) {
            lk.unlock();
            g_isr();                        /* never runs with the ring lock held */
            lk.lock();
            continue;
        }
        g_dma_idle_cv.wait_for(lk, std::chrono::microseconds(200));
    }
}

extern "C" unsigned long dma_completed_count(void) { return g_completed.load(); }

extern "C" unsigned long dma_inflight(void)
{
    std::lock_guard<std::mutex> lk(g_dma_lock);
    return (unsigned long)g_pending + (g_busy ? 1UL : 0UL);
}

extern "C" void dma_print_summary(void)
{
    struct bus_stats_t bs;
    uint64_t words = g_words_moved.load();

    bus_get_stats(&bs);
    printf("[DMA] summary: %lu descriptor(s) completed (%lu failed), %llu byte(s) moved, "
           "engine busy %lluus in total\n",
           g_completed.load(), g_failed.load(), LLU(g_bytes_moved.load()), LLU(g_busy_us.load()));
    printf("[DMA] interrupts: %lu raised, %lu serviced, %lu still pending\n",
           dma_irq_raised(), dma_irq_serviced(), dma_irq_pending());
    printf("[BUS] accesses by the co-processor: %llu read cycle(s), %llu write cycle(s) for %llu word(s) "
           "(%.1f read + %.1f write cycles per 32-bit word)\n",
           LLU(bs.rd_access), LLU(bs.wr_access), LLU(words),
           words ? (double)bs.rd_access / (double)words : 0.0,
           words ? (double)bs.wr_access / (double)words : 0.0);
}

extern "C" int do_dma(struct pcb_t *caller, uint64_t source, uint64_t destination, uint64_t length)
{
    unsigned id;
    int depth;
    uint64_t t_enter, t_sub;
    bool ring_was_full;

    if (length == 0)
        return 0;                          /* nothing to move */
    if (dma_worker_start() != 0)
        return -1;

    t_enter = bus_clock_us();
    {
        std::unique_lock<std::mutex> lk(g_dma_lock);
        /* ring full: wait for a free slot (back-pressure) instead of dropping */
        ring_was_full = g_pending >= DMA_RING;
        g_dma_idle_cv.wait(lk, [] { return g_pending < DMA_RING; });
        id = g_next_id++;
        t_sub = bus_clock_us();
        g_req[g_tail].owner = caller;
        g_req[g_tail].src = source;
        g_req[g_tail].dst = destination;
        g_req[g_tail].len = length;
        g_req[g_tail].id = id;
        g_req[g_tail].t_submit = t_sub;
        g_tail = (g_tail + 1) % DMA_RING;
        g_pending++;
        depth = g_pending + (g_busy ? 1 : 0);

        /* Logged under the lock so that SUBMIT always precedes the START of
         * the same descriptor, whatever the thread scheduling does. */
        printf("[DMA] t=%8lluus slot=%-4llu SUBMIT desc#%u pid=%u pa 0x%llx -> 0x%llx len=%llu "
               "(%d in flight) - ",
               LLU(t_sub), LLU(bus_slot()), id,
               caller != NULL ? (unsigned)caller->pid : 0u,
               LLU(source), LLU(destination), LLU(length), depth);
        if (ring_was_full)
            printf("ring was full: back-pressure, the CPU waited %lluus for a free slot\n",
                   LLU(t_sub - t_enter));
        else
            printf("CPU does not wait\n");
    }
    g_dma_cv.notify_one();
    return 0;                              /* the CPU does not wait here */
}

#if DMA_MAIN == 1
/* ------------------------------------------------------------------------
 * Stand-alone testbench:  ./dma_testbench [src dst len [async]]
 *                         ./dma_testbench --selftest
 *
 * It drives the very same path as the OS (do_dma -> worker -> RTL -> bus), but
 * on a private 1 MiB memory bank, and VERIFIES the result: the destination must
 * equal the source and the bytes just outside the destination must be intact.
 * Exit status: 0 = PASS, 1 = FAIL.
 * --------------------------------------------------------------------- */
#define BANK_SIZE (1024 * 1024)
#define GUARD 8                       /* bytes of canary on each side of dst */

/* Run one transfer and check it. async != 0: go through do_dma() and let the
 * "CPU" (this thread) do useful work until the interrupt arrives.
 * expect_reject != 0: the driver must refuse the descriptor (overlap). */
static int run_case(struct pcb_t *cpu_proc, uint64_t src, uint64_t dst, uint64_t len,
                    int async, int expect_reject)
{
    uint8_t *mem = (uint8_t *)memory_bank_get_ptr(0);
    uint8_t *expect;
    struct dma_irq_t irq;
    uint64_t i;
    int rc, ok = 1;

    if (!memory_bank_in_range(src, len) || !memory_bank_in_range(dst, len) ||
        dst < GUARD || !memory_bank_in_range(dst + len, GUARD)) {
        printf("[TB] FAIL: range out of the %d-byte bank\n", BANK_SIZE);
        return 1;
    }

    /* seed: canary around the destination first, then the source pattern, then
     * zero inside the destination. A canary byte that falls inside the source
     * (adjacent ranges) is source data, not a canary: it is not checked. */
    memset(mem + dst - GUARD, 0xEE, GUARD);
    memset(mem + dst + len, 0xEE, GUARD);
    for (i = 0; i < len; i++)
        mem[src + i] = (uint8_t)(i * 7 + 1);
    expect = (uint8_t *)malloc(len ? len : 1);
    memcpy(expect, mem + src, len);
    if (!expect_reject)
        memset(mem + dst, 0, len);

    while (dma_irq_take(&irq))          /* start from a quiet interrupt line */
        ;

    if (!async) {
        rc = dpi_dma_copy(cpu_proc, src, dst, len);
    } else {
        unsigned long work = 0;
        uint64_t t_sub, t_irq;

        t_sub = bus_clock_us();
        rc = do_dma(cpu_proc, src, dst, len);
        printf("[TB] t=%8lluus do_dma() returned rc=%d, the CPU goes on with its own work\n",
               LLU(bus_clock_us()), rc);
        /* the "CPU": count loop iterations of useful work until the interrupt line is seen */
        while (rc == 0 && !dma_irq_take(&irq)) {
            work++;
            std::this_thread::yield();
        }
        t_irq = bus_clock_us();
        if (rc == 0)
            printf("[TB] t=%8lluus ISR: serviced IRQ#%lu of desc#%u after %lu iterations of useful work "
                   "(%lluus after the submit)\n",
                   LLU(t_irq), irq.seq, irq.desc, work, LLU(t_irq - t_sub));
        dma_wait_all();
    }
    while (dma_irq_take(&irq))          /* sync case: handler runs right after the copy */
        ;

    if (expect_reject) {
        free(expect);
        if (rc != 0) {
            printf("[TB] PASS: the overlapping descriptor was refused (rc=%d)\n", rc);
            return 0;
        }
        printf("[TB] FAIL: an overlapping descriptor was NOT refused\n");
        return 1;
    }
    if (rc != 0) {
        printf("[TB] FAIL: transfer returned rc=%d\n", rc);
        free(expect);
        return 1;
    }

    for (i = 0; i < len; i++) {
        if (mem[dst + i] != expect[i]) {
            printf("[TB] FAIL: byte %llu is 0x%02x, expected 0x%02x\n",
                   LLU(i), mem[dst + i], expect[i]);
            ok = 0;
            break;
        }
    }
    for (i = 0; ok && i < GUARD; i++) {
        uint64_t lo = dst - GUARD + i, hi = dst + len + i;
        int lo_is_src = lo >= src && lo < src + len;
        int hi_is_src = hi >= src && hi < src + len;

        if ((!lo_is_src && mem[lo] != 0xEE) || (!hi_is_src && mem[hi] != 0xEE)) {
            printf("[TB] FAIL: the engine wrote outside the descriptor (guard byte %llu)\n", LLU(i));
            ok = 0;
        }
    }
    free(expect);
    if (ok)
        printf("[TB] PASS: %llu byte(s) 0x%llx -> 0x%llx verified, guard bytes intact\n",
               LLU(len), LLU(src), LLU(dst));
    return ok ? 0 : 1;
}

int main(int argc, char **argv)
{
    uint64_t source = 0x1000, destination = 0x2000, length = 512;
    int async = 0, selftest = 0, rc = 0;

    if (argc >= 2 && strcmp(argv[1], "--selftest") == 0) {
        selftest = 1;
    } else if (argc >= 4) {
        source = strtoull(argv[1], NULL, 0);
        destination = strtoull(argv[2], NULL, 0);
        length = strtoull(argv[3], NULL, 0);
        if (argc >= 5 && strcmp(argv[4], "async") == 0)
            async = 1;
    } else if (argc != 1) {
        printf("usage: %s [src dst len [async]] | --selftest\n", argv[0]);
        return 2;
    }

    memory_bank_init(BANK_SIZE);
    if (dma_worker_start() != 0) {      /* RTL up + worker thread + DMA_LATENCY_US */
        printf("Cannot initialize RTL simulation\n");
        return 1;
    }

    struct pcb_t *cpu_proc = (struct pcb_t *)calloc(1, sizeof(struct pcb_t));
    cpu_proc->krnl = (struct krnl_t *)calloc(1, sizeof(struct krnl_t));

    if (selftest) {
        /* lengths around the word (4 B) and page (4 KiB) boundaries, odd alignments */
        static const struct { uint64_t src, dst, len; } cases[] = {
            {0x1000, 0x2000, 1},    {0x1001, 0x2002, 2},    {0x1003, 0x2001, 3},
            {0x1000, 0x2000, 4},    {0x1000, 0x2003, 5},    {0x1002, 0x2001, 255},
            {0x1000, 0x2000, 256},  {0x1000, 0x2000, 1024}, {0x1005, 0x4007, 4093},
            {0x1000, 0x3000, 4096}, {0x1000, 0x3000, 4099}, {0x10000, 0x40000, 65536},
            {0x20000, 0x80001, 200003},
        };
        int n = (int)(sizeof(cases) / sizeof(cases[0])), i, fails = 0;

        printf("Running dma_testbench --selftest (%d cases + 1 overlap check)\n", n);
        for (i = 0; i < n; i++) {
            printf("[TB] case %2d: src=0x%llx dst=0x%llx len=%llu (%s)\n",
                   i + 1, LLU(cases[i].src), LLU(cases[i].dst), LLU(cases[i].len),
                   (i & 1) ? "asynchronous" : "direct");
            fails += run_case(cpu_proc, cases[i].src, cases[i].dst, cases[i].len, i & 1, 0);
        }
        /* an overlapping descriptor must be refused, not silently corrupted */
        printf("[TB] case %2d: overlapping descriptor\n", n + 1);
        fails += run_case(cpu_proc, 0x1000, 0x1100, 512, 0, 1);
        printf("[TB] selftest: %d of %d case(s) FAILED\n", fails, n + 1);
        rc = fails != 0;
    } else {
        printf("Running dma_testbench source=0x%llx, destination=0x%llx, length=%llu%s\n",
               LLU(source), LLU(destination), LLU(length), async ? " (asynchronous)" : "");
        rc = run_case(cpu_proc, source, destination, length, async, 0);
        printf("dma_testbench rc=%d\n", rc);
    }

    dma_print_summary();
    dma_worker_stop();                  /* also closes the RTL and the VCD */
    return rc == 0 ? 0 : 1;
}
#endif
