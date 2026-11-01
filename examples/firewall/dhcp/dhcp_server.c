/*
 * Copyright 2024, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <os/sddf.h>
#include <sddf/network/config.h>
#include <sddf/network/constants.h>
#include <sddf/network/queue.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <sddf/util/si_units.h>
#include <sddf/util/util.h>
#include <lions/firewall/config.h>
#include <lions/firewall/arp.h>
#include <lions/firewall/common.h>
#include <lions/firewall/dhcp.h>
#include <lions/firewall/dns.h>
#include <lions/firewall/hostname.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/queue.h>
#include "dhcp_protocol.h"

__attribute__((__section__(".net_client_config"))) net_client_config_t net_config;

__attribute__((__section__(".timer_client_config"))) timer_client_config_t timer_config;

__attribute__((__section__(".fw_dhcp_server_config"))) fw_dhcp_server_config_t dhcp_config;

#define DHCP_LEASE_IDX_INVALID UINT16_MAX

#define DHCP_OFFER_TIMEOUT_NS (60ULL * NS_IN_S)
#define DHCP_DECLINE_HOLD_NS (600ULL * NS_IN_S)
#define DHCP_EXPIRY_TIMER_NS NS_IN_S

// In place of supporting the max size option, we can limit our replies to the minimum allowed size
#define DHCP_MAX_IP_LEN 576

/* Type, server ID, maximum client ID, lease time and END must fit together. */
_Static_assert(IPV4_HDR_LEN_MIN + sizeof(udp_hdr_t) + DHCP_HDR_LEN + (2 + 1) + 2 * (2 + sizeof(uint32_t))
                       + (2 + DHCP_CLIENT_ID_MAX_LEN) + 1
                   <= DHCP_MAX_IP_LEN,
               "Required reply options exceed the DHCP reply limit");
_Static_assert(ETH_HDR_LEN + DHCP_MAX_IP_LEN <= NET_BUFFER_SIZE, "DHCP reply exceeds network buffer");

/* DHCP table index i represents pool_start + i.
 * Entries can be Free, Probing, Offered, Bound or Declined.
 * Only probing, offered and bound entries hold a client identity (id or mac), and only one entry per client.
 * Each slot can hold one deferred OFFER. Binding or freeing clears it.
 * Reservations progress Free -> Probing -> Offered -> Bound.
 * Authoritative renewal may recover a lost lease directly from Free -> Bound.
 * Release or expiry returns allocations to Free.
 * Conflicts (via ARP probe or DHCP decline) are marked Declined until expiry.
 */

/* Struct for holding DHCP client information to avoid copies */
typedef struct dhcp_client {
    const uint8_t *mac_addr;
    /* If client_id is NULL, use mac_addr */
    const uint8_t *client_id;
    uint8_t client_id_len;
} dhcp_client_t;

typedef struct dhcp_options {
    uint8_t msg_type;
    bool has_requested_ip;
    bool has_server_id;
    uint32_t requested_ip;
    uint32_t server_id;
    uint8_t client_id_len;
    uint8_t client_id[DHCP_CLIENT_ID_MAX_LEN];
    bool has_fqdn;
    uint8_t fqdn_flags;
    char hostname[DHCP_HOSTNAME_MAX_LEN + 1];
} dhcp_options_t;

typedef struct dhcp_message {
    const dhcp_hdr_t *hdr;
    dhcp_options_t options;
    dhcp_client_t client;
    /* True for requests sent to our IP, not for broadcast rebinding. */
    bool unicast;
} dhcp_message_t;

typedef enum {
    DHCP_ACTION_NONE,
    DHCP_ACTION_PROBE,
    DHCP_ACTION_ACK,
    DHCP_ACTION_NAK,
} dhcp_action_t;

/* Latest DISCOVER for this lease slot. No pointers into RX buffers. */
typedef struct dhcp_pending_offer {
    uint32_t xid;
    uint16_t flags;
    uint8_t chaddr[16];
    bool pending;
    bool has_fqdn;
    uint8_t fqdn_flags;
} dhcp_pending_offer_t;

typedef struct dhcp_reply {
    uint8_t msg_type;
    uint32_t xid;
    uint16_t flags;
    uint32_t ciaddr;
    uint32_t yiaddr;
    uint8_t chaddr[16];
    /* Borrowed from the decoded request or the lease until the reply is built. */
    const uint8_t *client_id;
    uint8_t client_id_len;
    uint32_t lease_time;
    bool has_fqdn;
    uint8_t fqdn_flags;
    bool update_dns;
    const char *hostname;
} dhcp_reply_t;

static fw_dhcp_lease_t *lease_entries;
static dhcp_pending_offer_t pending_offers[FW_DHCP_MAX_LEASES];
static uint16_t next_slot;

static net_queue_handle_t rx_queue;
static net_queue_handle_t tx_queue;
static fw_queue_t arp_req_queue;
static fw_queue_t arp_resp_queue;
static bool transmitted;
static bool notify_arp;

static void decode_hostname(const uint8_t *name, size_t len, bool wire, char hostname[DHCP_HOSTNAME_MAX_LEN + 1]);

static bool dhcp_message_parse(const void *data, size_t len, dhcp_message_t *message)
{
    dhcp_packet_t packet;
    if (!dhcp_packet_parse(data, len, DHCP_OP_BOOTREQUEST, &packet) || packet.hdr->giaddr != 0) {
        return false;
    }

    bool unicast = packet.dst_ip == dhcp_config.ip;
    uint32_t broadcast = (dhcp_config.ip & dhcp_config.netmask) | ~dhcp_config.netmask;
    if (!unicast && packet.dst_ip != htonl(UINT32_MAX) && packet.dst_ip != broadcast) {
        return false;
    }

    dhcp_options_t *options = &message->options;
    *options = (dhcp_options_t) { 0 };
    uint8_t hostname[UINT8_MAX];
    uint8_t fqdn[UINT8_MAX];
    enum { MSG_TYPE, REQUESTED_IP, SERVER_ID, CLIENT_ID, HOSTNAME, FQDN, LEASE_TIME, T1, T2 };
    dhcp_option_t fields[] = {
        [MSG_TYPE] = { .code = DHCP_OPT_MSG_TYPE, .data = &options->msg_type, .capacity = sizeof(uint8_t) },
        [REQUESTED_IP] = { .code = DHCP_OPT_REQUESTED_IP,
                           .data = &options->requested_ip,
                           .capacity = sizeof(uint32_t) },
        [SERVER_ID] = { .code = DHCP_OPT_SERVER_ID, .data = &options->server_id, .capacity = sizeof(uint32_t) },
        [CLIENT_ID] = { .code = DHCP_OPT_CLIENT_ID,
                        .data = options->client_id,
                        .capacity = sizeof(options->client_id) },
        [HOSTNAME] = { .code = DHCP_OPT_HOSTNAME, .data = hostname, .capacity = sizeof(hostname) },
        [FQDN] = { .code = DHCP_OPT_FQDN, .data = fqdn, .capacity = sizeof(fqdn) },
        /* Only validate the lengths of timing options. The server sets the lease duration. */
        [LEASE_TIME] = { .code = DHCP_OPT_LEASE_TIME },
        [T1] = { .code = DHCP_OPT_RENEWAL_T1 },
        [T2] = { .code = DHCP_OPT_REBINDING_T2 },
    };
    if (!dhcp_options_read(&packet, fields, ARRAY_SIZE(fields)) || fields[MSG_TYPE].len != 1
        || (fields[REQUESTED_IP].present && fields[REQUESTED_IP].len != sizeof(uint32_t))
        || (fields[SERVER_ID].present && fields[SERVER_ID].len != sizeof(uint32_t))
        || (fields[CLIENT_ID].present
            && (fields[CLIENT_ID].len < DHCP_CLIENT_ID_MIN_LEN || fields[CLIENT_ID].len > sizeof(options->client_id)))
        || (fields[HOSTNAME].present && (fields[HOSTNAME].len == 0 || fields[HOSTNAME].len > sizeof(hostname)))
        || (fields[FQDN].present && (fields[FQDN].len < DHCP_FQDN_HDR_LEN || fields[FQDN].len > sizeof(fqdn)))) {
        return false;
    }
    for (size_t i = LEASE_TIME; i <= T2; i++) {
        if (fields[i].present && fields[i].len != sizeof(uint32_t)) {
            return false;
        }
    }

    options->has_requested_ip = fields[REQUESTED_IP].present;
    options->has_server_id = fields[SERVER_ID].present;
    options->client_id_len = fields[CLIENT_ID].len;
    options->has_fqdn = fields[FQDN].present;
    if (options->has_fqdn) {
        options->fqdn_flags = fqdn[0];
        decode_hostname(fqdn + DHCP_FQDN_HDR_LEN, fields[FQDN].len - DHCP_FQDN_HDR_LEN,
                        options->fqdn_flags & DHCP_FQDN_FLAG_E, options->hostname);
    } else if (fields[HOSTNAME].present) {
        decode_hostname(hostname, fields[HOSTNAME].len, false, options->hostname);
    }

    message->hdr = packet.hdr;
    message->unicast = unicast;
    message->client = (dhcp_client_t) {
        .mac_addr = packet.hdr->chaddr,
        .client_id = options->client_id_len != 0 ? options->client_id : NULL,
        .client_id_len = options->client_id_len,
    };
    return true;
}

static void leases_init(void)
{
    assert(dhcp_config.pool_size > 0);
    assert(dhcp_config.pool_size <= dhcp_config.lease_table_capacity);
    assert(dhcp_config.pool_size <= ARRAY_SIZE(pending_offers));

    assert(dhcp_config.lease_table.vaddr != NULL);
    assert(dhcp_config.lease_table_capacity <= dhcp_config.lease_table.size / sizeof(*lease_entries));

    /* Pool must not overflow IPv4 address space */
    uint32_t first = ntohl(dhcp_config.pool_start);
    assert((uint64_t)first + dhcp_config.pool_size - 1 <= UINT32_MAX);

    lease_entries = dhcp_config.lease_table.vaddr;
    next_slot = 0;

    memset(lease_entries, 0, (size_t)dhcp_config.lease_table_capacity * sizeof(*lease_entries));
    memset(pending_offers, 0, sizeof(pending_offers));
}

/* Get IP for a given lease index */
static uint32_t lease_ip(uint16_t idx)
{
    assert(idx < dhcp_config.pool_size);
    return htonl(ntohl(dhcp_config.pool_start) + idx);
}

static void lease_set_state(uint16_t idx, fw_dhcp_lease_state_t state)
{
    static const char *const names[] = { "FREE", "PROBING", "OFFERED", "BOUND", "DECLINED" };
    if (lease_entries[idx].state != state) {
        LOG_FIREWALL("DHCP SERVER", "interface %u: lease %s %s -> %s\n", dhcp_config.interface,
                     ipaddr_to_string(lease_ip(idx), ip_addr_buf0), names[lease_entries[idx].state], names[state]);
    }
    lease_entries[idx].state = state;
}

/* Find the pool slot for a given IP */
static uint16_t lease_find_ip(uint32_t ip)
{
    uint32_t offset = ntohl(ip) - ntohl(dhcp_config.pool_start);
    if (offset >= dhcp_config.pool_size) {
        return DHCP_LEASE_IDX_INVALID;
    }

    return (uint16_t)offset;
}

static bool lease_is_live(const fw_dhcp_lease_t *lease, uint64_t now)
{
    bool owned = lease->state == DHCP_LEASE_STATE_PROBING || lease->state == DHCP_LEASE_STATE_OFFERED
              || lease->state == DHCP_LEASE_STATE_BOUND;

    // Manually check expiry in case we haven't ticked the lease state yet
    return owned && lease->expiry > now;
}

static bool lease_matches_client(const fw_dhcp_lease_t *lease, const dhcp_client_t *client)
{
    bool has_client_id = client->client_id != NULL;
    if (lease->has_client_id != has_client_id) {
        return false;
    }

    if (has_client_id) {
        return lease->client_id_len == client->client_id_len
            && memcmp(lease->client_id, client->client_id, client->client_id_len) == 0;
    }

    return memcmp(lease->mac_addr, client->mac_addr, MAC802_BYTES) == 0;
}

static uint16_t lease_find_client(const dhcp_client_t *client, uint64_t now)
{
    for (uint16_t i = 0; i < dhcp_config.pool_size; i++) {
        const fw_dhcp_lease_t *lease = &lease_entries[i];
        if (lease_is_live(lease, now) && lease_matches_client(lease, client)) {
            return i;
        }
    }

    return DHCP_LEASE_IDX_INVALID;
}

/* Validate the name and keep its first label. FQDN takes precedence over option 12. */
static void decode_hostname(const uint8_t *name, size_t len, bool wire, char hostname[DHCP_HOSTNAME_MAX_LEN + 1])
{
    hostname[0] = '\0';
    if (len == 0) {
        return;
    }

    // Strip possible null terminator from legacy ASCII format
    if (!wire && name[len - 1] == '\0') {
        len--;
    }

    // Validate whole hostname, grab the first label for return
    const uint8_t *first = NULL;
    size_t first_len = 0;
    while (len != 0) {
        size_t label_len = 0;
        if (wire) {
            label_len = *name++;
            len--;
            if (label_len == 0) {
                if (len != 0) {
                    return;
                }
                break;
            }
        } else {
            while (label_len < len && name[label_len] != '.') {
                label_len++;
            }
        }
        if (label_len > len || !fw_hostname_label_valid(name, label_len)) {
            return;
        }
        if (first == NULL) {
            first = name;
            first_len = label_len;
        }
        name += label_len;
        len -= label_len;
        if (!wire && len != 0) {
            name++;
            len--;
        }
    }
    if (first == NULL) {
        return;
    }
    memcpy(hostname, first, first_len);
    hostname[first_len] = '\0';
}

static bool hostname_in_use(uint16_t lease_idx, const char *hostname, uint64_t now)
{
    size_t len = strlen(hostname);
    if (dhcp_config.dns_enabled
        && fw_ascii_equal(hostname, len, FW_DNS_SERVER_HOSTNAME, sizeof(FW_DNS_SERVER_HOSTNAME) - 1)) {
        return true;
    }
    for (uint16_t i = 0; i < dhcp_config.pool_size; i++) {
        if (i != lease_idx && lease_is_live(&lease_entries[i], now)
            && fw_ascii_equal(lease_entries[i].hostname, strlen(lease_entries[i].hostname), hostname, len)) {
            return true;
        }
    }
    return false;
}

/* Assign a unique name for a lease, appending a suffix starting with "-2" if needed.
 * Increments suffix until free name is found, taking characters from the end of the name to stay
 * within the maximum length.
 */
static void set_unique_hostname(uint16_t lease_idx, const char *requested, uint64_t now,
                                char hostname[DHCP_HOSTNAME_MAX_LEN + 1])
{
    size_t len = strlen(requested);
    for (uint32_t discriminator = 1; discriminator <= (uint32_t)dhcp_config.pool_size + 1; discriminator++) {
        char suffix[7];
        char *end = suffix + sizeof(suffix);
        char *start = end;
        if (discriminator > 1) {
            uint32_t value = discriminator;
            do {
                *--start = '0' + value % 10;
                value /= 10;
            } while (value != 0);
            *--start = '-';
        }
        size_t suffix_len = end - start;
        size_t base_len = MIN(len, DHCP_HOSTNAME_MAX_LEN - suffix_len);
        memcpy(hostname, requested, base_len);
        memcpy(hostname + base_len, start, suffix_len);
        hostname[base_len + suffix_len] = '\0';
        if (!hostname_in_use(lease_idx, hostname, now)) {
            return;
        }
    }

    // We shouldn't be able to hit this since we loop for more names than pool size
    assert(false);
    hostname[0] = '\0';
}

static void lease_update_hostname(uint16_t idx, const char *hostname, uint64_t now)
{
    if (hostname[0] != '\0') {
        set_unique_hostname(idx, hostname, now, lease_entries[idx].hostname);
    }
}

static void dns_update(fw_dns_update_type_t type, uint16_t idx)
{
    if (!dhcp_config.dns_enabled) {
        return;
    }

    if (type == FW_DNS_UPDATE_UPSERT) {
        const fw_dhcp_lease_t *lease = &lease_entries[idx];
        fw_dns_update_t *update = dhcp_config.dns_update.vaddr;
        update->expiry = lease->expiry;
        update->hostname_len = strlen(lease->hostname);
        memcpy(update->hostname, lease->hostname, update->hostname_len + 1);
    }

    microkit_mr_set(0, idx);
    microkit_ppcall(dhcp_config.dns_ch, microkit_msginfo_new(type, 1));
    assert(microkit_mr_get(0) == FW_DNS_UPDATE_ERR_OKAY);
}

static void lease_free(uint16_t idx)
{
    assert(idx < dhcp_config.pool_size);

    if (lease_entries[idx].state == DHCP_LEASE_STATE_BOUND) {
        dns_update(FW_DNS_UPDATE_DELETE, idx);
    }
    pending_offers[idx].pending = false;
    lease_set_state(idx, DHCP_LEASE_STATE_FREE);
    memset(&lease_entries[idx], 0, sizeof(lease_entries[idx]));
}

static void lease_init_client(fw_dhcp_lease_t *lease, const dhcp_client_t *client)
{
    assert(client->mac_addr != NULL);
    assert(client->client_id != NULL || client->client_id_len == 0);
    assert(client->client_id == NULL || client->client_id_len >= DHCP_CLIENT_ID_MIN_LEN);

    memset(lease, 0, sizeof(*lease));
    lease->has_client_id = client->client_id != NULL;
    if (lease->has_client_id) {
        lease->client_id_len = client->client_id_len;
        memcpy(lease->client_id, client->client_id, client->client_id_len);
    }
    memcpy(lease->mac_addr, client->mac_addr, MAC802_BYTES);
}

static uint16_t lease_reserve(const dhcp_client_t *client, uint16_t preferred, uint64_t now)
{
    uint16_t idx = DHCP_LEASE_IDX_INVALID;
    if (preferred < dhcp_config.pool_size && lease_entries[preferred].state == DHCP_LEASE_STATE_FREE) {
        idx = preferred;
    }

    for (uint16_t i = 0; idx == DHCP_LEASE_IDX_INVALID && i < dhcp_config.pool_size; i++) {
        uint32_t slot = (uint32_t)next_slot + i;
        if (slot >= dhcp_config.pool_size) {
            slot -= dhcp_config.pool_size;
        }

        if (lease_entries[slot].state == DHCP_LEASE_STATE_FREE) {
            idx = (uint16_t)slot;
        }
    }

    if (idx == DHCP_LEASE_IDX_INVALID) {
        LOG_FIREWALL("DHCP SERVER", "interface %u: no free address in pool\n", dhcp_config.interface);
        return idx;
    }

    fw_dhcp_lease_t *lease = &lease_entries[idx];
    lease_init_client(lease, client);
    lease->expiry = now + DHCP_OFFER_TIMEOUT_NS;
    lease_set_state(idx, DHCP_LEASE_STATE_PROBING);

    next_slot = idx + 1 == dhcp_config.pool_size ? 0 : idx + 1;

    return idx;
}

static void lease_mark_offered(uint16_t idx, uint64_t now)
{
    assert(idx < dhcp_config.pool_size);

    fw_dhcp_lease_t *lease = &lease_entries[idx];
    assert(lease->state == DHCP_LEASE_STATE_PROBING);
    assert(lease->expiry > now);
    lease->expiry = now + DHCP_OFFER_TIMEOUT_NS;
    lease_set_state(idx, DHCP_LEASE_STATE_OFFERED);
}

static void lease_bind(uint16_t idx, const uint8_t *mac_addr, uint64_t now)
{
    assert(idx < dhcp_config.pool_size);

    fw_dhcp_lease_t *lease = &lease_entries[idx];
    assert(lease->state == DHCP_LEASE_STATE_OFFERED || lease->state == DHCP_LEASE_STATE_BOUND);
    assert(lease->expiry > now);

    pending_offers[idx].pending = false;

    // Re-copy the MAC address in case it changed (client using option 61 to identify itself, not MAC)
    memcpy(lease->mac_addr, mac_addr, MAC802_BYTES);
    lease->expiry = now + (uint64_t)dhcp_config.lease_time * NS_IN_S;
    lease_set_state(idx, DHCP_LEASE_STATE_BOUND);
}

static void lease_decline(uint16_t idx, uint64_t now)
{
    assert(idx < dhcp_config.pool_size);

    lease_free(idx);

    lease_entries[idx].expiry = now + DHCP_DECLINE_HOLD_NS;
    lease_set_state(idx, DHCP_LEASE_STATE_DECLINED);
}

static uint16_t lease_replace_conflict(uint16_t old_idx, uint64_t now)
{
    assert(old_idx < dhcp_config.pool_size);

    const fw_dhcp_lease_t *old = &lease_entries[old_idx];
    assert(old->state == DHCP_LEASE_STATE_PROBING);
    assert(old->expiry > now);

    dhcp_client_t client = {
        .mac_addr = old->mac_addr,
        .client_id = old->has_client_id ? old->client_id : NULL,
        .client_id_len = old->client_id_len,
    };

    // Find a new slot (old slot still set to probing, so it won't be reused)
    uint16_t new_idx = lease_reserve(&client, DHCP_LEASE_IDX_INVALID, now);

    if (new_idx != DHCP_LEASE_IDX_INVALID) {
        memcpy(lease_entries[new_idx].hostname, old->hostname, sizeof(lease_entries[new_idx].hostname));
        pending_offers[new_idx] = pending_offers[old_idx];
    }

    lease_decline(old_idx, now);

    return new_idx;
}

static void leases_reclaim(uint64_t now)
{
    for (uint16_t i = 0; i < dhcp_config.pool_size; i++) {
        if (lease_entries[i].state != DHCP_LEASE_STATE_FREE && lease_entries[i].expiry <= now) {
            lease_free(i);
        }
    }
}

static dhcp_action_t lease_select(const dhcp_client_t *client, uint32_t server_id, uint32_t requested_ip, uint64_t now,
                                  uint16_t *lease_idx)
{
    uint16_t idx = lease_find_client(client, now);
    // Check if another server was selected by the client - if so, drop our reservation and ignore the request
    if (server_id != dhcp_config.ip) {
        if (idx != DHCP_LEASE_IDX_INVALID && lease_entries[idx].state != DHCP_LEASE_STATE_BOUND) {
            lease_free(idx);
        }
        return DHCP_ACTION_NONE;
    }

    // NAK requests if client asks for an IP we did not allocate/offer them
    if (idx == DHCP_LEASE_IDX_INVALID || requested_ip != lease_ip(idx)) {
        return DHCP_ACTION_NAK;
    }

    /* The reservation belongs to the client and address. A retransmission can use a new XID. */
    uint8_t state = lease_entries[idx].state;
    if (state != DHCP_LEASE_STATE_OFFERED && state != DHCP_LEASE_STATE_BOUND) {
        return DHCP_ACTION_NAK;
    }

    // Commit or renew the allocation before ACK
    lease_bind(idx, client->mac_addr, now);
    *lease_idx = idx;

    return DHCP_ACTION_ACK;
}

static dhcp_action_t lease_init_reboot(const dhcp_client_t *client, uint32_t ip, uint64_t now, uint16_t *lease_idx)
{
    *lease_idx = DHCP_LEASE_IDX_INVALID;

    // Always NAK if requested IP is not in the same subnet
    if ((ip & dhcp_config.netmask) != (dhcp_config.ip & dhcp_config.netmask)) {
        return DHCP_ACTION_NAK;
    }

    uint16_t idx = lease_find_client(client, now);
    // RFC expects silence if we don't know the client, but the conventional implementation is to NAK
    // if we are authoritative on a subnet
    if (idx == DHCP_LEASE_IDX_INVALID) {
        return dhcp_config.authoritative ? DHCP_ACTION_NAK : DHCP_ACTION_NONE;
    }

    const fw_dhcp_lease_t *lease = &lease_entries[idx];
    bool can_bind = lease->state == DHCP_LEASE_STATE_BOUND || lease->state == DHCP_LEASE_STATE_OFFERED;
    // NAK if the client's allocation differs or has not finished probing
    if (!can_bind || ip != lease_ip(idx)) {
        return DHCP_ACTION_NAK;
    }

    // IP is known and matches, renew the allocation and ACK
    lease_bind(idx, client->mac_addr, now);
    *lease_idx = idx;
    return DHCP_ACTION_ACK;
}

static dhcp_action_t lease_renew(const dhcp_client_t *client, uint32_t ciaddr, bool unicast, uint64_t now,
                                 uint16_t *lease_idx)
{
    // Roughly follows dnsmasq's implementation rather than being fully RFC compliant
    // This means responding with NAKs and renewing leases if we are authoritative

    *lease_idx = DHCP_LEASE_IDX_INVALID;

    uint16_t idx = lease_find_client(client, now);
    if (idx != DHCP_LEASE_IDX_INVALID) {
        // Client is trying to renew the wrong IP, or an unfinished allocation
        if (ciaddr != lease_ip(idx) || lease_entries[idx].state == DHCP_LEASE_STATE_PROBING) {
            // If this only went to us, we are safe to NAK
            return unicast ? DHCP_ACTION_NAK : DHCP_ACTION_NONE;
        }
        // Client is renewing the correct IP, so extend lease and ACK
        lease_bind(idx, client->mac_addr, now);
    } else {
        // If we are not authoritative and the client is renewing an IP we don't know about
        // then we should ignore if the request was broadcase, but are safe to NAK if it was just to us
        if (!dhcp_config.authoritative) {
            return unicast ? DHCP_ACTION_NAK : DHCP_ACTION_NONE;
        }

        // We are authoritative, so we can try to reclaim the IP
        // No need to probe, since the client is already using it, so would reply to ARP anyway
        idx = lease_find_ip(ciaddr);
        if (idx == DHCP_LEASE_IDX_INVALID || lease_entries[idx].state != DHCP_LEASE_STATE_FREE) {
            return DHCP_ACTION_NAK;
        }

        fw_dhcp_lease_t *lease = &lease_entries[idx];
        lease_init_client(lease, client);
        lease->expiry = now + (uint64_t)dhcp_config.lease_time * NS_IN_S;
        lease_set_state(idx, DHCP_LEASE_STATE_BOUND);
    }

    *lease_idx = idx;
    return DHCP_ACTION_ACK;
}

static bool lease_release(const dhcp_client_t *client, uint32_t ciaddr, uint64_t now)
{
    // Ensure client is releasing their own address (find lease with client ID/MAC and check it matches ciaddr)
    uint16_t idx = lease_find_client(client, now);
    if (idx == DHCP_LEASE_IDX_INVALID || lease_entries[idx].state != DHCP_LEASE_STATE_BOUND
        || ciaddr != lease_ip(idx)) {
        return false;
    }

    lease_free(idx);
    return true;
}

static bool lease_client_decline(const dhcp_client_t *client, uint32_t requested_ip, uint64_t now)
{
    // Ignore conflict reports for addresses not allocated to this client
    uint16_t idx = lease_find_client(client, now);
    if (idx == DHCP_LEASE_IDX_INVALID || requested_ip != lease_ip(idx)) {
        return false;
    }

    lease_decline(idx, now);
    return true;
}

static dhcp_action_t dhcp_handle_discover(const dhcp_message_t *message, uint64_t now, uint16_t *lease_idx)
{
    const dhcp_options_t *options = &message->options;
    if (message->hdr->ciaddr != 0 || options->has_server_id) {
        return DHCP_ACTION_NONE;
    }

    uint16_t idx = lease_find_client(&message->client, now);
    if (idx == DHCP_LEASE_IDX_INVALID) {
        idx = lease_reserve(&message->client, lease_find_ip(options->requested_ip), now);
        if (idx == DHCP_LEASE_IDX_INVALID) {
            return DHCP_ACTION_NONE;
        }
    }

    fw_dhcp_lease_t *lease = &lease_entries[idx];
    if (lease->state != DHCP_LEASE_STATE_BOUND) {
        memcpy(lease->mac_addr, message->client.mac_addr, MAC802_BYTES);
        lease_update_hostname(idx, options->hostname, now);
        if (lease->state == DHCP_LEASE_STATE_OFFERED) {
            lease->expiry = now + DHCP_OFFER_TIMEOUT_NS;
        }
    }

    dhcp_pending_offer_t *offer = &pending_offers[idx];
    *offer = (dhcp_pending_offer_t) {
        .xid = message->hdr->xid,
        .flags = message->hdr->flags,
        .pending = true,
        .has_fqdn = options->has_fqdn,
        .fqdn_flags = options->fqdn_flags,
    };
    memcpy(offer->chaddr, message->hdr->chaddr, sizeof(offer->chaddr));
    *lease_idx = idx;
    return lease->state == DHCP_LEASE_STATE_PROBING ? DHCP_ACTION_PROBE : DHCP_ACTION_NONE;
}

static dhcp_action_t dhcp_handle_request(const dhcp_message_t *message, uint64_t now, uint16_t *lease_idx)
{
    const dhcp_options_t *options = &message->options;
    uint32_t requested_ip = options->requested_ip;
    uint32_t ciaddr = message->hdr->ciaddr;
    dhcp_action_t result;

    if (options->has_server_id) {
        // SELECTING requires both options and an unconfigured client
        uint32_t server_id = options->server_id;
        if (ciaddr != 0 || requested_ip == 0 || server_id == 0) {
            return DHCP_ACTION_NONE;
        }
        result = lease_select(&message->client, server_id, requested_ip, now, lease_idx);
    } else if (options->has_requested_ip) {
        // INIT-REBOOT has a remembered address in option 50 and an unconfigured client
        if (ciaddr != 0 || requested_ip == 0) {
            return DHCP_ACTION_NONE;
        }
        result = lease_init_reboot(&message->client, requested_ip, now, lease_idx);
    } else {
        // RENEWING and REBINDING has the held address in ciaddr
        if (ciaddr == 0) {
            return DHCP_ACTION_NONE;
        }
        result = lease_renew(&message->client, ciaddr, message->unicast, now, lease_idx);
    }

    if (result == DHCP_ACTION_ACK) {
        lease_update_hostname(*lease_idx, options->hostname, now);
        dns_update(lease_entries[*lease_idx].hostname[0] != '\0' ? FW_DNS_UPDATE_UPSERT : FW_DNS_UPDATE_DELETE,
                   *lease_idx);
    }
    return result;
}

static dhcp_action_t dhcp_receive(const void *packet, size_t len, uint64_t now, dhcp_message_t *message,
                                  uint16_t *lease_idx)
{
    *lease_idx = DHCP_LEASE_IDX_INVALID;
    if (!dhcp_message_parse(packet, len, message)) {
        LOG_FIREWALL("DHCP SERVER", "interface %u: rejected RX: invalid headers/checksum/options, len=%lu\n",
                     dhcp_config.interface, (unsigned long)len);
        return DHCP_ACTION_NONE;
    }
    LOG_FIREWALL("DHCP SERVER", "interface %u: received %s xid=0x%x ciaddr=%s\n", dhcp_config.interface,
                 dhcp_message_type_name(message->options.msg_type), ntohl(message->hdr->xid),
                 ipaddr_to_string(message->hdr->ciaddr, ip_addr_buf0));

    // Reclaim so all handlers can reuse expired allocations
    leases_reclaim(now);

    // Handle each message type, verifying that required options are correct as per RFC
    const dhcp_options_t *options = &message->options;
    switch (options->msg_type) {
    case DHCP_MSG_DISCOVER:
        return dhcp_handle_discover(message, now, lease_idx);
    case DHCP_MSG_REQUEST:
        return dhcp_handle_request(message, now, lease_idx);
    case DHCP_MSG_RELEASE:
        if (!options->has_requested_ip && message->hdr->ciaddr != 0 && options->has_server_id
            && options->server_id == dhcp_config.ip) {
            lease_release(&message->client, message->hdr->ciaddr, now);
        }
        break;
    case DHCP_MSG_DECLINE:
        if (message->hdr->ciaddr == 0 && options->has_requested_ip && options->has_server_id
            && options->server_id == dhcp_config.ip) {
            lease_client_decline(&message->client, options->requested_ip, now);
        }
        break;
    case DHCP_MSG_INFORM:
        if (message->hdr->ciaddr != 0 && !options->has_requested_ip && !options->has_server_id) {
            return DHCP_ACTION_ACK;
        }
        break;
    default:
        break;
    }

    return DHCP_ACTION_NONE;
}

static uint32_t reply_lease_time(uint16_t idx, uint64_t now)
{
    const fw_dhcp_lease_t *lease = &lease_entries[idx];
    if (lease->state != DHCP_LEASE_STATE_BOUND) {
        return dhcp_config.lease_time;
    }

    // If already bound, return remaining lease time (round down when converting to seconds)
    return lease->expiry > now ? (lease->expiry - now) / NS_IN_S : 0;
}

static void dhcp_reply_from_message(dhcp_action_t action, const dhcp_message_t *message, uint16_t lease_idx,
                                    uint64_t now, dhcp_reply_t *reply)
{
    const dhcp_options_t *options = &message->options;
    *reply = (dhcp_reply_t) {
        .msg_type = action == DHCP_ACTION_ACK ? DHCP_MSG_ACK : DHCP_MSG_NAK,
        .xid = message->hdr->xid,
        .flags = message->hdr->flags,
        .client_id = message->client.client_id,
        .client_id_len = message->client.client_id_len,
        .has_fqdn = options->has_fqdn,
        .fqdn_flags = options->fqdn_flags,
        .hostname = options->hostname,
    };
    memcpy(reply->chaddr, message->hdr->chaddr, sizeof(reply->chaddr));
    if (action == DHCP_ACTION_ACK) {
        reply->ciaddr = message->hdr->ciaddr;
        if (lease_idx != DHCP_LEASE_IDX_INVALID) {
            const fw_dhcp_lease_t *lease = &lease_entries[lease_idx];
            assert(lease->state == DHCP_LEASE_STATE_BOUND && lease->expiry > now);
            reply->yiaddr = lease_ip(lease_idx);
            reply->lease_time = reply_lease_time(lease_idx, now);
            reply->hostname = lease->hostname;
            reply->update_dns = dhcp_config.dns_enabled;
        }
    }
}

static void dhcp_option_put_fqdn(dhcp_option_writer_t *writer, const dhcp_reply_t *reply)
{
    size_t hostname_len = strlen(reply->hostname);
    size_t domain_len = strlen(dhcp_config.domain);
    bool wire = reply->fqdn_flags & DHCP_FQDN_FLAG_E;
    size_t len = DHCP_FQDN_HDR_LEN + hostname_len + domain_len + (wire ? 3 : 1);
    uint8_t *next = dhcp_option_reserve(writer, DHCP_OPT_FQDN, len);
    if (next == NULL) {
        return;
    }
    // Respect original wire (E) setting, set S if DNS server updating or N otherwise
    uint8_t flags = (reply->fqdn_flags & DHCP_FQDN_FLAG_E) | (reply->update_dns ? DHCP_FQDN_FLAG_S : DHCP_FQDN_FLAG_N);
    // If we changed the client's S(erver) setting, we must also set O to mark override
    if ((flags ^ reply->fqdn_flags) & DHCP_FQDN_FLAG_S) {
        flags |= DHCP_FQDN_FLAG_O;
    }
    *next++ = flags;
    *next++ = 255;
    *next++ = 255;
    if (wire) {
        *next++ = hostname_len;
        memcpy(next, reply->hostname, hostname_len);
        next += hostname_len;
        const char *label = dhcp_config.domain;
        while (*label != '\0') {
            const char *end = label;
            while (*end != '\0' && *end != '.') {
                end++;
            }
            *next++ = end - label;
            memcpy(next, label, end - label);
            next += end - label;
            label = *end == '.' ? end + 1 : end;
        }
        *next++ = 0;
    } else {
        memcpy(next, reply->hostname, hostname_len);
        next += hostname_len;
        *next++ = '.';
        memcpy(next, dhcp_config.domain, domain_len);
        next += domain_len;
    }
}

static size_t dhcp_reply_build(void *packet, size_t capacity, const dhcp_reply_t *reply)
{
    dhcp_option_writer_t writer;
    dhcp_hdr_t *hdr = dhcp_packet_begin(packet, MIN(capacity, ETH_HDR_LEN + DHCP_MAX_IP_LEN), DHCP_OP_BOOTREPLY,
                                        &writer);
    if (hdr == NULL) {
        return 0;
    }

    bool nak = reply->msg_type == DHCP_MSG_NAK;
    uint32_t ciaddr = nak ? 0 : reply->ciaddr;
    uint32_t yiaddr = nak ? 0 : reply->yiaddr;
    static const uint8_t broadcast_mac[MAC802_BYTES] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    bool broadcast = nak || (ciaddr == 0 && (ntohs(reply->flags) & DHCP_FLAG_BROADCAST));
    const uint8_t *dst_mac = broadcast ? broadcast_mac : reply->chaddr;
    uint32_t dst_ip = broadcast ? htonl(UINT32_MAX) : (ciaddr != 0 ? ciaddr : yiaddr);

    hdr->xid = reply->xid;
    hdr->flags = reply->flags & htons(DHCP_FLAG_BROADCAST);
    hdr->ciaddr = ciaddr;
    hdr->yiaddr = yiaddr;
    // No bootstrap service - siaddr, sname, and file are zeroed
    memcpy(hdr->chaddr, reply->chaddr, sizeof(hdr->chaddr));

    // Write required options, fail if any do not fit
    if (!dhcp_option_put(&writer, DHCP_OPT_MSG_TYPE, &reply->msg_type, 1)
        || !dhcp_option_put_u32(&writer, DHCP_OPT_SERVER_ID, dhcp_config.ip)
        || (reply->client_id != NULL
            && !dhcp_option_put(&writer, DHCP_OPT_CLIENT_ID, reply->client_id, reply->client_id_len))) {
        return 0;
    }
    // Write non-NAK options
    if (!nak) {
        if (reply->lease_time != 0) {
            if (!dhcp_option_put_u32(&writer, DHCP_OPT_LEASE_TIME, htonl(reply->lease_time))) {
                return 0;
            }
            // Optional renew and rebind times, dropped if they don't fit, or are 0
            if (reply->lease_time >= 3) {
                dhcp_option_put_u32(&writer, DHCP_OPT_RENEWAL_T1, htonl(reply->lease_time / 2));
                dhcp_option_put_u32(&writer, DHCP_OPT_REBINDING_T2, htonl((uint64_t)reply->lease_time * 7 / 8));
            }
        }
        // Send all 4 important optional options always (in place of implementing option selection)
        // If we run out of space, we will start dropping options
        // RFC requires mask sent before router
        dhcp_option_put_u32(&writer, DHCP_OPT_SUBNET_MASK, dhcp_config.netmask);
        dhcp_option_put_u32(&writer, DHCP_OPT_ROUTER, dhcp_config.router);
        dhcp_option_put_u32(&writer, DHCP_OPT_DNS, dhcp_config.dns);
        dhcp_option_put(&writer, DHCP_OPT_DOMAIN_NAME, dhcp_config.domain, strlen(dhcp_config.domain));
        if (reply->hostname[0] != '\0') {
            if (reply->has_fqdn) {
                dhcp_option_put_fqdn(&writer, reply);
            } else {
                dhcp_option_put(&writer, DHCP_OPT_HOSTNAME, reply->hostname, strlen(reply->hostname));
            }
        }
    }
    return dhcp_packet_finish(packet, &writer, dhcp_config.mac_addr, dst_mac, dhcp_config.ip, dst_ip);
}

/* Transmit a reply, borrowing its data only until this call returns. */
static bool dhcp_transmit(const dhcp_reply_t *reply)
{
    if (net_queue_empty_free(&tx_queue)) {
        net_request_signal_free(&tx_queue);
        if (net_queue_empty_free(&tx_queue)) {
            LOG_FIREWALL("DHCP SERVER", "interface %u: no TX buffer for %s\n", dhcp_config.interface,
                         dhcp_message_type_name(reply->msg_type));
            return false;
        }
    }
    net_cancel_signal_free(&tx_queue);

    net_buff_desc_t buffer;
    int err = net_dequeue_free(&tx_queue, &buffer);
    assert(!err);

    void *packet = (uint8_t *)net_config.tx_data.vaddr + buffer.io_or_offset;
    buffer.len = dhcp_reply_build(packet, NET_BUFFER_SIZE, reply);
    assert(buffer.len != 0);
    err = net_enqueue_active(&tx_queue, buffer);
    assert(!err);
    transmitted = true;
    LOG_FIREWALL("DHCP SERVER", "interface %u: queued %s xid=0x%x yiaddr=%s lease_s=%u\n", dhcp_config.interface,
                 dhcp_message_type_name(reply->msg_type), ntohl(reply->xid),
                 ipaddr_to_string(reply->yiaddr, ip_addr_buf0), reply->lease_time);
    return true;
}

static void dhcp_probe(uint16_t lease_idx)
{
    fw_arp_request_t request = { .ip = lease_ip(lease_idx), .state = ARP_STATE_INVALID };
    if (!fw_enqueue(&arp_req_queue, &request)) {
        notify_arp = true;
    } else {
        LOG_FIREWALL("DHCP SERVER", "interface %u: ARP queue full for %s\n", dhcp_config.interface,
                     ipaddr_to_string(request.ip, ip_addr_buf0));
    }
    // If this request fails, we will catch it on the next timer loop (by re-probing all leases)
    // The ARP requester conveniently coalesces multiple requests for the same IP :)
}

static void process_arp_responses(uint64_t now)
{
    leases_reclaim(now);
    while (!fw_queue_empty(&arp_resp_queue)) {
        fw_arp_request_t response;
        int err = fw_dequeue(&arp_resp_queue, &response);
        assert(!err);

        uint16_t idx = lease_find_ip(response.ip);
        if (idx == DHCP_LEASE_IDX_INVALID || lease_entries[idx].state != DHCP_LEASE_STATE_PROBING) {
            continue;
        }

        if (response.state == ARP_STATE_UNREACHABLE) {
            // Next timer loop we'll notice that the transaction is pending, but probe is done
            // so it will send an OFFER reply
            lease_mark_offered(idx, now);
        } else if (response.state == ARP_STATE_REACHABLE) {
            LOG_FIREWALL("DHCP SERVER", "interface %u: ARP conflict for %s\n", dhcp_config.interface,
                         ipaddr_to_string(response.ip, ip_addr_buf0));
            uint16_t replacement = lease_replace_conflict(idx, now);
            if (replacement != DHCP_LEASE_IDX_INVALID) {
                // Send lookup for new address straight away
                dhcp_probe(replacement);
            }
        }
    }
}

static void process_pending_offers(uint64_t now)
{
    for (uint16_t i = 0; i < dhcp_config.pool_size; i++) {
        dhcp_pending_offer_t *offer = &pending_offers[i];
        const fw_dhcp_lease_t *lease = &lease_entries[i];
        if (!offer->pending || lease->expiry <= now
            || (lease->state != DHCP_LEASE_STATE_OFFERED && lease->state != DHCP_LEASE_STATE_BOUND)) {
            continue;
        }
        uint32_t duration = reply_lease_time(i, now);
        if (duration == 0) {
            continue;
        }

        dhcp_reply_t reply = {
            .msg_type = DHCP_MSG_OFFER,
            .xid = offer->xid,
            .flags = offer->flags,
            .yiaddr = lease_ip(i),
            .client_id = lease->has_client_id ? lease->client_id : NULL,
            .client_id_len = lease->client_id_len,
            .lease_time = duration,
            .has_fqdn = offer->has_fqdn,
            .fqdn_flags = offer->fqdn_flags,
            .update_dns = dhcp_config.dns_enabled,
            .hostname = lease->hostname,
        };
        memcpy(reply.chaddr, offer->chaddr, sizeof(reply.chaddr));
        if (!dhcp_transmit(&reply)) {
            return;
        }
        offer->pending = false;
    }
}

static void receive(void)
{
    bool returned = false;
    while (true) {
        while (!net_queue_empty_active(&rx_queue)) {
            net_buff_desc_t buffer;
            int err = net_dequeue_active(&rx_queue, &buffer);
            assert(!err);

            const void *packet = (uint8_t *)net_config.rx_data.vaddr + buffer.io_or_offset;
            uint64_t now = sddf_timer_time_now(timer_config.driver_id);
            dhcp_message_t message;
            uint16_t lease_idx;
            dhcp_action_t action = dhcp_receive(packet, buffer.len, now, &message, &lease_idx);

            if (action == DHCP_ACTION_PROBE) {
                dhcp_probe(lease_idx);
            } else if (action == DHCP_ACTION_ACK || action == DHCP_ACTION_NAK) {
                dhcp_reply_t reply;
                dhcp_reply_from_message(action, &message, lease_idx, now, &reply);
                /* The client retries if a TX buffer was unavailable. */
                dhcp_transmit(&reply);
            }

            err = net_enqueue_free(&rx_queue, buffer);
            assert(!err);
            returned = true;
        }

        net_request_signal_active(&rx_queue);
        if (net_queue_empty_active(&rx_queue)) {
            break;
        }
        net_cancel_signal_active(&rx_queue);
    }

    if (returned && net_require_signal_free(&rx_queue)) {
        net_cancel_signal_free(&rx_queue);
        microkit_notify(net_config.rx.id);
    }
}

void init(void)
{
    assert(net_config_check_magic(&net_config));
    assert(timer_config_check_magic(&timer_config));

    net_queue_init(&rx_queue, net_config.rx.free_queue.vaddr, net_config.rx.active_queue.vaddr,
                   net_config.rx.num_buffers);
    net_queue_init(&tx_queue, net_config.tx.free_queue.vaddr, net_config.tx.active_queue.vaddr,
                   net_config.tx.num_buffers);
    net_buffers_init(&tx_queue, 0);
    net_request_signal_active(&rx_queue);

    fw_queue_init(&arp_req_queue, dhcp_config.arp_queue.request.vaddr, sizeof(fw_arp_request_t),
                  dhcp_config.arp_queue.capacity);
    fw_queue_init(&arp_resp_queue, dhcp_config.arp_queue.response.vaddr, sizeof(fw_arp_request_t),
                  dhcp_config.arp_queue.capacity);
    leases_init();
    LOG_FIREWALL("DHCP SERVER", "interface %u: ready ip=%s pool_start=%s pool_size=%u rx_ch=%u tx_ch=%u timer_ch=%u\n",
                 dhcp_config.interface, ipaddr_to_string(dhcp_config.ip, ip_addr_buf0),
                 ipaddr_to_string(dhcp_config.pool_start, ip_addr_buf1), dhcp_config.pool_size, net_config.rx.id,
                 net_config.tx.id, timer_config.driver_id);
    sddf_timer_set_timeout(timer_config.driver_id, DHCP_EXPIRY_TIMER_NS);
}

void notified(microkit_channel ch)
{
    if (ch == net_config.rx.id) {
        receive();
    } else if (ch == dhcp_config.arp_queue.ch) {
        process_arp_responses(sddf_timer_time_now(timer_config.driver_id));
    } else if (ch == timer_config.driver_id) {
        uint64_t now = sddf_timer_time_now(timer_config.driver_id);
        process_arp_responses(now);
        // Retry ARP probes (in case they were dropped)
        for (uint16_t i = 0; i < dhcp_config.pool_size; i++) {
            if (lease_entries[i].state == DHCP_LEASE_STATE_PROBING) {
                dhcp_probe(i);
            }
        }
        sddf_timer_set_timeout(timer_config.driver_id, DHCP_EXPIRY_TIMER_NS);
    }

    // Send pending DHCP offers (if any) after handling above ARP responses
    process_pending_offers(sddf_timer_time_now(timer_config.driver_id));

    if (notify_arp) {
        notify_arp = false;
        microkit_notify(dhcp_config.arp_queue.ch);
    }
    if (transmitted && net_require_signal_active(&tx_queue)) {
        net_cancel_signal_active(&tx_queue);
        microkit_deferred_notify(net_config.tx.id);
    }
    transmitted = false;
}
