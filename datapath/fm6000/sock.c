/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The switch-api socket, for the FM6000.
 *
 * Newline-delimited JSON on /run/nosd.sock, exactly as every other datapath in
 * this tree serves it -- the CLI, the config model and the HAL above must not
 * be able to tell which silicon answered. internal/nosd/proto and
 * internal/switchapi are the specification; datapath/common/query.c is another
 * implementation of it, not the definition, and it cannot be reused here
 * because every answer in it comes from a bcm_* call.
 *
 * WHAT THIS ANSWERS TODAY IS MOSTLY "NO", AND THAT IS THE POINT. A datapath
 * that reports capabilities it does not have produces a switch that accepts
 * configuration and silently does not apply it. Capabilities here are derived
 * from what the chip has actually been brought up to do, so they become true
 * one at a time as the port progresses, and `nosaic show caps` is worth
 * reading from the first boot.
 */
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "aging.h"
#include "fdb.h"
#include "pci.h"
#include "regs.h"
#include "replay.h"
#include "serdes.h"
#include "sock.h"
#include "vlan.h"

#ifndef NOSAIC_QUERY_DRIVER
#define NOSAIC_QUERY_DRIVER "fm6000"
#endif

static struct fm6000 *sock_dev;
static const char *sock_path;

/* Admin state for ports 1..8; index 0 unused. */
static bool port_admin_up[9];

/* Pull an integer argument out of a request. The protocol is deliberately dull
 * and so is this: a real JSON parser here would be more code than the whole
 * server. Same approach as the Broadcom datapath's query.c. */
static long req_int(const char *req, const char *key, long dflt)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	if ((p = strstr(req, pat)) == NULL)
		return dflt;
	return strtol(p + strlen(pat), NULL, 0);
}

/* Pull a string argument out of a request into buf[len]. Returns buf on
 * success or NULL if the key is absent or the value does not fit. */
static char *req_str(const char *req, const char *key, char *buf, size_t len)
{
	char pat[64];
	const char *p, *q;
	size_t n;

	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	if ((p = strstr(req, pat)) == NULL)
		return NULL;
	p += strlen(pat);
	if ((q = strchr(p, '"')) == NULL)
		return NULL;
	n = (size_t)(q - p);
	if (n >= len)
		return NULL;
	memcpy(buf, p, n);
	buf[n] = '\0';
	return buf;
}

/* Parse "etN" -> N. Returns 0 on failure. */
static int port_from_name(const char *name)
{
	long n;

	if (name == NULL || (name[0] != 'e' || name[1] != 't'))
		return 0;
	n = strtol(name + 2, NULL, 10);
	if (n < 1 || n > 8)
		return 0;
	return (int)n;
}

/* Read PORT_STATUS and LANE_STATUS for a port. Both are 0 on failure. */
static void read_port_hw(const struct fm_port *p,
			 uint32_t *port_status, uint32_t *lane_status)
{
	uint32_t lb = FM6000_EPL_LANE(p->epl, p->lane);

	*port_status = 0;
	*lane_status = 0;
	if (sock_dev == NULL)
		return;
	fm_rd(sock_dev, lb, port_status);
	fm_rd(sock_dev, lb + FM6000_EPL_LANE_STATUS_OFF, lane_status);
}

/*
 * A port is up when it is admin up and its EPL says so: PORT_STATUS's up bits
 * and the lane's 0x940. The one definition, for `show ports` (port.status) and
 * the panel's lamps (led.c). A port outside the SerDes table is never read --
 * an EPL that was not brought up can take the chip off the bus -- and is down.
 */
static bool link_up(int port, const struct fm_port *p)
{
	uint32_t ps, ls;

	read_port_hw(p, &ps, &ls);
	return (ps & FM6000_PORT_STATUS_UP) == FM6000_PORT_STATUS_UP &&
	       (ls & 0x940u) == 0x940u;
}

int fm_port_link_up(int port)
{
	const struct fm_port *p;

	if (port < 1 || port >= (int)(sizeof port_admin_up / sizeof port_admin_up[0]) ||
	    !port_admin_up[port] || (p = fm_port_lookup(port)) == NULL)
		return 0;
	return link_up(port, p) ? 1 : 0;
}

/*
 * A port's MTU is its EPL MAC's RxMaxFrameLength (MAC_CFG bits [79:64], word
 * 2 [15:0]) less 20: the 14-byte header, a 4-byte 802.1Q tag and... the
 * offset a forwarding chip uses -- every port it configured read 0x2414 =
 * 9236 for 9216. Frames longer than that are received as oversize errors.
 */
#define PORT_MTU_OVERHEAD	20u
#define PORT_MTU_MIN		576u
#define PORT_MTU_MAX		9216u

static int port_mtu(const struct fm_port *p, unsigned *mtu)
{
	uint32_t w = 0;
	int rv;

	if (sock_dev == NULL)
		return FM_ERR;
	rv = fm_rd(sock_dev, FM6000_EPL_LANE(p->epl, p->lane) + FM6000_EPL_MAC_CFG + 2u, &w);
	if (rv == FM_OK)
		*mtu = (w & 0xffffu) > PORT_MTU_OVERHEAD ? (w & 0xffffu) - PORT_MTU_OVERHEAD : 0;
	return rv;
}

static int set_port_mtu(const struct fm_port *p, unsigned mtu)
{
	uint32_t a = FM6000_EPL_LANE(p->epl, p->lane) + FM6000_EPL_MAC_CFG, w[4];
	unsigned i;
	int rv = FM_OK;

	/* All four words, read then written lowest first: a multi-word
	 * register commits on its last word. */
	for (i = 0; i < 4 && rv == FM_OK; i++)
		rv = fm_rd(sock_dev, a + i, &w[i]);
	if (rv != FM_OK)
		return rv;
	w[2] = (w[2] & ~0xffffu) | ((mtu + PORT_MTU_OVERHEAD) & 0xffffu);
	for (i = 0; i < 4 && rv == FM_OK; i++)
		rv = fm_wr(sock_dev, a + i, w[i]);
	return rv;
}

/* The reply to a write: ok, an error with its reason, or unsupported. */
static void reply(FILE *out, int rv, const char *err)
{
	const char *p;

	if (rv == 0) {
		fprintf(out, "{\"ok\":true}\n");
		return;
	}
	fprintf(out, "{\"ok\":false,\"error\":\"");
	for (p = err[0] != '\0' ? err : "failed"; *p != '\0'; p++)
		if (*p != '"' && *p != '\\')
			fputc(*p, out);
	fprintf(out, "\"%s}\n", rv == -2 ? ",\"unsupported\":true" : "");
}

/*
 * VLANs and SVIs. Matched on the op exactly, as the Broadcom datapaths do:
 * "vlan.port" is a prefix of "vlan.port.del", and port names are arbitrary.
 * Returns 1 if the request was one of these.
 */
static int handle_vlan(FILE *out, const char *req)
{
	char op[32], port[64], err[160];
	int vid = (int)req_int(req, "vid", 0), rv;

	op[0] = port[0] = err[0] = '\0';
	if (req_str(req, "op", op, sizeof op) == NULL)
		return 0;
	(void)req_str(req, "port", port, sizeof port);
	if (strcmp(op, "vlans") == 0) {
		fm_vlan_query(out);
		return 1;
	} else if (strcmp(op, "vlan.add") == 0) {
		rv = fm_vlan_add(vid, err, sizeof err);
	} else if (strcmp(op, "vlan.del") == 0) {
		rv = fm_vlan_del(vid, err, sizeof err);
	} else if (strcmp(op, "vlan.port") == 0) {
		rv = fm_vlan_port_set(port, vid, strstr(req, "\"tagged\":true") != NULL,
				      err, sizeof err);
	} else if (strcmp(op, "vlan.port.del") == 0) {
		rv = fm_vlan_port_del(port, vid, err, sizeof err);
	} else if (strcmp(op, "svi.add") == 0) {
		rv = fm_svi_add(vid, err, sizeof err);
	} else if (strcmp(op, "svi.del") == 0) {
		rv = fm_svi_del(vid, err, sizeof err);
	} else {
		return 0;
	}
	reply(out, rv, err);
	return 1;
}

/*
 * MAC aging (switchapi 1.12): mac.aging.set {seconds}, mac.aging. The
 * sweeper (aging.c) works with our own L2AR's learning tags, so under the
 * capture's (/mnt/flash/pipeline-capture) it is unsupported.
 */
static int handle_mac(FILE *out, const char *req)
{
	char op[32], err[160];
	int rv;

	op[0] = err[0] = '\0';
	if (req_str(req, "op", op, sizeof op) == NULL)
		return 0;
	if (strcmp(op, "l2.fdb") == 0) {
		if (sock_dev == NULL || fm_fdb_write(sock_dev, out) != FM_OK) {
			snprintf(err, sizeof err, "reading the MAC table failed");
			reply(out, -1, err);
		}
		return 1;
	}
	if (strcmp(op, "mac.aging") == 0) {
		fprintf(out, "{\"ok\":true,\"result\":{\"seconds\":%d}}\n", fm_aging_get());
		return 1;
	}
	if (strcmp(op, "mac.aging.set") != 0)
		return 0;
	if (!fm_pipeline_nosaic || sock_dev == NULL) {
		snprintf(err, sizeof err, "mac aging needs NOSaic's own L2AR (not /mnt/flash/pipeline-capture)");
		rv = -2;
	} else {
		int s = (int)req_int(req, "seconds", FM_AGING_DEFAULT);

		if (s != 0 && (s < FM_AGING_MIN || s > FM_AGING_MAX)) {
			snprintf(err, sizeof err, "mac aging %d s: must be %d to %d, or 0 for never",
				 s, FM_AGING_MIN, FM_AGING_MAX);
			rv = -1;
		} else {
			pthread_mutex_lock(&fm_cfg_lock);
			rv = fm_aging_set(sock_dev, s, NULL) == FM_OK ? 0 : -1;
			pthread_mutex_unlock(&fm_cfg_lock);
			if (rv != 0)
				snprintf(err, sizeof err, "mac aging %d s: writing the sweeper failed", s);
		}
	}
	reply(out, rv, err);
	return 1;
}

static void answer(FILE *out, const char *req)
{
	if (handle_vlan(out, req))
		return;
	if (handle_mac(out, req))
		return;

	/*
	 * capabilities. Every one of these is false or zero because none of it
	 * has been demonstrated on this chip yet, and the honest answer to
	 * "can you route" on a board whose ports have never linked is no.
	 *
	 * The fields become true as milestones land, and each should be turned
	 * on by the code that makes it true rather than in advance.
	 */
	if (strstr(req, "\"capabilities\"") != NULL) {
		/*
		 * EVERY field of switchapi.Capabilities, including the ones
		 * that are false -- not just the interesting ones.
		 *
		 * Omitting a field is not neutral: the Go side unmarshals the
		 * zero value and the CLI reports it as a definite "no". The
		 * Trident2+ datapath left ECMP out of this response and `show
		 * caps` answered "ecmp no" on a switch that had a working ECMP
		 * group in the chip, so an operator reading it would have
		 * designed around a limitation the board did not have. Here the
		 * zeroes happen to be true, which is exactly when the habit of
		 * omitting them takes hold.
		 */
		/*
		 * VLANs and SVIs are implemented (vlan.c). L3 is false although
		 * the chip routes IPv4 and IPv6 in hardware: the FIB mirrors the
		 * kernel's (fib_sync), and the contract's l3.route.* operations
		 * that "L3" promises are not implemented here.
		 */
		fprintf(out,
			"{\"ok\":true,\"result\":{\"Contract\":\"1.13\","
			"\"Driver\":\"%s\",\"MaxPorts\":8,"
			"\"VLANs\":true,\"MaxVLANs\":4091,\"SVIs\":true,"
			"\"LAGs\":false,\"MaxLAGs\":0,\"MaxLAGMembers\":0,\"LACP\":false,"
			"\"STP\":false,\"MLAG\":false,"
			"\"VirtualGateway\":false,\"VirtualGateway6\":false,"
			"\"MACAging\":%s,\"QinQ\":false,"
			"\"L2Learning\":%s,\"MaxFDB\":%u,"
			"\"L3\":false,\"MaxV4\":0,\"MaxV6\":0,\"IPv6\":false,"
			"\"ECMP\":false,\"MaxECMP\":0,"
			"\"ACL\":false,\"ACLSlices\":0,\"ACLEntries\":0,"
			"\"ACL6\":false,\"ACL6Entries\":0,"
			"\"Counters\":false,\"SFP\":false,\"Breakout\":false,"
			"\"VXLAN\":false}}\n",
			NOSAIC_QUERY_DRIVER, fm_pipeline_nosaic ? "true" : "false",
			fm_pipeline_nosaic ? "true" : "false", fm_pipeline_nosaic ? FM_FDB_ENTRIES : 0u);
		return;
	}

	/* ports: enumerate the eight known front-panel ports. */
	if (strstr(req, "\"ports\"") != NULL &&
	    strstr(req, "\"asic.ports\"") == NULL) {
		int i;
		const char *sep = "";

		fprintf(out, "{\"ok\":true,\"result\":[");
		for (i = 1; i <= 8; i++) {
			const struct fm_port *p = fm_port_lookup(i);

			if (p == NULL)
				continue;
			fprintf(out, "%s{\"Name\":\"et%d\",\"Index\":%d}",
				sep, p->port, p->port);
			sep = ",";
		}
		fprintf(out, "]}\n");
		return;
	}

	/* port.status: read PORT_STATUS and LANE_STATUS from hardware. */
	if (strstr(req, "\"port.status\"") != NULL) {
		char name[32];
		const struct fm_port *p;
		uint32_t ps, ls;
		unsigned mtu = 0;
		bool admin_up, oper_up;
		int port;

		if (req_str(req, "name", name, sizeof(name)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"missing name\"}\n");
			return;
		}
		if ((port = port_from_name(name)) == 0 ||
		    (p = fm_port_lookup(port)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"unknown port\"}\n");
			return;
		}
		read_port_hw(p, &ps, &ls);
		if (port_mtu(p, &mtu) != FM_OK)
			mtu = 0;
		admin_up = port_admin_up[port];
		oper_up = link_up(port, p);
		fprintf(out,
			"{\"ok\":true,\"result\":{"
			"\"Name\":\"%s\","
			"\"AdminUp\":%s,"
			"\"OperUp\":%s,"
			"\"SpeedMbps\":10000,"
			"\"FullDuplex\":true,"
			"\"MTU\":%u}}\n",
			name,
			admin_up ? "true" : "false",
			oper_up  ? "true" : "false", mtu);
		return;
	}

	/* port.mtu: the largest frame the port's MAC accepts. */
	if (strstr(req, "\"port.mtu\"") != NULL) {
		char name[32];
		const struct fm_port *p;
		long mtu = req_int(req, "mtu", 0);
		int port, rv;

		if (req_str(req, "name", name, sizeof(name)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"missing name\"}\n");
			return;
		}
		if ((port = port_from_name(name)) == 0 ||
		    (p = fm_port_lookup(port)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"unknown port\"}\n");
			return;
		}
		if (mtu < (long)PORT_MTU_MIN || mtu > (long)PORT_MTU_MAX) {
			fprintf(out, "{\"ok\":false,\"error\":\"mtu must be %u..%u\"}\n",
				PORT_MTU_MIN, PORT_MTU_MAX);
			return;
		}
		if (sock_dev == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"no chip attached\"}\n");
			return;
		}
		pthread_mutex_lock(&fm_cfg_lock);
		rv = set_port_mtu(p, (unsigned)mtu);
		pthread_mutex_unlock(&fm_cfg_lock);
		fprintf(out, rv == FM_OK ? "{\"ok\":true,\"result\":{}}\n"
					 : "{\"ok\":false,\"error\":\"write failed\"}\n");
		return;
	}

	/* port.admin: bring a port up or down. */
	if (strstr(req, "\"port.admin\"") != NULL) {
		char name[32];
		const struct fm_port *p;
		bool up;
		int port;

		if (req_str(req, "name", name, sizeof(name)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"missing name\"}\n");
			return;
		}
		if ((port = port_from_name(name)) == 0 ||
		    (p = fm_port_lookup(port)) == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"unknown port\"}\n");
			return;
		}
		up = strstr(req, "\"up\":true") != NULL;
		if (port_admin_up[port] == up) {
			fprintf(out, "{\"ok\":true,\"result\":{}}\n");
			return;
		}
		if (up) {
			uint32_t ps = 0, ls = 0;
			struct fm_lane_report rep;
			int rv;

			if (sock_dev == NULL) {
				fprintf(out,
					"{\"ok\":false,\"error\":\"no chip attached\"}\n");
				return;
			}
			/*
			 * If the lane is already locked (e.g. nosd restarted but
			 * the chip was never power-cycled), record admin up and
			 * return without touching the SerDes.  Re-running
			 * fm_lane_enable on a live lane issues a SBus device reset
			 * at step 1, which kills the lock, and the lane may not
			 * re-lock quickly enough to satisfy the wait.
			 */
			read_port_hw(p, &ps, &ls);
			if ((ps & FM6000_PORT_STATUS_UP) == FM6000_PORT_STATUS_UP &&
			    (ls & 0x940u) == 0x940u) {
				port_admin_up[port] = true;
				fprintf(out, "{\"ok\":true,\"result\":{}}\n");
				return;
			}
			memset(&rep, 0, sizeof(rep));
			pthread_mutex_lock(&fm_cfg_lock);
			rv = fm_lane_enable(sock_dev, p, &rep);
			pthread_mutex_unlock(&fm_cfg_lock);
			if (rv != FM_OK) {
				fprintf(out,
					"{\"ok\":false,\"error\":\"lane enable failed at step %d\"}\n",
					rep.reached);
				return;
			}
		}
		port_admin_up[port] = up;
		fprintf(out, "{\"ok\":true,\"result\":{}}\n");
		return;
	}

	/*
	 * asic.state -- this board's own diagnostic, not part of the contract.
	 *
	 * It exists because the single most important fact about this chip is
	 * one the contract has no field for: whether it is still on the PCIe
	 * bus. An operator looking at a switch that has stopped working needs
	 * that before anything else, and needs it without running a tool that
	 * might itself touch the chip.
	 */
	if (strstr(req, "\"asic.state\"") != NULL) {
		int off = sock_dev ? fm_is_offbus(sock_dev) : 1;

		fprintf(out,
			"{\"ok\":true,\"result\":{\"Slot\":\"%s\","
			"\"BarBytes\":%zu,\"OnBus\":%s,\"BanksInitialised\":%s,"
			"\"Reads\":%llu,\"Writes\":%llu,\"Refused\":%llu}}\n",
			sock_dev ? sock_dev->slot : "",
			sock_dev ? sock_dev->bar_bytes : 0,
			off ? "false" : "true",
			(sock_dev && sock_dev->banks_ready) ? "true" : "false",
			sock_dev ? sock_dev->reads : 0,
			sock_dev ? sock_dev->writes : 0,
			sock_dev ? sock_dev->refused : 0);
		return;
	}

	/*
	 * asic.reg -- read one register by word address.
	 *
	 * Read-only, and it goes through the same guard as everything else, so
	 * asking for a bank memory on a cold chip gets a refusal with a reason
	 * rather than a dead switch. That refusal is the feature.
	 */
	if (strstr(req, "\"asic.reg\"") != NULL) {
		uint32_t word = (uint32_t)req_int(req, "word", 0), v = 0;
		const char *why;
		int rv;

		if (sock_dev == NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"no chip attached\"}\n");
			return;
		}
		if ((why = fm_hazard(sock_dev, word, 0)) != NULL) {
			fprintf(out, "{\"ok\":false,\"error\":\"refused: %s\"}\n", why);
			return;
		}
		rv = fm_rd(sock_dev, word, &v);
		if (rv == FM_OK)
			fprintf(out,
				"{\"ok\":true,\"result\":{\"Word\":%u,"
				"\"Block\":\"%s\",\"Value\":%u}}\n",
				word, fm_block_name(word), v);
		else if (rv == FM_EOFFBUS)
			fprintf(out,
				"{\"ok\":false,\"error\":\"chip is off the PCIe bus\"}\n");
		else
			fprintf(out, "{\"ok\":false,\"error\":\"read failed\"}\n");
		return;
	}

	/*
	 * Everything else. Unsupported rather than an error, because the
	 * difference survives the wire and is what stops the capability model
	 * quietly ceasing to mean anything: "this hardware cannot yet" is not
	 * "this went wrong".
	 */
	fprintf(out,
		"{\"ok\":false,\"error\":\"not supported by this datapath: "
		"the fm6000 port does not implement this operation yet\",\"unsupported\":true}\n");
}

static void *serve(void *arg)
{
	int lfd = *(int *)arg;

	for (;;) {
		int cfd = accept(lfd, NULL, NULL);
		FILE *f;
		char line[4096];

		if (cfd < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if ((f = fdopen(cfd, "r+")) == NULL) {
			close(cfd);
			continue;
		}
		/* As many requests per connection as the client sends: the CLI
		 * dials once and issues every call down the same socket, and a
		 * server that answers one and closes breaks the second with a
		 * write error that looks like a network fault. */
		while (fgets(line, sizeof(line), f) != NULL) {
			answer(f, line);
			fflush(f);
		}
		fclose(f);
	}
	return NULL;
}

int fm_sock_start(struct fm6000 *d, const char *path)
{
	static int lfd;
	struct sockaddr_un sa;
	pthread_t th;

	sock_dev = d;
	sock_path = path ? path : NOSAIC_QUERY_SOCKET;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", sock_path);
	unlink(sock_path);

	if ((lfd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0)
		return -1;
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(lfd);
		return -1;
	}
	/* The CLI runs as a non-root operator; the daemon does not. */
	chmod(sock_path, 0666);
	if (listen(lfd, 8) != 0) {
		close(lfd);
		return -1;
	}
	if (pthread_create(&th, NULL, serve, &lfd) != 0) {
		close(lfd);
		return -1;
	}
	pthread_detach(th);
	return 0;
}
