#include <microkit.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sddf/serial/queue.h>
#include <sddf/serial/config.h>
#include <sddf/timer/config.h>
#include <lions/pager/config.h>
#include <lions/posix/posix.h>

#include <pager_instrumentation.h>

__attribute__((__section__(".serial_client_config"))) serial_client_config_t serial_config;
__attribute__((__section__(".pager_client_config"))) pager_client_config_t pager_config;

serial_queue_handle_t serial_tx_queue_handle;


timer_client_config_t timer_config;

#define TIMER_OVERHEAD_SAMPLES 1000

static long double op_ns[PAGER_TEST_OPS][seL4_MaxBatchedMap];
// Map then unmap, batched and one page at a time.
static long double batched_ns[seL4_MaxBatchedMap];
static long double unbatched_ns[seL4_MaxBatchedMap];

// Mapping, then unmapping, PAGER_TEST_BATCH_PAGES pages at each batch size from PAGER_TEST_BATCH_MIN up.
static long double batch_map_ns[PAGER_TEST_BATCH_SIZES];
static long double batch_unmap_ns[PAGER_TEST_BATCH_SIZES];

static long double timer_read_overhead(void)
{
    uint64_t total = 0;
    for (int i = 0; i < TIMER_OVERHEAD_SAMPLES; ++i) {
        uint64_t start = read_cntpct();
        uint64_t end = read_cntpct();
        total += end - start;
    }
    return (long double)total / TIMER_OVERHEAD_SAMPLES;
}

static bool measure(uintptr_t vaddr)
{
    uint64_t freq = read_cntfrq();
    long double overhead = timer_read_overhead();
    for (uint64_t pages = 1; pages <= seL4_MaxBatchedMap; ++pages) {
        microkit_mr_set(0, vaddr);
        microkit_mr_set(1, pages);
        microkit_msginfo reply = microkit_ppcall(pager_config.id, microkit_msginfo_new(PAGER_TEST_MAP, 2));
        if (microkit_msginfo_get_count(reply) < 1 + PAGER_TEST_OPS || microkit_mr_get(0) != seL4_NoError) {
            printf("pager map test failed at %lu pages: error %lu\n", pages, (uint64_t)microkit_mr_get(0));
            return false;
        }
        for (int op = 0; op < PAGER_TEST_OPS; ++op) {
            long double mean = (long double)microkit_mr_get(1 + op) / PAGER_TEST_MAP_RUNS - overhead;
            op_ns[op][pages - 1] = ticks_to_ns(mean, freq);
        }
        batched_ns[pages - 1] = op_ns[PAGER_TEST_BATCHED_MAP][pages - 1]
                                + op_ns[PAGER_TEST_BATCHED_UNMAP][pages - 1];
        unbatched_ns[pages - 1] = op_ns[PAGER_TEST_UNBATCHED_MAP][pages - 1]
                                  + op_ns[PAGER_TEST_UNBATCHED_UNMAP][pages - 1];
    }
    return true;
}

static bool measure_batch_sizes(uintptr_t vaddr)
{
    uint64_t freq = read_cntfrq();
    long double overhead = timer_read_overhead();
    microkit_mr_set(0, vaddr);
    microkit_msginfo reply = microkit_ppcall(pager_config.id, microkit_msginfo_new(PAGER_TEST_BATCH_SIZE, 1));
    if (microkit_msginfo_get_count(reply) < 1 + 2 * PAGER_TEST_BATCH_SIZES || microkit_mr_get(0) != seL4_NoError) {
        printf("pager batch size test failed: error %lu\n", (uint64_t)microkit_mr_get(0));
        return false;
    }
    for (int i = 0; i < PAGER_TEST_BATCH_SIZES; ++i) {
        batch_map_ns[i] = ticks_to_ns((long double)microkit_mr_get(1 + 2 * i) / PAGER_TEST_MAP_RUNS - overhead, freq);
        batch_unmap_ns[i] = ticks_to_ns((long double)microkit_mr_get(2 + 2 * i) / PAGER_TEST_MAP_RUNS - overhead, freq);
    }
    return true;
}

void init(void)
{
    assert(serial_config_check_magic(&serial_config));
    assert(pager_config_check_magic(&pager_config));

    serial_queue_init(&serial_tx_queue_handle, serial_config.tx.queue.vaddr, serial_config.tx.data.size,
                      serial_config.tx.data.vaddr);


    libc_init(NULL, (void *)pager_config.mmap_base, 0x20000000);

    // check CPU frequency.
    uint64_t pmcr; asm volatile("mrs %0, pmcr_el0" : "=r"(pmcr));
    asm volatile("msr pmcr_el0, %0" :: "r"((pmcr | 1) & ~(1UL << 3)));
    asm volatile("msr pmcntenset_el0, %0" :: "r"(1UL << 31));
    uint64_t c0, c1, t0 = read_cntpct();
    asm volatile("isb; mrs %0, pmccntr_el0" : "=r"(c0));
    for (volatile uint64_t i = 0; i < 100000000; i++);
    asm volatile("isb; mrs %0, pmccntr_el0" : "=r"(c1));
    uint64_t t1 = read_cntpct();
    printf("CPU ~%lu MHz\n", (c1 - c0) * read_cntfrq() / (t1 - t0) / 1000000);

    void *range = mmap(NULL, seL4_MaxBatchedMap * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (range == MAP_FAILED) {
        printf("could not reserve %d pages to map\n", seL4_MaxBatchedMap);
        return;
    }
    if (!measure((uintptr_t)range)) {
        return;
    }

    for (uint64_t pages = 1; pages <= seL4_MaxBatchedMap; ++pages) {
        printf("%lu,%.3Lf,%.3Lf,%.3Lf,%.3Lf\n", pages,
               op_ns[PAGER_TEST_BATCHED_MAP][pages - 1], op_ns[PAGER_TEST_UNBATCHED_MAP][pages - 1],
               op_ns[PAGER_TEST_BATCHED_UNMAP][pages - 1], op_ns[PAGER_TEST_UNBATCHED_UNMAP][pages - 1]);
    }

    if (!measure_batch_sizes((uintptr_t)range)) {
        return;
    }
    printf("batch,map_ns,unmap_ns\n");
    for (int i = 0; i < PAGER_TEST_BATCH_SIZES; ++i) {
        printf("%d,%.3Lf,%.3Lf\n", PAGER_TEST_BATCH_MIN + i, batch_map_ns[i], batch_unmap_ns[i]);
    }

    printf("benchmark done\n");
}

void notified(microkit_channel ch)
{
}

seL4_MessageInfo_t protected(microkit_channel ch, microkit_msginfo msginfo)
{
    return microkit_msginfo_new(0, 0);
}

seL4_Bool fault(microkit_child child, microkit_msginfo msginfo, microkit_msginfo *reply_msginfo)
{
    return seL4_False;
}
