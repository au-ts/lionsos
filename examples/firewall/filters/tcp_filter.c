/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stdint.h>
#include <os/sddf.h>
#include <sddf/util/util.h>
#include <sddf/util/printf.h>
#include <sddf/network/queue.h>
#include <sddf/network/config.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <lions/firewall/checksum.h>
#include <lions/firewall/config.h>
#include <lions/firewall/common.h>
#include <lions/firewall/filter.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/tcp.h>
#include <lions/firewall/queue.h>
#include <lions/firewall/tcp_filter.h>

__attribute__((__section__(".fw_filter_config"))) fw_filter_config_t filter_config;
__attribute__((__section__(".net_client_config"))) net_client_config_t net_config;
__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;

/* Queues for receiving and transmitting packets */
net_queue_handle_t rx_queue;
net_queue_handle_t tx_queue;
fw_queue_t router_queue;

/* Holds filtering rules and state */
fw_filter_state_t filter_state;

/* Interval between ticks, upon which timed out instances are removed */
#define TCP_TICK_NS (10 * NS_IN_S)

/* Time without traffic before an instance is removed, for each connection
state. Handshakes time out much sooner than established connections, so failed
or spoofed connections don't fill the table. */
/* Syn sent, no reply yet. Long enough for a client to retry its syn several times */
#define TCP_SYN_TIMEOUT_NS (120 * NS_IN_S)
/* Syn-ack sent, waiting for the final ack of the handshake */
#define TCP_SYNACK_TIMEOUT_NS (30 * NS_IN_S)
/* Handshake complete, idle connections are kept for a day */
#define TCP_ESTABLISHED_TIMEOUT_NS (24 * 60 * 60 * NS_IN_S)
/* One side has closed, the other may keep sending for a while */
#define TCP_CLOSING_TIMEOUT_NS (15 * 60 * NS_IN_S)
/* Both sides have sent a fin, waiting for the last acks */
#define TCP_FIN_WAIT_TIMEOUT_NS (45 * NS_IN_S)
/* Closed or reset, kept for a while to let late retransmissions through */
#define TCP_CLOSED_TIMEOUT_NS (90 * NS_IN_S)

/* Once the instance table is more than this full, timeouts shrink linearly so
that idle connections make room for new ones */
#define TCP_SHRINK_START_PERCENT 60
/* Timeouts are divided by this when the table is full */
#define TCP_FULL_TABLE_DIVISOR 3

/* Shortest timeout. A neighbour filter's clock may be up to one tick behind, so
this must be more than one tick for fw_tcp_filter_expire_instance to tell a new
timestamp from the one it checked. Three ticks leaves a margin. */
#define TCP_MIN_TIMEOUT_NS (3 * TCP_TICK_NS)

/* Multiplier used to mix the hash seed, 2^64 divided by the golden ratio. Every
input bit then affects the top 32 bits, which become the seed. */
#define TCP_SEED_MULTIPLIER 0x9E3779B97F4A7C15ull
/* Shift placing the interface in the top byte of the seed input */
#define TCP_SEED_IFACE_SHIFT 56

/* Current time in ns, updated each tick */
static uint64_t now_ns = 0;

static uint64_t state_timeout(fw_tcp_conn_state_t conn_state)
{
    switch (conn_state) {
    case TCP_SYN_SENT:
    case TCP_SYN_SEEN:
    case TCP_SYN_BOTH:
        return TCP_SYN_TIMEOUT_NS;
    case TCP_SYNACK_SENT:
    case TCP_SYNACK_SEEN:
        return TCP_SYNACK_TIMEOUT_NS;
    case TCP_ESTABLISHED:
        return TCP_ESTABLISHED_TIMEOUT_NS;
    case TCP_FIN_SENT:
    case TCP_FIN_SEEN:
        return TCP_CLOSING_TIMEOUT_NS;
    case TCP_FINACK_SENT:
    case TCP_FINACK_SEEN:
        return TCP_FIN_WAIT_TIMEOUT_NS;
    default:
        return TCP_CLOSED_TIMEOUT_NS;
    }
}

static void log_instance(const char *msg, fw_tcp_instance_t *instance)
{
    LOG_FIREWALL("TCP FILTER", "on interface %u %s for rule %u: (ip %s, port %u) -> (ip %s, port %u)\n",
                 filter_config.interface, msg, instance->rule_id, ipaddr_to_string(instance->src_ip, ip_addr_buf0),
                 htons(instance->src_port), ipaddr_to_string(instance->dst_ip, ip_addr_buf1),
                 htons(instance->dst_port));
}

/**
 * Shorten a timeout as the instance table fills. Below
 * TCP_SHRINK_START_PERCENT full the timeout is unchanged. Above it the timeout
 * shrinks linearly, reaching 1/TCP_FULL_TABLE_DIVISOR of its length when the
 * table is full.
 *
 * @param timeout_ns normal timeout for the connection's state.
 * @param num_instances number of instances in the table.
 *
 * @return timeout to use.
 */
static uint64_t adaptive_timeout(uint64_t timeout_ns, uint16_t num_instances)
{
    uint32_t capacity = filter_state.instances_capacity;
    uint32_t start = capacity * TCP_SHRINK_START_PERCENT / 100;
    if (num_instances <= start) {
        return timeout_ns;
    }

    uint64_t max_reduction = timeout_ns - timeout_ns / TCP_FULL_TABLE_DIVISOR;
    return timeout_ns - max_reduction * (num_instances - start) / (capacity - start);
}

/* Timeout of an instance, from its connection state and how full the table is */
static uint64_t instance_timeout(fw_tcp_instance_t *instance, uint16_t num_instances)
{
    fw_tcp_packet_data_t own;
    fw_tcp_packet_data_t peer;
    fw_tcp_read_side(&instance->internal, &own);
    fw_tcp_read_side(&instance->external, &peer);

    fw_tcp_conn_state_t conn_state = TCP_NONE;
    if (fw_tcp_conn_state(&own, &peer, &conn_state) != FILTER_ERR_OKAY) {
        /* Instances in an invalid state are removed as if closed */
        conn_state = TCP_CLOSED;
    }

    uint64_t timeout_ns = adaptive_timeout(state_timeout(conn_state), num_instances);
    return MAX(timeout_ns, TCP_MIN_TIMEOUT_NS);
}

/* Remove instances created by this filter which have not seen traffic within
their timeout. The whole table is scanned, stopping once every valid instance
has been checked. */
static void remove_timed_out_instances(void)
{
    fw_tcp_table_t *table = fw_tcp_table(filter_state.internal_instances_table);
    uint16_t num_instances = table->size;
    uint16_t unchecked = num_instances;
    for (uint16_t i = 0; i < filter_state.instances_capacity && unchecked > 0; i++) {
        fw_tcp_instance_t *instance = table->slots + i;
        if (instance->slot_state != FW_TCP_SLOT_VALID) {
            continue;
        }
        unchecked--;

        uint64_t timestamp = __atomic_load_n(&instance->timestamp, __ATOMIC_RELAXED);
        if (fw_tcp_elapsed(now_ns, timestamp) < instance_timeout(instance, num_instances)) {
            continue;
        }

        if (fw_tcp_filter_expire_instance(&filter_state, instance, timestamp, now_ns)) {
            log_instance("removing timed out connection", instance);
        }
    }

    fw_tcp_filter_clear_deleted(&filter_state, now_ns);
}

/* Remove instances created by a rule. The table has no index by rule, so it is
scanned, which is acceptable as rules are rarely removed. */
static void remove_rule_instances(uint16_t rule_id)
{
    fw_tcp_table_t *table = fw_tcp_table(filter_state.internal_instances_table);
    uint16_t unchecked = table->size;
    for (uint16_t i = 0; i < filter_state.instances_capacity && unchecked > 0; i++) {
        fw_tcp_instance_t *instance = table->slots + i;
        if (instance->slot_state != FW_TCP_SLOT_VALID) {
            continue;
        }
        unchecked--;

        if (instance->rule_id == rule_id) {
            fw_tcp_filter_remove_instance(&filter_state, instance, now_ns);
        }
    }
}

/* Remove a rule and the connections it created. The generic
fw_filter_remove_rule can't be used, as it expects the generic instance table. */
static fw_filter_err_t remove_rule(uint16_t rule_id)
{
    fw_action_t action;
    fw_filter_err_t err = fw_filter_remove_rule_entry(&filter_state, rule_id, &action);
    if (err == FILTER_ERR_OKAY && action == FILTER_ACT_CONNECT) {
        remove_rule_instances(rule_id);
    }

    return err;
}

/* Change the default action, removing the connections it created if it was
connect */
static void update_default_action(fw_action_t action)
{
    fw_action_t old_action = fw_filter_set_default_action(&filter_state, action);
    if (old_action == FILTER_ACT_CONNECT && action != FILTER_ACT_CONNECT) {
        remove_rule_instances(DEFAULT_ACTION_RULE_ID);
    }
}

/* Check a received packet isn't a fragment, as fragments are not reassembled, and
is long enough for its IP and TCP headers */
static bool packet_well_formed(net_buff_desc_t *buffer, ipv4_hdr_t *ip_hdr)
{
    if (buffer->len < IPV4_HDR_OFFSET + IPV4_HDR_LEN_MIN) {
        return false;
    }

    if (ip_hdr->more_frag || ip_hdr->frag_offset1 || ip_hdr->frag_offset2) {
        return false;
    }

    uint16_t total_len = htons(ip_hdr->tot_len);
    if (ipv4_header_length(ip_hdr) < IPV4_HDR_LEN_MIN || total_len < ipv4_header_length(ip_hdr) + sizeof(tcp_hdr_t)) {
        return false;
    }

    return buffer->len >= IPV4_HDR_OFFSET + total_len;
}

/**
 * Find the window scale option in a syn's TCP options. Each option starts with
 * a kind byte. End and no-op are a single byte, every other option is followed
 * by a length byte covering the whole option.
 *
 * @param opt start of the options.
 * @param opt_end end of the TCP header.
 *
 * @return window scale, capped at FW_TCP_MAX_WSCALE, or FW_TCP_NO_WSCALE if the
 * option is absent or the options are malformed.
 */
static uint8_t parse_window_scale(uint8_t *opt, uint8_t *opt_end)
{
    while (opt < opt_end) {
        uint8_t kind = opt[0];
        if (kind == TCP_OPT_END) {
            break;
        }

        if (kind == TCP_OPT_NOP) {
            opt++;
            continue;
        }

        /* Stop if the length byte is missing, too small or runs past the header */
        if (opt + 1 >= opt_end) {
            break;
        }
        uint8_t len = opt[1];
        if (len < TCP_OPT_MIN_LEN || len > opt_end - opt) {
            break;
        }

        if (kind == TCP_OPT_WSCALE && len == TCP_OPT_WSCALE_LEN) {
            /* The shift follows the kind and length bytes */
            uint8_t shift = opt[TCP_OPT_MIN_LEN];
            return MIN(shift, FW_TCP_MAX_WSCALE);
        }

        opt += len;
    }

    return FW_TCP_NO_WSCALE;
}

/* Extract the details of a TCP packet needed for tracking. Returns false if the
header lengths are invalid. */
static bool parse_packet(ipv4_hdr_t *ip_hdr, tcp_hdr_t *tcp_hdr, fw_tcp_packet_t *pkt)
{
    uint16_t tcp_hdr_len = TCP_DOFF_UNIT * tcp_hdr->doff;
    uint16_t headers_len = ipv4_header_length(ip_hdr) + tcp_hdr_len;
    uint16_t total_len = htons(ip_hdr->tot_len);
    if (tcp_hdr_len < sizeof(tcp_hdr_t) || headers_len > total_len) {
        return false;
    }
    uint32_t payload_len = total_len - headers_len;

    pkt->syn = tcp_hdr->syn;
    pkt->ack = tcp_hdr->ack;
    pkt->fin = tcp_hdr->fin;
    pkt->rst = tcp_hdr->rst;
    pkt->seq = htonl(tcp_hdr->seq);
    pkt->ack_seq = pkt->ack ? htonl(tcp_hdr->ack_seq) : 0;
    pkt->fin_seq = pkt->seq + payload_len;
    pkt->end = pkt->seq + payload_len + pkt->syn + pkt->fin;
    pkt->window = htons(tcp_hdr->window);
    pkt->wscale = FW_TCP_NO_WSCALE;

    /* The window scale option is only valid in syns */
    if (pkt->syn) {
        uint8_t *opt = (uint8_t *)tcp_hdr + sizeof(tcp_hdr_t);
        uint8_t *opt_end = (uint8_t *)tcp_hdr + tcp_hdr_len;
        pkt->wscale = parse_window_scale(opt, opt_end);
    }

    return true;
}

static void log_invalid_packet(fw_tcp_conn_state_t conn_state, fw_tcp_packet_t *pkt)
{
    LOG_FIREWALL("TCP FILTER", "on interface %u packet invalid in state %u: flags %c%c%c%c seq %u ack %u\n",
                 filter_config.interface, conn_state, pkt->syn ? 'S' : '-', pkt->ack ? 'A' : '-',
                 pkt->fin ? 'F' : '-', pkt->rst ? 'R' : '-', pkt->seq, pkt->ack_seq);
}

/* Create an instance for a syn matching a connect rule of this filter */
static bool start_connection(ipv4_hdr_t *ip_hdr, tcp_hdr_t *tcp_hdr, uint16_t rule_id, fw_tcp_packet_t *pkt)
{
    /* Only a syn may start a connection */
    if (!fw_tcp_new_syn(pkt)) {
        log_invalid_packet(TCP_NONE, pkt);
        return false;
    }

    fw_tcp_instance_t *instance = NULL;
    fw_filter_err_t err = fw_tcp_filter_add_instance(&filter_state, ip_hdr->src_ip, tcp_hdr->src_port,
                                                     ip_hdr->dst_ip, tcp_hdr->dst_port, rule_id, now_ns, &instance);
    if (err != FILTER_ERR_OKAY) {
        LOG_FIREWALL_ERR("TCP FILTER", "on interface %u could not establish connection for rule %u: (ip %s, "
                         "port %u) -> (ip %s, port %u): %s\n", filter_config.interface, rule_id,
                         ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0), htons(tcp_hdr->src_port),
                         ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf1), htons(tcp_hdr->dst_port),
                         fw_filter_err_str[err]);
        return false;
    }

    /* Not yet published, so nothing else can be reading it */
    fw_tcp_record_packet(&instance->internal, &instance->external, pkt);
    fw_tcp_filter_publish_instance(&filter_state, instance);
    log_instance("establishing connection", instance);
    return true;
}

/**
 * Track a packet matching a connect rule or an existing instance.
 *
 * @param ip_hdr IP header of the packet.
 * @param tcp_hdr TCP header of the packet.
 * @param rule_id id of the matching rule or instance.
 * @param instance matching instance, or NULL if the packet matched a connect
 * rule of this filter.
 * @param is_internal whether the instance is owned by this filter.
 *
 * @return whether the packet should be forwarded.
 */
static bool track_packet(ipv4_hdr_t *ip_hdr, tcp_hdr_t *tcp_hdr, uint16_t rule_id, fw_tcp_instance_t *instance,
                         bool is_internal)
{
    fw_tcp_packet_t pkt;
    if (!parse_packet(ip_hdr, tcp_hdr, &pkt)) {
        LOG_FIREWALL("TCP FILTER", "on interface %u dropping packet with invalid header length\n",
                     filter_config.interface);
        return false;
    }

    if (instance == NULL) {
        return start_connection(ip_hdr, tcp_hdr, rule_id, &pkt);
    }

    /* The side whose packets this filter receives, and the other side */
    fw_tcp_packet_data_t *own_side = is_internal ? &instance->internal : &instance->external;
    fw_tcp_packet_data_t *peer_side = is_internal ? &instance->external : &instance->internal;
    fw_tcp_packet_data_t own;
    fw_tcp_packet_data_t peer;
    fw_tcp_read_side(own_side, &own);
    fw_tcp_read_side(peer_side, &peer);

    fw_tcp_conn_state_t conn_state = TCP_NONE;
    fw_filter_err_t err = fw_tcp_conn_state(&own, &peer, &conn_state);
    if (err != FILTER_ERR_OKAY) {
        LOG_FIREWALL_ERR("TCP FILTER", "on interface %u could not extract connection state: %s\n",
                         filter_config.interface, fw_filter_err_str[err]);
        return false;
    }

    bool permitted = false;
    bool retransmission = false;
    if (pkt.rst) {
        permitted = fw_tcp_rst_valid(conn_state, &own, &peer, &pkt);
    } else if (fw_tcp_handshake_retransmission(&own, &pkt)) {
        permitted = true;
        retransmission = true;
    } else if (is_internal && (conn_state == TCP_CLOSED || conn_state == TCP_RESET) && fw_tcp_new_syn(&pkt)) {
        /* A new connection from the same side can reuse a finished one's ports */
        log_instance("replacing finished connection", instance);
        fw_tcp_filter_remove_instance(&filter_state, instance, now_ns);
        return start_connection(ip_hdr, tcp_hdr, rule_id, &pkt);
    } else {
        permitted = fw_tcp_packet_valid(conn_state, &own, &peer, &pkt);
    }

    if (!permitted) {
        log_invalid_packet(conn_state, &pkt);
        return false;
    }

    /* The neighbour filter which first accepts return traffic claims the
    instance, so return traffic on any other interface is dropped */
    if (!is_internal && !fw_tcp_filter_claim_instance(instance, filter_config.interface)) {
        return false;
    }

    if (!fw_tcp_filter_touch_instance(instance, is_internal, now_ns)) {
        LOG_FIREWALL("TCP FILTER", "on interface %u connection was removed by its owner during the packet\n",
                     filter_config.interface);
        return false;
    }

    /* Retransmitted syns and syn-acks don't change the tracking state */
    if (retransmission) {
        return true;
    }

    if (pkt.rst) {
        own.flags |= FW_TCP_RST_BIT;
    } else {
        fw_tcp_record_packet(&own, &peer, &pkt);
    }
    fw_tcp_write_side(own_side, &own);
    return true;
}

static void filter(void)
{
    bool transmitted = false;
    bool returned = false;
    bool reprocess = true;
    while (reprocess) {
        while (!net_queue_empty_active(&rx_queue)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_active(&rx_queue, &buffer);
            assert(!err);

            uintptr_t pkt_vaddr = (uintptr_t)(net_config.rx_data.vaddr + buffer.io_or_offset);
            ipv4_hdr_t *ip_hdr = (ipv4_hdr_t *)(pkt_vaddr + IPV4_HDR_OFFSET);

            if (!packet_well_formed(&buffer, ip_hdr)) {
                err = net_enqueue_free(&rx_queue, buffer);
                assert(!err);
                returned = true;
                LOG_FIREWALL("TCP FILTER", "on interface %u dropping fragment or truncated packet\n",
                             filter_config.interface);
                continue;
            }

            tcp_hdr_t *tcp_hdr = (tcp_hdr_t *)(pkt_vaddr + transport_layer_offset(ip_hdr));

            uint16_t rule_id = 0;
            fw_tcp_instance_t *instance = NULL;
            bool is_internal = false;
            fw_action_t action = fw_tcp_filter_find_action(&filter_state, ip_hdr->src_ip, tcp_hdr->src_port,
                                                           ip_hdr->dst_ip, tcp_hdr->dst_port, &rule_id,
                                                           filter_config.interface, &instance, &is_internal);

            bool forward_packet = false;
            switch (action) {
            case FILTER_ACT_ALLOW:
                forward_packet = true;
                break;
            case FILTER_ACT_CONNECT:
            case FILTER_ACT_ESTABLISHED:
                forward_packet = track_packet(ip_hdr, tcp_hdr, rule_id, instance, is_internal);
                break;
            default:
                break;
            }

            if (forward_packet) {
                /* Reset the checksum as it's recalculated in hardware */
#ifdef NETWORK_HW_HAS_CHECKSUM
                tcp_hdr->check = 0;
#endif
                err = fw_enqueue(&router_queue, &buffer);
                assert(!err);
                transmitted = true;

                if (action == FILTER_ACT_ALLOW || action == FILTER_ACT_CONNECT) {
                    LOG_FIREWALL("TCP FILTER", "on interface %u transmitting via rule %u: (ip %s, port %u) -> (ip %s, "
                                 "port %u)\n", filter_config.interface, rule_id, ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0),
                                 htons(tcp_hdr->src_port), ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf1), htons(tcp_hdr->dst_port));
                } else {
                    LOG_FIREWALL("TCP FILTER", "on interface %u transmitting tracked connection of rule %u: (ip %s, "
                                 "port %u) -> (ip %s, port %u)\n", filter_config.interface, rule_id, ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0),
                                 htons(tcp_hdr->src_port), ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf1), htons(tcp_hdr->dst_port));
                }
            } else {
                /* Return the buffer to the rx virtualiser */
                err = net_enqueue_free(&rx_queue, buffer);
                assert(!err);
                returned = true;

                LOG_FIREWALL("TCP FILTER", "on interface %u dropping via rule %u: (ip %s, port %u) -> (ip %s, port %u)\n",
                             filter_config.interface, rule_id, ipaddr_to_string(ip_hdr->src_ip, ip_addr_buf0),
                             htons(tcp_hdr->src_port), ipaddr_to_string(ip_hdr->dst_ip, ip_addr_buf1), htons(tcp_hdr->dst_port));
            }
        }

        net_request_signal_active(&rx_queue);
        reprocess = false;

        if (!net_queue_empty_active(&rx_queue)) {
            net_cancel_signal_active(&rx_queue);
            reprocess = true;
        }
    }

    if (returned) {
        microkit_deferred_notify(net_config.rx.id);
    }

    if (transmitted) {
        microkit_notify(filter_config.router.ch);
    }
}

microkit_msginfo protected(microkit_channel ch, microkit_msginfo msginfo)
{
    switch (microkit_msginfo_get_label(msginfo)) {
    case FILTER_SET_DEFAULT_ACTION: {
        fw_action_t action = microkit_mr_get(FILTER_SET_DEFAULT_ARG_ACTION);

        LOG_FIREWALL("TCP FILTER", "on interface %u changing default action from %u to %u\n",
                     filter_config.interface, filter_state.rule_table->rules[DEFAULT_ACTION_IDX].action, action);

        update_default_action(action);

        microkit_mr_set(FILTER_RET_ERR, FILTER_ERR_OKAY);
        return microkit_msginfo_new(0, 1);
    }
    case FILTER_ADD_RULE: {
        fw_action_t action = microkit_mr_get(FILTER_ADD_ARG_ACTION);
        uint32_t src_ip = microkit_mr_get(FILTER_ADD_ARG_SRC_IP);
        uint16_t src_port = microkit_mr_get(FILTER_ADD_ARG_SRC_PORT);
        uint32_t dst_ip = microkit_mr_get(FILTER_ADD_ARG_DST_IP);
        uint16_t dst_port = microkit_mr_get(FILTER_ADD_ARG_DST_PORT);
        uint8_t src_subnet = microkit_mr_get(FILTER_ADD_ARG_SRC_SUBNET);
        uint8_t dst_subnet = microkit_mr_get(FILTER_ADD_ARG_DST_SUBNET);
        bool src_port_any = microkit_mr_get(FILTER_ADD_ARG_SRC_ANY_PORT);
        bool dst_port_any = microkit_mr_get(FILTER_ADD_ARG_DST_ANY_PORT);

        /* TCP filter does not support this action */
        if (action == 0 || action > FW_FILTER_NUM_ACTIONS || !filter_config.webserver.actions[action - 1]) {
            microkit_mr_set(FILTER_RET_ERR, FILTER_ERR_UNSUPPORTED_ACTION);
            return microkit_msginfo_new(0, 1);
        }

        uint16_t rule_id = 0;
        fw_filter_err_t err = fw_filter_add_rule(&filter_state, src_ip, src_port, dst_ip, dst_port, src_subnet,
                                                 dst_subnet, src_port_any, dst_port_any, action, &rule_id);

        LOG_FIREWALL("TCP FILTER", "on interface %u create rule %u: (ip %s, mask %u, port %u, any_port %u) - (%s) -> "
                     "(ip %s, mask %u, port %u, any_port %u): %s\n", filter_config.interface, rule_id,
                     ipaddr_to_string(src_ip, ip_addr_buf0), src_subnet, htons(src_port), src_port_any, fw_filter_action_str[action],
                     ipaddr_to_string(dst_ip, ip_addr_buf1), dst_subnet, htons(dst_port), dst_port_any, fw_filter_err_str[err]);

        microkit_mr_set(FILTER_RET_ERR, err);
        microkit_mr_set(FILTER_RET_RULE_ID, rule_id);
        return microkit_msginfo_new(0, 2);
    }
    case FILTER_DEL_RULE: {
        uint16_t rule_id = microkit_mr_get(FILTER_DELETE_ARG_RULE_ID);
        fw_filter_err_t err = remove_rule(rule_id);

        LOG_FIREWALL("TCP FILTER", "on interface %u remove rule id %u: %s\n", filter_config.interface, rule_id,
                     fw_filter_err_str[err]);

        microkit_mr_set(FILTER_RET_ERR, err);
        return microkit_msginfo_new(0, 1);
    }
    default:
        LOG_FIREWALL_ERR("TCP FILTER", "on interface %u, unknown request %lu on channel %u\n", filter_config.interface,
                         microkit_msginfo_get_label(msginfo), ch);
        break;
    }

    return microkit_msginfo_new(0, 0);
}

void notified(microkit_channel ch)
{
    if (ch == net_config.rx.id) {
        filter();
    } else if (ch == timer_config.driver_id) {
        now_ns = sddf_timer_time_now(timer_config.driver_id);
        remove_timed_out_instances();
        sddf_timer_set_timeout(timer_config.driver_id, TCP_TICK_NS);
    } else {
        LOG_FIREWALL_ERR("TCP FILTER", "on interface %u, received notification on unknown channel: %d!\n",
                         filter_config.interface, ch);
    }
}

void init(void)
{
    assert(net_config_check_magic((void *)&net_config));

    net_queue_init(&rx_queue, net_config.rx.free_queue.vaddr, net_config.rx.active_queue.vaddr,
                   net_config.rx.num_buffers);

    fw_queue_init(&router_queue, filter_config.router.queue.vaddr, sizeof(net_buff_desc_t),
                  filter_config.router.capacity);

    fw_filter_state_init(&filter_state, filter_config.webserver.rules.vaddr, filter_config.rule_id_bitmap.vaddr,
                         filter_config.webserver.rules_capacity, filter_config.internal_instances.vaddr,
                         filter_config.external_instances, filter_config.instances_capacity,
                         filter_config.initial_rules, filter_config.num_initial_rules,
                         filter_config.num_external_instances);
    now_ns = sddf_timer_time_now(timer_config.driver_id);

    /* Seed the hash from the start up time and interface, so each filter and
    each boot place connections differently. This isn't secret, it only stops
    every table using the same hash. Neighbour filters read the seed. */
    uint64_t seed_input = now_ns ^ ((uint64_t)filter_config.interface << TCP_SEED_IFACE_SHIFT);
    uint32_t seed = (seed_input * TCP_SEED_MULTIPLIER) >> 32;
    __atomic_store_n(&fw_tcp_table(filter_state.internal_instances_table)->hash_seed, seed, __ATOMIC_RELAXED);

    sddf_timer_set_timeout(timer_config.driver_id, TCP_TICK_NS);
}
