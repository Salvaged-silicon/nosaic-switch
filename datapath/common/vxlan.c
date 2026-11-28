/*
 * Broadcom hardware VXLAN / EVPN datapath (L2 + L3 VNIs, remote VTEP tunnels,
 * BUM multicast replication, and Linux AF_BRIDGE netlink EVPN FDB sync).
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_link.h>
#include <linux/neighbour.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <sal/types.h>
#include <bcm/error.h>
#include <bcm/l2.h>
#include <bcm/l3.h>
#include <bcm/multicast.h>
#include <bcm/port.h>
#include <bcm/switch.h>
#include <bcm/tunnel.h>
#include <bcm/vlan.h>
#include <bcm/vxlan.h>

#include "vxlan.h"

#define MAX_VNIS         256
#define MAX_VTEPS        128
#define MAX_VNI_VTEPS    64
#define MAX_ACCESS_PORTS 132
#define MAX_LOCAL_MACS   2048
#define MAX_SVI_BINDS    256
#define VXLAN_UDP_PORT   4789

#ifndef IFLA_VRF_TABLE
#define IFLA_VRF_TABLE 1
#endif
#ifndef NTF_MASTER
#define NTF_MASTER 0x04
#endif
#ifndef NTF_EXT_LEARNED
#define NTF_EXT_LEARNED 0x10
#endif
#ifndef NUD_NOARP
#define NUD_NOARP 0x40
#endif

struct vtep_entry {
	int         used;
	uint32_t    dip;          /* host byte order */
	bcm_if_t    ul_egr;       /* underlay L3 egress object */
	bcm_if_t    vxlan_egr;    /* BCM_L3_VXLAN_ONLY clone of ul_egr */
	bcm_if_t    tnl_intf;     /* L3 intf carrying the tunnel initiator */
	bcm_gport_t init_id;      /* tunnel initiator gport */
	bcm_gport_t term_id;      /* tunnel terminator gport */
};

struct vni_vtep {
	int         used;
	uint32_t    dip;
	bcm_gport_t vp_id;        /* network VXLAN gport */
	bcm_if_t    l3_egr;       /* per-(L3 VNI, VTEP) overlay egress */
	int         l3_egr_owned; /* 1 if l3_egr was created by us (not ul_egr fallback) */
	uint8_t     rmac[6];      /* remote VTEP Router MAC (EVPN Type-5) */
	int         has_rmac;
	int         in_bum;       /* added to vni->mcast */
};

struct access_vp {
	int         used;
	bcm_port_t  port;
	bcm_gport_t vp_id;
};

struct vni_entry {
	int              used;
	int              vni;
	int              vid;
	int              l3;
	char             vrf[32];
	uint32_t         table_id;  /* Linux VRF routing table ID */
	bcm_vrf_t        vrf_id;    /* hardware bcm_vrf_t (1..255) */
	bcm_if_t         l3_ing_if; /* hardware bcm_l3_ingress_t for VRF */
	bcm_vpn_t        vpn;
	bcm_multicast_t  mcast;
	struct vni_vtep  peers[MAX_VNI_VTEPS];
	struct access_vp access[MAX_ACCESS_PORTS];
	unsigned long    macs_synced;
};

struct local_mac_entry {
	int     used;
	int     vid;
	uint8_t mac[6];
	int     seen;
};

struct svi_vrf_bind {
	int        used;
	bcm_vlan_t vid;
	bcm_if_t   l3_ing_if;
};

static int vxlan_unit = -1;
static int vxlan_ok = 0;
static pthread_mutex_t vxlan_lock = PTHREAD_MUTEX_INITIALIZER;
static char vtep_ip[32];
static uint32_t local_vtep_hbo = 0;
static struct vni_entry vnis[MAX_VNIS];
static struct vtep_entry vteps[MAX_VTEPS];
static struct local_mac_entry local_macs[MAX_LOCAL_MACS];
static struct svi_vrf_bind svi_binds[MAX_SVI_BINDS];

int nosaic_vxlan_supported(void)
{
	return vxlan_ok;
}

static int resolve_underlay_egr(uint32_t dip_hbo, bcm_if_t *egr_out)
{
	bcm_l3_route_t rt;
	bcm_l3_host_t host;
	int plen;

	bcm_l3_host_t_init(&host);
	host.l3a_ip_addr = dip_hbo;
	if (bcm_l3_host_find(vxlan_unit, &host) == BCM_E_NONE) {
		*egr_out = host.l3a_intf;
		return 0;
	}
	/* Longest-prefix match (/32 down to /1) for routed underlay prefixes. */
	for (plen = 32; plen >= 1; plen--) {
		uint32_t mask = (plen == 32) ? 0xffffffffU : (0xffffffffU << (32 - plen));

		bcm_l3_route_t_init(&rt);
		rt.l3a_subnet = dip_hbo & mask;
		rt.l3a_ip_mask = mask;
		if (bcm_l3_route_get(vxlan_unit, &rt) == BCM_E_NONE) {
			*egr_out = rt.l3a_intf;
			return 0;
		}
	}
	return -1;
}

/* Free any vteps[] slot no longer referenced by any active VNI peer.
 * Caller holds vxlan_lock. */
static void vtep_gc_locked(void)
{
	int ti, vi, pi;

	for (ti = 0; ti < MAX_VTEPS; ti++) {
		int refs = 0;
		bcm_l3_intf_t intf;

		if (!vteps[ti].used)
			continue;
		for (vi = 0; vi < MAX_VNIS && !refs; vi++) {
			if (!vnis[vi].used)
				continue;
			for (pi = 0; pi < MAX_VNI_VTEPS; pi++) {
				if (vnis[vi].peers[pi].used &&
				    vnis[vi].peers[pi].dip == vteps[ti].dip) {
					refs = 1;
					break;
				}
			}
		}
		if (refs)
			continue;
		(void)bcm_vxlan_tunnel_terminator_destroy(vxlan_unit, vteps[ti].term_id);
		(void)bcm_vxlan_tunnel_initiator_destroy(vxlan_unit, vteps[ti].init_id);
		if (vteps[ti].vxlan_egr != 0 && vteps[ti].vxlan_egr != vteps[ti].ul_egr)
			(void)bcm_l3_egress_destroy(vxlan_unit, vteps[ti].vxlan_egr);
		if (vteps[ti].tnl_intf != 0) {
			bcm_l3_intf_t_init(&intf);
			intf.l3a_intf_id = vteps[ti].tnl_intf;
			(void)bcm_l3_intf_delete(vxlan_unit, &intf);
		}
		vteps[ti].used = 0;
	}
}

/* Ensure a hardware VXLAN tunnel initiator + terminator exists for remote VTEP dip_hbo.
 * Caller holds vxlan_lock. Returns index into vteps[] or -1. */
static int vtep_ensure_locked(uint32_t dip_hbo)
{
	static int err_logged = 0;
	int i, slot = -1, rv;
	bcm_if_t ul_egr = 0;
	bcm_l3_intf_t intf;
	bcm_tunnel_initiator_t tinit;
	bcm_tunnel_terminator_t tterm;
	bcm_port_config_t pcfg;
	struct in_addr ia;

	if (local_vtep_hbo == 0 || dip_hbo == 0 || dip_hbo == local_vtep_hbo)
		return -1;

	for (i = 0; i < MAX_VTEPS; i++) {
		if (vteps[i].used && vteps[i].dip == dip_hbo)
			return i;
		if (!vteps[i].used && slot < 0)
			slot = i;
	}
	if (slot < 0)
		return -1;

	ia.s_addr = htonl(dip_hbo);
	if (resolve_underlay_egr(dip_hbo, &ul_egr) != 0) {
		if (err_logged < 8) {
			err_logged++;
			fprintf(stderr, "vxlan: no hardware underlay route to VTEP %s yet\n",
				inet_ntoa(ia));
			fflush(stderr);
		}
		return -1;
	}

	bcm_l3_intf_t_init(&intf);
	intf.l3a_vid = 1;
	intf.l3a_mac_addr[0] = 0x02;
	intf.l3a_mac_addr[1] = 0xfe;
	intf.l3a_mac_addr[5] = (uint8)(slot + 1);
	rv = bcm_l3_intf_create(vxlan_unit, &intf);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "vxlan: bcm_l3_intf_create(%s): %s\n",
			inet_ntoa(ia), bcm_errmsg(rv));
		fflush(stderr);
		return -1;
	}

	bcm_tunnel_initiator_t_init(&tinit);
	tinit.type = bcmTunnelTypeVxlan;
	tinit.sip = local_vtep_hbo;
	tinit.dip = dip_hbo;
	tinit.udp_dst_port = VXLAN_UDP_PORT;
	tinit.udp_src_port = 0xffff;
	tinit.ttl = 64;
	rv = bcm_vxlan_tunnel_initiator_create(vxlan_unit, &tinit);
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "vxlan: bcm_vxlan_tunnel_initiator_create(%s): %s\n",
			inet_ntoa(ia), bcm_errmsg(rv));
		fflush(stderr);
		(void)bcm_l3_intf_delete(vxlan_unit, &intf);
		return -1;
	}

	bcm_tunnel_terminator_t_init(&tterm);
	tterm.type = bcmTunnelTypeVxlan;
	tterm.flags = BCM_TUNNEL_TERM_TUNNEL_WITH_ID;
	tterm.tunnel_id = tinit.tunnel_id;
	tterm.vlan = 1;
	tterm.sip = dip_hbo;
	tterm.sip_mask = 0xffffffffU;
	tterm.dip = local_vtep_hbo;
	tterm.dip_mask = 0xffffffffU;
	tterm.udp_dst_port = VXLAN_UDP_PORT;
	if (bcm_port_config_get(vxlan_unit, &pcfg) == BCM_E_NONE)
		BCM_PBMP_ASSIGN(tterm.pbmp, pcfg.e);
	rv = bcm_vxlan_tunnel_terminator_create(vxlan_unit, &tterm);
	if (rv != BCM_E_NONE && rv != BCM_E_EXISTS) {
		fprintf(stderr, "vxlan: bcm_vxlan_tunnel_terminator_create(%s): %s\n",
			inet_ntoa(ia), bcm_errmsg(rv));
		fflush(stderr);
		(void)bcm_vxlan_tunnel_initiator_destroy(vxlan_unit, tinit.tunnel_id);
		(void)bcm_l3_intf_delete(vxlan_unit, &intf);
		return -1;
	}

	memset(&vteps[slot], 0, sizeof(vteps[slot]));
	vteps[slot].used = 1;
	vteps[slot].dip = dip_hbo;
	vteps[slot].ul_egr = ul_egr;
	vteps[slot].vxlan_egr = ul_egr;
	{
		bcm_l3_egress_t ul_obj;
		bcm_if_t vx_egr = 0;

		bcm_l3_egress_t_init(&ul_obj);
		if (bcm_l3_egress_get(vxlan_unit, ul_egr, &ul_obj) == BCM_E_NONE) {
			ul_obj.flags |= BCM_L3_VXLAN_ONLY;
			if (bcm_l3_egress_create(vxlan_unit, 0, &ul_obj, &vx_egr) == BCM_E_NONE)
				vteps[slot].vxlan_egr = vx_egr;
		}
	}
	vteps[slot].tnl_intf = intf.l3a_intf_id;
	vteps[slot].init_id = tinit.tunnel_id;
	vteps[slot].term_id = tterm.tunnel_id;

	printf("vxlan: created VTEP tunnel to %s (egr 0x%x, vx_egr 0x%x)\n",
	       inet_ntoa(ia), (unsigned)ul_egr, (unsigned)vteps[slot].vxlan_egr);
	fflush(stdout);
	return slot;
}

/* Ensure a network VXLAN gport exists on vnis[vi] for remote VTEP dip_hbo.
 * Caller holds vxlan_lock. Returns pointer to vni_vtep or NULL. */
static struct vni_vtep *vni_peer_ensure_locked(int vi, uint32_t dip_hbo)
{
	struct vni_entry *ve = &vnis[vi];
	int i, slot = -1, ti, rv;
	bcm_vxlan_port_t vp;

	for (i = 0; i < MAX_VNI_VTEPS; i++) {
		if (ve->peers[i].used && ve->peers[i].dip == dip_hbo)
			return &ve->peers[i];
		if (!ve->peers[i].used && slot < 0)
			slot = i;
	}
	if (slot < 0)
		return NULL;

	ti = vtep_ensure_locked(dip_hbo);
	if (ti < 0)
		return NULL;

	bcm_vxlan_port_t_init(&vp);
	vp.flags = BCM_VXLAN_PORT_NETWORK | BCM_VXLAN_PORT_EGRESS_TUNNEL;
	vp.criteria = BCM_VXLAN_PORT_MATCH_VN_ID;
	vp.match_tunnel_id = vteps[ti].term_id;
	vp.egress_tunnel_id = vteps[ti].init_id;
	vp.egress_if = vteps[ti].vxlan_egr;

	rv = bcm_vxlan_port_add(vxlan_unit, ve->vpn, &vp);
	if (rv != BCM_E_NONE) {
		struct in_addr ia;
		ia.s_addr = htonl(dip_hbo);
		fprintf(stderr, "vxlan: bcm_vxlan_port_add(vni %d, peer %s): %s\n",
			ve->vni, inet_ntoa(ia), bcm_errmsg(rv));
		fflush(stderr);
		return NULL;
	}

	ve->peers[slot].used = 1;
	ve->peers[slot].dip = dip_hbo;
	ve->peers[slot].vp_id = vp.vxlan_port_id;
	ve->peers[slot].in_bum = 0;
	return &ve->peers[slot];
}

static void handle_evpn_fdb(int is_add, int vni, const unsigned char mac[6],
			    uint32_t dip_hbo)
{
	static const unsigned char zero_mac[6] = { 0 };
	int vi = -1, i;
	struct vni_vtep *peer;

	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].vni == vni) {
			vi = i;
			break;
		}
	}
	if (vi < 0) {
		pthread_mutex_unlock(&vxlan_lock);
		return;
	}

	if (memcmp(mac, zero_mac, 6) == 0) {
		/* EVPN Type-3 IMET: remote VTEP BUM replication list. */
		if (is_add) {
			peer = vni_peer_ensure_locked(vi, dip_hbo);
			if (peer != NULL && !peer->in_bum && vnis[vi].mcast != 0) {
				bcm_if_t encap = 0;
				if (bcm_multicast_vxlan_encap_get(vxlan_unit, vnis[vi].mcast,
								  peer->vp_id, peer->vp_id,
								  &encap) == BCM_E_NONE) {
					if (bcm_multicast_egress_add(vxlan_unit, vnis[vi].mcast,
								     peer->vp_id, encap) == BCM_E_NONE)
						peer->in_bum = 1;
				}
			}
		} else {
			for (i = 0; i < MAX_VNI_VTEPS; i++) {
				if (vnis[vi].peers[i].used &&
				    vnis[vi].peers[i].dip == dip_hbo &&
				    vnis[vi].peers[i].in_bum) {
					bcm_if_t encap = 0;
					if (bcm_multicast_vxlan_encap_get(vxlan_unit, vnis[vi].mcast,
									  vnis[vi].peers[i].vp_id,
									  vnis[vi].peers[i].vp_id,
									  &encap) == BCM_E_NONE) {
						(void)bcm_multicast_egress_delete(vxlan_unit,
										  vnis[vi].mcast,
										  vnis[vi].peers[i].vp_id,
										  encap);
					}
					vnis[vi].peers[i].in_bum = 0;
					(void)bcm_vxlan_port_delete(vxlan_unit, vnis[vi].vpn,
								    vnis[vi].peers[i].vp_id);
					vnis[vi].peers[i].used = 0;
					vtep_gc_locked();
				}
			}
		}
		pthread_mutex_unlock(&vxlan_lock);
		return;
	}

	/* EVPN Type-2 MAC entry pointing to remote VTEP. */
	if (is_add) {
		bcm_l2_addr_t l2;
		peer = vni_peer_ensure_locked(vi, dip_hbo);
		if (peer != NULL) {
			bcm_l2_addr_t_init(&l2, (uint8 *)mac, vnis[vi].vpn);
			l2.port = peer->vp_id;
			l2.flags = BCM_L2_STATIC;
			if (bcm_l2_addr_add(vxlan_unit, &l2) == BCM_E_NONE)
				vnis[vi].macs_synced++;
		}
	} else {
		(void)bcm_l2_addr_delete(vxlan_unit, (uint8 *)mac, vnis[vi].vpn);
	}
	pthread_mutex_unlock(&vxlan_lock);
}

static void parse_nl_neigh(const struct nlmsghdr *nlh)
{
	const struct ndmsg *ndm;
	const struct rtattr *rta;
	int rlen, vni;
	char ifname[IF_NAMESIZE];
	const unsigned char *mac = NULL;
	uint32_t dip_hbo = 0;

	if (nlh->nlmsg_type != RTM_NEWNEIGH && nlh->nlmsg_type != RTM_DELNEIGH)
		return;
	ndm = (const struct ndmsg *)NLMSG_DATA(nlh);
	if (ndm->ndm_family != AF_BRIDGE)
		return;
	if (if_indextoname((unsigned)ndm->ndm_ifindex, ifname) == NULL)
		return;
	if (strncmp(ifname, "vxlan", 5) != 0)
		return;
	vni = atoi(ifname + 5);
	if (vni <= 0)
		return;

	rlen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*ndm));
	for (rta = (const struct rtattr *)((const char *)ndm + NLMSG_ALIGN(sizeof(*ndm)));
	     RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
		if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == 6) {
			mac = (const unsigned char *)RTA_DATA(rta);
		} else if (rta->rta_type == NDA_DST && RTA_PAYLOAD(rta) == 4) {
			uint32_t net_ip;
			memcpy(&net_ip, RTA_DATA(rta), 4);
			dip_hbo = ntohl(net_ip);
		}
	}
	if (mac != NULL && dip_hbo != 0)
		handle_evpn_fdb(nlh->nlmsg_type == RTM_NEWNEIGH, vni, mac, dip_hbo);
}

static void request_fdb_dump(int fd)
{
	struct {
		struct nlmsghdr nlh;
		struct ndmsg    ndm;
	} req;

	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = RTM_GETNEIGH;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.ndm.ndm_family = AF_BRIDGE;
	(void)send(fd, &req, sizeof(req), 0);
}

/* Push or remove a locally learned hardware MAC on vxloc<vid> (a bridge slave
 * of br<vid>) so FRR zebra/bgpd originates or withdraws an EVPN Type-2 route. */
static void linux_fdb_sync_mac(int is_add, int vid, const uint8_t mac[6])
{
	struct {
		struct nlmsghdr nlh;
		struct ndmsg    ndm;
		struct rtattr   rta;
		uint8_t         mac[6];
		uint8_t         pad[2];
	} req;
	char ifname[IF_NAMESIZE];
	int fd, ifx;

	snprintf(ifname, sizeof(ifname), "vxloc%d", vid);
	ifx = (int)if_nametoindex(ifname);
	if (ifx <= 0)
		return;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(req.ndm)) + RTA_LENGTH(6);
	req.nlh.nlmsg_type = is_add ? RTM_NEWNEIGH : RTM_DELNEIGH;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | (is_add ? (NLM_F_CREATE | NLM_F_REPLACE) : 0);
	req.ndm.ndm_family = AF_BRIDGE;
	req.ndm.ndm_ifindex = ifx;
	req.ndm.ndm_state = is_add ? NUD_NOARP : 0;
	req.ndm.ndm_flags = is_add ? (NTF_MASTER | NTF_EXT_LEARNED) : NTF_MASTER;
	req.rta.rta_type = NDA_LLADDR;
	req.rta.rta_len = RTA_LENGTH(6);
	memcpy(req.mac, mac, 6);
	(void)send(fd, &req, req.nlh.nlmsg_len, 0);
	close(fd);
}

struct l2_vni_snap {
	int         vid;
	bcm_vpn_t   vpn;
	int         npeers;
	bcm_gport_t peer_vp[MAX_VNI_VTEPS];
};

struct local_mac_walk_ctx {
	struct l2_vni_snap snaps[MAX_VNIS];
	int                nsnaps;
};

static int local_mac_cb(int unit, bcm_l2_addr_t *info, void *user_data)
{
	struct local_mac_walk_ctx *ctx = (struct local_mac_walk_ctx *)user_data;
	int i, j, slot = -1;

	(void)unit;
	if (info == NULL)
		return BCM_E_NONE;
	/* Skip multicast/broadcast and static entries (EVPN remote MACs are static). */
	if ((info->mac[0] & 1) != 0 || (info->flags & BCM_L2_STATIC) != 0)
		return BCM_E_NONE;

	for (i = 0; i < ctx->nsnaps; i++) {
		if (info->vid != ctx->snaps[i].vpn && info->vid != (bcm_vlan_t)ctx->snaps[i].vid)
			continue;
		/* Ignore entries pointing at any remote VTEP network gport. */
		for (j = 0; j < ctx->snaps[i].npeers; j++) {
			if (info->port == ctx->snaps[i].peer_vp[j])
				return BCM_E_NONE;
		}
		for (j = 0; j < MAX_LOCAL_MACS; j++) {
			if (local_macs[j].used &&
			    local_macs[j].vid == ctx->snaps[i].vid &&
			    memcmp(local_macs[j].mac, info->mac, 6) == 0) {
				local_macs[j].seen = 1;
				return BCM_E_NONE;
			}
			if (!local_macs[j].used && slot < 0)
				slot = j;
		}
		if (slot >= 0) {
			local_macs[slot].used = 1;
			local_macs[slot].vid = ctx->snaps[i].vid;
			memcpy(local_macs[slot].mac, info->mac, 6);
			local_macs[slot].seen = 1;
			linux_fdb_sync_mac(1, ctx->snaps[i].vid, info->mac);
		}
		break;
	}
	return BCM_E_NONE;
}

static void sync_local_macs_to_linux(void)
{
	struct local_mac_walk_ctx *ctx;
	int i, j;

	ctx = calloc(1, sizeof(*ctx));
	if (ctx == NULL)
		return;

	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		struct l2_vni_snap *s;

		if (!vnis[i].used || vnis[i].l3)
			continue;
		s = &ctx->snaps[ctx->nsnaps++];
		s->vid = vnis[i].vid;
		s->vpn = vnis[i].vpn;
		for (j = 0; j < MAX_VNI_VTEPS; j++) {
			if (vnis[i].peers[j].used)
				s->peer_vp[s->npeers++] = vnis[i].peers[j].vp_id;
		}
	}
	pthread_mutex_unlock(&vxlan_lock);

	if (ctx->nsnaps == 0) {
		free(ctx);
		return;
	}

	for (i = 0; i < MAX_LOCAL_MACS; i++)
		local_macs[i].seen = 0;

	(void)bcm_l2_traverse(vxlan_unit, local_mac_cb, ctx);

	for (i = 0; i < MAX_LOCAL_MACS; i++) {
		if (local_macs[i].used && !local_macs[i].seen) {
			linux_fdb_sync_mac(0, local_macs[i].vid, local_macs[i].mac);
			local_macs[i].used = 0;
		}
	}
	free(ctx);
}

/* Refresh underlay next-hop egress objects for remote VTEPs when IGP routes shift. */
static void vtep_refresh_underlay(void)
{
	int ti, vi, pi;

	pthread_mutex_lock(&vxlan_lock);
	for (ti = 0; ti < MAX_VTEPS; ti++) {
		bcm_if_t new_ul = 0;

		if (!vteps[ti].used)
			continue;
		if (resolve_underlay_egr(vteps[ti].dip, &new_ul) != 0)
			continue;
		if (new_ul == vteps[ti].ul_egr)
			continue;
		vteps[ti].ul_egr = new_ul;
		for (vi = 0; vi < MAX_VNIS; vi++) {
			if (!vnis[vi].used)
				continue;
			for (pi = 0; pi < MAX_VNI_VTEPS; pi++) {
				bcm_vxlan_port_t vp;

				if (!vnis[vi].peers[pi].used ||
				    vnis[vi].peers[pi].dip != vteps[ti].dip)
					continue;
				bcm_vxlan_port_t_init(&vp);
				vp.flags = BCM_VXLAN_PORT_NETWORK |
					   BCM_VXLAN_PORT_EGRESS_TUNNEL |
					   BCM_VXLAN_PORT_SERVICE_TAGGED |
					   BCM_VXLAN_PORT_WITH_ID |
					   BCM_VXLAN_PORT_REPLACE;
				vp.vxlan_port_id = vnis[vi].peers[pi].vp_id;
				vp.criteria = BCM_VXLAN_PORT_MATCH_VN_ID;
				vp.match_tunnel_id = vteps[ti].term_id;
				vp.egress_tunnel_id = vteps[ti].init_id;
				vp.egress_if = new_ul;
				(void)bcm_vxlan_port_add(vxlan_unit, vnis[vi].vpn, &vp);
			}
		}
	}
	pthread_mutex_unlock(&vxlan_lock);
}

static void *vxlan_nl_thread(void *arg)
{
	struct sockaddr_nl sa;
	unsigned char buf[16384];
	int fd, ticks = 0;

	(void)arg;
	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return NULL;
	memset(&sa, 0, sizeof(sa));
	sa.nl_family = AF_NETLINK;
	sa.nl_groups = RTMGRP_NEIGH;
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return NULL;
	}

	request_fdb_dump(fd);
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 5000);
		if (pr > 0 && (pfd.revents & POLLIN)) {
			ssize_t n = recv(fd, buf, sizeof(buf), 0);
			if (n > 0) {
				const struct nlmsghdr *nlh = (const struct nlmsghdr *)buf;
				int rem = (int)n;
				for (; NLMSG_OK(nlh, rem); nlh = NLMSG_NEXT(nlh, rem))
					parse_nl_neigh(nlh);
			}
		} else {
			sync_local_macs_to_linux();
			ticks++;
			if (ticks >= 6) { /* periodic reconcile every ~30s */
				request_fdb_dump(fd);
				vtep_refresh_underlay();
				ticks = 0;
			}
		}
	}
	close(fd);
	return NULL;
}

int nosaic_vxlan_start(int unit)
{
	pthread_t th;
	int rv;

	vxlan_unit = unit;
	rv = bcm_vxlan_init(unit);
	if (rv == BCM_E_UNAVAIL) {
		vxlan_ok = 0;
		return 0;
	}
	if (rv != BCM_E_NONE) {
		fprintf(stderr, "vxlan: bcm_vxlan_init: %s (disabled)\n", bcm_errmsg(rv));
		vxlan_ok = 0;
		return -1;
	}
	(void)bcm_switch_control_set(unit, bcmSwitchL3EgressMode, 1);
	(void)bcm_switch_control_set(unit, bcmSwitchL3IngressMode, 1);
	(void)bcm_switch_control_set(unit, bcmSwitchL3IngressInterfaceMapSet, 1);
	(void)bcm_switch_control_set(unit, bcmSwitchVxlanUdpDestPortSet, VXLAN_UDP_PORT);
	(void)bcm_switch_control_set(unit, bcmSwitchVxlanTunnelMissToCpu, 1);
	vxlan_ok = 1;
	if (pthread_create(&th, NULL, vxlan_nl_thread, NULL) == 0)
		pthread_detach(th);
	printf("vxlan: hardware VXLAN + EVPN netlink sync enabled (UDP port %d)\n",
	       VXLAN_UDP_PORT);
	fflush(stdout);
	return 0;
}

int nosaic_vxlan_set_vtep(const char *ip, char *err, size_t errlen)
{
	struct in_addr a;

	if (!vxlan_ok) {
		snprintf(err, errlen, "VXLAN is not supported on this ASIC");
		return -2;
	}
	if (ip == NULL || inet_pton(AF_INET, ip, &a) != 1) {
		snprintf(err, errlen, "invalid VTEP IPv4 address \"%s\"", ip ? ip : "");
		return -1;
	}
	pthread_mutex_lock(&vxlan_lock);
	if (local_vtep_hbo == ntohl(a.s_addr)) {
		pthread_mutex_unlock(&vxlan_lock);
		return 0;
	}
	snprintf(vtep_ip, sizeof(vtep_ip), "%s", ip);
	local_vtep_hbo = ntohl(a.s_addr);
	pthread_mutex_unlock(&vxlan_lock);
	printf("vxlan: local VTEP set to %s\n", ip);
	fflush(stdout);
	return 0;
}

/* Query Linux netlink (RTM_GETLINK) for a VRF interface's routing table ID. */
static uint32_t vrf_table_id(const char *vrf_name)
{
	struct {
		struct nlmsghdr  nlh;
		struct ifinfomsg ifi;
	} req;
	unsigned char buf[8192];
	int fd, ifx;
	ssize_t n;

	if (vrf_name == NULL || vrf_name[0] == '\0')
		return 0;
	ifx = (int)if_nametoindex(vrf_name);
	if (ifx <= 0)
		return 0;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return 0;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = RTM_GETLINK;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = ifx;
	if (send(fd, &req, sizeof(req), 0) < 0) {
		close(fd);
		return 0;
	}
	n = recv(fd, buf, sizeof(buf), 0);
	close(fd);
	if (n <= 0)
		return 0;

	{
		const struct nlmsghdr *nlh = (const struct nlmsghdr *)buf;
		int rem = (int)n;
		for (; NLMSG_OK(nlh, rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct ifinfomsg *ifi;
			const struct rtattr *rta;
			int rlen;

			if (nlh->nlmsg_type != RTM_NEWLINK)
				continue;
			ifi = (const struct ifinfomsg *)NLMSG_DATA(nlh);
			rta = (const struct rtattr *)((const char *)ifi + NLMSG_ALIGN(sizeof(*ifi)));
			rlen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*ifi));
			for (; RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type != IFLA_LINKINFO)
					continue;
				const struct rtattr *li = (const struct rtattr *)RTA_DATA(rta);
				int lilen = (int)RTA_PAYLOAD(rta);
				for (; RTA_OK(li, lilen); li = RTA_NEXT(li, lilen)) {
					if (li->rta_type != IFLA_INFO_DATA)
						continue;
					const struct rtattr *da = (const struct rtattr *)RTA_DATA(li);
					int dalen = (int)RTA_PAYLOAD(li);
					for (; RTA_OK(da, dalen); da = RTA_NEXT(da, dalen)) {
						if (da->rta_type == IFLA_VRF_TABLE && RTA_PAYLOAD(da) == 4) {
							uint32_t tbl = 0;
							memcpy(&tbl, RTA_DATA(da), 4);
							return tbl;
						}
					}
				}
			}
		}
	}
	return 0;
}

/* Bind all front-panel ports currently in ve->vid as local VXLAN access ports
 * on ve->vpn and add them to ve->mcast so remote BUM traffic floods locally.
 * Also detach any access ports that have left ve->vid.
 * Caller holds vxlan_lock. */
static void vni_bind_access_ports_locked(int vi)
{
	struct vni_entry *ve = &vnis[vi];
	bcm_pbmp_t pbmp, ubmp;
	bcm_port_t p;
	int i;

	if (!ve->used || ve->vid <= 0)
		return;
	BCM_PBMP_CLEAR(pbmp);
	BCM_PBMP_CLEAR(ubmp);
	if (bcm_vlan_port_get(vxlan_unit, (bcm_vlan_t)ve->vid, &pbmp, &ubmp) != BCM_E_NONE)
		BCM_PBMP_CLEAR(pbmp);

	/* Detach ports that are no longer members of ve->vid. */
	for (i = 0; i < MAX_ACCESS_PORTS; i++) {
		bcm_gport_t gp;
		bcm_if_t encap = 0;

		if (!ve->access[i].used)
			continue;
		if (BCM_PBMP_MEMBER(pbmp, ve->access[i].port))
			continue;
		if (ve->mcast != 0 &&
		    bcm_port_gport_get(vxlan_unit, ve->access[i].port, &gp) == BCM_E_NONE &&
		    bcm_multicast_vxlan_encap_get(vxlan_unit, ve->mcast, gp,
						  ve->access[i].vp_id, &encap) == BCM_E_NONE) {
			(void)bcm_multicast_egress_delete(vxlan_unit, ve->mcast, gp, encap);
		}
		(void)bcm_vxlan_port_delete(vxlan_unit, ve->vpn, ve->access[i].vp_id);
		ve->access[i].used = 0;
	}

	BCM_PBMP_ITER(pbmp, p) {
		bcm_gport_t gp;
		bcm_vxlan_port_t vp;
		bcm_if_t encap = 0;
		int exists = 0, slot = -1;

		if (p == 0) /* skip CPU port */
			continue;
		for (i = 0; i < MAX_ACCESS_PORTS; i++) {
			if (ve->access[i].used && ve->access[i].port == p) {
				exists = 1;
				break;
			}
			if (!ve->access[i].used && slot < 0)
				slot = i;
		}
		if (exists || slot < 0)
			continue;
		if (bcm_port_gport_get(vxlan_unit, p, &gp) != BCM_E_NONE)
			continue;
		bcm_vxlan_port_t_init(&vp);
		if (!BCM_PBMP_MEMBER(ubmp, p)) {
			vp.flags = BCM_VXLAN_PORT_SERVICE_TAGGED;
			vp.egress_service_tpid = 0x8100;
			vp.egress_service_vlan = (bcm_vlan_t)ve->vid;
		}
		vp.criteria = BCM_VXLAN_PORT_MATCH_PORT_VLAN;
		vp.match_port = gp;
		vp.match_vlan = (bcm_vlan_t)ve->vid;
		if (bcm_vxlan_port_add(vxlan_unit, ve->vpn, &vp) != BCM_E_NONE)
			continue;
		ve->access[slot].used = 1;
		ve->access[slot].port = p;
		ve->access[slot].vp_id = vp.vxlan_port_id;
		if (ve->mcast != 0 &&
		    bcm_multicast_vxlan_encap_get(vxlan_unit, ve->mcast, gp,
						  vp.vxlan_port_id, &encap) == BCM_E_NONE) {
			(void)bcm_multicast_egress_add(vxlan_unit, ve->mcast, gp, encap);
		}
	}
}

void nosaic_vxlan_sync_vlan(int vid)
{
	int i;

	if (!vxlan_ok || vid <= 0)
		return;
	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].vid == vid)
			vni_bind_access_ports_locked(i);
	}
	pthread_mutex_unlock(&vxlan_lock);
}

/* Query Linux netlink (RTM_GETLINK) for an interface's master device name. */
static int iface_master_name(const char *ifname, char *master_out, size_t master_len)
{
	struct {
		struct nlmsghdr  nlh;
		struct ifinfomsg ifi;
	} req;
	unsigned char buf[8192];
	int fd, ifx;
	ssize_t n;

	if (ifname == NULL || ifname[0] == '\0' || master_out == NULL || master_len == 0)
		return -1;
	master_out[0] = '\0';
	ifx = (int)if_nametoindex(ifname);
	if (ifx <= 0)
		return -1;

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = RTM_GETLINK;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = ifx;
	if (send(fd, &req, sizeof(req), 0) < 0) {
		close(fd);
		return -1;
	}
	n = recv(fd, buf, sizeof(buf), 0);
	close(fd);
	if (n <= 0)
		return -1;

	{
		const struct nlmsghdr *nlh = (const struct nlmsghdr *)buf;
		int rem = (int)n;
		for (; NLMSG_OK(nlh, rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct ifinfomsg *ifi;
			const struct rtattr *rta;
			int rlen;

			if (nlh->nlmsg_type != RTM_NEWLINK)
				continue;
			ifi = (const struct ifinfomsg *)NLMSG_DATA(nlh);
			rta = (const struct rtattr *)((const char *)ifi + NLMSG_ALIGN(sizeof(*ifi)));
			rlen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*ifi));
			for (; RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == IFLA_MASTER && RTA_PAYLOAD(rta) == 4) {
					uint32_t midx = 0;
					char mname[IF_NAMESIZE];
					memcpy(&midx, RTA_DATA(rta), 4);
					if (if_indextoname(midx, mname) != NULL) {
						snprintf(master_out, master_len, "%s", mname);
						return 0;
					}
				}
			}
		}
	}
	return -1;
}

static void bind_vlan_ingress_if(bcm_vlan_t vid, bcm_if_t ing_if)
{
	bcm_vlan_control_vlan_t vctl;

	if (ing_if == 0)
		return;
	bcm_vlan_control_vlan_t_init(&vctl);
	if (bcm_vlan_control_vlan_get(vxlan_unit, vid, &vctl) == BCM_E_NONE) {
		if (vctl.ingress_if != ing_if) {
			vctl.ingress_if = ing_if;
			(void)bcm_vlan_control_vlan_set(vxlan_unit, vid, vctl);
		}
	}
}

void nosaic_vxlan_bind_svi_vrf(const char *ifname, bcm_vlan_t vid)
{
	char master[IF_NAMESIZE];
	bcm_if_t ing_if = 0;
	int i, slot = -1;

	if (!vxlan_ok || ifname == NULL || vid == 0)
		return;
	if (iface_master_name(ifname, master, sizeof(master)) != 0)
		return;

	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].l3 && vnis[i].l3_ing_if != 0 &&
		    strcmp(vnis[i].vrf, master) == 0) {
			ing_if = vnis[i].l3_ing_if;
			break;
		}
	}
	if (ing_if == 0) {
		pthread_mutex_unlock(&vxlan_lock);
		return;
	}
	for (i = 0; i < MAX_SVI_BINDS; i++) {
		if (svi_binds[i].used && svi_binds[i].vid == vid) {
			if (svi_binds[i].l3_ing_if == ing_if) {
				pthread_mutex_unlock(&vxlan_lock);
				return;
			}
			slot = i;
			break;
		}
		if (!svi_binds[i].used && slot < 0)
			slot = i;
	}
	bind_vlan_ingress_if(vid, ing_if);
	if (slot >= 0) {
		svi_binds[slot].used = 1;
		svi_binds[slot].vid = vid;
		svi_binds[slot].l3_ing_if = ing_if;
	}
	pthread_mutex_unlock(&vxlan_lock);
	printf("vxlan: bound %s (vlan %u) to VRF %s ingress_if %d\n",
	       ifname, (unsigned)vid, master, (int)ing_if);
	fflush(stdout);
}

int nosaic_vxlan_vrf_for_table(uint32_t table_id, bcm_vrf_t *vrf_out)
{
	int i;

	if (!vxlan_ok || table_id == 0)
		return -1;
	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		if (!vnis[i].used || !vnis[i].l3)
			continue;
		if (vnis[i].table_id == 0 && vnis[i].vrf[0] != '\0')
			vnis[i].table_id = vrf_table_id(vnis[i].vrf);
		if (vnis[i].table_id == table_id && vnis[i].vrf_id > 0) {
			if (vrf_out != NULL)
				*vrf_out = vnis[i].vrf_id;
			pthread_mutex_unlock(&vxlan_lock);
			return 0;
		}
	}
	pthread_mutex_unlock(&vxlan_lock);
	return -1;
}

/* Look up the remote VTEP's Router MAC (RMAC) from Linux's IPv4 neighbor cache
 * (installed by FRR zebra on the L3 VNI bridge for EVPN Type-5 gateways). */
static int lookup_vtep_rmac(uint32_t gw_hbo, uint8_t mac_out[6])
{
	struct {
		struct nlmsghdr nlh;
		struct ndmsg    ndm;
	} req;
	unsigned char buf[16384];
	int fd, found = 0;
	ssize_t n;
	uint32_t want_nbo = htonl(gw_hbo);

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = RTM_GETNEIGH;
	req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.ndm.ndm_family = AF_INET;
	if (send(fd, &req, sizeof(req), 0) < 0) {
		close(fd);
		return -1;
	}
	while (!found && (n = recv(fd, buf, sizeof(buf), 0)) > 0) {
		const struct nlmsghdr *nlh = (const struct nlmsghdr *)buf;
		int rem = (int)n, done = 0;

		for (; NLMSG_OK(nlh, rem); nlh = NLMSG_NEXT(nlh, rem)) {
			const struct ndmsg *ndm;
			const struct rtattr *rta;
			int rlen;
			const uint8_t *ll = NULL;
			int ip_ok = 0;

			if (nlh->nlmsg_type == NLMSG_DONE) {
				done = 1;
				break;
			}
			if (nlh->nlmsg_type != RTM_NEWNEIGH)
				continue;
			ndm = (const struct ndmsg *)NLMSG_DATA(nlh);
			if (ndm->ndm_family != AF_INET)
				continue;
			rta = (const struct rtattr *)((const char *)ndm + NLMSG_ALIGN(sizeof(*ndm)));
			rlen = (int)nlh->nlmsg_len - (int)NLMSG_LENGTH(sizeof(*ndm));
			for (; RTA_OK(rta, rlen); rta = RTA_NEXT(rta, rlen)) {
				if (rta->rta_type == NDA_DST && RTA_PAYLOAD(rta) == 4 &&
				    memcmp(RTA_DATA(rta), &want_nbo, 4) == 0) {
					ip_ok = 1;
				} else if (rta->rta_type == NDA_LLADDR && RTA_PAYLOAD(rta) == 6) {
					ll = (const uint8_t *)RTA_DATA(rta);
				}
			}
			if (ip_ok && ll != NULL && (ll[0] & 1) == 0) {
				memcpy(mac_out, ll, 6);
				found = 1;
				break;
			}
		}
		if (done)
			break;
	}
	close(fd);
	return found ? 0 : -1;
}

/* Resolve the target L3 VNI index for an EVPN Type-5 route.
 * Prefer matching the outgoing bridge/vxlan device (br<vid> / vxlan<vni>) so
 * cross-VRF Route-Target leaked routes encapsulate with the destination VRF's
 * L3 VNI; fall back to the route's own VRF L3 VNI. Caller holds vxlan_lock. */
static int find_l3_vni_locked(bcm_vrf_t vrf, const char *oif_name)
{
	int i;

	if (oif_name != NULL) {
		if (strncmp(oif_name, "br", 2) == 0) {
			int vid = atoi(oif_name + 2);
			if (vid > 0) {
				for (i = 0; i < MAX_VNIS; i++) {
					if (vnis[i].used && vnis[i].l3 && vnis[i].vid == vid)
						return i;
				}
			}
		} else if (strncmp(oif_name, "vxlan", 5) == 0) {
			int vni = atoi(oif_name + 5);
			if (vni > 0) {
				for (i = 0; i < MAX_VNIS; i++) {
					if (vnis[i].used && vnis[i].l3 && vnis[i].vni == vni)
						return i;
				}
			}
		}
	}
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].l3 && vnis[i].vrf_id == vrf)
			return i;
	}
	return -1;
}

int nosaic_vxlan_l3_egress(bcm_vrf_t vrf, const char *oif_name,
			   uint32_t gw_hbo, bcm_if_t *egr_out)
{
	int vi, ti, have_rmac;
	uint8_t rmac[6];
	struct vni_vtep *peer;
	bcm_l3_egress_t egr;

	if (!vxlan_ok || vrf <= 0 || gw_hbo == 0 || egr_out == NULL)
		return -1;
	have_rmac = (lookup_vtep_rmac(gw_hbo, rmac) == 0);
	pthread_mutex_lock(&vxlan_lock);
	vi = find_l3_vni_locked(vrf, oif_name);
	if (vi < 0) {
		pthread_mutex_unlock(&vxlan_lock);
		return -1;
	}
	ti = vtep_ensure_locked(gw_hbo);
	if (ti < 0) {
		pthread_mutex_unlock(&vxlan_lock);
		return -1;
	}
	peer = vni_peer_ensure_locked(vi, gw_hbo);
	if (peer == NULL) {
		pthread_mutex_unlock(&vxlan_lock);
		return -1;
	}
	if (peer->l3_egr == 0) {
		bcm_l3_egress_t_init(&egr);
		egr.intf = vteps[ti].tnl_intf;
		egr.port = peer->vp_id;
		egr.flags = BCM_L3_VXLAN_ONLY;
		if (have_rmac) {
			memcpy(egr.mac_addr, rmac, 6);
			memcpy(peer->rmac, rmac, 6);
			peer->has_rmac = 1;
		}
		if (bcm_l3_egress_create(vxlan_unit, 0, &egr, &peer->l3_egr) == BCM_E_NONE) {
			peer->l3_egr_owned = 1;
		} else {
			/* Fallback to underlay egress if chip does not support BCM_L3_VXLAN_ONLY. */
			peer->l3_egr = vteps[ti].ul_egr;
			peer->l3_egr_owned = 0;
		}
	} else if (have_rmac &&
		   peer->l3_egr_owned &&
		   (!peer->has_rmac || memcmp(peer->rmac, rmac, 6) != 0)) {
		bcm_l3_egress_t_init(&egr);
		egr.intf = vteps[ti].tnl_intf;
		egr.port = peer->vp_id;
		egr.flags = BCM_L3_VXLAN_ONLY;
		memcpy(egr.mac_addr, rmac, 6);
		if (bcm_l3_egress_create(vxlan_unit, BCM_L3_REPLACE | BCM_L3_WITH_ID,
					 &egr, &peer->l3_egr) == BCM_E_NONE) {
			memcpy(peer->rmac, rmac, 6);
			peer->has_rmac = 1;
		}
	}
	*egr_out = peer->l3_egr;
	pthread_mutex_unlock(&vxlan_lock);
	return 0;
}

/* Helper to append a netlink rtattr into a message buffer. */
static struct rtattr *nl_add_attr(struct nlmsghdr *nlh, size_t maxlen,
				  unsigned short type, const void *data, size_t dlen)
{
	size_t len = RTA_LENGTH(dlen);
	struct rtattr *rta;

	if (NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(len) > maxlen)
		return NULL;
	rta = (struct rtattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
	rta->rta_type = type;
	rta->rta_len = (unsigned short)len;
	if (dlen > 0 && data != NULL)
		memcpy(RTA_DATA(rta), data, dlen);
	nlh->nlmsg_len = (uint32_t)(NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(len));
	return rta;
}

/* Create Linux vxlan<vni> netdev via netlink (RTM_NEWLINK) with proper VNI,
 * UDP dstport 4789, local VTEP IP, and nolearning. BusyBox `ip link add type
 * vxlan` ignores those parameters and creates a VNI-0 device, so nosd creates
 * the kernel VXLAN device directly. */
static void linux_vxlan_ensure(int vni, int vid, uint32_t local_ip_hbo)
{
	unsigned char buf[1024];
	struct nlmsghdr *nlh = (struct nlmsghdr *)buf;
	struct ifinfomsg *ifi;
	struct rtattr *linkinfo, *infodata;
	char vxname[IF_NAMESIZE], brname[IF_NAMESIZE];
	uint32_t vni_u32 = (uint32_t)vni;
	uint32_t local_nbo = htonl(local_ip_hbo);
	uint16_t port_nbo = htons(VXLAN_UDP_PORT);
	uint8_t learning = 0;
	uint32_t br_idx;
	int fd;

	if (vni <= 0 || local_ip_hbo == 0)
		return;
	snprintf(vxname, sizeof(vxname), "vxlan%d", vni);
	if (if_nametoindex(vxname) > 0)
		return;

	memset(buf, 0, sizeof(buf));
	nlh->nlmsg_len = NLMSG_LENGTH(sizeof(*ifi));
	nlh->nlmsg_type = RTM_NEWLINK;
	nlh->nlmsg_flags = NLM_F_REQUEST | NLM_F_CREATE | NLM_F_EXCL | NLM_F_ACK;
	ifi = (struct ifinfomsg *)NLMSG_DATA(nlh);
	ifi->ifi_family = AF_UNSPEC;
	ifi->ifi_flags = IFF_UP;
	ifi->ifi_change = IFF_UP;

	nl_add_attr(nlh, sizeof(buf), IFLA_IFNAME, vxname, strlen(vxname) + 1);
	snprintf(brname, sizeof(brname), "br%d", vid);
	br_idx = if_nametoindex(brname);
	if (br_idx > 0)
		nl_add_attr(nlh, sizeof(buf), IFLA_MASTER, &br_idx, sizeof(br_idx));

	linkinfo = nl_add_attr(nlh, sizeof(buf), IFLA_LINKINFO, NULL, 0);
	if (linkinfo == NULL)
		return;
	nl_add_attr(nlh, sizeof(buf), IFLA_INFO_KIND, "vxlan", 6);
	infodata = nl_add_attr(nlh, sizeof(buf), IFLA_INFO_DATA, NULL, 0);
	if (infodata == NULL)
		return;
	nl_add_attr(nlh, sizeof(buf), IFLA_VXLAN_ID, &vni_u32, sizeof(vni_u32));
	nl_add_attr(nlh, sizeof(buf), IFLA_VXLAN_LOCAL, &local_nbo, sizeof(local_nbo));
	nl_add_attr(nlh, sizeof(buf), IFLA_VXLAN_LEARNING, &learning, sizeof(learning));
	nl_add_attr(nlh, sizeof(buf), IFLA_VXLAN_PORT, &port_nbo, sizeof(port_nbo));
	infodata->rta_len = (unsigned short)((char *)nlh + nlh->nlmsg_len - (char *)infodata);
	linkinfo->rta_len = (unsigned short)((char *)nlh + nlh->nlmsg_len - (char *)linkinfo);

	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return;
	if (send(fd, buf, nlh->nlmsg_len, 0) > 0)
		(void)recv(fd, buf, sizeof(buf), 0);
	close(fd);
}

static void linux_vxlan_delete(int vni)
{
	struct {
		struct nlmsghdr  nlh;
		struct ifinfomsg ifi;
	} req;
	char vxname[IF_NAMESIZE];
	unsigned int idx;
	int fd;

	snprintf(vxname, sizeof(vxname), "vxlan%d", vni);
	idx = if_nametoindex(vxname);
	if (idx == 0)
		return;
	fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return;
	memset(&req, 0, sizeof(req));
	req.nlh.nlmsg_len = sizeof(req);
	req.nlh.nlmsg_type = RTM_DELLINK;
	req.nlh.nlmsg_flags = NLM_F_REQUEST;
	req.ifi.ifi_family = AF_UNSPEC;
	req.ifi.ifi_index = (int)idx;
	(void)send(fd, &req, sizeof(req), 0);
	close(fd);
}

int nosaic_vxlan_add_vni(int vni, int vid, const char *vrf, int l3,
			 char *err, size_t errlen)
{
	bcm_vxlan_vpn_config_t cfg;
	bcm_multicast_t mcast = 0;
	uint32_t vtep_hbo;
	int i, slot = -1, rv;

	if (!vxlan_ok) {
		snprintf(err, errlen, "VXLAN is not supported on this ASIC");
		return -2;
	}
	if (vni < 1 || vni > 16777215) {
		snprintf(err, errlen, "VNI %d out of range (1..16777215)", vni);
		return -1;
	}
	if (vid < 1 || vid > 4094) {
		snprintf(err, errlen, "VLAN %d out of range (1..4094)", vid);
		return -1;
	}

	pthread_mutex_lock(&vxlan_lock);
	vtep_hbo = local_vtep_hbo;
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].vni == vni) {
			if (vnis[i].vid == vid && vnis[i].l3 == (l3 ? 1 : 0) &&
			    strcmp(vnis[i].vrf, vrf ? vrf : "") == 0) {
				pthread_mutex_unlock(&vxlan_lock);
				linux_vxlan_ensure(vni, vid, vtep_hbo);
				return 0;
			}
			pthread_mutex_unlock(&vxlan_lock);
			snprintf(err, errlen, "VNI %d already exists on VLAN %d", vni, vnis[i].vid);
			return -1;
		}
		if (!vnis[i].used && slot < 0)
			slot = i;
	}
	if (slot < 0) {
		pthread_mutex_unlock(&vxlan_lock);
		snprintf(err, errlen, "all %d VNI slots are in use", MAX_VNIS);
		return -1;
	}

	rv = bcm_multicast_create(vxlan_unit, BCM_MULTICAST_TYPE_VXLAN, &mcast);
	if (rv != BCM_E_NONE) {
		pthread_mutex_unlock(&vxlan_lock);
		snprintf(err, errlen, "bcm_multicast_create(vni %d): %s", vni, bcm_errmsg(rv));
		return -1;
	}

	bcm_vxlan_vpn_config_t_init(&cfg);
	cfg.vnid = (uint32)vni;
	cfg.flags = BCM_VXLAN_VPN_ELAN | BCM_VXLAN_VPN_WITH_VPNID;
	cfg.broadcast_group = mcast;
	cfg.unknown_unicast_group = mcast;
	cfg.unknown_multicast_group = mcast;

	rv = bcm_vxlan_vpn_create(vxlan_unit, &cfg);
	if (rv != BCM_E_NONE) {
		(void)bcm_multicast_destroy(vxlan_unit, mcast);
		pthread_mutex_unlock(&vxlan_lock);
		snprintf(err, errlen, "bcm_vxlan_vpn_create(vni %d): %s", vni, bcm_errmsg(rv));
		return -1;
	}

	memset(&vnis[slot], 0, sizeof(vnis[slot]));
	vnis[slot].used = 1;
	vnis[slot].vni = vni;
	vnis[slot].vid = vid;
	vnis[slot].l3 = l3 ? 1 : 0;
	if (vrf != NULL)
		snprintf(vnis[slot].vrf, sizeof(vnis[slot].vrf), "%s", vrf);
	vnis[slot].vpn = cfg.vpn;
	vnis[slot].mcast = mcast;
	if (l3) {
		bcm_l3_ingress_t l3i;
		bcm_if_t l3_ing_if = 0;

		vnis[slot].vrf_id = (bcm_vrf_t)(slot + 1);
		vnis[slot].table_id = vrf_table_id(vrf);
		bcm_l3_ingress_t_init(&l3i);
		l3i.vrf = vnis[slot].vrf_id;
		if (bcm_l3_ingress_create(vxlan_unit, &l3i, &l3_ing_if) == BCM_E_NONE) {
			vnis[slot].l3_ing_if = l3_ing_if;
			bind_vlan_ingress_if(cfg.vpn, l3_ing_if);
			bind_vlan_ingress_if((bcm_vlan_t)vid, l3_ing_if);
		}
	}
	vni_bind_access_ports_locked(slot);
	pthread_mutex_unlock(&vxlan_lock);

	linux_vxlan_ensure(vni, vid, vtep_hbo);

	printf("vxlan: added %s VNI %d (vlan %d%s%s, vpn 0x%x)\n",
	       l3 ? "L3" : "L2", vni, vid,
	       (vrf && vrf[0]) ? ", vrf " : "", (vrf && vrf[0]) ? vrf : "",
	       (unsigned)cfg.vpn);
	fflush(stdout);
	return 0;
}

int nosaic_vxlan_del_vni(int vni, char *err, size_t errlen)
{
	int i, j;

	if (!vxlan_ok) {
		snprintf(err, errlen, "VXLAN is not supported on this ASIC");
		return -2;
	}
	pthread_mutex_lock(&vxlan_lock);
	for (i = 0; i < MAX_VNIS; i++) {
		if (vnis[i].used && vnis[i].vni == vni) {
			for (j = 0; j < MAX_VNI_VTEPS; j++) {
				if (vnis[i].peers[j].used) {
					if (vnis[i].peers[j].l3_egr_owned && vnis[i].peers[j].l3_egr != 0)
						(void)bcm_l3_egress_destroy(vxlan_unit,
									    vnis[i].peers[j].l3_egr);
					(void)bcm_vxlan_port_delete(vxlan_unit, vnis[i].vpn,
								    vnis[i].peers[j].vp_id);
				}
			}
			for (j = 0; j < MAX_ACCESS_PORTS; j++) {
				if (vnis[i].access[j].used) {
					(void)bcm_vxlan_port_delete(vxlan_unit, vnis[i].vpn,
								    vnis[i].access[j].vp_id);
				}
			}
			(void)bcm_vxlan_vpn_destroy(vxlan_unit, vnis[i].vpn);
			if (vnis[i].mcast != 0)
				(void)bcm_multicast_destroy(vxlan_unit, vnis[i].mcast);
			if (vnis[i].l3_ing_if != 0) {
				for (j = 0; j < MAX_SVI_BINDS; j++) {
					if (svi_binds[j].used &&
					    svi_binds[j].l3_ing_if == vnis[i].l3_ing_if)
						svi_binds[j].used = 0;
				}
				(void)bcm_l3_ingress_destroy(vxlan_unit, vnis[i].l3_ing_if);
			}
			vnis[i].used = 0;
			vtep_gc_locked();
			pthread_mutex_unlock(&vxlan_lock);
			linux_vxlan_delete(vni);
			printf("vxlan: removed VNI %d\n", vni);
			fflush(stdout);
			return 0;
		}
	}
	pthread_mutex_unlock(&vxlan_lock);
	snprintf(err, errlen, "VNI %d not found", vni);
	return -1;
}

void nosaic_vxlan_query(FILE *out)
{
	int i, j, emitted = 0;

	pthread_mutex_lock(&vxlan_lock);
	fprintf(out, "{\"ok\":true,\"result\":{\"vtep\":\"%s\",\"vnis\":[", vtep_ip);
	for (i = 0; i < MAX_VNIS; i++) {
		int npeers = 0;

		if (!vnis[i].used)
			continue;
		for (j = 0; j < MAX_VNI_VTEPS; j++)
			if (vnis[i].peers[j].used)
				npeers++;
		fprintf(out,
			"%s{\"vni\":%d,\"vid\":%d,\"vrf\":\"%s\",\"l3\":%s,"
			"\"peers\":%d,\"macs\":%lu}",
			emitted++ ? "," : "",
			vnis[i].vni, vnis[i].vid, vnis[i].vrf,
			vnis[i].l3 ? "true" : "false",
			npeers, vnis[i].macs_synced);
	}
	fprintf(out, "]}}\n");
	pthread_mutex_unlock(&vxlan_lock);
}
