#pragma once

#include "pager_config.h"

/* The benchmarks time themselves with these whether or not the pager is instrumented. */
static inline uint64_t read_cntpct(void)
{
    uint64_t value;

    asm volatile(
        "isb\n\t"
        "mrs %0, cntpct_el0"
        : "=r"(value)
        :
        : "memory"
    );

    return value;
}


static inline uint64_t read_cntfrq(void)
{
    uint64_t value;

    asm volatile(
        "mrs %0, cntfrq_el0"
        : "=r"(value)
    );

    return value;
}

// I need this to be long double in order to have accurate measurements.
static inline long double ticks_to_ns(long double ticks, uint64_t freq)
{
    return (ticks * 1000000000) / freq;
}
#define PAGER_INSTRUMENTATION_TAG 321
#define PAGER_TEST_MAP 322
#define PAGER_TEST_BATCH_SIZE 323
#define PAGER_TEST_MAP_RUNS 10
#define PAGER_TEST_BATCH_PAGES seL4_MaxBatchedMap
#define PAGER_TEST_BATCH_MIN 2
#define PAGER_TEST_BATCH_SIZES (PAGER_TEST_BATCH_PAGES - PAGER_TEST_BATCH_MIN + 1)
enum {
    PAGER_TEST_BATCHED_MAP,
    PAGER_TEST_BATCHED_UNMAP,
    PAGER_TEST_UNBATCHED_MAP,
    PAGER_TEST_UNBATCHED_UNMAP,
    PAGER_TEST_OPS,
};

#ifdef PAGER_INSTRUMENTATION

/* Faults each side has room to record. */
#define PAGER_MAX_SAMPLES 50000
/* The pager only records faults in the client's mmap arena, which is this long. */
/* Label of the PPC a client sends to request instrumentation data. */


extern uint64_t before_faults[PAGER_MAX_SAMPLES];
extern uint64_t after_faults[PAGER_MAX_SAMPLES];
/* Faults recorded so far. The pager and the benchmark each count their own. */
extern uint64_t fault_idx;

#endif
