/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include "frame_table.h"
#include "cspace.h"
#include "page_table.h"
#include "pager.h"
#include "untyped.h"
#include "pager_config.h"

#include <string.h>
#include <sddf/util/printf.h>

seL4_CPtr frame_cnode_cptr;
#ifdef USE_GZP
seL4_CPtr zero_page_cnode_cptr;
#endif
seL4_CPtr frame_copy_cnode_cptr;

/* Folio metadata, bump-allocated out of the memory given to frame_table_init(). */
static uintptr_t frame_memory;
static uint32_t frame_idx = 1;

#ifdef USE_GZP
/* The frame every read-only anonymous mapping is backed by. */
static uint32_t global_zero_page;
#endif

// Bookkeeping for frames.
static struct folio *unused_frames[BUFFERS_SIZE];
static uint32_t unused_frames_idx = 0;

#ifdef USE_GZP
// Bookkeeping for global zero pages.
static uint32_t gzp_idx = 1;

static uint32_t unused_gzp[BUFFERS_SIZE];
static uint32_t unused_gzp_idx = 0;

/* Copies still carrying a mapping we have since overwritten. */
static uint32_t dirty_gzp[BUFFERS_SIZE];
static uint32_t dirty_gzp_idx = 0;
#endif

// Bookkeeping for frame cap copies.
static uint32_t frame_copy_idx = 1;

static uint32_t unused_frame_copies[BUFFERS_SIZE];
static uint32_t unused_frame_copies_idx = 0;

struct folio *get_folio_from_idx(uint32_t idx) {
    if (idx == 0 || idx > FOLIO_COUNT) {
        sddf_printf("folio index out of range: %u\n", idx);
        return NULL;
    }
    return (struct folio *)(frame_memory + (idx - 1) * sizeof(struct folio)); 
}

static seL4_Error map_into_pager(uint32_t frame)
{
    uint32_t copy = copy_frame_cap(frame);
    if (!copy) {
        return seL4_NotEnoughMemory;
    }
    seL4_Word vaddr = (seL4_Word)get_frame_memory(frame);
    seL4_Error err;
    while ((err = seL4_ARM_Page_Map(frame_copy_cptr(copy), PAGER_OWN_VSPACE_CPTR, vaddr,
                                    create_cap_rights(true),
                                    seL4_ARM_Default_VMAttributes)) == seL4_FailedLookup) {
        // One paging structure per missing level.
        uint32_t ips = get_ips();
        if (!ips) {
            break;
        }
        if (seL4_ARM_PageTable_Map(ips_cptr(ips), PAGER_OWN_VSPACE_CPTR, vaddr,
                                   seL4_ARM_Default_VMAttributes)) {
            put_ips(ips);
            break;
        }
    }
    if (err) {
        delete_copied_frame_cap(copy);
    }
    return err;
}

// Slub allocator local functions.

/**
 * This function also maps the frames to the pager's vspace in order to do fast zeroing of pages.
 */
static void refill_frames(uint32_t n) {
    sddf_dprintf("refilling frames\n");
    while (n) {
        uint32_t batch = n > RETYPE_BATCH ? RETYPE_BATCH : n;
        if (frame_idx + batch > FOLIO_COUNT || unused_frames_idx + batch > BUFFERS_SIZE) {
            sddf_printf("frame metadata exhausted\n");
            return;
        }
        seL4_Error err = untyped_alloc(seL4_ARM_SmallPageObject, seL4_PageBits, frame_idx, frame_cnode_cptr, batch);
        if (err) {
            sddf_printf("error occured when refilling frames %d\n", err);
            return;
        }
        for (uint32_t i = 0; i < batch; ++i) {
            struct folio *folio = get_folio_from_idx(frame_idx);
            folio->frame_page = frame_idx;
            folio->refcount = 0;
            unused_frames[unused_frames_idx] = folio;

            seL4_Error map_err = map_into_pager(frame_idx);
            if (map_err) {
                sddf_printf("error occured when mapping frame %u into the pager %d\n", frame_idx, map_err);
            }

            ++frame_idx;
            ++unused_frames_idx;
        }
        n -= batch;
    }
}

struct folio *get_frame() {
    if (!unused_frames_idx) {
        refill_frames(REFILL_SIZE);
        if (!unused_frames_idx) {
            return NULL;
        }
    }
    struct folio *folio = unused_frames[--unused_frames_idx];
    folio->refcount = 1;
    return folio;
}

void put_frame(struct folio *folio) {
    if (folio == NULL) {
        return;
    }
    if (folio->refcount > 0) {
        --folio->refcount;
    }
    // Another process still maps it.
    if (folio->refcount > 0) {
        return;
    }
    if (unused_frames_idx < BUFFERS_SIZE) {
        unused_frames[unused_frames_idx++] = folio;
    }
}

#ifdef USE_GZP
static void refill_gzp(uint32_t n) {
    sddf_dprintf("refilling gzp\n");
    // there is no batched seL4_CNode_Copy, one mapping needs one cap.
    while (n--) {
        if (unused_gzp_idx >= BUFFERS_SIZE) {
            return;
        }
        seL4_Error err = seL4_CNode_Copy(zero_page_cnode_cptr, gzp_idx, 58, frame_cnode_cptr, global_zero_page, 58, create_cap_rights(false));
        if (err) {
            sddf_printf("error occured when copying GZP caps %d\n", err);
            return;
        }
        unused_gzp[unused_gzp_idx] = gzp_idx;
        ++gzp_idx;
        ++unused_gzp_idx;
    }
}

/* Unmapping is what makes a dirty copy reusable; the PTE it used to own has
 * already been overwritten, so the kernel does no TLB work here. */
static void drain_gzp(uint32_t n) {
    while (n-- && dirty_gzp_idx && unused_gzp_idx < BUFFERS_SIZE) {
        uint32_t gzp = dirty_gzp[--dirty_gzp_idx];
        seL4_Error err = seL4_ARM_Page_Unmap(gzp_cptr(gzp));
        if (err) {
            sddf_printf("error occured when unmapping a GZP cap %d\n", err);
            continue;
        }
        unused_gzp[unused_gzp_idx++] = gzp;
    }
}

uint32_t get_gzp() {
    if (!unused_gzp_idx) {
        drain_gzp(REFILL_SIZE);
        if (!unused_gzp_idx) {
            refill_gzp(REFILL_SIZE);
            if (!unused_gzp_idx) {
                return 0;
            }
        }
    }
    return unused_gzp[--unused_gzp_idx];
}

void put_gzp(uint32_t gzp) {
    if (unused_gzp_idx < BUFFERS_SIZE) {
        unused_gzp[unused_gzp_idx++] = gzp;
    }
}

void put_dirty_gzp(uint32_t gzp) {
    if (dirty_gzp_idx < BUFFERS_SIZE) {
        dirty_gzp[dirty_gzp_idx++] = gzp;
    }
}

void frame_table_zero_gzp(seL4_CPtr vspace)
{
    // one call per missing level, seL4 maps at whichever it finds first.
    for (int i = 0; i < 3; ++i) {
        seL4_ARM_PageTable_Map(ips_cptr(get_ips()), vspace, SCRATCH_VADDR, seL4_ARM_Default_VMAttributes);
    }
    seL4_Error err = seL4_ARM_Page_Map(frame_cptr(global_zero_page), vspace, SCRATCH_VADDR,
                                       create_cap_rights(true), seL4_ARM_Default_VMAttributes);
    if (err) {
        sddf_printf("error occured on mapping the global zero page %d\n", err);
        return;
    }
    memset((void *)SCRATCH_VADDR, 0, PAGE_SIZE);
    err = seL4_ARM_Page_Unmap(frame_cptr(global_zero_page));
    if (err) {
        sddf_printf("error occured on unmapping the global zero page %d\n", err);
    }
}
#endif


void frame_table_zero_frame(uint32_t frame)
{
    void *vaddr = get_frame_memory(frame);
    if (!vaddr) {
        sddf_printf("cannot zero frame %u, it is out of range\n", frame);
        return;
    }
    memset(vaddr, 0, PAGE_SIZE);
}

void frame_table_init(uintptr_t memory, seL4_CPtr frame_cnode,
                      seL4_CPtr zero_page_cnode, seL4_CPtr frame_copy_cnode)
{
    frame_memory = memory;
    frame_cnode_cptr = frame_cnode;
    frame_copy_cnode_cptr = frame_copy_cnode;

    #ifdef USE_GZP
    zero_page_cnode_cptr = zero_page_cnode;
    // create the global zero page.
    global_zero_page = frame_idx;
    untyped_alloc(seL4_ARM_SmallPageObject, seL4_PageBits, frame_idx, frame_cnode_cptr, 1);
    ++frame_idx;
    sddf_printf("global zero page is %d\n", global_zero_page);
    #endif

    // refill buffers
    refill_frames(INIT_FRAMES);
    #ifdef USE_GZP
    // copy a bunch of zero pages to the zero page thing
    refill_gzp(INIT_GZP);
    #endif
}

struct folio *frame_table_adopt(seL4_CPtr cnode, seL4_Word slot)
{
    if (frame_idx >= FOLIO_COUNT) {
        sddf_printf("frame metadata exhausted\n");
        return NULL;
    }
    seL4_Error err = seL4_CNode_Move(frame_cnode_cptr, frame_idx, PAGER_CNODE_DEPTH, cnode, slot,
                                     PAGER_CNODE_DEPTH);
    if (err) {
        sddf_printf("error occured when adopting frame cap %lu %d\n", slot, err);
        return NULL;
    }
    seL4_Error map_err = map_into_pager(frame_idx);
    if (map_err) {
        sddf_printf("error occured when mapping adopted frame %u into the pager %d\n", frame_idx, map_err);
    }
    struct folio *folio = get_folio_from_idx(frame_idx);
    folio->frame_page = frame_idx;
    folio->refcount = 1;
    ++frame_idx;
    return folio;
}

uint32_t copy_frame_cap(uint32_t frame)
{
    uint32_t copy;
    if (unused_frame_copies_idx) {
        copy = unused_frame_copies[--unused_frame_copies_idx];
    } else if (frame_copy_idx < (1u << pager_config.frame_copies.size_bits)) {
        copy = frame_copy_idx++;
    } else {
        sddf_printf("frame cap copies exhausted\n");
        return 0;
    }
    seL4_Error err = seL4_CNode_Copy(frame_copy_cnode_cptr, copy, PAGER_CNODE_DEPTH, frame_cnode_cptr,
                                     frame, PAGER_CNODE_DEPTH, seL4_AllRights);
    if (err) {
        sddf_printf("error occured when copying frame cap %u %d\n", frame, err);
        unused_frame_copies[unused_frame_copies_idx++] = copy;
        return 0;
    }
    return copy;
}

void delete_copied_frame_cap(uint32_t copy)
{
    seL4_Error err = seL4_CNode_Delete(frame_copy_cnode_cptr, copy, PAGER_CNODE_DEPTH);
    if (err) {
        sddf_printf("error occured when deleting frame cap copy %u %d\n", copy, err);
        return;
    }
    if (unused_frame_copies_idx < BUFFERS_SIZE) {
        unused_frame_copies[unused_frame_copies_idx++] = copy;
    }
}

seL4_Error frame_table_copy_frame(uint32_t dst, uint32_t src)
{
    // src's own cap already carries a client's mapping, so it is read through a copy.
    uint32_t copy = copy_frame_cap(src);
    if (!copy) {
        return seL4_NotEnoughMemory;
    }
    seL4_Error err = seL4_ARM_Page_Map(frame_copy_cptr(copy), PAGER_OWN_VSPACE_CPTR, SCRATCH_SRC_VADDR,
                                       create_cap_rights(false), seL4_ARM_Default_VMAttributes);
    if (err) {
        sddf_printf("error occured on mapping frame %u to copy it %d\n", src, err);
        delete_copied_frame_cap(copy);
        return err;
    }
    err = seL4_ARM_Page_Map(frame_cptr(dst), PAGER_OWN_VSPACE_CPTR, SCRATCH_VADDR,
                            create_cap_rights(true), seL4_ARM_Default_VMAttributes);
    if (err) {
        sddf_printf("error occured on mapping frame %u to copy into it %d\n", dst, err);
        delete_copied_frame_cap(copy);
        return err;
    }
    memcpy((void *)SCRATCH_VADDR, (void *)SCRATCH_SRC_VADDR, PAGE_SIZE);
    err = seL4_ARM_Page_Unmap(frame_cptr(dst));
    if (err) {
        sddf_printf("error occured on unmapping copied frame %u %d\n", dst, err);
    }
    // Deleting the copy unmaps src.
    delete_copied_frame_cap(copy);
    return err;
}