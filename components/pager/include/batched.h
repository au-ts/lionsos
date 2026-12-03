/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#pragma once
#include <stdbool.h>
#include <sel4/sel4.h>

typedef struct map_batch_ {
    seL4_ARM_BatchedMapping mappings[seL4_MaxBatchedMap];
    seL4_Word count;
    seL4_CapRights_t rights;
    seL4_ARM_VMAttributes attr;
    bool is_active;
    seL4_ARM_VSpace vspace;
    seL4_Word size;
} map_batch;

static map_batch current_maps[2] = {
    {.count = 0, .is_active = false},
    {.count = 0, .is_active = false}
};

static inline seL4_Error seL4_ARM_start_batched_mapping(seL4_ARM_VSpace vspace, seL4_CapRights_t rights, seL4_ARM_VMAttributes attr, seL4_Word index, seL4_Word size) {
    if ( current_maps[index].is_active) {
        return seL4_IllegalOperation;
    }
    if (size == 0 || size > seL4_MaxBatchedMap) {
        return seL4_RangeError;
    }
    current_maps[index].count = 0;
    current_maps[index].is_active = true;
    current_maps[index].rights = rights;
    current_maps[index].attr = attr;
    current_maps[index].vspace = vspace;
    current_maps[index].size = size;
    return seL4_NoError;
}

static inline seL4_Error seL4_ARM_add_batched_map(seL4_CPtr frame, seL4_Word vaddr, seL4_Word index) {
    if (!current_maps[index].is_active) {
        return seL4_IllegalOperation; // Not in a batched mapping operation
    }

    current_maps[index].mappings[current_maps[index].count].frame = frame;
    current_maps[index].mappings[current_maps[index].count].vaddr = vaddr;
    current_maps[index].count++;

    if (current_maps[index].count >= current_maps[index].size) {
        seL4_Error err = seL4_ARM_VSpace_Map_Batched(current_maps[index].vspace, current_maps[index].count, current_maps[index].mappings, current_maps[index].rights, current_maps[index].attr);
        current_maps[index].count = 0;
        if (err != seL4_NoError) {
            return err;
        }
    }

    return seL4_NoError;
}

static inline seL4_Error seL4_ARM_finish_batched_mapping(seL4_Word index) {
    seL4_Error err = seL4_NoError;

    if (current_maps[index].count > 0) {
        err = seL4_ARM_VSpace_Map_Batched(current_maps[index].vspace, current_maps[index].count, current_maps[index].mappings, current_maps[index].rights, current_maps[index].attr);
        current_maps[index].count = 0;
    }
    current_maps[index].is_active = false;

    return err;
}

typedef struct unmap_batch_ {
    seL4_CPtr frames[seL4_MaxBatchedUnmap];
    seL4_Word count;
    bool is_active;
    seL4_ARM_VSpace vspace;
    seL4_Word size;
} unmap_batch;

static unmap_batch current_unmap = {.count = 0, .is_active = false};

static inline seL4_Error seL4_ARM_start_batched_unmapping(seL4_ARM_VSpace vspace, seL4_Word size) {
    if (current_unmap.is_active) {
        return seL4_IllegalOperation; // Already in a batched unmapping operation
    }
    if (size == 0 || size > seL4_MaxBatchedUnmap) {
        return seL4_RangeError;
    }
    current_unmap.count = 0;
    current_unmap.is_active = true;
    current_unmap.vspace = vspace;
    current_unmap.size = size;
    return seL4_NoError;
}

static inline seL4_Error seL4_ARM_add_batched_unmap(seL4_CPtr frame) {
    if (!current_unmap.is_active) {
        return seL4_IllegalOperation;
    }

    current_unmap.frames[current_unmap.count] = frame;
    current_unmap.count++;

    if (current_unmap.count >= current_unmap.size) {
        seL4_Error err = seL4_ARM_VSpace_Unmap_Batched(current_unmap.vspace, current_unmap.count, current_unmap.frames);
        current_unmap.count = 0;
        if (err != seL4_NoError) {
            return err;
        }
    }

    return seL4_NoError;
}

static inline seL4_Error seL4_ARM_finish_batched_unmapping(void) {
    seL4_Error err = seL4_NoError;

    if (current_unmap.count > 0) {
        err = seL4_ARM_VSpace_Unmap_Batched(current_unmap.vspace, current_unmap.count, current_unmap.frames);
        current_unmap.count = 0;
    }
    current_unmap.is_active = false;

    return err;
}
