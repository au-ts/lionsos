/*
 * Copyright 2025, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include <stdint.h>
#include <string.h>
#include <os/sddf.h>
#include <py/runtime.h>
#include <sddf/network/util.h>
#include <sddf/timer/client.h>
#include <sddf/timer/config.h>
#include <sddf/util/printf.h>
#include <lions/firewall/config.h>
#include <lions/firewall/ap_control.h>
#include <lions/firewall/dhcp.h>
#include <lions/firewall/filter.h>
#include <lions/firewall/ip.h>
#include <lions/firewall/routing.h>

#include "mpfirewallport.h"

extern timer_client_config_t timer_config;

/* Firewall internal errors */
typedef enum {
    OS_ERR_OKAY = 0,          /* No error */
    OS_ERR_INVALID_INTERFACE, /* Invalid interface ID */
    OS_ERR_INVALID_PROTOCOL,  /* Invalid protocol number */
    OS_ERR_INVALID_ROUTE_ID,  /* Invalid route ID */
    OS_ERR_INVALID_RULE_ID,   /* Invalid rule ID */
    OS_ERR_INVALID_ROUTE_ARGS,/* Invalid arguments to add route */
    OS_ERR_DUPLICATE,         /* Duplicate route or rule */
    OS_ERR_CLASH,             /* Clashing route or rule */
    OS_ERR_INVALID_ARGUMENTS, /* Invalid arguments supplied */
    OS_ERR_INVALID_ROUTE_NUM, /* Invalid route number supplied to route_get_nth */
    OS_ERR_INVALID_RULE_NUM,  /* Invalid route number supplied to rule_get_nth */
    OS_ERR_OUT_OF_MEMORY,     /* Data structures full */
    OS_ERR_INTERNAL_ERROR,    /* Unknown internal error */
    OS_ERR_UNSUPPORTED_ACTION,/* Unsupported action for selected protocol */
    OS_ERR_INVALID_INPUT,     /* Invalid input supplied by the UI server */
    OS_ERR_NO_DHCP_SERVER,    /* Interface has no DHCP server */
    OS_ERR_INVALID_LEASE_NUM  /* Invalid lease number supplied to dhcp_lease_get_nth */
} fw_os_err_t;

static const char *fw_os_err_str[] = {
    "Ok.",
    "Invalid interface ID supplied.",
    "No matching filter for supplied protocol number.",
    "No route matching supplied route ID.",
    "No rule matching supplied rule ID, or rule ID is for default action.",
    "Invalid arguments supplied to add route.",
    "Route or rule supplied already exists.",
    "Route or rule supplied clashes with an existing route or rule.",
    "Too many or too few arguments supplied.",
    "Route number supplied is greater than the number of routes.",
    "Rule number supplied is the default action rule index, or greater than the number of rules.",
    "Internal data structures are already at capacity.",
    "Unknown internal error.",
    "Unsupported action for the protocol selected.",
    "Input supplied does not match the format of the field.",
    "Interface has no DHCP server.",
    "Lease number supplied is negative or outside the lease pool."
};

/* Convert a routing error to OS error */
static fw_os_err_t fw_routing_err_to_os_err(fw_routing_err_t routing_err)
{
    switch (routing_err) {
    case ROUTING_ERR_OKAY:
        return OS_ERR_OKAY;
    case ROUTING_ERR_FULL:
        return OS_ERR_OUT_OF_MEMORY;
    case ROUTING_ERR_DUPLICATE:
        return OS_ERR_DUPLICATE;
    case ROUTING_ERR_CLASH:
        return OS_ERR_CLASH;
    case ROUTING_ERR_INVALID_ID:
        return OS_ERR_INVALID_ROUTE_ID;
    case ROUTING_ERR_INVALID_ROUTE:
        return OS_ERR_INVALID_ROUTE_ARGS;
    default:
        return OS_ERR_INTERNAL_ERROR;
    }
}

/* Convert a filter error to OS error */
static fw_os_err_t filter_err_to_os_err(fw_filter_err_t filter_err)
{
    switch (filter_err) {
    case FILTER_ERR_OKAY:
        return OS_ERR_OKAY;
    case FILTER_ERR_FULL:
        return OS_ERR_OUT_OF_MEMORY;
    case FILTER_ERR_DUPLICATE:
        return OS_ERR_DUPLICATE;
    case FILTER_ERR_CLASH:
        return OS_ERR_CLASH;
    case FILTER_ERR_INVALID_RULE_ID:
        return OS_ERR_INVALID_RULE_ID;
    case FILTER_ERR_UNSUPPORTED_ACTION:
        return OS_ERR_UNSUPPORTED_ACTION;
    default:
        return OS_ERR_INTERNAL_ERROR;
    }
}

/* Prints and raises an OS error. */
static void raise_error(fw_os_err_t err)
{
    sddf_printf("WEBSERVER|LOG: %s\n", fw_os_err_str[err]);
    mp_raise_OSError(err);
}

/* Checks if an interface index is valid. Raises a micropython error if invalid. */
static bool check_interface_index(mp_int_t interface_idx)
{
    if (interface_idx < 0 || interface_idx >= fw_config.num_interfaces) {
        raise_error(OS_ERR_INVALID_INTERFACE);
        return false;
    }
    return true;
}

/* Find the index of a filter matching the given protocol on an interface.
 * Raises a micropython error and returns FW_MAX_FILTERS if no matching filter
 * is found. */
static uint8_t find_filter_index(uint8_t interface_idx, uint16_t protocol)
{
    for (uint8_t i = 0; i < fw_config.interfaces[interface_idx].num_filters; i++) {
        if (fw_config.interfaces[interface_idx].filters[i].protocol == protocol) {
            return i;
        }
    }

    raise_error(OS_ERR_INVALID_PROTOCOL);
    return FW_MAX_FILTERS;
}

/* Checks whether a filter supports an action. Raises a micropython action is
unsupported. */
static bool is_action_supported_for_filter(fw_webserver_filter_config_t *filter, uint8_t action)
{
    if (action == 0 || action > FW_FILTER_NUM_ACTIONS) {
        return false;
    }

    if (filter->actions[action - 1]) {
        return true;
    }

    raise_error(OS_ERR_UNSUPPORTED_ACTION);
    return false;
}

/* Get number of configured interfaces */
static mp_obj_t interface_count(void)
{
    return mp_obj_new_int_from_uint(fw_config.num_interfaces);
}

static MP_DEFINE_CONST_FUN_OBJ_0(interface_count_obj, interface_count);

/* Get MAC address for network interface */
static mp_obj_t interface_get_mac(mp_obj_t interface_idx_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    mp_obj_t tuple[MAC802_BYTES];
    for (uint8_t i = 0; i < MAC802_BYTES; i++) {
        tuple[i] = mp_obj_new_int_from_uint(fw_config.interfaces[interface_idx].mac_addr[i]);
    }

    return mp_obj_new_tuple(MAC802_BYTES, tuple);
}

static MP_DEFINE_CONST_FUN_OBJ_1(interface_get_mac_obj, interface_get_mac);

/* Get inteface name */
static mp_obj_t interface_get_name(mp_obj_t interface_idx_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint8_t len = strnlen(fw_config.interfaces[interface_idx].name, FW_MAX_INTERFACE_NAME_LEN);
    return mp_obj_new_str(fw_config.interfaces[interface_idx].name, len);
}

static MP_DEFINE_CONST_FUN_OBJ_1(interface_get_name_obj, interface_get_name);

static void interface_state_get(uint8_t interface_idx)
{
    microkit_mr_set(FW_INTERFACE_STATUS_ARG_INTERFACE, interface_idx);
    microkit_msginfo reply = microkit_ppcall(fw_config.router.routing_ch,
                                             microkit_msginfo_new(FW_INTERFACE_STATUS, FW_INTERFACE_STATUS_NUM_ARGS));
    if (microkit_msginfo_get_count(reply) != FW_INTERFACE_NUM_RET
        || microkit_mr_get(FW_INTERFACE_RET_ERR) != FW_INTERFACE_ERR_OKAY) {
        raise_error(OS_ERR_INTERNAL_ERROR);
    }
}

/* Get the current IP address, or zero if no lease. */
static mp_obj_t interface_get_ip(mp_obj_t interface_idx_in)
{
    mp_int_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    interface_state_get(interface_idx);
    return mp_obj_new_int_from_uint(microkit_mr_get(FW_INTERFACE_RET_IP));
}

static MP_DEFINE_CONST_FUN_OBJ_1(interface_get_ip_obj, interface_get_ip);

static mp_obj_t interface_get_net_state(mp_obj_t interface_idx_in)
{
    mp_int_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    interface_state_get(interface_idx);
    uint32_t ip = microkit_mr_get(FW_INTERFACE_RET_IP);
    uint8_t subnet = microkit_mr_get(FW_INTERFACE_RET_SUBNET);
    uint32_t gateway = microkit_mr_get(FW_INTERFACE_RET_GATEWAY);
    uint32_t dns = microkit_mr_get(FW_INTERFACE_RET_DNS);
    uint64_t expiry = microkit_mr_get(FW_INTERFACE_RET_LEASE_EXPIRY);
    bool dhcp = fw_config.interfaces[interface_idx].dhcp_client;

    mp_obj_t remaining = mp_const_none;
    if (dhcp && ip != 0 && expiry != 0) {
        uint64_t now = sddf_timer_time_now(timer_config.driver_id);
        remaining = mp_obj_new_int_from_ull(expiry > now ? (expiry - now) / NS_IN_S : 0);
    }

    mp_obj_t tuple[6] = {
        mp_obj_new_int_from_uint(ip),
        mp_obj_new_int_from_uint(subnet),
        mp_obj_new_int_from_uint(gateway),
        mp_obj_new_int_from_uint(dns),
        remaining,
        mp_obj_new_bool(dhcp),
    };
    return mp_obj_new_tuple(6, tuple);
}

static MP_DEFINE_CONST_FUN_OBJ_1(interface_get_net_state_obj, interface_get_net_state);

/* Add a route to the routing table for a network interface */
static mp_obj_t route_add(mp_uint_t n_args, const mp_obj_t *args)
{
    if (n_args != 4) {
        raise_error(OS_ERR_INVALID_ARGUMENTS);
        return mp_const_none;
    }

    uint8_t interface_idx = mp_obj_get_int(args[0]);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }
    uint32_t ip = mp_obj_get_int(args[1]);
    uint8_t subnet = mp_obj_get_int(args[2]);
    uint32_t next_hop = mp_obj_get_int(args[3]);
    microkit_mr_set(ROUTER_ADD_ARG_IP, ip);
    microkit_mr_set(ROUTER_ADD_ARG_SUBNET, subnet);
    microkit_mr_set(ROUTER_ADD_ARG_NEXT_HOP, next_hop);
    microkit_mr_set(ROUTER_ADD_ARG_INTERFACE, interface_idx);

    (void)microkit_ppcall(fw_config.router.routing_ch, microkit_msginfo_new(ROUTER_ADD_ROUTE, ROUTER_ADD_NUM_ARGS));
    fw_os_err_t os_err = fw_routing_err_to_os_err(microkit_mr_get(ROUTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_obj_new_int_from_uint(os_err);
    }

    return mp_obj_new_int_from_uint(os_err);
}

static MP_DEFINE_CONST_FUN_OBJ_VAR(route_add_obj, 4, route_add);

/* Delete a route from the interface routing table */
static mp_obj_t route_delete(mp_obj_t route_id_in)
{
    uint16_t route_id = mp_obj_get_int(route_id_in);
    microkit_mr_set(ROUTER_DELETE_ARG_ROUTE_ID, route_id);
    (void)microkit_ppcall(fw_config.router.routing_ch, microkit_msginfo_new(ROUTER_DEL_ROUTE, ROUTER_DELETE_NUM_ARGS));
    fw_os_err_t os_err = fw_routing_err_to_os_err(microkit_mr_get(ROUTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_obj_new_int_from_uint(os_err);
    }

    return mp_obj_new_int_from_uint(route_id);
}

static MP_DEFINE_CONST_FUN_OBJ_1(route_delete_obj, route_delete);

/* Enable or disable ICMP ping responses on an interface */
static mp_obj_t ping_response_set(mp_obj_t interface_idx_in, mp_obj_t enable_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }
    bool enable = mp_obj_is_true(enable_in);
    microkit_mr_set(ROUTER_PING_ARG_PING_STATE, enable ? 1 : 0);
    microkit_mr_set(ROUTER_PING_ARG_INTERFACE, interface_idx);

    microkit_msginfo msginfo = microkit_ppcall(fw_config.router.routing_ch,
                                               microkit_msginfo_new(ROUTER_SET_PING_RESPONSE, ROUTER_PING_NUM_ARGS));
    fw_os_err_t os_err = fw_routing_err_to_os_err(microkit_mr_get(ROUTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_const_none;
    }

    /* Store the state of the ping response */
    fw_interface_state[interface_idx].ping_enabled = enable;

    return mp_const_none;
}

static MP_DEFINE_CONST_FUN_OBJ_2(ping_response_set_obj, ping_response_set);

/* Get status of ICMP ping responses on an interface */
static mp_obj_t ping_response_get(mp_obj_t interface_idx_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    return mp_obj_new_bool(fw_interface_state[interface_idx].ping_enabled);
}

static MP_DEFINE_CONST_FUN_OBJ_1(ping_response_get_obj, ping_response_get);

/* Count the number of routes in an interface routing table */
static mp_obj_t route_count()
{
    return mp_obj_new_int_from_uint(fw_routing_table->size);
}

static MP_DEFINE_CONST_FUN_OBJ_0(route_count_obj, route_count);

/* Return nth route in the unified routing table */
static mp_obj_t route_get_nth(mp_obj_t route_idx_in)
{
    uint16_t route_idx = mp_obj_get_int(route_idx_in);
    if (route_idx >= fw_routing_table->size) {
        raise_error(OS_ERR_INVALID_ROUTE_NUM);
        return mp_const_none;
    }

    fw_routing_entry_t *entry = (fw_routing_entry_t *)(fw_routing_table->entries + route_idx);

    mp_obj_t tuple[5];
    tuple[0] = mp_obj_new_int_from_uint(route_idx);
    tuple[1] = mp_obj_new_int_from_uint(entry->ip);
    tuple[2] = mp_obj_new_int_from_uint(entry->subnet);
    tuple[3] = mp_obj_new_int_from_uint(entry->next_hop);
    tuple[4] = mp_obj_new_int_from_uint(entry->interface);
    return mp_obj_new_tuple(5, tuple);
}

static MP_DEFINE_CONST_FUN_OBJ_1(route_get_nth_obj, route_get_nth);

/* Add a rule to a filter on an interface */
static mp_obj_t rule_add(mp_uint_t n_args, const mp_obj_t *args)
{
    if (n_args != 11) {
        mp_raise_OSError(OS_ERR_INVALID_ARGUMENTS);
        return mp_const_none;
    }

    uint8_t interface_idx = mp_obj_get_int(args[0]);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t protocol = mp_obj_get_int(args[1]);
    uint32_t src_ip = mp_obj_get_int(args[2]);
    uint16_t src_port = mp_obj_get_int(args[3]);
    bool src_port_any = mp_obj_get_int(args[4]);
    uint8_t src_subnet = mp_obj_get_int(args[5]);
    uint32_t dst_ip = mp_obj_get_int(args[6]);
    uint16_t dst_port = mp_obj_get_int(args[7]);
    bool dst_port_any = mp_obj_get_int(args[8]);
    uint8_t dst_subnet = mp_obj_get_int(args[9]);
    uint8_t action = mp_obj_get_int(args[10]);

    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    if (!is_action_supported_for_filter(&fw_config.interfaces[interface_idx].filters[protocol_match], action)) {
        return mp_const_none;
    }

    microkit_mr_set(FILTER_ADD_ARG_ACTION, action);
    microkit_mr_set(FILTER_ADD_ARG_SRC_IP, src_ip);
    microkit_mr_set(FILTER_ADD_ARG_SRC_SUBNET, src_subnet);
    microkit_mr_set(FILTER_ADD_ARG_SRC_PORT, src_port);
    microkit_mr_set(FILTER_ADD_ARG_SRC_ANY_PORT, src_port_any);
    microkit_mr_set(FILTER_ADD_ARG_DST_IP, dst_ip);
    microkit_mr_set(FILTER_ADD_ARG_DST_SUBNET, dst_subnet);
    microkit_mr_set(FILTER_ADD_ARG_DST_PORT, dst_port);
    microkit_mr_set(FILTER_ADD_ARG_DST_ANY_PORT, dst_port_any);

    (void)microkit_ppcall(fw_config.interfaces[interface_idx].filters[protocol_match].ch,
                          microkit_msginfo_new(FILTER_ADD_RULE, FILTER_ADD_NUM_ARGS));
    fw_os_err_t os_err = filter_err_to_os_err(microkit_mr_get(FILTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_obj_new_int_from_uint(os_err);
    }

    uint16_t rule_id = microkit_mr_get(FILTER_RET_RULE_ID);
    return mp_obj_new_int_from_uint(rule_id);
}

static MP_DEFINE_CONST_FUN_OBJ_VAR(rule_add_obj, 11, rule_add);

/* Delete a filter on an interface */
static mp_obj_t rule_delete(mp_obj_t interface_idx_in, mp_obj_t rule_id_in, mp_obj_t protocol_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t rule_id = mp_obj_get_int(rule_id_in);
    uint16_t protocol = mp_obj_get_int(protocol_in);
    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    microkit_mr_set(FILTER_DELETE_ARG_RULE_ID, rule_id);
    (void)microkit_ppcall(fw_config.interfaces[interface_idx].filters[protocol_match].ch,
                          microkit_msginfo_new(FILTER_DEL_RULE, FILTER_DELETE_NUM_ARGS));
    fw_os_err_t os_err = filter_err_to_os_err(microkit_mr_get(FILTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_obj_new_int_from_uint(os_err);
    }

    return mp_obj_new_int_from_uint(rule_id);
}

static MP_DEFINE_CONST_FUN_OBJ_3(rule_delete_obj, rule_delete);

/* Get number of filter rules for a filter */
static mp_obj_t rule_count(mp_obj_t interface_idx_in, mp_obj_t protocol_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t protocol = mp_obj_get_int(protocol_in);
    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    return mp_obj_new_int_from_uint(fw_interface_state[interface_idx].filter_states[protocol_match].rule_table->size);
}

static MP_DEFINE_CONST_FUN_OBJ_2(rule_count_obj, rule_count);

/* Set interface filter default action */
static mp_obj_t filter_set_default_action(mp_obj_t interface_idx_in, mp_obj_t protocol_in, mp_obj_t action_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t protocol = mp_obj_get_int(protocol_in);
    uint8_t action = mp_obj_get_int(action_in);
    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    if (!is_action_supported_for_filter(&fw_config.interfaces[interface_idx].filters[protocol_match], action)) {
        return mp_const_none;
    }

    microkit_mr_set(FILTER_SET_DEFAULT_ARG_ACTION, action);
    (void)microkit_ppcall(fw_config.interfaces[interface_idx].filters[protocol_match].ch,
                          microkit_msginfo_new(FILTER_SET_DEFAULT_ACTION, FILTER_DEFAULT_NUM_ARGS));
    fw_os_err_t os_err = filter_err_to_os_err(microkit_mr_get(FILTER_RET_ERR));
    if (os_err != OS_ERR_OKAY) {
        raise_error(os_err);
        return mp_obj_new_int_from_uint(os_err);
    }

    return mp_obj_new_int_from_uint(os_err);
}

static MP_DEFINE_CONST_FUN_OBJ_3(filter_set_default_action_obj, filter_set_default_action);

/* Get interface filter default action */
static mp_obj_t filter_get_default_action(mp_obj_t interface_idx_in, mp_obj_t protocol_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t protocol = mp_obj_get_int(protocol_in);
    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    return mp_obj_new_int_from_uint(
        fw_interface_state[interface_idx].filter_states[protocol_match].rule_table->rules[DEFAULT_ACTION_IDX].action);
}

static MP_DEFINE_CONST_FUN_OBJ_2(filter_get_default_action_obj, filter_get_default_action);

/* Get the nth interface filter rule */
static mp_obj_t rule_get_nth(mp_obj_t interface_idx_in, mp_obj_t protocol_in, mp_obj_t rule_idx_in)
{
    uint8_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (!check_interface_index(interface_idx)) {
        return mp_const_none;
    }

    uint16_t protocol = mp_obj_get_int(protocol_in);
    uint16_t rule_idx = mp_obj_get_int(rule_idx_in);
    int8_t protocol_match = find_filter_index(interface_idx, protocol);
    if (protocol_match == FW_MAX_FILTERS) {
        return mp_const_none;
    }

    if (rule_idx == DEFAULT_ACTION_IDX
        || rule_idx >= fw_interface_state[interface_idx].filter_states[protocol_match].rule_table->size) {
        raise_error(OS_ERR_INVALID_RULE_NUM);
        return mp_const_none;
    }

    fw_rule_t *rule = (fw_rule_t *)(fw_interface_state[interface_idx].filter_states[protocol_match].rule_table->rules
                                    + rule_idx);
    mp_obj_t tuple[10];
    tuple[0] = mp_obj_new_int_from_uint(rule->rule_id);
    tuple[1] = mp_obj_new_int_from_uint(rule->src_ip);
    tuple[2] = mp_obj_new_int_from_uint(rule->src_port);
    tuple[3] = mp_obj_new_int_from_uint(rule->src_port_any);
    tuple[4] = mp_obj_new_int_from_uint(rule->dst_ip);
    tuple[5] = mp_obj_new_int_from_uint(rule->dst_port);
    tuple[6] = mp_obj_new_int_from_uint(rule->dst_port_any);
    tuple[7] = mp_obj_new_int_from_uint(rule->src_subnet);
    tuple[8] = mp_obj_new_int_from_uint(rule->dst_subnet);
    tuple[9] = mp_obj_new_int_from_uint(rule->action);
    return mp_obj_new_tuple(10, tuple);
}

static MP_DEFINE_CONST_FUN_OBJ_3(rule_get_nth_obj, rule_get_nth);

/* Validate before narrowing the Python integer to an interface index. */
static const fw_webserver_interface_config_t *dhcp_interface(mp_obj_t interface_idx_in)
{
    mp_int_t interface_idx = mp_obj_get_int(interface_idx_in);
    if (interface_idx < 0 || interface_idx >= fw_config.num_interfaces) {
        raise_error(OS_ERR_INVALID_INTERFACE);
        return NULL;
    }

    return &fw_config.interfaces[interface_idx];
}

/* Find the read-only lease table of an interface with a DHCP server. */
static const fw_dhcp_lease_t *dhcp_lease_table(const fw_webserver_interface_config_t *interface)
{
    if (interface->lease_table.vaddr == NULL || interface->lease_pool_size == 0) {
        raise_error(OS_ERR_NO_DHCP_SERVER);
        return NULL;
    }

    return interface->lease_table.vaddr;
}

static mp_obj_t dhcp_enabled(mp_obj_t interface_idx_in)
{
    const fw_webserver_interface_config_t *interface = dhcp_interface(interface_idx_in);
    return mp_obj_new_bool(interface->lease_table.vaddr != NULL && interface->lease_pool_size != 0);
}

static MP_DEFINE_CONST_FUN_OBJ_1(dhcp_enabled_obj, dhcp_enabled);

/* Count all reserved, bound and declined addresses, matching the status view. */
static mp_obj_t dhcp_lease_count(mp_obj_t interface_idx_in)
{
    const fw_webserver_interface_config_t *interface = dhcp_interface(interface_idx_in);
    const fw_dhcp_lease_t *leases = dhcp_lease_table(interface);
    uint16_t count = 0;
    for (uint16_t i = 0; i < interface->lease_pool_size; i++) {
        if (leases[i].state != DHCP_LEASE_STATE_FREE) {
            count++;
        }
    }

    return mp_obj_new_int_from_uint(count);
}

static MP_DEFINE_CONST_FUN_OBJ_1(dhcp_lease_count_obj, dhcp_lease_count);

/* Return the nth non-free lease. The server can reclaim entries between the
count and this call, so a missing entry returns None for the UI to skip. */
static mp_obj_t dhcp_lease_get_nth(mp_obj_t interface_idx_in, mp_obj_t lease_idx_in)
{
    const fw_webserver_interface_config_t *interface = dhcp_interface(interface_idx_in);
    const fw_dhcp_lease_t *leases = dhcp_lease_table(interface);
    mp_int_t lease_idx = mp_obj_get_int(lease_idx_in);
    if (lease_idx < 0 || lease_idx >= interface->lease_pool_size) {
        raise_error(OS_ERR_INVALID_LEASE_NUM);
        return mp_const_none;
    }

    uint16_t count = 0;
    for (uint16_t i = 0; i < interface->lease_pool_size; i++) {
        if (leases[i].state == DHCP_LEASE_STATE_FREE || count++ != lease_idx) {
            continue;
        }

        fw_dhcp_lease_t lease = leases[i];
        if (lease.state == DHCP_LEASE_STATE_FREE) {
            return mp_const_none;
        }

        uint32_t ip = htonl(ntohl(interface->lease_pool_start) + i);
        uint64_t now = sddf_timer_time_now(timer_config.driver_id);
        uint64_t remaining_s = lease.expiry > now ? (lease.expiry - now) / NS_IN_S : 0;

        mp_obj_t mac[MAC802_BYTES];
        for (uint8_t j = 0; j < MAC802_BYTES; j++) {
            mac[j] = mp_obj_new_int_from_uint(lease.mac_addr[j]);
        }

        mp_obj_t tuple[5];
        tuple[0] = mp_obj_new_int_from_uint(ip);
        tuple[1] = mp_obj_new_tuple(MAC802_BYTES, mac);
        tuple[2] = mp_obj_new_str(lease.hostname, strnlen(lease.hostname, DHCP_HOSTNAME_MAX_LEN));
        tuple[3] = mp_obj_new_int_from_uint(lease.state);
        tuple[4] = mp_obj_new_int_from_ull(remaining_s);
        return mp_obj_new_tuple(5, tuple);
    }

    return mp_const_none;
}

static MP_DEFINE_CONST_FUN_OBJ_2(dhcp_lease_get_nth_obj, dhcp_lease_get_nth);

static void wifi_put(mp_obj_t dict, const char *key, mp_obj_t value)
{
    mp_obj_dict_store(dict, mp_obj_new_str(key, strlen(key)), value);
}
static void wifi_put_uint(mp_obj_t dict, const char *key, uint64_t value)
{
    wifi_put(dict, key, mp_obj_new_int_from_ull(value));
}

static mp_obj_t wifi_settings(const ap_settings_t *s)
{
    mp_obj_t dict = mp_obj_new_dict(6);
    wifi_put(dict, "country", mp_obj_new_str((const char *)s->country, 2));
    wifi_put_uint(dict, "band", s->band);
    wifi_put_uint(dict, "channel", s->channel);
    wifi_put_uint(dict, "width", s->width);
    wifi_put(dict, "radio_enabled", mp_obj_new_bool(s->radio_enabled));
    wifi_put(dict, "ssid", mp_obj_new_str((const char *)s->ssid, s->ssid_len));
    return dict;
}

static mp_obj_t wifi_direction(const volatile wifi_link_direction_t *s)
{
    mp_obj_t dict = mp_obj_new_dict(6);
    wifi_put_uint(dict, "packets", s->packets);
    wifi_put_uint(dict, "bytes", s->bytes);
    wifi_put_uint(dict, "invalid", s->invalid);
    wifi_put_uint(dict, "no_buffer", s->no_buffer);
    wifi_put_uint(dict, "disabled", s->disabled);
    wifi_put_uint(dict, "queue_hwm", s->queue_hwm);
    return dict;
}

static mp_obj_t wifi_snapshot(mp_obj_t refresh)
{
    if (!fw_config.wifi_enabled) {
        return mp_const_none;
    }
    bool include_status = mp_obj_is_true(refresh);
    microkit_ppcall(fw_config.ap_control_ch, microkit_msginfo_new(include_status ? WIFI_REFRESH : WIFI_GET_CONFIG, 0));
    const ap_state_t *state = fw_config.ap_state.vaddr;
    mp_obj_t dict = mp_obj_new_dict(0);
    wifi_put(dict, "busy", mp_obj_new_bool(state->flags & AP_SHARED_BUSY));
    wifi_put(dict, "ready", mp_obj_new_bool(state->flags & AP_SHARED_CAPABILITIES_VALID));
    wifi_put_uint(dict, "flags", state->flags);
    wifi_put(dict, "config", wifi_settings(&state->config));
    if (!include_status) {
        const ap_capabilities_t *caps = &state->capabilities;
        mp_obj_t capabilities = mp_obj_new_dict(2);
        wifi_put(capabilities, "country", mp_obj_new_str((const char *)caps->country, 2));
        mp_obj_t options = mp_obj_new_list(0, NULL);
        for (size_t i = 0; i < caps->option_count; i++) {
            const ap_radio_option_t *option = &caps->options[i];
            mp_obj_t entry = mp_obj_new_dict(3);
            wifi_put_uint(entry, "band", option->band);
            wifi_put_uint(entry, "channel", option->channel);
            wifi_put_uint(entry, "width", option->width);
            mp_obj_list_append(options, entry);
        }
        wifi_put(capabilities, "options", options);
        wifi_put(dict, "capabilities", capabilities);
        return dict;
    }
    const volatile wifi_link_stats_t *link = fw_config.wifi_link_stats.vaddr;
    uint64_t now = sddf_timer_time_now(timer_config.driver_id);
    bool valid = (state->flags & AP_SHARED_STATE_VALID) && state->fetched_ns <= now;
    uint64_t age = valid ? (now - state->fetched_ns) / 1000000ULL : 0;
    wifi_put_uint(dict, "operation", state->operation);
    wifi_put_uint(dict, "last_result", state->last_result);
    wifi_put_uint(dict, "control_result", state->control_result);
    wifi_put_uint(dict, "interface", fw_config.wifi_interface);
    wifi_put(dict, "age_ms", valid ? mp_obj_new_int_from_ull(age) : mp_const_none);
    wifi_put(dict, "stale", mp_obj_new_bool(!valid || age > 10000 || (state->flags & AP_SHARED_STATE_STALE)));
    const ap_status_t *s = &state->status;
    mp_obj_t status = mp_obj_new_dict(13);
    wifi_put_uint(status, "state", s->state);
    wifi_put_uint(status, "ap_uptime_s", s->ap_uptime_s);
    wifi_put_uint(status, "freq_mhz", s->freq_mhz);
    wifi_put_uint(status, "station_count", s->station_count);
    wifi_put_uint(status, "last_error_code", s->last_error_code);
    wifi_put_uint(status, "band", s->band);
    wifi_put_uint(status, "channel", s->channel);
    wifi_put_uint(status, "width", s->width);
    wifi_put_uint(status, "flags", s->flags);
    wifi_put(status, "ssid", mp_obj_new_str((const char *)s->ssid, s->ssid_len));
    wifi_put(status, "bssid", mp_obj_new_bytes(s->bssid, sizeof(s->bssid)));
    wifi_put(status, "country", mp_obj_new_str((const char *)s->country, 2));
    wifi_put(dict, "status", status);
    mp_obj_t stations = mp_obj_new_list(0, NULL);
    for (size_t i = 0; i < state->station_valid; i++) {
        const ap_station_t *station = &state->stations[i];
        mp_obj_t entry = mp_obj_new_dict(4);
        wifi_put(entry, "mac", mp_obj_new_bytes(station->mac, sizeof(station->mac)));
        wifi_put(entry, "signal_dbm",
                 station->flags & AP_STATION_SIGNAL_VALID ? mp_obj_new_int(station->signal_dbm) : mp_const_none);
        wifi_put(entry, "rx_bytes",
                 station->flags & AP_STATION_RX_BYTES_VALID ? mp_obj_new_int_from_ull(station->rx_bytes)
                                                            : mp_const_none);
        wifi_put(entry, "tx_bytes",
                 station->flags & AP_STATION_TX_BYTES_VALID ? mp_obj_new_int_from_ull(station->tx_bytes)
                                                            : mp_const_none);
        mp_obj_list_append(stations, entry);
    }
    wifi_put(dict, "stations", stations);
    mp_obj_t native = mp_obj_new_dict(5);
    wifi_put(native, "enabled", mp_obj_new_bool(link->enabled));
    wifi_put_uint(native, "queue_errors", link->queue_errors);
    wifi_put(native, "rx", wifi_direction(&link->rx));
    wifi_put(native, "tx", wifi_direction(&link->tx));
    wifi_put(dict, "link", native);
    return dict;
}
static MP_DEFINE_CONST_FUN_OBJ_1(wifi_snapshot_obj, wifi_snapshot);

static mp_obj_t wifi_value(mp_obj_t dict, const char *key)
{
    mp_map_elem_t *entry = mp_map_lookup(mp_obj_dict_get_map(dict), mp_obj_new_str(key, strlen(key)), MP_MAP_LOOKUP);
    return entry ? entry->value : MP_OBJ_NULL;
}

static bool wifi_number(mp_obj_t dict, const char *key, uint8_t minimum, uint8_t maximum, uint8_t *number)
{
    mp_obj_t value = wifi_value(dict, key);
    if (value == MP_OBJ_NULL || !mp_obj_is_int(value) || value == mp_const_true || value == mp_const_false) {
        return false;
    }
    mp_int_t integer = mp_obj_get_int(value);
    if (integer < minimum || integer > maximum) {
        return false;
    }
    *number = integer;
    return true;
}

static mp_obj_t wifi_config_set(mp_obj_t values)
{
    if (!fw_config.wifi_enabled) {
        return mp_obj_new_int(WIFI_PP_UNAVAILABLE);
    }
    if (!mp_obj_is_type(values, &mp_type_dict)) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    ap_config_ipc_t request = { 0 };
    if (!wifi_number(values, "band", 0, AP_BAND_COUNT - 1, &request.config.settings.band)
        || !wifi_number(values, "channel", 1, UINT8_MAX, &request.config.settings.channel)
        || !wifi_number(values, "width", 0, AP_WIDTH_COUNT - 1, &request.config.settings.width)) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    mp_obj_t enabled = wifi_value(values, "radio_enabled");
    if (enabled != mp_const_true && enabled != mp_const_false) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    request.config.settings.radio_enabled = enabled == mp_const_true;
    size_t length;
    mp_obj_t country = wifi_value(values, "country");
    mp_obj_t ssid = wifi_value(values, "ssid");
    if (country == MP_OBJ_NULL || ssid == MP_OBJ_NULL || !mp_obj_is_str(country) || !mp_obj_is_str(ssid)) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    const char *text = mp_obj_str_get_data(country, &length);
    if (length != 2) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    memcpy(request.config.settings.country, text, 2);
    text = mp_obj_str_get_data(ssid, &length);
    if (!length || length > AP_SSID_MAX_LEN) {
        return mp_obj_new_int(WIFI_PP_INVALID);
    }
    request.config.settings.ssid_len = length;
    memcpy(request.config.settings.ssid, text, length);
    mp_obj_t password = wifi_value(values, "passphrase");
    if (password != MP_OBJ_NULL) {
        if (!mp_obj_is_str(password)) {
            return mp_obj_new_int(WIFI_PP_INVALID);
        }
        text = mp_obj_str_get_data(password, &length);
        if (length < 8 || length > AP_PASSPHRASE_MAX_LEN) {
            return mp_obj_new_int(WIFI_PP_INVALID);
        }
        request.config.passphrase_len = length;
        memcpy(request.config.passphrase, text, length);
    }
    for (size_t i = 0; i < AP_CONFIG_MR_COUNT; i++) {
        microkit_mr_set(i, request.words[i]);
    }
    microkit_msginfo reply = microkit_ppcall(fw_config.ap_control_ch,
                                             microkit_msginfo_new(WIFI_CONFIG_SET, AP_CONFIG_MR_COUNT));
    return mp_obj_new_int(microkit_msginfo_get_label(reply));
}
static MP_DEFINE_CONST_FUN_OBJ_1(wifi_config_set_obj, wifi_config_set);

static mp_obj_t wifi_disable(void)
{
    if (!fw_config.wifi_enabled) {
        return mp_obj_new_int(WIFI_PP_UNAVAILABLE);
    }
    microkit_msginfo reply = microkit_ppcall(fw_config.ap_control_ch, microkit_msginfo_new(WIFI_DISABLE, 0));
    return mp_obj_new_int(microkit_msginfo_get_label(reply));
}
static MP_DEFINE_CONST_FUN_OBJ_0(wifi_disable_obj, wifi_disable);

static const mp_rom_map_elem_t lions_firewall_module_globals_table[] = {
    { MP_ROM_QSTR(MP_QSTR_wifi_snapshot), MP_ROM_PTR(&wifi_snapshot_obj) },
    { MP_ROM_QSTR(MP_QSTR_wifi_config_set), MP_ROM_PTR(&wifi_config_set_obj) },
    { MP_ROM_QSTR(MP_QSTR_wifi_disable), MP_ROM_PTR(&wifi_disable_obj) },
    { MP_OBJ_NEW_QSTR(MP_QSTR___name__), MP_ROM_QSTR(MP_QSTR_lions_firewall) },
    { MP_ROM_QSTR(MP_QSTR_interface_ip_get), MP_ROM_PTR(&interface_get_ip_obj) },
    { MP_ROM_QSTR(MP_QSTR_interface_net_state_get), MP_ROM_PTR(&interface_get_net_state_obj) },
    { MP_ROM_QSTR(MP_QSTR_route_delete), MP_ROM_PTR(&route_delete_obj) },
    { MP_ROM_QSTR(MP_QSTR_route_get_nth), MP_ROM_PTR(&route_get_nth_obj) },
    { MP_ROM_QSTR(MP_QSTR_ping_response_set), MP_ROM_PTR(&ping_response_set_obj) },
    { MP_ROM_QSTR(MP_QSTR_ping_response_get), MP_ROM_PTR(&ping_response_get_obj) },
    { MP_ROM_QSTR(MP_QSTR_rule_delete), MP_ROM_PTR(&rule_delete_obj) },
    { MP_ROM_QSTR(MP_QSTR_rule_get_nth), MP_ROM_PTR(&rule_get_nth_obj) },
    { MP_ROM_QSTR(MP_QSTR_interface_mac_get), MP_ROM_PTR(&interface_get_mac_obj) },
    { MP_ROM_QSTR(MP_QSTR_interface_count_get), MP_ROM_PTR(&interface_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_interface_name_get), MP_ROM_PTR(&interface_get_name_obj) },
    { MP_ROM_QSTR(MP_QSTR_route_add), MP_ROM_PTR(&route_add_obj) },
    { MP_ROM_QSTR(MP_QSTR_route_count), MP_ROM_PTR(&route_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_rule_add), MP_ROM_PTR(&rule_add_obj) },
    { MP_ROM_QSTR(MP_QSTR_rule_count), MP_ROM_PTR(&rule_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_filter_get_default_action), MP_ROM_PTR(&filter_get_default_action_obj) },
    { MP_ROM_QSTR(MP_QSTR_filter_set_default_action), MP_ROM_PTR(&filter_set_default_action_obj) },
    { MP_ROM_QSTR(MP_QSTR_dhcp_enabled), MP_ROM_PTR(&dhcp_enabled_obj) },
    { MP_ROM_QSTR(MP_QSTR_dhcp_lease_count), MP_ROM_PTR(&dhcp_lease_count_obj) },
    { MP_ROM_QSTR(MP_QSTR_dhcp_lease_get_nth), MP_ROM_PTR(&dhcp_lease_get_nth_obj) },
};

static MP_DEFINE_CONST_DICT(lions_firewall_module_globals, lions_firewall_module_globals_table);

const mp_obj_module_t lions_firewall_module = {
    .base = { &mp_type_module },
    .globals = (mp_obj_dict_t *)&lions_firewall_module_globals,
};

MP_REGISTER_MODULE(MP_QSTR_lions_firewall, lions_firewall_module);
