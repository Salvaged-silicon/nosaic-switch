/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_TAPBRIDGE_H
#define NOSAIC_TAPBRIDGE_H

/* The most taps one datapath can have.
 *
 * ⚠ EXPORTED SO CALLERS STOP INVENTING THEIR OWN, SMALLER ONE.
 *
 * nosaic_tap_start() below refuses rather than truncates, on the reasoning
 * that silently dropping taps produces a switch that is short some ports for
 * no stated reason. That protection is worthless if the caller has already
 * truncated to fill a fixed array: both td2 and td2p sized theirs at 8 and
 * stopped scanning properties at 8, so a board declaring all 54 of its ports
 * got 8, silently, and the network service then waited out its full deadline
 * for interfaces that were never going to be made.
 */
#define NOSAIC_MAX_TAPS 132

/* One hardware port presented to Linux under a name. */
struct tap_spec {
	const char *name;
	int         port;
	/* A dedicated VLAN for this routed port, or 0 to leave the port as it is.
	 * Without one the chip tags what it sends and a routed neighbour drops it
	 * -- counted as both received and dropped at the far end. */
	int         vlan;
	/* Interface MTU, or 0 for whatever the kernel gives a new tap. It has to
	 * match the neighbour: OSPF carries the MTU in its database description
	 * packets and refuses an adjacency when the two disagree, leaving it
	 * stuck in ExStart with no message saying why. */
	int         mtu;
};

/* Create the taps and start receiving. Returns how many were created. */
/*
 * A board's own test for "this port really has link", for boards where the
 * SDK's link status alone is not one.
 *
 * On a board with external PHYs every copper port can report link with the
 * driver bound, cable or not -- "Link Up with Speed 0M!" -- so a diagnostic
 * gated on link alone fires for every unconnected port. Measured on a
 * 7050TX-64: 42 of 52 ports matched every interval, against one real fault.
 * A detector with that signal-to-noise is worse than none, because the one
 * line that matters is invisible in the other forty-one.
 *
 * The board supplies the discriminator because only it has one, and asking
 * the SDK per port per interval is not an option: a naive speed sweep across
 * 48 external PHYs is the exact call pattern that once killed copper receive
 * on that board. A board that already tracks "link AND a real negotiated
 * speed" for its own purposes can answer for free.
 *
 * Return 1 if the port genuinely has link, 0 if not. A port with no external
 * PHY should return 1 and let link status stand. Unset means link status is
 * trusted, which is right for a board whose ports are direct SerDes.
 */
void nosaic_tap_link_filter(int (*fn)(int port));

int nosaic_tap_start(int unit, const struct tap_spec *specs, int n);

/*
 * Before any port is enabled: every front-panel port out of VLAN 1, and L2
 * aging on. Each datapath's nosaic_sdk_ports() calls it first. See the
 * comment in tapbridge.c for what each prevents.
 */
void nosaic_tap_prepare(int unit);

/* The MAC aging time, switchapi's SetMACAging: 0 (never) or 10-1000000 s.
 * 0, or -1 with a reason in err. */
int nosaic_tap_aging_set(int unit, int seconds, char *err, size_t errlen);
int nosaic_tap_aging_get(void);

/* How many taps exist, and what each one is.
 *
 * The chip has to be programmed to match the interface: same MAC, same VLAN,
 * same MTU. Reading it back from here rather than re-deriving it from the
 * properties means the two cannot disagree -- and a router interface whose MAC
 * differs from the tap's is a switch that answers ARP and then drops
 * everything sent to the address it answered with.
 */
int nosaic_tap_count(void);
int nosaic_tap_info(int i, const char **name, int *port, int *vlan, int *mtu,
		    unsigned char mac[6]);
int nosaic_tap_set_mtu(const char *name, int mtu, char *err, size_t errlen);

/* Dynamically add or remove a front-panel port tap (used by live flexport). */
int  nosaic_tap_port_add(int unit, const char *name, int port, int vlan, int mtu,
			 unsigned char mac[6]);
void nosaic_tap_port_del(int port, char *name_out, size_t name_len);

/*
 * A tap for a routed VLAN interface, named name (vlan<VID>), carrying VID
 * vid. Its MAC is written to mac. Not a port: nosaic_tap_count and
 * nosaic_tap_info do not include it. Deleting it destroys the interface.
 */
int  nosaic_tap_svi_add(int vid, const char *name, unsigned char mac[6]);
void nosaic_tap_svi_del(int vid);

/* A routed LAG's tap, po<N>, on its service VLAN; deleted with
 * nosaic_tap_svi_del(vid). Its transmit goes to one distributing member. */
int  nosaic_tap_lag_add(int vid, const char *name, unsigned char mac[6], int lag);

/* Send a frame the datapath originates into VLAN vid through its SVI. */
int  nosaic_tap_svi_xmit(int vid, const unsigned char *frame, int len);

/* Send a frame the datapath originates (an LACPDU) out of one port. */
int  nosaic_tap_xmit(int port, int vid, const unsigned char *frame, int len);

/* Sync the Linux carrier state on every TAP to the BCM SDK's current link
 * state. Call once after linkscan has settled (i.e. after the link-settle
 * sleep in nosaic_sdk_ports). The linkscan callback registered by
 * nosaic_tap_start handles all subsequent changes. */
void nosaic_tap_sync_carrier(int unit);

/* Print what the chip did with each bridged port: frames in and out, and the
 * discards and errors that separate "never sent" from "sent and rejected". */
void nosaic_tap_stats(void);

/* Pump frames from Linux to the wire. Does not return.
 *
 * tick is called every tick_ms milliseconds, for work that has to happen
 * whether or not there is traffic -- mirroring the routing table, in
 * particular, which must not wait for a packet to arrive. */
void nosaic_tap_pump(void (*tick)(void), int tick_ms);

#endif
