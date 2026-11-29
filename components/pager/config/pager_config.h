#pragma once

#include <stdint.h>

// Uncomment this line to enable debug logging for the pager component
// #define PAGER_DEBUG


// #define PAGER_INSTRUMENTATION
// #define PAGER_INSTRUMENTATION_MAPREPLYRECV
// #define PAGER_MAPREPLYRECV
// #define USE_GZP
// #define PAGER_TEST_BATCHED_MAPPINGS
// #define USE_BATCHED_MAPPINGS

// Other global level things
#define PAGER_HEAP_SIZE 0x20000000UL
#define PAGE_SIZE 4096
#define PAGER_MAPPED_START 0x3000000000UL