/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The switch-api socket, for the Prestera xCat.
 *
 * Newline-delimited JSON on /run/nosd.sock, as every datapath in this tree
 * serves it; internal/nosd/proto and internal/switchapi are the
 * specification. As many requests per connection as the client sends, and
 * as many connections at once as there are clients.
 *
 * WHAT IT ANSWERS IS MOSTLY "NO", ON PURPOSE. A capability reported before
 * the chip has been shown to do it gives a switch that accepts configuration
 * and silently does not apply it. Today the chip bridges every front-panel
 * port in VLAN 1 by itself and each port has a tap; that is what is claimed.
 * Every other operation answers unsupported, which the controller and the CLI
 * both treat as "this hardware cannot yet" rather than a failure.
 */
#include <errno.h>
#include <stdint.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "rstp.h"
#include "xcat.h"
#include "lldp.h"

#define CONTRACT "1.15"
#define DRIVER   "xcat"

/* A key's value out of one request line. Not a JSON parser, as in the other
 * C datapaths: the requests are flat and machine-written. */
static long req_int(const char *req, const char *key, long dflt)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	if ((p = strstr(req, pat)) == NULL)
		return dflt;
	return strtol(p + strlen(pat), NULL, 0);
}

static char *req_str(const char *req, const char *key, char *buf, size_t len)
{
	char pat[64];
	const char *p, *q;

	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	if ((p = strstr(req, pat)) == NULL)
		return NULL;
	p += strlen(pat);
	if ((q = strchr(p, '"')) == NULL || (size_t)(q - p) >= len)
		return NULL;
	memcpy(buf, p, (size_t)(q - p));
	buf[q - p] = '\0';
	return buf;
}

static void fail(FILE *out, const char *msg)
{
	fprintf(out, "{\"ok\":false,\"error\":\"%s\"}\n", msg);
}

static void unsupported(FILE *out, const char *op)
{
	fprintf(out, "{\"ok\":false,\"error\":\"not supported by this datapath: "
		"the xcat datapath does not implement %s yet\",\"unsupported\":true}\n", op);
}

/* Every field of switchapi.Capabilities, the false ones included: an omitted
 * field unmarshals as a definite "no", and a habit of omitting the zeroes
 * outlives the day they stop being true. */
static void capabilities(FILE *out)
{
	fprintf(out,
		"{\"ok\":true,\"result\":{\"Contract\":\"" CONTRACT "\","
		"\"Driver\":\"" DRIVER "\",\"MaxPorts\":%d,"
		"\"VLANs\":true,\"MaxVLANs\":4094,\"SVIs\":true,"
		"\"LAGs\":false,\"MaxLAGs\":0,\"MaxLAGMembers\":0,\"LACP\":false,"
		"\"STP\":%s,\"MLAG\":false,"
		"\"VirtualGateway\":false,\"VirtualGateway6\":false,"
		"\"MACAging\":true,\"QinQ\":false,"
		"\"L2Learning\":true,\"MaxFDB\":16384,"
		"\"L3\":%s,\"MaxV4\":%d,\"MaxV6\":%d,\"IPv6\":%s,"
		"\"ECMP\":%s,\"MaxECMP\":%d,"
		"\"ACL\":false,\"ACLSlices\":0,\"ACLEntries\":0,"
		"\"ACL6\":false,\"ACL6Entries\":0,"
		"\"Counters\":%s,\"SFP\":false,\"Breakout\":false,"
		"\"VXLAN\":false,\"CPUCounters\":true}}\n",
		xcat_nports(), nosaic_rstp_supported() ? "true" : "false",
		xcat_route_enabled() ? "true" : "false",
		xcat_route_capacity(), xcat_route6_capacity(),
		xcat_route6_capacity() ? "true" : "false",
		xcat_route_max_paths() ? "true" : "false", xcat_route_max_paths(),
		xcat_counters_supported() ? "true" : "false");
}

static void ports(FILE *out)
{
	int i;

	fprintf(out, "{\"ok\":true,\"result\":[");
	for (i = 0; i < xcat_nports(); i++)
		fprintf(out, "%s{\"Name\":\"%s\",\"Index\":%d}", i ? "," : "",
			xcat_port_name(i), xcat_port_asic(i));
	fprintf(out, "]}\n");
}

static int port_arg(FILE *out, const char *req)
{
	char name[32];
	int i;

	if (req_str(req, "name", name, sizeof(name)) == NULL) {
		fail(out, "missing name");
		return -1;
	}
	if ((i = xcat_port_find(name)) < 0) {
		fail(out, "unknown port");
		return -1;
	}
	return i;
}

static void port_status(FILE *out, const char *req)
{
	int i = port_arg(out, req), admin, frame, mtu = 0;
	uint32_t st;

	if (i < 0)
		return;
	admin = xcat_port_admin(i);
	st = xcat_port_mac_status(i);
	frame = xcat_port_max_frame(i);
	/* Header, one 802.1Q tag and the CRC. */
	if (frame > 22)
		mtu = frame - 22;
	fprintf(out,
		"{\"ok\":true,\"result\":{\"Name\":\"%s\",\"AdminUp\":%s,"
		"\"OperUp\":%s,\"SpeedMbps\":%d,\"FullDuplex\":%s,\"MTU\":%d}}\n",
		xcat_port_name(i), admin ? "true" : "false",
		admin && (st & 1) ? "true" : "false",
		!(st & 1) ? 0 : (st & 2) ? 1000 : (st & 4) ? 100 : 10,
		(st & 1) && (st & 8) ? "true" : "false", mtu);
}

static void port_admin(FILE *out, const char *req)
{
	int i = port_arg(out, req);

	if (i < 0)
		return;
	if (xcat_port_set_admin(i, strstr(req, "\"up\":true") != NULL) != 0) {
		fail(out, "setting the port's PHY failed");
		return;
	}
	fprintf(out, "{\"ok\":true,\"result\":{}}\n");
}

static void port_counters(FILE *out, const char *req)
{
	struct xcat_counters c;
	int i = port_arg(out, req);

	if (i < 0)
		return;
	if (xcat_port_counters(i, &c) != 0) {
		fail(out, "no counters for this port");
		return;
	}
	fprintf(out,
		"{\"ok\":true,\"result\":{"
		"\"RxPackets\":%llu,\"TxPackets\":%llu,"
		"\"RxBytes\":%llu,\"TxBytes\":%llu,"
		"\"RxErrors\":%llu,\"TxErrors\":%llu,"
		"\"RxDrops\":%llu,\"TxDrops\":%llu}}\n",
		(unsigned long long)c.rx_packets, (unsigned long long)c.tx_packets,
		(unsigned long long)c.rx_bytes, (unsigned long long)c.tx_bytes,
		(unsigned long long)c.rx_errors, (unsigned long long)c.tx_errors,
		(unsigned long long)c.rx_drops, (unsigned long long)c.tx_drops);
}

static void port_cpu_counters(FILE *out, const char *req)
{
	int i = port_arg(out, req);

	if (i < 0)
		return;
	if (xcat_port_cpu_counters(i, out) != 0)
		fail(out, "no CPU counters for this port");
}

/*
 * asic.reg -- one chip register, read-only, through the module's guard.
 * This board's diagnostic, not part of the contract: a refusal with a reason
 * is better than a read that wedges the bus.
 */
static void asic_reg(FILE *out, const char *req)
{
	uint32_t addr = (uint32_t)req_int(req, "addr", -1), v = 0;
	int i, rv;

	/* A counter word clears when read: a look at one would take its counts
	 * from the port's totals (counters.c). */
	for (i = 0; i < xcat_nports(); i++) {
		uint32_t base = xcat_mib_base(xcat_port_asic(i));

		if (base != 0 && addr >= base && addr < base + 0x80) {
			fail(out, "refused: a port counter clears on read; use port.counters");
			return;
		}
	}
	rv = xcat_reg_read(addr, &v);
	if (rv == -EPERM)
		fail(out, "refused: reading that register hangs the chip");
	else if (rv != 0)
		fail(out, "read failed");
	else
		fprintf(out, "{\"ok\":true,\"result\":{\"Addr\":%u,\"Value\":%u}}\n", addr, v);
}

static void lldp_set(FILE *out, const char *req)
{
	char name[32] = "", err[128];

	req_str(req, "name", name, sizeof(name));
	if (nosaic_lldp_set(name, strstr(req, "\"enabled\":true") != NULL,
			    err, sizeof(err)) != 0)
		fail(out, err);
	else
		fprintf(out, "{\"ok\":true,\"result\":{}}\n");
}

static void json_str(FILE *out, const char *s)
{
	fputc('"', out);
	for (; *s != '\0'; s++) {
		unsigned char c = (unsigned char)*s;

		if (c == '"' || c == '\\') {
			fputc('\\', out);
			fputc(c, out);
		} else if (c == '\n') {
			fputs("\\n", out);
		} else if (c == '\t') {
			fputs("\\t", out);
		} else if (c == '\r') {
			fputs("\\r", out);
		} else if (c < 0x20) {
			fprintf(out, "\\u%04x", c);
		} else {
			fputc(c, out);
		}
	}
	fputc('"', out);
}

static void reply(FILE *out, int rv, const char *err)
{
	if (rv == 0) {
		fprintf(out, "{\"ok\":true,\"result\":{}}\n");
		return;
	}
	fprintf(out, "{\"ok\":false,\"error\":");
	json_str(out, err[0] != '\0' ? err : "failed");
	fprintf(out, "%s}\n", rv == -2 ? ",\"unsupported\":true" : "");
}

/*
 * VLANs, SVIs and the spanning tree (vlan.c, ../common/rstp.c), as the
 * Broadcom datapaths answer them (common/query.c). Matched on the op exactly:
 * "vlan.port" is a prefix of "vlan.port.del".
 */
static int l2_op(FILE *out, const char *op, const char *req)
{
	char port[64] = "", name[64] = "", err[160] = "";
	int vid = req_int(req, "vid", 0), rv;

	req_str(req, "port", port, sizeof(port));
	req_str(req, "name", name, sizeof(name));
	if (!strcmp(op, "vlans")) {
		nosaic_vlan_query(out);
		return 1;
	} else if (!strcmp(op, "stp")) {
		nosaic_rstp_query(out);
		return 1;
	} else if (!strcmp(op, "vlan.add")) {
		rv = nosaic_vlan_add(vid, err, sizeof(err));
	} else if (!strcmp(op, "vlan.del")) {
		rv = nosaic_vlan_del(vid, err, sizeof(err));
	} else if (!strcmp(op, "vlan.port")) {
		rv = nosaic_vlan_port_set(port, vid, strstr(req, "\"tagged\":true") != NULL,
					  err, sizeof(err));
	} else if (!strcmp(op, "vlan.port.del")) {
		rv = nosaic_vlan_port_del(port, vid, err, sizeof(err));
	} else if (!strcmp(op, "svi.add")) {
		rv = nosaic_svi_add(vid, err, sizeof(err));
	} else if (!strcmp(op, "svi.del")) {
		rv = nosaic_svi_del(vid, err, sizeof(err));
	} else if (!strcmp(op, "mac.aging")) {
		fprintf(out, "{\"ok\":true,\"result\":{\"seconds\":%d}}\n", xcat_fdb_aging_get());
		return 1;
	} else if (!strcmp(op, "mac.aging.set")) {
		int sec = req_int(req, "seconds", 300);

		rv = xcat_fdb_aging_set(sec);
		if (rv != 0)
			snprintf(err, sizeof(err), "mac aging %d s: must be 10 to 630 in steps "
				 "of 10 on this chip", sec);
	} else if (!strcmp(op, "stp.set")) {
		rv = nosaic_rstp_set(strstr(req, "\"enabled\":true") != NULL,
				     req_int(req, "priority", 32768), req_int(req, "hello_time", 0),
				     req_int(req, "forward_delay", 0), req_int(req, "max_age", 0),
				     err, sizeof(err));
	} else if (!strcmp(op, "stp.port")) {
		rv = nosaic_rstp_port(name, strstr(req, "\"edge\":true") != NULL,
				      req_int(req, "cost", 0), req_int(req, "port_priority", 0),
				      strstr(req, "\"bpdu_guard\":true") != NULL,
				      strstr(req, "\"root_guard\":true") != NULL, err, sizeof(err));
	} else {
		return 0;
	}
	reply(out, rv, err);
	return 1;
}

/*
 * Requests are answered one at a time across all connections (conn(),
 * below). Each is short, and a PHY write is a page select followed by the
 * write, which two clients must not interleave.
 *
 * l2.fdb is the exception: its walk of the whole MAC table takes about
 * 0.3 s, measured, and serializing every other client's requests behind it
 * for that long would turn one `nosaic show mac` into a stall for the
 * controller and the gNMI server too. It is correct without answer_lock:
 * each register access it makes is already atomic in the driver, and
 * fdb_lock (main.c) is what actually keeps it from overlapping a flush, the
 * only other user of those five registers.
 */
static pthread_mutex_t answer_lock = PTHREAD_MUTEX_INITIALIZER;

static void answer(FILE *out, const char *req)
{
	char op[40];

	if (req_str(req, "op", op, sizeof(op)) == NULL) {
		fail(out, "missing op");
		return;
	}
	if (!strcmp(op, "capabilities"))
		capabilities(out);
	else if (!strcmp(op, "ports"))
		ports(out);
	else if (!strcmp(op, "port.status"))
		port_status(out, req);
	else if (!strcmp(op, "port.admin"))
		port_admin(out, req);
	else if (!strcmp(op, "l2.fdb")) {
		int rv;

		pthread_mutex_unlock(&answer_lock);
		rv = xcat_fdb_dump(out);
		pthread_mutex_lock(&answer_lock);
		if (rv != 0)
			fail(out, "reading the MAC table failed");
	} else if (!strcmp(op, "port.counters"))
		port_counters(out, req);
	else if (!strcmp(op, "port.cpu.counters"))
		port_cpu_counters(out, req);
	else if (!strcmp(op, "asic.reg"))
		asic_reg(out, req);
	else if (!strcmp(op, "l3.routes"))
		xcat_route_dump(out);
	else if (!strcmp(op, "l3.routes6"))	/* this board's diagnostic */
		xcat_route6_dump(out);
	else if (!strcmp(op, "lldp"))
		nosaic_lldp_query(out);
	else if (!strcmp(op, "lldp.config"))
		nosaic_lldp_config_query(out);
	else if (!strcmp(op, "lldp.set"))
		lldp_set(out, req);
	else if (!l2_op(out, op, req))
		unsupported(out, op);
}

/*
 * One thread per connection. The controller and the gNMI server each hold a
 * connection open for as long as they run, so a server that answered one
 * connection at a time would belong to whichever connected first, and every
 * `nosaic` command after it would wait forever. answer_lock (above) is what
 * actually serializes requests across those connections.
 */
static void *conn(void *arg)
{
	int cfd = (int)(intptr_t)arg;
	char line[4096];
	FILE *f = fdopen(cfd, "r+");

	if (f == NULL) {
		close(cfd);
		return NULL;
	}
	while (fgets(line, sizeof(line), f) != NULL) {
		pthread_mutex_lock(&answer_lock);
		answer(f, line);
		pthread_mutex_unlock(&answer_lock);
		fflush(f);
	}
	fclose(f);
	return NULL;
}

static void *serve(void *arg)
{
	int lfd = (int)(intptr_t)arg;

	for (;;) {
		pthread_t th;
		int cfd = accept(lfd, NULL, NULL);

		if (cfd < 0) {
			if (errno == EINTR || errno == ECONNABORTED)
				continue;
			break;
		}
		if (pthread_create(&th, NULL, conn, (void *)(intptr_t)cfd) != 0) {
			close(cfd);
			continue;
		}
		pthread_detach(th);
	}
	return NULL;
}

void xcat_sock_start(const char *path)
{
	struct sockaddr_un sa;
	pthread_t th;
	int lfd;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
	unlink(path);
	if ((lfd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0 ||
	    bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    listen(lfd, 8) != 0) {
		fprintf(stderr, "nosd-xcat: %s: %s\n", path, strerror(errno));
		if (lfd >= 0)
			close(lfd);
		return;
	}
	/* The CLI runs as a non-root operator; the daemon does not. */
	chmod(path, 0666);
	if (pthread_create(&th, NULL, serve, (void *)(intptr_t)lfd) != 0) {
		fprintf(stderr, "nosd-xcat: socket thread: %s\n", strerror(errno));
		close(lfd);
		return;
	}
	pthread_detach(th);
	printf("socket       %s\n", path);
}
