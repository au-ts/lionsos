/*
 * Copyright 2026, UNSW
 *
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <os/sddf.h>
#include <stdint.h>
#include <stdbool.h>
#include <sddf/util/util.h>
#include <lions/firewall/common.h>
#include <lions/firewall/filter.h>

/*
 * TCP connection tracking, see examples/firewall/docs/tcp_tracking.md.
 *
 * Each TCP filter owns an instance table holding the connections created by its
 * connect rules. An instance tracks both sides of a connection. The owning
 * filter records the packets it receives in the internal side, and the
 * neighbour filter which receives the return traffic records them in the
 * external side.
 *
 * Neighbour filters map the table read-write and may run at the same time as
 * the owner. Every field except timestamp has one writer:
 * - the owner writes the connection details, rule_id, slot_state and the
 *   internal side.
 * - the neighbour writes the external side, once it has claimed the instance
 *   through external_iface.
 * Both write timestamp, see fw_tcp_filter_expire_instance.
 * Tracking state is only read with fw_tcp_read_side and written with
 * fw_tcp_write_side, so neither filter reads a field while it is being written.
 */

/* TCP flags recorded for each side, at the same bit positions as in the TCP
header */
#define FW_TCP_FIN_BIT BIT(0)
#define FW_TCP_SYN_BIT BIT(1)
#define FW_TCP_RST_BIT BIT(2)
#define FW_TCP_ACK_BIT BIT(4)

/* Window scale recorded when a side did not send the window scale option */
#define FW_TCP_NO_WSCALE 0xFF
/* Largest shift the window scale option allows */
#define FW_TCP_MAX_WSCALE 14
/* Acks may lag this far behind the data sent, even if the windows seen so far
are smaller. A little more than the largest unscaled window of 65535. */
#define FW_TCP_MIN_ACK_WINDOW 66000

/* Interface recorded when no neighbour filter has claimed an instance */
#define FW_TCP_NO_IFACE 0xFF

/* Time before a deleted instance can be reused. A neighbour filter only holds a
pointer to an instance while handling one packet, so this is far longer than it
needs, as long as no filter stalls for this long. */
#define FW_TCP_REUSE_GRACE_NS (20 * NS_IN_S)

/* Prime of the 32 bit FNV hash */
#define FW_TCP_HASH_PRIME 16777619

typedef enum {
    /* never used, ends a lookup */
    FW_TCP_SLOT_EMPTY = 0,
    /* holds a tracked connection */
    FW_TCP_SLOT_VALID,
    /* connection removed, slot may be reused after the grace period */
    FW_TCP_SLOT_DELETED
} fw_tcp_slot_state_t;

/* Tracking state for one side of a connection */
typedef struct fw_tcp_packet_data {
    /* flags of the last packet. Fin and rst remain set once sent */
    uint8_t flags;
    /* window scale sent in this side's syn, or FW_TCP_NO_WSCALE */
    uint8_t wscale;
    /* sequence number of the last packet, or of the fin once sent */
    uint32_t seq;
    /* last acknowledgement number */
    uint32_t ack;
    /* highest sequence number sent plus one */
    uint32_t end;
    /* largest scaled window advertised */
    uint32_t max_win;
    /* acknowledgement number plus window, how far the other side may send */
    uint32_t granted_end;
} fw_tcp_packet_data_t;

/* TCP filter specific instance */
typedef struct fw_tcp_instance {
    /* source ip of traffic, as seen by the owning filter */
    uint32_t src_ip;
    /* destination ip of traffic, as seen by the owning filter */
    uint32_t dst_ip;
    /* source port of traffic, as seen by the owning filter */
    uint16_t src_port;
    /* destination port of traffic, as seen by the owning filter */
    uint16_t dst_port;
    /* ID of the rule this instance was created from. Allows instances
    to be removed upon rule removal */
    uint16_t rule_id;
    /* fw_tcp_slot_state_t. Only the owner writes it, neighbours load it with
    acquire before reading the fields above */
    uint8_t slot_state;
    /* interface of the neighbour filter that writes the external side,
    FW_TCP_NO_IFACE until claimed */
    uint8_t external_iface;
    /* tracking state of the owning filter's side */
    fw_tcp_packet_data_t internal;
    /* tracking state of the neighbour filter's side */
    fw_tcp_packet_data_t external;
    /* time in ns of the last permitted packet, or of deletion */
    uint64_t timestamp;
} fw_tcp_instance_t;

/* TCP instance table, an open addressing hash table with linear probing */
typedef struct fw_tcp_table {
    /* number of valid instances, only used by the owner */
    uint16_t size;
    /* seed for hashing connections, set by the owner on start up */
    uint32_t hash_seed;
    fw_tcp_instance_t slots[];
} fw_tcp_table_t;

typedef enum {
    /* no traffic has been seen */
    TCP_NONE,
    /* this filter has received a syn */
    TCP_SYN_SENT,
    /* neighbour filter has received a syn */
    TCP_SYN_SEEN,
    /* both sides have sent a syn (simultaneous open) */
    TCP_SYN_BOTH,
    /* this filter has received a syn-ack */
    TCP_SYNACK_SENT,
    /* neighbour filter has received a syn-ack */
    TCP_SYNACK_SEEN,
    /* three-way syn handshake has been completed */
    TCP_ESTABLISHED,
    /* this filter has received a fin */
    TCP_FIN_SENT,
    /* neighbour filter has received a fin */
    TCP_FIN_SEEN,
    /* both sides have sent a fin, and this side's fin hasn't been acknowledged */
    TCP_FINACK_SENT,
    /* both sides have sent a fin, and only this side's fin has been acknowledged */
    TCP_FINACK_SEEN,
    /* both fins have been acknowledged */
    TCP_CLOSED,
    /* a valid rst has been sent by either side, no more traffic permitted */
    TCP_RESET
} fw_tcp_conn_state_t;

/* Details of a TCP packet used for tracking */
typedef struct fw_tcp_packet {
    bool syn;
    bool ack;
    bool fin;
    bool rst;
    /* sequence number */
    uint32_t seq;
    /* acknowledgement number */
    uint32_t ack_seq;
    /* sequence number following the packet. Syns and fins occupy one */
    uint32_t end;
    /* sequence number of fin, which follows any data */
    uint32_t fin_seq;
    /* unscaled window */
    uint16_t window;
    /* window scale option, only parsed for syns */
    uint8_t wscale;
} fw_tcp_packet_t;

/*
 * Compare sequence numbers, which wrap around at 2^32. a is before b if b is
 * less than 2^31 ahead of a, so the comparison stays correct across the wrap
 * as long as the two are within 2^31 of each other. This is serial number
 * arithmetic, see https://en.wikipedia.org/wiki/Serial_number_arithmetic
 */
static inline bool fw_tcp_seq_before(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) < 0;
}

static inline bool fw_tcp_seq_after(uint32_t a, uint32_t b)
{
    return (int32_t)(b - a) < 0;
}

/* Create TCP flags from a set of booleans */
static inline uint8_t fw_tcp_flags_to_bits(bool syn, bool ack, bool fin)
{
    uint8_t result = 0;
    if (syn) {
        result |= FW_TCP_SYN_BIT;
    }

    if (ack) {
        result |= FW_TCP_ACK_BIT;
    }

    if (fin) {
        result |= FW_TCP_FIN_BIT;
    }

    return result;
}

/* Only a syn, which may start a connection */
static inline bool fw_tcp_new_syn(fw_tcp_packet_t *pkt)
{
    return pkt->syn && !pkt->ack && !pkt->fin && !pkt->rst;
}

/* Hash a connection, given from the owning filter's perspective. This is FNV-1a
applied to 32 bit words rather than bytes, starting from the table's seed. */
static inline uint16_t fw_tcp_hash(uint32_t seed, uint32_t src_ip, uint16_t src_port, uint32_t dst_ip,
                                   uint16_t dst_port, uint16_t capacity)
{
    uint32_t h = seed;
    h = (h ^ src_ip) * FW_TCP_HASH_PRIME;
    h = (h ^ dst_ip) * FW_TCP_HASH_PRIME;
    /* Both 16 bit ports packed into one word */
    h = (h ^ (((uint32_t)src_port << 16) | dst_port)) * FW_TCP_HASH_PRIME;
    return h % capacity;
}

/* Time since a timestamp, which may be slightly ahead if the neighbour filter
wrote it */
static inline uint64_t fw_tcp_elapsed(uint64_t now, uint64_t timestamp)
{
    return timestamp > now ? 0 : now - timestamp;
}

/* Filter state holds instance tables with the generic instance table type, but
TCP tables have their own layout */
static inline fw_tcp_table_t *fw_tcp_table(fw_instances_table_t *table)
{
    return (fw_tcp_table_t *)table;
}

/**
 * Copy one side's tracking state, which another filter may be writing.
 *
 * The flags are loaded with acquire, pairing with the release store in
 * fw_tcp_write_side, so the copy holds fields at least as new as the packet
 * the flags describe. Fields may be from a later packet, which is the same as
 * that packet having arrived slightly earlier, as fields the other side checks
 * only move forward or are fixed once a fin is sent.
 *
 * @param side tracking state to read.
 * @param copy set to a copy of the tracking state.
 */
static inline void fw_tcp_read_side(fw_tcp_packet_data_t *side, fw_tcp_packet_data_t *copy)
{
    copy->flags = __atomic_load_n(&side->flags, __ATOMIC_ACQUIRE);
    copy->wscale = __atomic_load_n(&side->wscale, __ATOMIC_RELAXED);
    copy->seq = __atomic_load_n(&side->seq, __ATOMIC_RELAXED);
    copy->ack = __atomic_load_n(&side->ack, __ATOMIC_RELAXED);
    copy->end = __atomic_load_n(&side->end, __ATOMIC_RELAXED);
    copy->max_win = __atomic_load_n(&side->max_win, __ATOMIC_RELAXED);
    copy->granted_end = __atomic_load_n(&side->granted_end, __ATOMIC_RELAXED);
}

/**
 * Write this filter's side of the tracking state. The flags are stored last
 * with release, so a filter which loads them in fw_tcp_read_side also sees the
 * other fields written here.
 *
 * @param side tracking state to write, only ever written by this filter.
 * @param update new tracking state.
 */
static inline void fw_tcp_write_side(fw_tcp_packet_data_t *side, fw_tcp_packet_data_t *update)
{
    __atomic_store_n(&side->wscale, update->wscale, __ATOMIC_RELAXED);
    __atomic_store_n(&side->seq, update->seq, __ATOMIC_RELAXED);
    __atomic_store_n(&side->ack, update->ack, __ATOMIC_RELAXED);
    __atomic_store_n(&side->end, update->end, __ATOMIC_RELAXED);
    __atomic_store_n(&side->max_win, update->max_win, __ATOMIC_RELAXED);
    __atomic_store_n(&side->granted_end, update->granted_end, __ATOMIC_RELAXED);
    __atomic_store_n(&side->flags, update->flags, __ATOMIC_RELEASE);
}

/**
 * Find a valid instance in an instance table.
 *
 * @param table instance table to search.
 * @param capacity capacity of the table.
 * @param src_ip source ip from the table owner's perspective.
 * @param src_port source port from the table owner's perspective.
 * @param dst_ip destination ip from the table owner's perspective.
 * @param dst_port destination port from the table owner's perspective.
 *
 * @return matching instance, or NULL if none exists.
 */
static inline fw_tcp_instance_t *fw_tcp_table_find(fw_instances_table_t *table, uint16_t capacity, uint32_t src_ip,
                                                   uint16_t src_port, uint32_t dst_ip, uint16_t dst_port)
{
    fw_tcp_table_t *tcp_table = fw_tcp_table(table);
    /* The seed is written once when the owner starts, before it creates any
    instances. Reading it early only fails to find an instance that can't exist
    yet. */
    uint32_t seed = __atomic_load_n(&tcp_table->hash_seed, __ATOMIC_RELAXED);
    uint16_t idx = fw_tcp_hash(seed, src_ip, src_port, dst_ip, dst_port, capacity);
    for (uint16_t probes = 0; probes < capacity; probes++) {
        fw_tcp_instance_t *slot = tcp_table->slots + idx;
        /* Acquire pairs with the release in fw_tcp_filter_publish_instance, so
        the connection details below are fully written */
        uint8_t slot_state = __atomic_load_n(&slot->slot_state, __ATOMIC_ACQUIRE);
        if (slot_state == FW_TCP_SLOT_EMPTY) {
            return NULL;
        }

        if (slot_state == FW_TCP_SLOT_VALID && slot->src_ip == src_ip && slot->dst_ip == dst_ip
            && slot->src_port == src_port && slot->dst_port == dst_port) {
            return slot;
        }

        idx = (idx + 1 == capacity) ? 0 : idx + 1;
    }

    return NULL;
}

/**
 * Find the filter action to be applied for a given source and destination ip
 * and port number. Instances are checked first, then filter rules.
 *
 * @param state address of filter state.
 * @param src_ip source ip to match.
 * @param src_port source port to match.
 * @param dst_ip destination ip to match.
 * @param dst_port destination port to match.
 * @param rule_id id of matching rule.
 * @param iface interface of this filter.
 * @param tcp_instance matching instance. Unmodified if no match.
 * @param is_internal whether the matching instance is owned by this filter.
 *
 * @return filter action to be applied.
 */
static inline fw_action_t fw_tcp_filter_find_action(fw_filter_state_t *state, uint32_t src_ip, uint16_t src_port,
                                                    uint32_t dst_ip, uint16_t dst_port, uint16_t *rule_id,
                                                    uint8_t iface, fw_tcp_instance_t **tcp_instance,
                                                    bool *is_internal)
{
    fw_tcp_instance_t *instance = fw_tcp_table_find(state->internal_instances_table, state->instances_capacity,
                                                    src_ip, src_port, dst_ip, dst_port);
    if (instance != NULL) {
        *rule_id = instance->rule_id;
        *tcp_instance = instance;
        *is_internal = true;
        return FILTER_ACT_ESTABLISHED;
    }

    for (size_t i = 0; i < state->num_interfaces; i++) {
        instance = fw_tcp_table_find(state->external_instances_table[i], state->instances_capacity, dst_ip,
                                     dst_port, src_ip, src_port);
        if (instance == NULL) {
            continue;
        }

        /* Return traffic belongs to the interface which first received it. The
        claim is checked again when it is taken, so a stale value only means a
        packet is dropped. */
        uint8_t claimed = __atomic_load_n(&instance->external_iface, __ATOMIC_RELAXED);
        if (claimed == FW_TCP_NO_IFACE || claimed == iface) {
            *rule_id = instance->rule_id;
            *tcp_instance = instance;
            *is_internal = false;
            return FILTER_ACT_ESTABLISHED;
        }
    }

    return fw_filter_match_rule(state, src_ip, src_port, dst_ip, dst_port, rule_id);
}

/* Internal client has sent a syn, external hasn't */
static inline bool fw_tcp_syn_sent(uint8_t internal_flags, uint8_t external_flags)
{
    return internal_flags == FW_TCP_SYN_BIT && !external_flags;
}

/* External client has sent a syn, internal has replied with a syn-ack */
static inline bool fw_tcp_synack_sent(uint8_t internal_flags, uint8_t external_flags)
{
    return internal_flags == (FW_TCP_SYN_BIT | FW_TCP_ACK_BIT) && external_flags == FW_TCP_SYN_BIT;
}

/* The syn handshake has completed and neither client has sent a fin */
static inline bool fw_tcp_established(uint8_t internal_flags, uint8_t external_flags)
{
    return !(internal_flags & FW_TCP_SYN_BIT) && (internal_flags & FW_TCP_ACK_BIT)
        && (external_flags & FW_TCP_ACK_BIT) && !(internal_flags & FW_TCP_FIN_BIT)
        && !(external_flags & FW_TCP_FIN_BIT);
}

/* Both clients have sent a syn-ack, completing a simultaneous open */
static inline bool fw_tcp_simultaneous_established(uint8_t internal_flags, uint8_t external_flags)
{
    return internal_flags == (FW_TCP_SYN_BIT | FW_TCP_ACK_BIT) && external_flags == (FW_TCP_SYN_BIT | FW_TCP_ACK_BIT);
}

/* Internal client has sent a fin and the external client has not */
static inline bool fw_tcp_fin_sent(uint8_t internal_flags, uint8_t external_flags)
{
    return (internal_flags & FW_TCP_FIN_BIT) && !(external_flags & FW_TCP_FIN_BIT);
}

/**
 * Determine the state of a connection from this filter's perspective.
 *
 * @param own tracking state of this filter's side.
 * @param peer tracking state of the other side.
 * @param conn_state set to the connection state.
 *
 * @return error status.
 */
static inline fw_filter_err_t fw_tcp_conn_state(fw_tcp_packet_data_t *own, fw_tcp_packet_data_t *peer,
                                                fw_tcp_conn_state_t *conn_state)
{
    uint8_t own_flags = own->flags;
    uint8_t peer_flags = peer->flags;

    if ((own_flags | peer_flags) & FW_TCP_RST_BIT) {
        *conn_state = TCP_RESET;
    } else if (fw_tcp_established(own_flags, peer_flags) || fw_tcp_established(peer_flags, own_flags)
               || fw_tcp_simultaneous_established(own_flags, peer_flags)) {
        /* Most common case checked first */
        *conn_state = TCP_ESTABLISHED;
    } else if (fw_tcp_syn_sent(own_flags, peer_flags)) {
        *conn_state = TCP_SYN_SENT;
    } else if (fw_tcp_syn_sent(peer_flags, own_flags)) {
        *conn_state = TCP_SYN_SEEN;
    } else if (own_flags == FW_TCP_SYN_BIT && peer_flags == FW_TCP_SYN_BIT) {
        *conn_state = TCP_SYN_BOTH;
    } else if (fw_tcp_synack_sent(own_flags, peer_flags)) {
        *conn_state = TCP_SYNACK_SENT;
    } else if (fw_tcp_synack_sent(peer_flags, own_flags)) {
        *conn_state = TCP_SYNACK_SEEN;
    } else if (fw_tcp_fin_sent(own_flags, peer_flags)) {
        *conn_state = TCP_FIN_SENT;
    } else if (fw_tcp_fin_sent(peer_flags, own_flags)) {
        *conn_state = TCP_FIN_SEEN;
    } else if ((own_flags & FW_TCP_FIN_BIT) && (peer_flags & FW_TCP_FIN_BIT)) {
        /* Both sides have sent a fin, check which have been acknowledged. A
        fin occupies one sequence number, so its ack is one past it. */
        bool own_fin_acked = peer->ack == own->seq + 1;
        bool peer_fin_acked = own->ack == peer->seq + 1;
        if (own_fin_acked && peer_fin_acked) {
            *conn_state = TCP_CLOSED;
        } else if (own_fin_acked) {
            *conn_state = TCP_FINACK_SEEN;
        } else {
            *conn_state = TCP_FINACK_SENT;
        }
    } else {
        return FILTER_ERR_INVALID_INSTANCE_STATE;
    }

    return FILTER_ERR_OKAY;
}

/**
 * Check a packet lies within the sequence and acknowledgement windows of the
 * connection.
 *
 * @param sender tracking state of the side which sent the packet.
 * @param receiver tracking state of the other side.
 * @param pkt packet to check.
 *
 * @return whether the packet is within the windows.
 */
static inline bool fw_tcp_in_window(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                    fw_tcp_packet_t *pkt)
{
    /* Data must start within the window the receiver has advertised */
    if (fw_tcp_seq_after(pkt->seq, receiver->granted_end)) {
        return false;
    }

    /* Data must not end before the oldest data the receiver could still accept */
    if (fw_tcp_seq_before(pkt->end, sender->end - receiver->max_win)) {
        return false;
    }

    if (pkt->ack) {
        /* Data which has not been sent cannot be acknowledged */
        if (fw_tcp_seq_after(pkt->ack_seq, receiver->end)) {
            return false;
        }

        /* Acknowledgements must not be older than a window */
        uint32_t ack_win = MAX(sender->max_win, FW_TCP_MIN_ACK_WINDOW);
        if (fw_tcp_seq_before(pkt->ack_seq, receiver->end - ack_win)) {
            return false;
        }
    }

    return true;
}

/**
 * Check whether a rst is valid. Its sequence number must be the next one the
 * other side expects.
 *
 * @param conn_state state of the connection.
 * @param sender tracking state of the side which sent the rst.
 * @param receiver tracking state of the other side.
 * @param pkt rst packet.
 *
 * @return whether the rst is valid.
 */
static inline bool fw_tcp_rst_valid(fw_tcp_conn_state_t conn_state, fw_tcp_packet_data_t *sender,
                                    fw_tcp_packet_data_t *receiver, fw_tcp_packet_t *pkt)
{
    switch (conn_state) {
    case TCP_NONE:
        return false;
    case TCP_SYN_SENT:
        /* Other side has not sent anything, this side may abort its syn */
        return pkt->seq == sender->end;
    case TCP_SYN_SEEN:
        /* Refusing a connection */
        return pkt->ack && pkt->ack_seq == receiver->end;
    default:
        /* What the other side last acknowledged, or the end of what was sent */
        return pkt->seq == receiver->ack || pkt->seq == sender->end;
    }
}

/**
 * Check for a retransmitted syn or syn-ack. These are permitted until the
 * sender sends anything else.
 *
 * @param sender tracking state of the side which sent the packet.
 * @param pkt packet to check.
 *
 * @return whether the packet repeats the sender's last syn or syn-ack.
 */
static inline bool fw_tcp_handshake_retransmission(fw_tcp_packet_data_t *sender, fw_tcp_packet_t *pkt)
{
    if (!pkt->syn || pkt->fin || pkt->end != sender->end) {
        return false;
    }

    if (!pkt->ack) {
        return sender->flags == FW_TCP_SYN_BIT;
    }

    return sender->flags == (FW_TCP_SYN_BIT | FW_TCP_ACK_BIT) && pkt->ack_seq == sender->ack;
}

/* A syn-ack acknowledging the other side's syn */
static inline bool fw_tcp_synack_valid(fw_tcp_packet_data_t *receiver, fw_tcp_packet_t *pkt)
{
    return pkt->syn && pkt->ack && !pkt->fin && pkt->ack_seq == receiver->end;
}

/* A syn-ack in a simultaneous open, which must repeat the sender's own syn */
static inline bool fw_tcp_simultaneous_synack_valid(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                                    fw_tcp_packet_t *pkt)
{
    return fw_tcp_synack_valid(receiver, pkt) && pkt->end == sender->end;
}

/* The final ack of the three-way handshake */
static inline bool fw_tcp_handshake_ack_valid(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                              fw_tcp_packet_t *pkt)
{
    return !pkt->syn && pkt->ack && pkt->ack_seq == receiver->end && pkt->seq == sender->end;
}

/* Data or an ack on an open connection, which may include a fin */
static inline bool fw_tcp_data_valid(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                     fw_tcp_packet_t *pkt)
{
    return !pkt->syn && pkt->ack && fw_tcp_in_window(sender, receiver, pkt);
}

/**
 * Check a packet from a side which has sent a fin. Only retransmissions and
 * acks are allowed.
 *
 * @param sender tracking state of the side which sent the packet.
 * @param receiver tracking state of the other side.
 * @param pkt packet to check.
 *
 * @return whether the packet is valid.
 */
static inline bool fw_tcp_after_fin_valid(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                          fw_tcp_packet_t *pkt)
{
    if (pkt->syn || !pkt->ack) {
        return false;
    }

    if (pkt->fin) {
        if (pkt->fin_seq != sender->seq) {
            return false;
        }
    } else if (pkt->end != pkt->seq) {
        /* Data must end before the fin */
        if (fw_tcp_seq_after(pkt->end, sender->seq)) {
            return false;
        }
    } else if (fw_tcp_seq_after(pkt->seq, sender->seq + 1)) {
        /* Acks can't come after the fin */
        return false;
    }

    return fw_tcp_in_window(sender, receiver, pkt);
}

/**
 * Check whether a packet, other than a rst or retransmitted syn, is valid in
 * the connection's current state.
 *
 * @param conn_state state of the connection.
 * @param sender tracking state of the side which sent the packet.
 * @param receiver tracking state of the other side.
 * @param pkt packet to check.
 *
 * @return whether the packet is valid.
 */
static inline bool fw_tcp_packet_valid(fw_tcp_conn_state_t conn_state, fw_tcp_packet_data_t *sender,
                                       fw_tcp_packet_data_t *receiver, fw_tcp_packet_t *pkt)
{
    switch (conn_state) {
    case TCP_SYN_SEEN:
        /* A syn-ack, or a syn crossing the other side's syn (simultaneous open) */
        return fw_tcp_synack_valid(receiver, pkt) || fw_tcp_new_syn(pkt);
    case TCP_SYN_BOTH:
        return fw_tcp_simultaneous_synack_valid(sender, receiver, pkt);
    case TCP_SYNACK_SEEN:
        return fw_tcp_handshake_ack_valid(sender, receiver, pkt)
            || fw_tcp_simultaneous_synack_valid(sender, receiver, pkt);
    case TCP_ESTABLISHED:
    case TCP_FIN_SEEN:
        /* The other side closing doesn't stop this side sending data and its fin */
        return fw_tcp_data_valid(sender, receiver, pkt);
    case TCP_FIN_SENT:
    case TCP_FINACK_SENT:
    case TCP_FINACK_SEEN:
    case TCP_CLOSED:
        return fw_tcp_after_fin_valid(sender, receiver, pkt);
    default:
        /* This side is waiting for a reply, or the connection was reset. Only
        retransmitted syns and syn-acks are allowed, which are checked first. */
        return false;
    }
}

/**
 * Update the sender's tracking state for a permitted packet. Once a fin has
 * been sent, its sequence number is kept.
 *
 * @param sender copy of the tracking state of the side which sent the packet.
 * @param receiver tracking state of the other side, only read.
 * @param pkt permitted packet.
 */
static inline void fw_tcp_record_packet(fw_tcp_packet_data_t *sender, fw_tcp_packet_data_t *receiver,
                                        fw_tcp_packet_t *pkt)
{
    bool first_ack = pkt->ack && !(sender->flags & FW_TCP_ACK_BIT);

    /* Window is only scaled if both sides sent the option, and never for syns */
    uint32_t win = pkt->window;
    if (pkt->syn) {
        sender->wscale = pkt->wscale;
        sender->end = pkt->end;
    } else {
        if (sender->wscale != FW_TCP_NO_WSCALE && receiver->wscale != FW_TCP_NO_WSCALE) {
            win <<= sender->wscale;
        }
        if (fw_tcp_seq_after(pkt->end, sender->end)) {
            sender->end = pkt->end;
        }
    }

    if (win > sender->max_win) {
        sender->max_win = win;
    }

    if (pkt->ack && (first_ack || fw_tcp_seq_after(pkt->ack_seq + win, sender->granted_end))) {
        sender->granted_end = pkt->ack_seq + win;
    }

    /* Retransmitted packets may have older acknowledgement numbers */
    if (pkt->ack && (first_ack || fw_tcp_seq_after(pkt->ack_seq, sender->ack))) {
        sender->ack = pkt->ack_seq;
    }

    if (sender->flags & FW_TCP_FIN_BIT) {
        sender->flags = fw_tcp_flags_to_bits(false, pkt->ack, true);
    } else {
        sender->flags = fw_tcp_flags_to_bits(pkt->syn, pkt->ack, pkt->fin);
        sender->seq = pkt->fin ? pkt->fin_seq : pkt->seq;
    }
}

/**
 * Reserve a slot for a new instance. Other filters can't see it until it is
 * published with fw_tcp_filter_publish_instance.
 *
 * @param state address of filter state.
 * @param src_ip source ip of instance traffic.
 * @param src_port source port of instance traffic.
 * @param dst_ip destination ip of instance traffic.
 * @param dst_port destination port of instance traffic.
 * @param rule_id id of connect rule.
 * @param now current time in ns.
 * @param return_instance reserved instance.
 *
 * @return error status.
 */
static inline fw_filter_err_t fw_tcp_filter_add_instance(fw_filter_state_t *state, uint32_t src_ip,
                                                         uint16_t src_port, uint32_t dst_ip, uint16_t dst_port,
                                                         uint16_t rule_id, uint64_t now,
                                                         fw_tcp_instance_t **return_instance)
{
    uint16_t capacity = state->instances_capacity;
    fw_tcp_table_t *table = fw_tcp_table(state->internal_instances_table);
    uint16_t idx = fw_tcp_hash(table->hash_seed, src_ip, src_port, dst_ip, dst_port, capacity);

    /* Use the first empty slot along the probe sequence, or a deleted slot no
    neighbour filter can still be using. slot_state is only written by this
    filter, so needs no atomic load here. */
    fw_tcp_instance_t *free_slot = NULL;
    for (uint16_t probes = 0; probes < capacity && free_slot == NULL; probes++) {
        fw_tcp_instance_t *slot = table->slots + idx;
        if (slot->slot_state == FW_TCP_SLOT_EMPTY
            || (slot->slot_state == FW_TCP_SLOT_DELETED
                && fw_tcp_elapsed(now, __atomic_load_n(&slot->timestamp, __ATOMIC_RELAXED))
                       >= FW_TCP_REUSE_GRACE_NS)) {
            free_slot = slot;
        }
        idx = (idx + 1 == capacity) ? 0 : idx + 1;
    }

    if (free_slot == NULL) {
        return FILTER_ERR_FULL;
    }

    /* Neighbour filters don't read these until the slot is published */
    free_slot->src_ip = src_ip;
    free_slot->src_port = src_port;
    free_slot->dst_ip = dst_ip;
    free_slot->dst_port = dst_port;
    free_slot->rule_id = rule_id;
    free_slot->external_iface = FW_TCP_NO_IFACE;
    free_slot->internal = (fw_tcp_packet_data_t) { .wscale = FW_TCP_NO_WSCALE };
    free_slot->external = (fw_tcp_packet_data_t) { .wscale = FW_TCP_NO_WSCALE };
    free_slot->timestamp = now;
    *return_instance = free_slot;
    return FILTER_ERR_OKAY;
}

/* Make a reserved instance visible to other filters. Release pairs with the
acquire in fw_tcp_table_find, so a filter which finds the instance also sees
everything written to it before this. */
static inline void fw_tcp_filter_publish_instance(fw_filter_state_t *state, fw_tcp_instance_t *instance)
{
    __atomic_store_n(&instance->slot_state, FW_TCP_SLOT_VALID, __ATOMIC_RELEASE);
    fw_tcp_table(state->internal_instances_table)->size++;
}

/**
 * Remove an instance owned by this filter. The slot isn't reused until
 * FW_TCP_REUSE_GRACE_NS has passed. A neighbour filter part way through a
 * packet may still forward it, the same as if it had arrived just before the
 * removal.
 *
 * @param state address of filter state.
 * @param instance instance to remove.
 * @param now current time in ns.
 */
static inline void fw_tcp_filter_remove_instance(fw_filter_state_t *state, fw_tcp_instance_t *instance,
                                                 uint64_t now)
{
    __atomic_store_n(&instance->timestamp, now, __ATOMIC_RELAXED);
    __atomic_store_n(&instance->slot_state, FW_TCP_SLOT_DELETED, __ATOMIC_RELEASE);
    fw_tcp_table(state->internal_instances_table)->size--;
}

/**
 * Remove an instance owned by this filter which has timed out, unless a
 * neighbour filter permits a packet for it meanwhile.
 *
 * The neighbour stores the timestamp then loads slot_state, in
 * fw_tcp_filter_touch_instance. This stores slot_state then loads the
 * timestamp. All four accesses are sequentially consistent, so at least one
 * side sees the other's store: either the new timestamp is seen here and the
 * instance is kept, or the neighbour sees the instance deleted and drops its
 * packet. With weaker orderings both could miss the other's store, removing a
 * connection that just forwarded a packet.
 *
 * The neighbour's timestamp always differs from the one checked, as its clock
 * is at most one tick behind and an instance is idle for at least
 * TCP_MIN_TIMEOUT_NS before it times out.
 *
 * @param state address of filter state.
 * @param instance instance to remove.
 * @param timestamp timestamp that was checked.
 * @param now current time in ns.
 *
 * @return whether the instance was removed.
 */
static inline bool fw_tcp_filter_expire_instance(fw_filter_state_t *state, fw_tcp_instance_t *instance,
                                                 uint64_t timestamp, uint64_t now)
{
    __atomic_store_n(&instance->slot_state, FW_TCP_SLOT_DELETED, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&instance->timestamp, __ATOMIC_SEQ_CST) != timestamp) {
        /* A packet was permitted after the timeout was checked. Release so a
        filter which finds the instance again sees its details, as when it was
        first published. */
        __atomic_store_n(&instance->slot_state, FW_TCP_SLOT_VALID, __ATOMIC_RELEASE);
        return false;
    }

    /* Start of the grace period before the slot can be reused */
    __atomic_store_n(&instance->timestamp, now, __ATOMIC_RELAXED);
    fw_tcp_table(state->internal_instances_table)->size--;
    return true;
}

/**
 * Record that a packet was permitted, resetting the instance's timeout. A
 * neighbour filter then checks the owner hasn't removed the instance since it
 * was found, see fw_tcp_filter_expire_instance.
 *
 * @param instance instance the packet belongs to.
 * @param is_internal whether the instance is owned by this filter.
 * @param now current time in ns.
 *
 * @return whether the packet may be forwarded.
 */
static inline bool fw_tcp_filter_touch_instance(fw_tcp_instance_t *instance, bool is_internal, uint64_t now)
{
    if (is_internal) {
        /* The owner can't race with itself removing the instance */
        __atomic_store_n(&instance->timestamp, now, __ATOMIC_RELAXED);
        return true;
    }

    __atomic_store_n(&instance->timestamp, now, __ATOMIC_SEQ_CST);
    return __atomic_load_n(&instance->slot_state, __ATOMIC_SEQ_CST) == FW_TCP_SLOT_VALID;
}

/**
 * Turn deleted slots followed by an empty slot back into empty slots, to keep
 * lookups short. Lookups stop at an empty slot, so a deleted slot can only be
 * emptied once the slot after it is empty.
 *
 * @param state address of filter state.
 * @param now current time in ns.
 */
static inline void fw_tcp_filter_clear_deleted(fw_filter_state_t *state, uint64_t now)
{
    uint16_t capacity = state->instances_capacity;
    fw_tcp_instance_t *slots = fw_tcp_table(state->internal_instances_table)->slots;

    /* Go backwards so a run of deleted slots is emptied in one pass, and twice
    around to handle runs which wrap past the end of the table */
    for (uint32_t step = 0; step < 2 * (uint32_t)capacity; step++) {
        uint16_t idx = capacity - 1 - (step % capacity);
        uint16_t next = (idx + 1 == capacity) ? 0 : idx + 1;
        if (slots[idx].slot_state == FW_TCP_SLOT_DELETED && slots[next].slot_state == FW_TCP_SLOT_EMPTY
            && fw_tcp_elapsed(now, __atomic_load_n(&slots[idx].timestamp, __ATOMIC_RELAXED))
                   >= FW_TCP_REUSE_GRACE_NS) {
            /* Nothing is published with an empty slot, so relaxed is enough */
            __atomic_store_n(&slots[idx].slot_state, FW_TCP_SLOT_EMPTY, __ATOMIC_RELAXED);
        }
    }
}

/**
 * Claim an instance for this filter's interface, so that only one neighbour
 * filter writes the external side. Only the claim itself is shared, nothing
 * is published with it, so relaxed ordering is enough.
 *
 * This is the only read-modify-write atomic in the TCP filter. sDDF builds with
 * -mno-outline-atomics on AArch64, so it is compiled inline rather than as a
 * call into a runtime library.
 *
 * @param instance instance owned by another filter.
 * @param iface interface of this filter.
 *
 * @return whether this filter holds the claim.
 */
static inline bool fw_tcp_filter_claim_instance(fw_tcp_instance_t *instance, uint8_t iface)
{
    uint8_t expected = FW_TCP_NO_IFACE;
    if (__atomic_compare_exchange_n(&instance->external_iface, &expected, iface, false, __ATOMIC_RELAXED,
                                    __ATOMIC_RELAXED)) {
        return true;
    }

    return expected == iface;
}
