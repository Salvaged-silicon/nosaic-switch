/*
 * nosaic vlan | svi | switchport | lag | show vlans | show lags -- the C
 * CLI's half of switchapi 1.2 and 1.3, for the board the Go CLI cannot run on.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Same words, same meaning as cmd/nosaic/vlan.go: a configuration line that
 * works on one switch works on every switch, which is what the single-CLI
 * commitment is for. `switchport` states a port's whole membership and
 * removes what the line does not name, so it can be applied over and over.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "query.h"
#include "show.h"

#define MAX_VID 4096

/* One request, and its error printed if it failed. 0 on success. */
static int ask(const char *req)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, req);

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		char err[256];

		nosaic_jstr(resp, "error", err, sizeof(err));
		fprintf(stderr, "nosaic: %s\n", err[0] ? err : resp);
		free(resp);
		return 1;
	}
	free(resp);
	return 0;
}

static int parse_vid(const char *s)
{
	char *end;
	long v = strtol(s, &end, 10);

	if (*s == '\0' || *end != '\0' || v < 1 || v > 4094) {
		fprintf(stderr, "nosaic: vlan \"%s\" is not a number from 1 to 4094\n", s);
		return -1;
	}
	return (int)v;
}

int nosaic_vlan_cmd(int argc, char **argv)
{
	char req[128];
	int vid;

	if (argc != 4 || (strcmp(argv[2], "add") != 0 && strcmp(argv[2], "del") != 0)) {
		fprintf(stderr, "usage: nosaic vlan add|del <vid>\n");
		return 2;
	}
	if ((vid = parse_vid(argv[3])) < 0)
		return 2;
	snprintf(req, sizeof(req), "{\"op\":\"vlan.%s\",\"args\":{\"vid\":%d}}",
		 argv[2], vid);
	return ask(req);
}

int nosaic_svi_cmd(int argc, char **argv)
{
	char req[128];
	int vid;

	if (argc != 4 || (strcmp(argv[2], "add") != 0 && strcmp(argv[2], "del") != 0)) {
		fprintf(stderr, "usage: nosaic svi add|del <vid>\n");
		return 2;
	}
	if ((vid = parse_vid(argv[3])) < 0)
		return 2;
	snprintf(req, sizeof(req), "{\"op\":\"svi.%s\",\"args\":{\"vid\":%d}}",
		 argv[2], vid);
	if (ask(req) != 0)
		return 1;
	if (strcmp(argv[2], "add") == 0)
		printf("vlan%d\n", vid);
	return 0;
}

/*
 * The `vlans` answer, walked for one port: have[vid] is 0 (not a member),
 * 1 (untagged) or 2 (tagged). The shape is ours --
 *   {"VID":10,"SVI":true,"Members":[{"Port":"swp1","Tagged":false},...]}
 * -- so finding each record by its key is enough.
 */
static char *vlans(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"vlans\"}");

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return NULL;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		char err[256];

		nosaic_jstr(resp, "error", err, sizeof(err));
		fprintf(stderr, "nosaic: %s\n", err[0] ? err : resp);
		free(resp);
		return NULL;
	}
	return resp;
}

static void membership(const char *resp, const char *port, unsigned char *have)
{
	const char *v = resp;
	char pat[96];

	memset(have, 0, MAX_VID);
	snprintf(pat, sizeof(pat), "{\"Port\":\"%s\",", port);
	while ((v = strstr(v, "{\"VID\":")) != NULL) {
		int vid = atoi(v + 7);
		const char *next = strstr(v + 1, "{\"VID\":");
		const char *m = strstr(v, pat);

		if (m != NULL && (next == NULL || m < next) && vid > 0 && vid < MAX_VID)
			have[vid] = strncmp(m + strlen(pat), "\"Tagged\":true", 13) == 0 ? 2 : 1;
		v++;
	}
}

int nosaic_switchport_cmd(int argc, char **argv)
{
	static const char usage[] =
		"usage: nosaic switchport <port> access <vid>\n"
		"       nosaic switchport <port> trunk <vid,...> [native <vid>] [tpid <0x..>]\n"
		"       nosaic switchport <port> tunnel <svid> [access <cvid>]\n"
		"       nosaic switchport <port> none\n";
	unsigned char want[MAX_VID], have[MAX_VID];
	const char *port;
	char req[256], *resp;
	int vid, cvid, rc = 0, tpid = -1;

	if (argc < 4) {
		fputs(usage, stderr);
		return 2;
	}
	port = argv[2];
	/*
	 * A QinQ customer port: one statement, one membership. "access <cvid>"
	 * gives untagged ingress its own tag before svid wraps it, instead of
	 * folding straight into svid with no tag of its own.
	 */
	if (strcmp(argv[3], "tunnel") == 0) {
		if ((argc != 5 && argc != 7) ||
		    (argc == 7 && strcmp(argv[5], "access") != 0)) {
			fputs(usage, stderr);
			return 2;
		}
		if ((vid = parse_vid(argv[4])) < 0)
			return 2;
		cvid = 0;
		if (argc == 7 && (cvid = parse_vid(argv[6])) < 0)
			return 2;
		snprintf(req, sizeof(req), "{\"op\":\"vlan.tunnel\",\"args\":"
			 "{\"name\":\"%s\",\"svid\":%d,\"cvid\":%d}}", port, vid, cvid);
		return ask(req);
	}
	/* A trunk's outer TPID, if given: the last two words. */
	if (strcmp(argv[3], "trunk") == 0) {
		tpid = 0;
		if (argc >= 7 && strcmp(argv[argc - 2], "tpid") == 0) {
			tpid = (int)strtol(argv[argc - 1], NULL, 0);
			argc -= 2;
		}
	}
	memset(want, 0, sizeof(want));
	if (strcmp(argv[3], "access") == 0 && argc == 5) {
		if ((vid = parse_vid(argv[4])) < 0)
			return 2;
		want[vid] = 1;
	} else if (strcmp(argv[3], "trunk") == 0 && (argc == 5 || argc == 7)) {
		char list[256], *tok, *save = NULL;

		snprintf(list, sizeof(list), "%s", argv[4]);
		for (tok = strtok_r(list, ",", &save); tok != NULL;
		     tok = strtok_r(NULL, ",", &save)) {
			if ((vid = parse_vid(tok)) < 0)
				return 2;
			want[vid] = 2;
		}
		if (argc == 7) {
			if (strcmp(argv[5], "native") != 0) {
				fputs(usage, stderr);
				return 2;
			}
			if ((vid = parse_vid(argv[6])) < 0)
				return 2;
			want[vid] = 1;
		}
	} else if (strcmp(argv[3], "none") != 0 || argc != 4) {
		fputs(usage, stderr);
		return 2;
	}

	if ((resp = vlans()) == NULL)
		return 1;
	membership(resp, port, have);
	free(resp);

	/* Removals first, so a native VLAN moving elsewhere is not briefly two. */
	for (vid = 1; vid < MAX_VID; vid++) {
		if (have[vid] && !want[vid]) {
			snprintf(req, sizeof(req), "{\"op\":\"vlan.port.del\",\"args\":"
				 "{\"vid\":%d,\"port\":\"%s\"}}", vid, port);
			rc |= ask(req);
		}
	}
	for (vid = 1; vid < MAX_VID; vid++) {
		if (!want[vid] || want[vid] == have[vid])
			continue;
		snprintf(req, sizeof(req), "{\"op\":\"vlan.port\",\"args\":"
			 "{\"vid\":%d,\"port\":\"%s\"%s}}", vid, port,
			 want[vid] == 2 ? ",\"tagged\":true" : "");
		rc |= ask(req);
	}
	/* The whole statement: a trunk line without a tpid is 0x8100 again. */
	if (tpid >= 0) {
		snprintf(req, sizeof(req), "{\"op\":\"port.tpid\",\"args\":"
			 "{\"name\":\"%s\",\"tpid\":%d}}", port, tpid);
		rc |= ask(req);
	}
	return rc;
}

int nosaic_show_vlans(void)
{
	char *resp = vlans();
	const char *v;
	int any = 0;

	if (resp == NULL)
		return 1;
	for (v = resp; (v = strstr(v, "{\"VID\":")) != NULL; v++) {
		const char *next = strstr(v + 1, "{\"VID\":");
		const char *m = v;
		char untagged[512] = "", tagged[512] = "", tunnel[512] = "";
		int vid = atoi(v + 7);

		if (!any)
			printf("%-6s%-9s%-24s%-24s%s\n", "VLAN", "SVI", "UNTAGGED", "TAGGED", "TUNNEL");
		any = 1;
		while ((m = strstr(m, "{\"Port\":\"")) != NULL && (next == NULL || m < next)) {
			char name[64];
			const char *q = m + 9;
			size_t n = 0;
			char *dst;

			while (*q != '"' && *q != '\0' && n + 1 < sizeof(name))
				name[n++] = *q++;
			name[n] = '\0';
			/* {"Port":"<name>","Tagged":true|false,"Tunnel":..,"TPID":n}
			 * -- q is at the name's closing quote. */
			{
				const char *e = strchr(q, '}');
				const char *tu = strstr(q, "\"Tunnel\":true");
				const char *sv = strstr(q, "\"SVID\":");
				const char *tp = strstr(q, "\"TPID\":");
				int t = tp != NULL && (e == NULL || tp < e) ? atoi(tp + 7) : 0x8100;
				int svid = sv != NULL && (e == NULL || sv < e) ? atoi(sv + 7) : 0;

				dst = strncmp(q, "\",\"Tagged\":true", 15) == 0 ? tagged : untagged;
				if (tu != NULL && (e == NULL || tu < e))
					dst = tunnel;
				if (dst[0] != '\0')
					strncat(dst, ",", 511 - strlen(dst));
				strncat(dst, name, 511 - strlen(dst));
				if (dst == tunnel && svid != 0 && svid != vid) {
					/* A separate customer VLAN: this row is listed under
					 * it, not the service VLAN it is wrapped in. */
					char s[16];

					snprintf(s, sizeof(s), "(%d)", svid);
					strncat(dst, s, 511 - strlen(dst));
				} else if (dst != tunnel && t != 0x8100) {
					char s[16];

					snprintf(s, sizeof(s), "(0x%04x)", t);
					strncat(dst, s, 511 - strlen(dst));
				}
			}
			m++;
		}
		{
			char svi[16] = "-";

			if (strstr(v, "\"SVI\":true") != NULL &&
			    (next == NULL || strstr(v, "\"SVI\":true") < next))
				snprintf(svi, sizeof(svi), "vlan%d", vid);
			printf("%-6d%-9s%-24s%-24s%s\n", vid, svi,
			       untagged[0] ? untagged : "-", tagged[0] ? tagged : "-",
			       tunnel[0] ? tunnel : "-");
		}
	}
	if (!any)
		printf("no vlans; add one with: nosaic vlan add <vid>\n");
	free(resp);
	return 0;
}

/*
 * nosaic lag <poN> lacp|static <port,...> [mlag <id>] [rate fast|slow]
 *            [mode active|passive] [port-priority <n>]  |  nosaic lag <poN> none
 *
 * The LAG's whole configuration, like cmd/nosaic/lag.go: members the line
 * does not name leave, and options it leaves out go back to their defaults.
 */
int nosaic_lag_cmd(int argc, char **argv)
{
	static const char usage[] =
		"usage: nosaic lag <poN> lacp|static <port,...> [mlag <id>] [rate fast|slow]\n"
		"                  [mode active|passive] [port-priority <n>]\n"
		"       nosaic lag <poN> none\n";
	char req[1024], list[512], rate[8] = "", *tok, *save = NULL;
	size_t n;
	int first = 1, mlag = 0, passive = 0, pprio = 0, i;

	if (argc == 4 && strcmp(argv[3], "none") == 0) {
		snprintf(req, sizeof(req), "{\"op\":\"lag.del\",\"args\":"
			 "{\"name\":\"%s\"}}", argv[2]);
		return ask(req);
	}
	if (argc < 5 || (argc - 5) % 2 != 0 ||
	    (strcmp(argv[3], "lacp") != 0 && strcmp(argv[3], "static") != 0)) {
		fputs(usage, stderr);
		return 2;
	}
	/* Keyword and value pairs after the ports, in any order. */
	for (i = 5; i + 1 < argc; i += 2) {
		if (strcmp(argv[i], "mlag") == 0) {
			if ((mlag = atoi(argv[i + 1])) < 1) {
				fprintf(stderr, "nosaic: mlag id \"%s\" is not a number from 1\n", argv[i + 1]);
				return 2;
			}
		} else if (strcmp(argv[i], "rate") == 0) {
			snprintf(rate, sizeof(rate), "%s", argv[i + 1]);
		} else if (strcmp(argv[i], "mode") == 0) {
			if (strcmp(argv[i + 1], "active") != 0 && strcmp(argv[i + 1], "passive") != 0) {
				fprintf(stderr, "nosaic: lacp mode \"%s\": active or passive\n", argv[i + 1]);
				return 2;
			}
			passive = strcmp(argv[i + 1], "passive") == 0;
		} else if (strcmp(argv[i], "port-priority") == 0) {
			pprio = atoi(argv[i + 1]);
		} else {
			fputs(usage, stderr);
			return 2;
		}
	}
	snprintf(req, sizeof(req), "{\"op\":\"lag.add\",\"args\":"
		 "{\"name\":\"%s\"%s}}", argv[2],
		 strcmp(argv[3], "lacp") == 0 ? ",\"lacp\":true" : "");
	if (ask(req) != 0)
		return 1;
	n = (size_t)snprintf(req, sizeof(req), "{\"op\":\"lag.members\",\"args\":"
			     "{\"name\":\"%s\",\"ports\":[", argv[2]);
	snprintf(list, sizeof(list), "%s", argv[4]);
	for (tok = strtok_r(list, ",", &save); tok != NULL && n < sizeof(req);
	     tok = strtok_r(NULL, ",", &save)) {
		n += (size_t)snprintf(req + n, sizeof(req) - n, "%s\"%s\"",
				      first ? "" : ",", tok);
		first = 0;
	}
	if (n < sizeof(req))
		snprintf(req + n, sizeof(req) - n, "]}}");
	if (ask(req) != 0)
		return 1;
	/* The whole configuration: what a line leaves out is the default. */
	snprintf(req, sizeof(req), "{\"op\":\"lag.options\",\"args\":{\"name\":\"%s\","
		 "\"rate\":\"%s\",\"passive\":%s,\"port_priority\":%d}}", argv[2], rate,
		 passive ? "true" : "false", pprio);
	if (ask(req) != 0)
		return 1;
	snprintf(req, sizeof(req), "{\"op\":\"lag.mlag\",\"args\":"
		 "{\"name\":\"%s\",\"mlag\":%d}}", argv[2], mlag);
	return ask(req);
}

/* nosaic lacp system-priority <n> */
int nosaic_lacp_cmd(int argc, char **argv)
{
	char req[128];

	if (argc != 4 || strcmp(argv[2], "system-priority") != 0) {
		fprintf(stderr, "usage: nosaic lacp system-priority <n>\n");
		return 2;
	}
	snprintf(req, sizeof(req), "{\"op\":\"lacp.priority\",\"args\":{\"priority\":%d}}",
		 atoi(argv[3]));
	return ask(req);
}

/* nosaic mac aging <seconds>: 0 is never, 10-1000000 otherwise. */
int nosaic_mac_cmd(int argc, char **argv)
{
	char req[128];

	if (argc != 4 || strcmp(argv[2], "aging") != 0) {
		fprintf(stderr, "usage: nosaic mac aging <seconds>\n");
		return 2;
	}
	snprintf(req, sizeof(req), "{\"op\":\"mac.aging.set\",\"args\":{\"seconds\":%d}}",
		 atoi(argv[3]));
	return ask(req);
}

int nosaic_show_mac(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"mac.aging\"}");
	int s;

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		fprintf(stderr, "nosaic: %s", resp);
		free(resp);
		return 1;
	}
	s = nosaic_jint(resp, "seconds", -1);
	if (s == 0)
		printf("%-14snever\n", "aging");
	else
		printf("%-14s%d s\n", "aging", s);
	free(resp);
	return 0;
}

int nosaic_show_lags(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"lags\"}");
	const char *g;
	int any = 0;

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		char err[256];

		nosaic_jstr(resp, "error", err, sizeof(err));
		fprintf(stderr, "nosaic: %s\n", err[0] ? err : resp);
		free(resp);
		return 1;
	}
	/* {"Name":"po1","LACP":true,...,"Members":[{"Port":"swp1","Active":true,...}]} */
	for (g = resp; (g = strstr(g, "{\"Name\":\"")) != NULL; g++) {
		const char *next = strstr(g + 1, "{\"Name\":\"");
		const char *m = g;
		char name[16], act[512] = "", inact[512] = "";
		size_t n = 0;
		const char *q = g + 9;

		while (*q != '"' && *q != '\0' && n + 1 < sizeof(name))
			name[n++] = *q++;
		name[n] = '\0';
		if (!any)
			printf("%-6s%-8s%-24s%s\n", "LAG", "MODE", "ACTIVE", "INACTIVE");
		any = 1;
		while ((m = strstr(m, "{\"Port\":\"")) != NULL && (next == NULL || m < next)) {
			char port[64];
			char *dst;

			q = m + 9;
			n = 0;
			while (*q != '"' && *q != '\0' && n + 1 < sizeof(port))
				port[n++] = *q++;
			port[n] = '\0';
			dst = strncmp(q, "\",\"Active\":true", 15) == 0 ? act : inact;
			if (dst[0] != '\0')
				strncat(dst, ",", 511 - strlen(dst));
			strncat(dst, port, 511 - strlen(dst));
			m++;
		}
		printf("%-6s%-8s%-24s%s\n", name,
		       strncmp(g + 9 + strlen(name), "\",\"LACP\":true", 13) == 0 ?
		       "lacp" : "static", act[0] ? act : "-", inact[0] ? inact : "-");
	}
	if (!any)
		printf("no lags; add one with: nosaic lag po1 lacp <port,...>\n");
	free(resp);
	return 0;
}

/*
 * nosaic stp on [priority <n>] [hello <s>] [forward-delay <s>] [max-age <s>]
 * nosaic stp off
 * nosaic stp port <port> [edge] [cost <n>] [priority <n>] [bpdu-guard] [root-guard]
 *
 * The end state, like cmd/nosaic/stp.go: what "stp on" leaves out is the
 * default, and "stp port swp1" alone puts swp1 back to defaults.
 */
int nosaic_stp_cmd(int argc, char **argv)
{
	static const char usage[] =
		"usage: nosaic stp on [priority <n>] [hello <s>] [forward-delay <s>] [max-age <s>]\n"
		"       nosaic stp off\n"
		"       nosaic stp port <port> [edge] [cost <n>] [priority <n>] [bpdu-guard] [root-guard]\n";
	char req[384];
	int i, edge = 0, cost = 0, pprio = 0, bguard = 0, rguard = 0;

	if (argc >= 3 && (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "off") == 0)) {
		int on = strcmp(argv[2], "on") == 0, prio = 32768, hello = 0, fwd = 0, age = 0;

		if ((argc - 3) % 2 != 0 || (!on && argc != 3)) {
			fputs(usage, stderr);
			return 2;
		}
		for (i = 3; i + 1 < argc; i += 2) {
			int v = atoi(argv[i + 1]);

			if (strcmp(argv[i], "priority") == 0)
				prio = v;
			else if (strcmp(argv[i], "hello") == 0)
				hello = v;
			else if (strcmp(argv[i], "forward-delay") == 0)
				fwd = v;
			else if (strcmp(argv[i], "max-age") == 0)
				age = v;
			else {
				fputs(usage, stderr);
				return 2;
			}
		}
		snprintf(req, sizeof(req), "{\"op\":\"stp.set\",\"args\":{\"enabled\":%s,"
			 "\"priority\":%d,\"hello_time\":%d,\"forward_delay\":%d,\"max_age\":%d}}",
			 on ? "true" : "false", prio, hello, fwd, age);
		return ask(req);
	}
	if (argc < 4 || strcmp(argv[2], "port") != 0) {
		fputs(usage, stderr);
		return 2;
	}
	for (i = 4; i < argc; i++) {
		if (strcmp(argv[i], "edge") == 0)
			edge = 1;
		else if (strcmp(argv[i], "bpdu-guard") == 0)
			bguard = 1;
		else if (strcmp(argv[i], "root-guard") == 0)
			rguard = 1;
		else if (strcmp(argv[i], "cost") == 0 && i + 1 < argc)
			cost = atoi(argv[++i]);
		else if (strcmp(argv[i], "priority") == 0 && i + 1 < argc)
			pprio = atoi(argv[++i]);
		else {
			fputs(usage, stderr);
			return 2;
		}
	}
	snprintf(req, sizeof(req), "{\"op\":\"stp.port\",\"args\":"
		 "{\"name\":\"%s\",\"edge\":%s,\"cost\":%d,\"port_priority\":%d,"
		 "\"bpdu_guard\":%s,\"root_guard\":%s}}", argv[3],
		 edge ? "true" : "false", cost, pprio, bguard ? "true" : "false",
		 rguard ? "true" : "false");
	return ask(req);
}

int nosaic_show_stp(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"stp\"}");
	char bridge[32], root[32], rport[64];
	const char *m;

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		char err[256];

		nosaic_jstr(resp, "error", err, sizeof(err));
		fprintf(stderr, "nosaic: %s\n", err[0] ? err : resp);
		free(resp);
		return 1;
	}
	if (!nosaic_jbool(resp, "Enabled", 0)) {
		printf("spanning tree is off; every switched port forwards. Turn it on with: nosaic stp on\n");
		free(resp);
		return 0;
	}
	nosaic_jstr(resp, "BridgeID", bridge, sizeof(bridge));
	nosaic_jstr(resp, "RootID", root, sizeof(root));
	nosaic_jstr(resp, "RootPort", rport, sizeof(rport));
	printf("%-18s%-20spriority %d\n", "bridge", bridge, nosaic_jint(resp, "Priority", 0));
	if (rport[0] == '\0')
		printf("%-18s%-20sthis bridge\n", "root", root);
	else
		printf("%-18s%-20scost %d via %s\n", "root", root,
		       nosaic_jint(resp, "RootCost", 0), rport);
	printf("%-18shello %d s, forward delay %d s, max age %d s\n", "times",
	       nosaic_jint(resp, "HelloTime", 0), nosaic_jint(resp, "ForwardDelay", 0),
	       nosaic_jint(resp, "MaxAge", 0));
	/* A bridge below the root runs on the root's times, not its own. */
	{
		int rh = nosaic_jint(resp, "RootHelloTime", 0);
		int rf = nosaic_jint(resp, "RootForwardDelay", 0);
		int rm = nosaic_jint(resp, "RootMaxAge", 0);

		if (rh && (rh != nosaic_jint(resp, "HelloTime", 0) ||
			   rf != nosaic_jint(resp, "ForwardDelay", 0) ||
			   rm != nosaic_jint(resp, "MaxAge", 0)))
			printf("%-18shello %d s, forward delay %d s, max age %d s\n",
			       "root times", rh, rf, rm);
	}
	printf("%-18s%d\n\n", "topology changes", nosaic_jint(resp, "TopologyChanges", 0));
	m = strstr(resp, "\"Ports\":[");
	if (m == NULL || m[9] == ']') {
		printf("no switched ports; spanning tree runs on ports and LAGs in a VLAN\n");
		free(resp);
		return 0;
	}
	printf("%-8s%-12s%-12s%-10s%-6s%s\n", "PORT", "ROLE", "STATE", "COST", "EDGE", "GUARD");
	/* {"Port":"swp1","Role":"root","State":"forwarding","Edge":false,"Cost":2000,...} */
	while ((m = strstr(m, "{\"Port\":\"")) != NULL) {
		char port[64], role[16], state[16], guard[16] = "", g[64], rec[512];
		int bg, rg;
		const char *e = strchr(m, '}');
		size_t n = e ? (size_t)(e - m + 1) : strlen(m);

		if (n >= sizeof(rec))
			n = sizeof(rec) - 1;
		memcpy(rec, m, n);
		rec[n] = '\0';
		nosaic_jstr(rec, "Port", port, sizeof(port));
		nosaic_jstr(rec, "Role", role, sizeof(role));
		nosaic_jstr(rec, "State", state, sizeof(state));
		/* The guards configured, the one holding the port in capitals,
		 * like cmd/nosaic/stp.go. */
		nosaic_jstr(rec, "Guard", guard, sizeof(guard));
		bg = nosaic_jbool(rec, "BPDUGuard", 0);
		rg = nosaic_jbool(rec, "RootGuard", 0);
		snprintf(g, sizeof(g), "%s%s%s",
			 strcmp(guard, "bpdu-guard") == 0 ? "BPDU-GUARD (blocking)" : bg ? "bpdu-guard" : "",
			 (bg || strcmp(guard, "bpdu-guard") == 0) && (rg || strcmp(guard, "root-guard") == 0) ?
			 ", " : "",
			 strcmp(guard, "root-guard") == 0 ? "ROOT-GUARD (blocking)" : rg ? "root-guard" : "");
		printf("%-8s%-12s%-12s%-10d%-6s%s\n", port, role, state,
		       nosaic_jint(rec, "Cost", 0), nosaic_jbool(rec, "Edge", 0) ? "edge" : "-",
		       g[0] ? g : "-");
		m++;
	}
	free(resp);
	return 0;
}

/*
 * nosaic mlag on peer-link <port> [peer-address <ip>] [priority <n>]
 *                [hello <ms>] [dead <ms>] [settle <ms>] [heartbeat-port <n>]
 *                [reload-delay <s>]
 * nosaic mlag off
 */
int nosaic_mlag_cmd(int argc, char **argv)
{
	static const char usage[] =
		"usage: nosaic mlag on peer-link <port> [peer-address <ip>] [priority <n>]\n"
		"                     [hello <ms>] [dead <ms>] [settle <ms>] [heartbeat-port <n>]\n"
		"                     [reload-delay <s>]\n"
		"       nosaic mlag off\n";
	char req[512], plink[64] = "", paddr[64] = "";
	int i, prio = 32768, hello = 0, dead = 0, settle = 0, port = 0, reload = 0;

	if (argc == 3 && strcmp(argv[2], "off") == 0)
		return ask("{\"op\":\"mlag.set\",\"args\":{\"enabled\":false,"
			   "\"peer_link\":\"\",\"peer_address\":\"\",\"priority\":0}}");
	if (argc < 5 || strcmp(argv[2], "on") != 0 || (argc - 3) % 2 != 0) {
		fputs(usage, stderr);
		return 2;
	}
	for (i = 3; i + 1 < argc; i += 2) {
		if (strcmp(argv[i], "peer-link") == 0)
			snprintf(plink, sizeof(plink), "%s", argv[i + 1]);
		else if (strcmp(argv[i], "peer-address") == 0)
			snprintf(paddr, sizeof(paddr), "%s", argv[i + 1]);
		else if (strcmp(argv[i], "priority") == 0)
			prio = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "hello") == 0)
			hello = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "dead") == 0)
			dead = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "settle") == 0)
			settle = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "heartbeat-port") == 0)
			port = atoi(argv[i + 1]);
		else if (strcmp(argv[i], "reload-delay") == 0)
			reload = atoi(argv[i + 1]);
		else {
			fputs(usage, stderr);
			return 2;
		}
	}
	snprintf(req, sizeof(req), "{\"op\":\"mlag.set\",\"args\":{\"enabled\":true,"
		 "\"peer_link\":\"%s\",\"peer_address\":\"%s\",\"priority\":%d,"
		 "\"hello_ms\":%d,\"dead_ms\":%d,\"settle_ms\":%d,\"heartbeat_port\":%d,"
		 "\"reload_delay\":%d}}",
		 plink, paddr, prio, hello, dead, settle, port, reload);
	return ask(req);
}

int nosaic_show_mlag(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"mlag\"}");
	char role[16], plink[64], peer[32], sys[32];
	const char *m;

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	if (strstr(resp, "\"ok\":true") == NULL) {
		char err[256];

		nosaic_jstr(resp, "error", err, sizeof(err));
		fprintf(stderr, "nosaic: %s\n", err[0] ? err : resp);
		free(resp);
		return 1;
	}
	if (!nosaic_jbool(resp, "Enabled", 0)) {
		printf("mlag is off. Turn it on with: nosaic mlag on peer-link <port>\n");
		free(resp);
		return 0;
	}
	nosaic_jstr(resp, "Role", role, sizeof(role));
	nosaic_jstr(resp, "PeerLink", plink, sizeof(plink));
	nosaic_jstr(resp, "Peer", peer, sizeof(peer));
	nosaic_jstr(resp, "SystemID", sys, sizeof(sys));
	printf("%-14s%s\n", "role", role);
	printf("%-14s%s\n", "peer", peer[0] ? peer : "not heard");
	printf("%-14s%s, link %s, peer %s\n", "peer-link", plink,
	       nosaic_jbool(resp, "PeerLinkUp", 0) ? "up" : "down",
	       nosaic_jbool(resp, "PeerAlive", 0) ? "heard" : "not heard");
	printf("%-14s%s\n", "heartbeat", nosaic_jbool(resp, "Heartbeat", 0) ? "heard" : "not heard");
	printf("%-14s%s\n", "lacp system", sys);
	printf("%-14s%d\n", "synced macs", nosaic_jint(resp, "SyncedMACs", 0));
	printf("%-14shello %d ms, dead %d ms, settle %d ms, heartbeat port %d, priority %d\n",
	       "timers", nosaic_jint(resp, "HelloMs", 0), nosaic_jint(resp, "DeadMs", 0),
	       nosaic_jint(resp, "SettleMs", 0), nosaic_jint(resp, "HeartbeatPort", 0),
	       nosaic_jint(resp, "Priority", 0));
	if (nosaic_jint(resp, "ReloadDelay", 0) > 0)
		printf("%-14s%d s\n\n", "reload delay", nosaic_jint(resp, "ReloadDelay", 0));
	else
		printf("%-14soff\n\n", "reload delay");
	m = strstr(resp, "\"Interfaces\":[");
	if (m == NULL || m[14] == ']') {
		printf("no mlag interfaces; make one with: nosaic lag po7 lacp <port> mlag 7\n");
		free(resp);
		return 0;
	}
	printf("%-6s%-8s%-8s%-8s%s\n", "ID", "LAG", "LOCAL", "PEER", "STATE");
	while ((m = strstr(m, "{\"LAG\":\"")) != NULL) {
		char lag[16], st[64], held[16] = "", rec[320];
		const char *e = strchr(m, '}');
		size_t n = e ? (size_t)(e - m + 1) : strlen(m);

		if (n >= sizeof(rec))
			n = sizeof(rec) - 1;
		memcpy(rec, m, n);
		rec[n] = '\0';
		nosaic_jstr(rec, "LAG", lag, sizeof(lag));
		nosaic_jstr(rec, "State", st, sizeof(st));
		nosaic_jstr(rec, "Held", held, sizeof(held));
		if (strcmp(held, "reload") == 0)
			snprintf(st, sizeof(st), "held: reload delay, %d s left",
				 nosaic_jint(rec, "HeldSeconds", 0));
		else if (strcmp(held, "peer") == 0) {
			char s0[24];

			snprintf(s0, sizeof(s0), "%s", st);
			snprintf(st, sizeof(st), "%s, floods held until the peer confirms", s0);
		}
		printf("%-6d%-8s%-8s%-8s%s\n", nosaic_jint(rec, "ID", 0), lag,
		       nosaic_jbool(rec, "Local", 0) ? "up" : "down",
		       nosaic_jbool(rec, "Peer", 0) ? "up" : "down", st);
		m++;
	}
	free(resp);
	return 0;
}

/*
 * nosaic gateway mac <mac> | gateway add|del <svi> <address/len>
 */
int nosaic_gateway_cmd(int argc, char **argv)
{
	char req[256];

	if (argc == 4 && strcmp(argv[2], "mac") == 0) {
		snprintf(req, sizeof(req), "{\"op\":\"gateway.mac\",\"args\":{\"mac\":\"%s\"}}",
			 argv[3]);
		return ask(req);
	}
	if (argc != 5 || (strcmp(argv[2], "add") != 0 && strcmp(argv[2], "del") != 0)) {
		fprintf(stderr, "usage: nosaic gateway mac <mac> | gateway add|del <svi> <address/len>\n");
		return 2;
	}
	snprintf(req, sizeof(req), "{\"op\":\"gateway.%s\",\"args\":{\"svi\":\"%s\","
		 "\"prefix\":\"%s\"}}", argv[2], argv[3], argv[4]);
	return ask(req);
}

int nosaic_show_gateways(void)
{
	char *resp = nosaic_query_once(NOSAIC_QUERY_SOCKET, "{\"op\":\"gateways\"}");
	const char *m;
	int any = 0;

	if (resp == NULL) {
		nosaic_query_explain(NOSAIC_QUERY_SOCKET);
		return 1;
	}
	for (m = resp; (m = strstr(m, "{\"SVI\":\"")) != NULL; m++) {
		char svi[32], addr[64], mac[32], rec[256];
		const char *e = strchr(m, '}');
		size_t n = e ? (size_t)(e - m + 1) : strlen(m);

		if (n >= sizeof(rec))
			n = sizeof(rec) - 1;
		memcpy(rec, m, n);
		rec[n] = '\0';
		nosaic_jstr(rec, "SVI", svi, sizeof(svi));
		nosaic_jstr(rec, "Address", addr, sizeof(addr));
		nosaic_jstr(rec, "MAC", mac, sizeof(mac));
		if (!any)
			printf("%-10s%-20s%s\n", "SVI", "ADDRESS", "MAC");
		any = 1;
		printf("%-10s%-20s%s\n", svi, addr, mac);
	}
	if (!any)
		printf("no virtual gateways; add one with: nosaic gateway add vlan10 10.0.10.254/24\n");
	free(resp);
	return 0;
}
