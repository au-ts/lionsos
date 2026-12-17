<!--
     Copyright 2026, UNSW
     SPDX-License-Identifier: CC-BY-SA-4.0
-->

# TCP Connection Tracking

This document describes how the firewall's TCP filter tracks connections. It
covers the design, the data shared between filters and how that sharing is
synchronised, and the limits of the current implementation.

The code lives in:

- [`include/lions/firewall/tcp_filter.h`](/include/lions/firewall/tcp_filter.h):
  the instance table, connection state and packet checks.
- [`examples/firewall/filters/tcp_filter.c`](/examples/firewall/filters/tcp_filter.c):
  packet handling, timeouts and rule removal.

## Background

Each network interface has one filter per protocol. A filter matches each
packet against its rules, and a **connect** rule allows traffic out and lets
the matching return traffic back in on another interface. To do this, the
filter which matched the connect rule creates an **instance** in its instance
table. The filters on other interfaces (its **neighbours**) map that table, and
permit return traffic which matches an instance.

The ICMP and UDP filters still work this way: any packet matching a connect
rule creates an instance, and any reply matching it is let through. Before this
change the TCP filter did the same, so a single packet of any kind opened a
connection, and any packet with the right addresses and ports was let through
in either direction.

The TCP filter now follows each connection through the TCP protocol:

- only a syn can open a connection.
- the three-way handshake must complete before data is allowed.
- sequence and acknowledgement numbers must lie within each side's window.
- fins close the connection, after which only retransmissions and acks are
  allowed.
- a rst is only accepted if its sequence number is one the other side expects,
  and it ends the connection.
- idle connections time out, with timeouts depending on the connection's state.

## Terms

- **Owner**: the filter which matched the connect rule and created the
  instance, on the interface the connection was opened from.
- **Neighbour**: a filter on another interface which receives the return
  traffic.
- **Internal side**: the endpoint whose packets the owner receives.
- **External side**: the endpoint whose packets the neighbour receives.

## Instance table

Each TCP filter has one table, in a memory region it maps read-write. Every
neighbour also maps it read-write, as the neighbour records its side of the
connection in the instance. Keeping both sides in one instance means each
filter checks a packet against both sides' state with a single lookup, and the
owner can work out the connection's state when deciding whether it has timed
out. The table holds 1024 instances of 72 bytes each, set by
`tcp_filter_instances_buffer` in
[`pyfw/constants.py`](/examples/firewall/pyfw/constants.py).

The table is a hash table with open addressing and linear probing, so a lookup
is usually a few slots rather than a scan of the table. The generic instance
table used by ICMP and UDP is searched linearly, which would be too slow for the
number of TCP connections a firewall may see.

Each slot is in one of three states:

| State | Meaning |
|---|---|
| `FW_TCP_SLOT_EMPTY` | Never used, or cleaned up. A lookup stops here. |
| `FW_TCP_SLOT_VALID` | Holds a connection. |
| `FW_TCP_SLOT_DELETED` | Connection removed. A lookup continues past it. |

Removed connections become deleted slots rather than empty ones, as emptying a
slot would cut off any connection placed after it on the same probe sequence. A
deleted slot is reused for a new connection once `FW_TCP_REUSE_GRACE_NS` (20
seconds) has passed, so a neighbour which found the connection just before it
was removed is never still using the slot when it is overwritten. Each tick,
`fw_tcp_filter_clear_deleted` turns deleted slots followed by an empty slot back
into empty slots, to keep lookups short.

The hash is FNV-1a over the connection's addresses and ports, seeded on start
up from the time and the interface. The seed isn't secret, it only means
filters and boots don't all place connections the same way.

### Instance contents

An instance holds the connection's addresses and ports as the owner sees them,
the id of the rule which created it, the time of its last permitted packet, and
the tracking state of each side:

| Field | Meaning |
|---|---|
| `flags` | Syn, ack, fin and rst of the side's last packet. Fin and rst stay set once sent. |
| `wscale` | Window scale option from the side's syn, or none. Windows are only scaled if both sides sent it. |
| `seq` | Sequence number of the last packet, or of the fin once sent. |
| `ack` | Highest acknowledgement number sent. |
| `end` | Highest sequence number sent, plus one. |
| `max_win` | Largest window the side has advertised. |
| `granted_end` | Acknowledgement number plus window: how far the other side may send. |

## Connection state

The connection state isn't stored. `fw_tcp_conn_state` works it out from the
flags of both sides each time a packet arrives, from the perspective of the
filter handling the packet. "Sent" means this filter's side sent it, "seen"
means the other side did.

| State | Flags | Packets allowed from this side |
|---|---|---|
| `TCP_SYN_SENT` | This side sent a syn | Retransmitted syn |
| `TCP_SYN_SEEN` | Other side sent a syn | Syn-ack, or a syn (simultaneous open) |
| `TCP_SYN_BOTH` | Both sent a syn | Syn-ack repeating this side's syn |
| `TCP_SYNACK_SENT` | This side sent a syn-ack | Retransmitted syn-ack |
| `TCP_SYNACK_SEEN` | Other side sent a syn-ack | Final handshake ack, or a syn-ack (simultaneous open) |
| `TCP_ESTABLISHED` | Handshake complete | Data and acks within the windows |
| `TCP_FIN_SENT` | This side sent a fin | Retransmissions and acks |
| `TCP_FIN_SEEN` | Other side sent a fin | Data, acks and this side's fin |
| `TCP_FINACK_SENT` / `TCP_FINACK_SEEN` | Both sent a fin, not both acknowledged | Retransmissions and acks |
| `TCP_CLOSED` | Both fins acknowledged | Retransmissions and acks |
| `TCP_RESET` | Either side sent a valid rst | Nothing |

Some packets are checked before the state:

1. A rst is checked by `fw_tcp_rst_valid`. Its sequence number must be the next
   one the other side expects.
2. A retransmitted syn or syn-ack is allowed until its sender sends anything
   else.
3. A syn from the internal side on a closed or reset connection replaces it,
   so a client can reuse its port.

### Window checks

`fw_tcp_in_window` checks that a packet's data starts within the window the
receiver has granted, doesn't end before the oldest data the receiver could
still accept, and acknowledges only data that has been sent and isn't older
than a window. Sequence numbers wrap at 2^32, so they are compared with serial
number arithmetic (`fw_tcp_seq_before` and `fw_tcp_seq_after`).

Acks may lag up to `FW_TCP_MIN_ACK_WINDOW` (66000) behind the data sent, even if
the windows seen so far are smaller. This allows for windows which grew before
the firewall saw them.

## Timeouts

TCP filters are timer clients. Every `TCP_TICK_NS` (10 seconds) each filter
updates its clock and removes its instances which have been idle for longer
than their state's timeout:

| State | Timeout | Reason |
|---|---|---|
| Syn sent | 2 minutes | Long enough for a client to retry its syn several times. |
| Syn-ack sent | 30 seconds | A real client answers quickly. |
| Established | 24 hours | Long-lived idle connections are common. |
| One side closed | 15 minutes | The other side may keep sending (half close). |
| Both sides closed | 45 seconds | Only the last acks are expected. |
| Closed or reset | 90 seconds | Lets late retransmissions through. |

Once the table is more than 60% full, timeouts shrink linearly, reaching a
third of their normal length when the table is full, so idle connections make
room for new ones. No timeout is shorter than three ticks, for the reason given
in [Expiry](#expiry). If the table is still full, syns for new connections are
dropped until instances time out.

Timestamps only change every tick, so timeouts are accurate to about one tick.

Each tick the filter scans its table for timed out instances, stopping once it
has seen every valid instance. Removing a connect rule scans the table the same
way. With 1024 slots this is cheap. A much larger table would want to spread
the scan over several ticks, or keep a list of instances per rule.

## Rule changes

When a connect rule is removed, or the default action stops being connect, the
connections it created are removed. The generic `fw_filter_remove_rule` and
`fw_filter_update_default_action` remove instances from the generic instance
table, which has a different layout. The TCP filter instead calls
`fw_filter_remove_rule_entry` and `fw_filter_set_default_action`, which only
change the rule table, and then removes its own instances.

Rule matching was split out of `fw_filter_find_action` into
`fw_filter_match_rule`, so the TCP filter can check its own tables first and
then match rules. `fw_filter_find_action` is unchanged for the other filters.

## Sharing instances between filters

Filters are separate protection domains, which may run on different cores at
the same time, and they share instances through memory. Most fields have a
single writer. The two exceptions, `external_iface` and `timestamp`, are covered
in [Claiming return traffic](#claiming-return-traffic) and [Expiry](#expiry).

| Field | Written by |
|---|---|
| Addresses, ports, `rule_id`, `slot_state` | Owner |
| Internal side | Owner |
| External side | The neighbour which has claimed the instance |
| `external_iface` | Each neighbour, once, through a compare and swap |
| `timestamp` | Owner and neighbour |

Every other access is a read by the other filter. The rules below make sure no
filter reads a field while another writes it, and that what it reads is
consistent enough to make decisions with.

### Publishing an instance

The owner fills in a new instance while its slot isn't valid, so no neighbour
reads it. It then stores `FW_TCP_SLOT_VALID` with release. Neighbours load
`slot_state` with acquire before reading the other fields, so a neighbour which
sees a valid slot also sees the connection details written before it.

### Tracking state

Each side's tracking state is only read with `fw_tcp_read_side` and written with
`fw_tcp_write_side`. Every field is accessed atomically, so a read never
overlaps a write. The writer stores `flags` last with release, and the reader
loads it first with acquire, so the reader sees the fields belonging to those
flags or fields from a later packet. Reading a later packet's fields is the same
as that packet having arrived slightly earlier. The fields the other side
checks only move forward, or are fixed once a fin is sent, so this is safe.

A filter takes a copy of both sides, checks the packet against the copies,
then writes back its own side.

### Claiming return traffic

Return traffic could arrive at more than one neighbour, for example with three
interfaces. The first neighbour to accept a return packet claims the instance
by swapping its interface into `external_iface`, and from then on only that
neighbour writes the external side. Return traffic arriving on any other
interface is dropped. Nothing is published with the claim, so it uses relaxed
ordering.

### Expiry

The owner may decide to remove an idle instance at the same moment a neighbour
permits a packet for it. Without care, the owner removes the connection just
after the neighbour lets a packet through, and the connection then breaks.

The two sides synchronise through `timestamp` and `slot_state`:

- The neighbour, in `fw_tcp_filter_touch_instance`, stores the new timestamp
  and then loads `slot_state`. If the instance has been deleted it drops the
  packet.
- The owner, in `fw_tcp_filter_expire_instance`, stores `FW_TCP_SLOT_DELETED`
  and then loads the timestamp. If the timestamp has changed since it decided
  the instance timed out, it makes the slot valid again and keeps the instance.

Each side stores one location and then loads the other, so with weaker memory
orderings both loads could miss the other side's store. All four accesses are
sequentially consistent, which guarantees at least one side sees the other's
store. Either the owner keeps the connection, or the neighbour drops the packet
and the connection is removed. A dropped packet is retransmitted by TCP.

The owner tells a new timestamp from the old one by comparing values, so the two
must differ. A neighbour's clock is at most one tick behind the owner's, and an
instance must be idle for at least three ticks before it times out, so a
neighbour's timestamp is always newer.

A stress test written while developing this, which is not in the repository,
ran the two sides on separate threads on an x86 host two million times. The
bad outcome happened 430,580 times with the previous design (no check by the
neighbour), 12,799 times with release and acquire ordering, and never with
sequentially consistent ordering.

Removing an instance for any other reason, such as its rule being removed,
stores `FW_TCP_SLOT_DELETED` with release. A neighbour part way through a packet
may still forward it, which is the same as the packet arriving just before the
removal.

### Atomic operations

On AArch64, read-modify-write atomics such as compare and swap would otherwise
be compiled as calls into a runtime library. sDDF's toolchain makefiles pass
`-mno-outline-atomics`, so they are compiled inline. The only read-modify-write
operation used is the compare and swap that claims an instance.

## Assumptions

- No filter stalls for longer than `FW_TCP_REUSE_GRACE_NS` (20 seconds) while
  handling a packet. A neighbour holds a pointer to an instance only for the
  length of one packet.
- Each filter's clock is at most one tick behind the others, as all read the
  same timer.

## Limitations

- IP fragments aren't reassembled, so fragmented TCP packets are dropped, even
  under allow rules.
- Return traffic is only accepted on the interface which first received it.
- A connection which was open before its instance existed, for example
  across a firewall reboot, can't be picked up part way through and is
  dropped.
- Timeouts and rule removal scan the whole table. This is fine at 1024 slots,
  but not for much larger tables.
