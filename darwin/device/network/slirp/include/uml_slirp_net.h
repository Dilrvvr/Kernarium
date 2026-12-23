/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UML_SLIRP_NET_H
#define UML_SLIRP_NET_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The SLiRP user-mode network provider, as a launcher hands it to the
 * emulator's network operations. A context comes from uml_slirp_net_create
 * and is released by uml_slirp_net_destroy, after uml_slirp_net_stop. The
 * other calls return a negative value on failure. */
void *uml_slirp_net_create(void);
void uml_slirp_net_destroy(void *context);
int uml_slirp_net_add_forward(void *context, const char *specification);
int uml_slirp_net_open(void *context, unsigned char mac[6], unsigned int *mtu);
/* Sets the hardware address uml_slirp_net_open reports from the next call on,
 * in place of the default 52:54:00:12:34:56. Returns 0, or -EINVAL for a
 * multicast address, an all-zero one or 52:55:0a:00:02:xx, which the router
 * and servers of the user network answer from. A caller that never calls it
 * keeps the default. */
int uml_slirp_net_set_mac(void *context, const unsigned char mac[6]);
/* Sets the service types, such as "_ipp._tcp,_scanner._tcp", whose multicast
 * DNS questions the guest gets answered from the host's DNS service discovery.
 * A null or empty list, the default, answers none: the guest's multicast stays
 * on the virtual link. A change takes effect at once, also while the link is
 * open, and lasts across stop and open. Returns 0, or -EINVAL for a list with a
 * malformed entry or more than 64 types. */
int uml_slirp_net_set_discovery(void *context, const char *types);
/* The descriptor that is readable while received frames wait. A caller only
 * watches it and never reads from it: the provider counts the bytes in it, and
 * uml_slirp_net_read takes them. */
int uml_slirp_net_irq_fd(void *context);
int uml_slirp_net_read(void *context, void *buffer, size_t capacity);
int uml_slirp_net_write(void *context, const void *buffer, size_t length);
void uml_slirp_net_stop(void *context);

enum {
    UML_PORT_FORWARD_TCP = 1,
    UML_PORT_FORWARD_UDP = 2,
    UML_PORT_FORWARD_LIMIT = 16,
};

/* An app forward always targets the guest's Ethernet address. */
typedef struct uml_port_forward {
    uint64_t id;
    uint16_t host_port;
    uint16_t guest_port;
    uint8_t protocols;
    uint8_t enabled;
    uint8_t external;
} uml_port_forward;

typedef struct uml_port_forward_state {
    uml_port_forward forward;
    /* Zero when listening or inactive, otherwise a positive errno. */
    int error;
    uint8_t failed_protocol;
    uint8_t listening;
} uml_port_forward_state;

/* A null before value adds an entry. A null after value deletes it.
 * A zero result commits the record. A negative result leaves it as it was.
 * The detail describes a refused bind, or a committed change awaiting a
 * retry, when supplied. */
int uml_slirp_net_change_port_forward(void *context,
    const uml_port_forward *before, const uml_port_forward *after,
    uml_port_forward_state *detail);
int uml_slirp_net_enable_port_forwards(void *context, int enabled);
int uml_slirp_net_set_port_forward_gate(void *context, int open,
    int keep_connections);
/* The asynchronous form lets a caller serialize gate writes with its own
 * lifecycle lock and then wait outside that lock. Zero needs no wait. */
uint64_t uml_slirp_net_begin_port_forward_gate(void *context, int open,
    int keep_connections);
int uml_slirp_net_wait_port_forward_gate(void *context, uint64_t revision);
int uml_slirp_net_check_port_forwards(void *context);
/* Fills up to capacity entries and optionally reports the master switch.
 * Returns the number of saved entries. */
int uml_slirp_net_port_forward_states(void *context,
    uml_port_forward_state *states, size_t capacity, int *master_enabled);

/* What the provider has counted since uml_slirp_net_create, numbers only:
 * never an address, a port or a name. The fields are the NetworkCounts of the
 * provider (network_counters.hpp), which says what each one counts. A reader
 * that wants one guest session's share subtracts the reading it took when the
 * session began. */
typedef struct uml_slirp_net_counters {
    uint64_t dns_answered;
    uint64_t dns_policy_denied;
    uint64_t dns_timed_out;
    uint64_t dns_failed;
    uint64_t dhcp_discovers;
    uint64_t dhcp_requests;
    uint64_t dhcp_acks;
    uint64_t tcp_attempts;
    uint64_t tcp_established;
    uint64_t tcp_unreachable;
    uint64_t tcp_reset;
} uml_slirp_net_counters;

/* Fills `counters`; returns 0, or -EINVAL for a null argument. Any thread; it
 * takes no lock and allocates nothing. */
int uml_slirp_net_read_counters(void *context, uml_slirp_net_counters *counters);

#ifdef __cplusplus
}
#endif

#endif
