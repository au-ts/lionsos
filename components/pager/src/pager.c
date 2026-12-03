/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include "conn.h"
#include "cspace.h"
#include "frame_table.h"
#include "mem.h"
#include "page_table.h"
#include "pager.h"
#include "proc.h"
#include "untyped.h"
#include "pager_config.h"
#include "pager_instrumentation.h"
#include "batched.h"

#include <microkit.h>
#include <sddf/util/printf.h>
#include <string.h>

__attribute__((__section__(".pager_server_config"))) pager_server_config_t pager_config;

/*
 * Patched into pager.elf by the Microkit tool
 */
uint32_t vspaces[PAGER_MAX_CLIENTS];
uint32_t elf_caps[PAGER_MAX_CLIENTS][PAGER_MAX_ELF_FRAMES];
uint64_t elf_vaddrs[PAGER_MAX_CLIENTS][PAGER_MAX_ELF_FRAMES];
uint32_t elf_sizes[PAGER_MAX_CLIENTS];

cnode_specs_t untyped_cnode;

#define PAGER_NO_CLIENT 0xFF
static uint8_t client_of_channel[MICROKIT_MAX_CHANNELS];


#ifdef PAGER_INSTRUMENTATION
    uint64_t mapping_latencies[PAGER_MAX_SAMPLES];
    uint64_t received_faults[PAGER_MAX_SAMPLES];
    uint64_t return_faults[PAGER_MAX_SAMPLES];
    uint64_t fault_idx = 0;

#ifdef PAGER_INSTRUMENTATION_MAPREPLYRECV
#define INSTRUMENT_VM_FAULT
#else
#define INSTRUMENT_FAULT
#endif

static inline void record_fault(bool measure, uint64_t received, uint64_t mapping)
{
    if (!measure) {
        return;
    }
    mapping_latencies[fault_idx] = mapping;
    received_faults[fault_idx] = received;
    fault_idx++;
    return_faults[fault_idx - 1] = read_cntpct();
}
#endif

void init(void)
{
    if (!pager_config_check_magic(&pager_config)) {
        sddf_printf("pager: invalid config magic\n");
        return;
    }

    memset(client_of_channel, PAGER_NO_CLIENT, sizeof(client_of_channel));
    for (uint8_t i = 0; i < pager_config.num_clients; ++i) {
        client_of_channel[pager_config.clients[i].id] = pager_config.clients[i].fault_id;
    }

    allocator_init(&pager_config);
    untyped_init((uintptr_t)pager_config.bootinfo.vaddr,
                 microkit_cspace_root_slot_to_cptr(pager_config.untypeds.slot));
    page_table_init((uintptr_t)pager_config.memory.vaddr + FOLIO_MEMORY_SIZE,
                    pager_config.memory.size - FOLIO_MEMORY_SIZE,
                    microkit_cspace_root_slot_to_cptr(pager_config.paging_structures.slot));
    // Maps every frame it retypes into our own VSpace, so needs the paging structures.
    frame_table_init((uintptr_t)pager_config.memory.vaddr,
                     microkit_cspace_root_slot_to_cptr(pager_config.frames.slot),
                     microkit_cspace_root_slot_to_cptr(pager_config.zero_page_copies.slot),
                     microkit_cspace_root_slot_to_cptr(pager_config.frame_copies.slot));
    #ifdef USE_GZP
    frame_table_zero_gzp();
    #endif
    // Takes over the clients' ELF mappings, so needs both tables.
    process_init(microkit_cspace_root_slot_to_cptr(pager_config.process_cspaces.slot),
                 pager_config.process_cspaces.size_bits, pager_config.num_clients);
    conn_init();
}

uint8_t pager_claim_channel(uint32_t child)
{
    for (uint8_t ch = 0; ch < MICROKIT_MAX_CHANNELS; ++ch) {
        if (client_of_channel[ch] == PAGER_NO_CLIENT) {
            client_of_channel[ch] = (uint8_t)child;
            return ch;
        }
    }
    return PAGER_NO_CHANNEL;
}

void notified(microkit_channel ch)
{
    // does nothing for now.
}

#ifdef PAGER_MAPREPLYRECV
// for when we do mapreplyrecv.
seL4_Bool vm_fault(microkit_child child, microkit_msginfo msginfo, microkit_msginfo *reply_msginfo, seL4_CPtr src, seL4_Word *sender, seL4_CPtr reply)
{
    #ifdef INSTRUMENT_VM_FAULT
    uint64_t ct_received_fault = read_cntpct();
    #endif
    // Only VM faults carry an address and an FSR in the message registers,
    // every other fault type would be decoded as garbage below.
    if (microkit_msginfo_get_label(msginfo) != seL4_Fault_VMFault) {
        sddf_printf("unhandled fault %lu from child %u at ip 0x%lx\n",
            microkit_msginfo_get_label(msginfo), child, microkit_mr_get(0));
        return seL4_False;
    }
    // get fault info
    uintptr_t fault_addr = ROUND_DOWN_TO_4K(microkit_mr_get(1));
    uint64_t fsr = microkit_mr_get(3);
    uint64_t fsc = fsr & 0x3F;
    #ifdef USE_GZP
    bool is_write = (fsr >> 6) & 1;
    #endif
    #ifdef INSTRUMENT_VM_FAULT
    uintptr_t heap_base = pager_config.clients[child].mmap_base;
    bool measure = fault_addr >= heap_base && fault_addr - heap_base < PAGER_HEAP_SIZE
                   && fault_idx < PAGER_MAX_SAMPLES;
    #endif
    struct folio *folio;
    uint32_t frame;
    seL4_CPtr frame_cap;
    /* After a copy-on-write, the cap this VSpace mapped the shared frame through. */
    pte_t shared_entry = 0;

    // // TODO: implement access flag faults.
    // if (fsc >= 0x08 && fsc <= 0x0B) {
    //     // Access flag fault (level 0–3)
    //     // unset access flag
    // }
    // Nothing but a translation or a permission fault is serviceable, and
    // classifying first keeps an unserviceable one from allocating anything.
    if (fsc < 0x04 || (fsc > 0x07 && fsc < 0x0D) || fsc > 0x0F) {
        sddf_printf("unhandled fault status code 0x%lx at 0x%lx ip 0x%lx\n", fsc, fault_addr,
            microkit_mr_get(0));
        return seL4_False;
    }
    *reply_msginfo = microkit_msginfo_new(0, 0);

    pte_t *page_entry = make_page_table_entry(fault_addr, child);
    if (!page_entry) {
        sddf_printf("out of shadow page tables for 0x%lx\n", fault_addr);
        return seL4_False;
    }

    // Translation fault (level 0–3)
    if (fsc <= 0x07) {
        #ifdef USE_GZP
        // if it is a read fault, map global zero page.
        if (!is_write) {
            frame = get_gzp();
            // add global zero page to the frame cap.
            insert_frame_to_page(frame, page_entry);

            #ifdef INSTRUMENT_VM_FAULT
            record_fault(measure, ct_received_fault, 0);
            #endif
            *reply_msginfo = seL4_ARM_Page_MapReplyRecv(gzp_cptr(frame), vspaces[child], fault_addr, create_cap_rights(false), seL4_ARM_Default_VMAttributes, src, *reply_msginfo, sender, reply);
            return seL4_True;
        }
        #endif
        folio = get_frame();
        if (!folio) {
            sddf_printf("out of frames for 0x%lx\n", fault_addr);
            return seL4_False;
        }
        frame = folio->frame_page;
        *page_entry = DESC_NG;
        insert_frame_to_page(frame, page_entry);
        frame_cap = frame_cptr(frame);
    }
    // Permission fault (level 1–3)
    else {
        #ifdef USE_GZP
        // if global zero page get new frame
        if (!(*page_entry & DESC_NG)) {
            uint32_t gzp = get_frame_from_page(*page_entry);
            folio = get_frame();
            if (!folio) {
                sddf_printf("out of frames for 0x%lx\n", fault_addr);
                return seL4_False;
            }
            frame = folio->frame_page;
            *page_entry = DESC_NG;
            insert_frame_to_page(frame, page_entry);
            frame_cap = frame_cptr(frame);
            // The map below overwrites the zero page's PTE, so the copy only
            // needs unmapping before it is handed out again.
            put_dirty_gzp(gzp);
        } else
        #endif
        {
            frame = get_frame_from_page(*page_entry);
            folio = get_folio_from_idx(frame);
            if (!folio) {
                return seL4_False;
            }
            if (folio->refcount > 1) {
                // copy on write
                struct folio *new_folio = get_frame();
                if (!new_folio) {
                    sddf_printf("out of frames for 0x%lx\n", fault_addr);
                    return seL4_False;
                }
                if (frame_table_copy_frame(new_folio->frame_page, frame) != seL4_NoError) {
                    put_frame(new_folio);
                    return seL4_False;
                }
                shared_entry = *page_entry;
                --folio->refcount;
                frame = new_folio->frame_page;
                *page_entry = DESC_NG;
                insert_frame_to_page(frame, page_entry);
                frame_cap = frame_cptr(frame);
            } else {
                // The last one mapping it, through whichever cap it already does.
                frame_cap = mapping_cptr(*page_entry);
            }
        }
    }

    if (shared_entry) {
        uint32_t copy = get_copy_from_page(shared_entry);
        if (copy) {
            delete_copied_frame_cap(copy);
        } else {
            seL4_ARM_Page_Unmap(frame_cptr(get_frame_from_page(shared_entry)));
        }
    }
    #ifdef INSTRUMENT_VM_FAULT
    record_fault(measure, ct_received_fault, 0);
    #endif
    *reply_msginfo = seL4_ARM_Page_MapReplyRecv(frame_cap, vspaces[child], fault_addr, create_cap_rights(true), seL4_ARM_Default_VMAttributes, src, *reply_msginfo, sender, reply);
    return seL4_True;
}
#endif

seL4_Bool fault(microkit_child child, microkit_msginfo msginfo, microkit_msginfo *reply_msginfo)
{
    #ifdef INSTRUMENT_FAULT
    uint64_t ct_before_map, ct_after_map;
    uint64_t ct_received_fault = read_cntpct();
    #endif
    // Only VM faults carry an address and an FSR in the message registers,
    // every other fault type would be decoded as garbage below.
    if (microkit_msginfo_get_label(msginfo) != seL4_Fault_VMFault) {
        sddf_printf("unhandled fault %lu from child %u at ip 0x%lx\n",
            microkit_msginfo_get_label(msginfo), child, microkit_mr_get(0));
        return seL4_False;
    }
    // get fault info
    uintptr_t fault_addr = ROUND_DOWN_TO_4K(microkit_mr_get(1));
    uint64_t fsr = microkit_mr_get(3);
    uint64_t fsc = fsr & 0x3F;
    #ifdef USE_GZP
    bool is_write = (fsr >> 6) & 1;
    #endif
    #ifdef INSTRUMENT_FAULT
    uintptr_t heap_base = pager_config.clients[child].mmap_base;
    bool measure = fault_addr >= heap_base && fault_addr - heap_base < PAGER_HEAP_SIZE
                   && fault_idx < PAGER_MAX_SAMPLES;
    #endif
    struct folio *folio;
    uint32_t frame;
    seL4_CPtr frame_cap;
    /* After a copy-on-write, the cap this VSpace mapped the shared frame through. */
    pte_t shared_entry = 0;

    // // TODO: implement access flag faults.
    // if (fsc >= 0x08 && fsc <= 0x0B) {
    //     // Access flag fault (level 0–3)
    //     // unset access flag
    // }
    // Nothing but a translation or a permission fault is serviceable, and
    // classifying first keeps an unserviceable one from allocating anything.
    if (fsc < 0x04 || (fsc > 0x07 && fsc < 0x0D) || fsc > 0x0F) {
        sddf_printf("unhandled fault status code 0x%lx at 0x%lx ip 0x%lx\n", fsc, fault_addr,
            microkit_mr_get(0));
        return seL4_False;
    }
    *reply_msginfo = microkit_msginfo_new(0, 0);

    pte_t *page_entry = make_page_table_entry(fault_addr, child);
    if (!page_entry) {
        sddf_printf("out of shadow page tables for 0x%lx\n", fault_addr);
        return seL4_False;
    }

    // Translation fault (level 0–3)
    if (fsc <= 0x07) {
        #ifdef USE_GZP
        // if it is a read fault, map global zero page.
        if (!is_write) {
            frame = get_gzp();
            #ifdef INSTRUMENT_FAULT
            ct_before_map = read_cntpct();
            #endif
            seL4_Error err = seL4_ARM_Page_Map(gzp_cptr(frame), vspaces[child], fault_addr, create_cap_rights(false), seL4_ARM_Default_VMAttributes);
            #ifdef INSTRUMENT_FAULT
            ct_after_map = read_cntpct();
            #endif
            if (err) {
                sddf_printf("error occured on map frame zero %d\n", err);
            }
            // add global zero page to the frame cap.
            insert_frame_to_page(frame, page_entry);

            #ifdef INSTRUMENT_FAULT
            record_fault(measure, ct_received_fault, ct_after_map - ct_before_map);
            #endif
            return seL4_True;
        }
        #endif
        folio = get_frame();
        if (!folio) {
            sddf_printf("out of frames for 0x%lx\n", fault_addr);
            return seL4_False;
        }
        frame = folio->frame_page;
        *page_entry = DESC_NG;
        insert_frame_to_page(frame, page_entry);
        frame_cap = frame_cptr(frame);
    }
    // Permission fault (level 1–3)
    else {
        #ifdef USE_GZP
        // if global zero page get new frame
        if (!(*page_entry & DESC_NG)) {
            uint32_t gzp = get_frame_from_page(*page_entry);
            folio = get_frame();
            if (!folio) {
                sddf_printf("out of frames for 0x%lx\n", fault_addr);
                return seL4_False;
            }
            frame = folio->frame_page;
            *page_entry = DESC_NG;
            insert_frame_to_page(frame, page_entry);
            frame_cap = frame_cptr(frame);
            // The map below overwrites the zero page's PTE, so the copy only
            // needs unmapping before it is handed out again.
            put_dirty_gzp(gzp);
        } else
        #endif
        {
            frame = get_frame_from_page(*page_entry);
            folio = get_folio_from_idx(frame);
            if (!folio) {
                return seL4_False;
            }
            if (folio->refcount > 1) {
                // copy on write
                struct folio *new_folio = get_frame();
                if (!new_folio) {
                    sddf_printf("out of frames for 0x%lx\n", fault_addr);
                    return seL4_False;
                }
                if (frame_table_copy_frame(new_folio->frame_page, frame) != seL4_NoError) {
                    put_frame(new_folio);
                    return seL4_False;
                }
                shared_entry = *page_entry;
                --folio->refcount;
                frame = new_folio->frame_page;
                *page_entry = DESC_NG;
                insert_frame_to_page(frame, page_entry);
                frame_cap = frame_cptr(frame);
            } else {
                // The last one mapping it, through whichever cap it already does.
                frame_cap = mapping_cptr(*page_entry);
            }
        }
    }

    if (shared_entry) {
        uint32_t copy = get_copy_from_page(shared_entry);
        if (copy) {
            delete_copied_frame_cap(copy);
        } else {
            seL4_ARM_Page_Unmap(frame_cptr(get_frame_from_page(shared_entry)));
        }
    }
    // do mapping
    #ifdef INSTRUMENT_FAULT
    ct_before_map = read_cntpct();
    #endif
    seL4_Error err = seL4_ARM_Page_Map(frame_cap, vspaces[child], fault_addr, create_cap_rights(true), seL4_ARM_Default_VMAttributes);
    #ifdef INSTRUMENT_FAULT
    ct_after_map = read_cntpct();
    #endif
    if (err) {
        sddf_printf("error occured on map frame %d\n", err);
    }
    #ifdef INSTRUMENT_FAULT
    record_fault(measure, ct_received_fault, ct_after_map - ct_before_map);
    #endif
    return seL4_True;
}

#define PAGER_TEST_MAX_PAGES 4096
static struct folio *test_frames[PAGER_TEST_MAX_PAGES];

static seL4_MessageInfo_t test_reply(seL4_Error err, const uint64_t ticks[PAGER_TEST_OPS])
{
    microkit_mr_set(0, err);
    for (int op = 0; op < PAGER_TEST_OPS; ++op) {
        microkit_mr_set(1 + op, ticks[op]);
    }
    return microkit_msginfo_new(0, 1 + PAGER_TEST_OPS);
}

static seL4_Error test_map(seL4_CPtr vspace, uintptr_t vaddr, uint64_t npages, seL4_Word batch)
{
    seL4_CapRights_t rights = create_cap_rights(true);
    if (batch) {
        seL4_Error err = seL4_ARM_start_batched_mapping(vspace, rights, seL4_ARM_Default_VMAttributes, 0, batch);
        for (uint64_t i = 0; !err && i < npages; ++i) {
            err = seL4_ARM_add_batched_map(frame_cptr(test_frames[i]->frame_page), vaddr + i * PAGE_SIZE, 0);
        }
        seL4_Error finish_err = seL4_ARM_finish_batched_mapping(0);
        return err ? err : finish_err;
    }
    seL4_Error err = seL4_NoError;
    for (uint64_t i = 0; !err && i < npages; ++i) {
        err = seL4_ARM_Page_Map(frame_cptr(test_frames[i]->frame_page), vspace, vaddr + i * PAGE_SIZE,
                                rights, seL4_ARM_Default_VMAttributes);
    }
    return err;
}

static seL4_Error test_unmap(seL4_CPtr vspace, uint64_t npages, seL4_Word batch)
{
    if (batch) {
        seL4_Error err = seL4_ARM_start_batched_unmapping(vspace, batch);
        for (uint64_t i = 0; !err && i < npages; ++i) {
            err = seL4_ARM_add_batched_unmap(frame_cptr(test_frames[i]->frame_page));
        }
        seL4_Error finish_err = seL4_ARM_finish_batched_unmapping();
        return err ? err : finish_err;
    }
    seL4_Error err = seL4_NoError;
    for (uint64_t i = 0; i < npages; ++i) {
        seL4_Error unmap_err = seL4_ARM_Page_Unmap(frame_cptr(test_frames[i]->frame_page));
        if (!err) {
            err = unmap_err;
        }
    }
    return err;
}

static seL4_Error test_runs(seL4_CPtr vspace, uintptr_t vaddr, uint64_t npages, seL4_Word batch,
                            uint64_t *map_ticks, uint64_t *unmap_ticks, seL4_Error *unmap_err)
{
    seL4_Error err = seL4_NoError;

    for (uint32_t run = 0; !err && run <= PAGER_TEST_MAP_RUNS; ++run) {
        uint64_t start = read_cntpct();
        seL4_Error map_err = test_map(vspace, vaddr, npages, batch);
        uint64_t mapped = read_cntpct();
        *unmap_err = test_unmap(vspace, npages, batch);
        uint64_t unmapped = read_cntpct();

        if (run) {
            *map_ticks += mapped - start;
            *unmap_ticks += unmapped - mapped;
        }
        err = map_err ? map_err : *unmap_err;
    }
    return err;
}

/* Checks that nothing is mapped in the npages at vaddr and takes a test frame for each. */
static seL4_Error test_setup(uint32_t client, uintptr_t vaddr, uint64_t npages)
{
    if (vaddr & (PAGE_SIZE - 1)) {
        return seL4_InvalidArgument;
    }
    if (npages == 0 || npages > PAGER_TEST_MAX_PAGES) {
        return seL4_RangeError;
    }
    for (uint64_t i = 0; i < npages; ++i) {
        pte_t *entry = make_page_table_entry(vaddr + i * PAGE_SIZE, client);
        if (!entry) {
            return seL4_NotEnoughMemory;
        }
        if (*entry) {
            return seL4_DeleteFirst;
        }
    }
    for (uint64_t i = 0; i < npages; ++i) {
        test_frames[i] = get_frame();
        if (!test_frames[i]) {
            while (i--) {
                put_frame(test_frames[i]);
            }
            return seL4_NotEnoughMemory;
        }
    }
    return seL4_NoError;
}

static void test_teardown(uint64_t npages, seL4_Error unmap_err)
{
    for (uint64_t i = 0; i < npages; ++i) {
        if (unmap_err) {
            seL4_ARM_Page_Unmap(frame_cptr(test_frames[i]->frame_page));
        }
        put_frame(test_frames[i]);
    }
}

static seL4_MessageInfo_t test_batch_size(uint32_t client)
{
    uintptr_t vaddr = microkit_mr_get(0);
    seL4_CPtr vspace = vspaces[client];
    uint64_t map_ticks[PAGER_TEST_BATCH_SIZES] = {0};
    uint64_t unmap_ticks[PAGER_TEST_BATCH_SIZES] = {0};

    seL4_Error err = test_setup(client, vaddr, PAGER_TEST_BATCH_PAGES);
    if (!err) {
        seL4_Error unmap_err = seL4_NoError;
        for (seL4_Word i = 0; !err && i < PAGER_TEST_BATCH_SIZES; ++i) {
            err = test_runs(vspace, vaddr, PAGER_TEST_BATCH_PAGES, PAGER_TEST_BATCH_MIN + i,
                            &map_ticks[i], &unmap_ticks[i], &unmap_err);
        }
        test_teardown(PAGER_TEST_BATCH_PAGES, unmap_err);
    }

    microkit_mr_set(0, err);
    for (seL4_Word i = 0; i < PAGER_TEST_BATCH_SIZES; ++i) {
        microkit_mr_set(1 + 2 * i, map_ticks[i]);
        microkit_mr_set(2 + 2 * i, unmap_ticks[i]);
    }
    return microkit_msginfo_new(0, 1 + 2 * PAGER_TEST_BATCH_SIZES);
}

static seL4_MessageInfo_t test_map_unmap(uint32_t client)
{
    uintptr_t vaddr = microkit_mr_get(0);
    uint64_t npages = microkit_mr_get(1);
    seL4_CPtr vspace = vspaces[client];
    uint64_t ticks[PAGER_TEST_OPS] = {0};

    seL4_Error err = test_setup(client, vaddr, npages);
    if (err) {
        return test_reply(err, ticks);
    }

    seL4_Error unmap_err = seL4_NoError;
    err = test_runs(vspace, vaddr, npages, seL4_MaxBatchedMap, &ticks[PAGER_TEST_BATCHED_MAP],
                    &ticks[PAGER_TEST_BATCHED_UNMAP], &unmap_err);
    if (!err) {
        err = test_runs(vspace, vaddr, npages, 0, &ticks[PAGER_TEST_UNBATCHED_MAP],
                        &ticks[PAGER_TEST_UNBATCHED_UNMAP], &unmap_err);
    }
    test_teardown(npages, unmap_err);
    return test_reply(err, ticks);
}

seL4_MessageInfo_t protected(microkit_channel ch, microkit_msginfo msginfo)
{
    if (ch >= MICROKIT_MAX_CHANNELS || client_of_channel[ch] == PAGER_NO_CLIENT) {
        sddf_printf("pager: protected procedure call on unconfigured channel %u\n", ch);
        return microkit_msginfo_new(0, 0);
    }
#ifdef PAGER_INSTRUMENTATION
    if (microkit_msginfo_get_label(msginfo) == PAGER_INSTRUMENTATION_TAG) {
        uint64_t i = microkit_mr_get(0);
        microkit_mr_set(0, fault_idx);
        if (i >= fault_idx) {
            return microkit_msginfo_new(0, 1);
        }
        microkit_mr_set(1, mapping_latencies[i]);
        microkit_mr_set(2, received_faults[i]);
        microkit_mr_set(3, return_faults[i]);
        return microkit_msginfo_new(0, 4);
    }
#endif
    if (microkit_msginfo_get_label(msginfo) == PAGER_TEST_MAP) {
        return test_map_unmap(client_of_channel[ch]);
    }
    if (microkit_msginfo_get_label(msginfo) == PAGER_TEST_BATCH_SIZE) {
        return test_batch_size(client_of_channel[ch]);
    }
    microkit_mr_set(0, pager_mem_call(msginfo, client_of_channel[ch]));
    return microkit_msginfo_new(0, 1);
}
