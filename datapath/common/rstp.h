/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_RSTP_H
#define NOSAIC_RSTP_H

#include <stdio.h>
#include <stddef.h>

/*
 * Rapid spanning tree (IEEE 802.1D-2004 clause 17, originally 802.1w), one
 * instance for every user VLAN. switchapi 1.4.
 *
 * It runs on switched interfaces only -- ports and LAGs that are members of a
 * VLAN -- keyed exactly as vlan.c keys them: a port by its tap index, a LAG
 * by NOSAIC_MAX_TAPS + its number. Every user VLAN sits in one spanning-tree
 * group of the chip's, and an interface's state is written there for each of
 * its ports.
 */
#ifndef NOSAIC_RSTP_NO_BCM
int  nosaic_rstp_start(int unit);
#else
/*
 * Without the Broadcom SDK (NOSAIC_RSTP_NO_BCM): the datapath does the chip
 * calls. A state is one of NOSAIC_STP_*; nosaic_rstp_port_state() returns
 * them too.
 */
enum { NOSAIC_STP_BLOCK = 1, NOSAIC_STP_LEARN = 2, NOSAIC_STP_FORWARD = 3 };
struct nosaic_rstp_host {
	int  (*link)(int port);                 /* 1 when the port has link */
	int  (*speed)(int port);                /* Mb/s; 0 when not known */
	void (*state)(int port, int state);     /* in the user VLANs' group */
	void (*flush)(int port);                /* forget what it learned */
	void (*vlan)(int vid);                  /* a user VLAN joins the group */
};
/* group: the chip's spanning-tree group the user VLANs are in. */
int  nosaic_rstp_start_host(const struct nosaic_rstp_host *host, int group);
/* A received frame. 1 when it was a BPDU, taken (or dropped); 0 otherwise. */
int  nosaic_rstp_input(int port, const unsigned char *frame, int len);
#endif

/* The contract calls. 0, -1 with a reason in err, or -2 for unsupported. */
int  nosaic_rstp_set(int enabled, int priority, int hello, int fwd_delay, int max_age,
		     char *err, size_t errlen);
int  nosaic_rstp_port(const char *name, int edge, int cost, int priority, int bpdu_guard,
		      int root_guard, char *err, size_t errlen);
void nosaic_rstp_query(FILE *out);
int  nosaic_rstp_supported(void);

/*
 * For vlan.c. An interface became switched (1) or routed again (0); a user
 * VLAN was created and has to join the spanning tree's group.
 */
void nosaic_rstp_iface(int key, int switched);
void nosaic_rstp_vlan(int vid);

/*
 * The state a port must have in the user VLANs' group: BCM_STG_STP_FORWARD
 * (NOSAIC_STP_FORWARD)
 * when spanning tree is off, otherwise its interface's state. Lock-free.
 */
int  nosaic_rstp_port_state(int port);
/* Whether the CPU may send a switched frame out of this port. Lock-free. */
int  nosaic_rstp_forwarding(int port);

#endif
