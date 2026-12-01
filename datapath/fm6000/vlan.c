/* SPDX-License-Identifier: Apache-2.0 */
/*
 * User VLANs and SVIs on the FM6000 (switchapi vlan.* / svi.*).
 *
 * The rules, the same as the other datapaths':
 *   - A port has at most one untagged VLAN: its native VLAN. Untagged
 *     frames it receives land there, and that VLAN's frames leave it
 *     untagged. Setting a different untagged VLAN moves it.
 *   - A port in any user VLAN is SWITCHED: its routed interface (etN)
 *     stops carrying traffic, because a frame arriving on it now belongs to
 *     a VLAN rather than to the port. Leaving its last VLAN routes it again.
 *   - An SVI is the CPU in the VLAN, tagged, behind a vlanN interface.
 *
 * VLANs 1, 1006 and 1007 are not offered: 1 is the chip's default for every
 * port not otherwise placed, and 1006/1007 are the routed ports' own.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pci.h"
#include "portmap.h"
#include "routed.h"
#include "vlan.h"

#define MAX_VID 4096
#define MAX_FP  FM6000_FRONT_PORTS

int (*fm_vlan_svi_hook)(int vid, int add);
void (*fm_vlan_switched_hook)(unsigned fp, int switched);

static struct fm6000 *vdev;
static pthread_mutex_t vlock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char user[MAX_VID], svi[MAX_VID];
static uint64_t mem[MAX_VID], tag[MAX_VID];	/* bit fp-1 */
static unsigned pvid[MAX_FP + 1];		/* 0 = none */
static unsigned routed_vlan[MAX_FP + 1];	/* 0 = not a routed port */

static int reserved(int vid)
{
	return vid <= 1 || vid >= MAX_VID - 1 || vid == 1006 || vid == 1007;
}

static int fp_of(const char *name)
{
	char *end;
	long n;

	if (name == NULL || strncmp(name, "et", 2) != 0)
		return 0;
	n = strtol(name + 2, &end, 10);
	if (*end != '\0' || n < 1 || n > MAX_FP)
		return 0;
	return (int)n;
}

static int say(char *err, size_t n, const char *msg, int rv)
{
	if (err != NULL && n > 0)
		snprintf(err, n, "%s", msg);
	return rv;
}

static void bit(uint32_t m[3], unsigned hw)
{
	m[hw / 32u] |= 1u << (hw % 32u);
}

/* Push a VLAN's membership to the chip. Called with vlock held. */
static int sync_vlan(int vid)
{
	uint32_t m[3] = { 0, 0, 0 }, t[3] = { 0, 0, 0 };
	unsigned fp;

	for (fp = 1; fp <= MAX_FP; fp++) {
		if (!(mem[vid] >> (fp - 1) & 1))
			continue;
		bit(m, fm6000_alta_of[fp]);
		if (tag[vid] >> (fp - 1) & 1)
			bit(t, fm6000_alta_of[fp]);
	}
	if (svi[vid]) {
		bit(m, 0);	/* the CPU, tagged */
		bit(t, 0);
	}
	return fm_vlan_entries(vdev, (unsigned)vid, m, t) == FM_OK ? 0 : -1;
}

static int in_any(unsigned fp)
{
	int v;

	for (v = 2; v < MAX_VID; v++)
		if (user[v] && (mem[v] >> (fp - 1) & 1))
			return 1;
	return 0;
}

/* The port's state after a membership change. Called with vlock held. */
static int settle_port(unsigned fp)
{
	unsigned hw = fm6000_alta_of[fp];
	int sw = in_any(fp);

	if (sw) {
		unsigned v = pvid[fp] ? pvid[fp] : 1u;	/* trunk with no native: VLAN 1 is empty */
		unsigned nr;

		if (fm_port_pvid(vdev, hw, fp, v) != FM_OK ||
		    fm_port_learning(vdev, hw, 1, &nr) != FM_OK)	/* a switch port learns */
			return -1;
	} else if (routed_vlan[fp]) {
		struct fm_routed_port rp = { hw, fp, routed_vlan[fp] };

		if (fm_routed_port(vdev, &rp) != FM_OK)
			return -1;
	} else if (fm_port_pvid(vdev, hw, fp, 1) != FM_OK) {
		return -1;
	}
	if (routed_vlan[fp] && fm_vlan_switched_hook != NULL)
		fm_vlan_switched_hook(fp, sw);
	return 0;
}

void fm_vlan_start(struct fm6000 *d)
{
	static const uint32_t none[3] = { 0, 0, 0 };

	vdev = d;
	/*
	 * VLAN 1 is where a port with no native VLAN puts untagged frames, so
	 * it must have no members: then those frames go nowhere. The boot
	 * tables leave et2 (port 20) in it, which would flood a trunk's
	 * untagged traffic into et2.
	 */
	pthread_mutex_lock(&fm_cfg_lock);
	(void)fm_vlan_members(d, 1, none, none);
	pthread_mutex_unlock(&fm_cfg_lock);
}

void fm_vlan_routed(unsigned fp, unsigned vlan)
{
	if (fp >= 1 && fp <= MAX_FP)
		routed_vlan[fp] = vlan;
}

int fm_vlan_add(int vid, char *err, size_t n)
{
	int rv = 0;

	if (vdev == NULL)
		return -2;
	if (reserved(vid))
		return say(err, n, "vlan id reserved on this board (1, 1006, 1007, 4095)", -1);
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (!user[vid]) {
		mem[vid] = tag[vid] = 0;
		svi[vid] = 0;
		if (sync_vlan(vid) != 0)
			rv = say(err, n, "chip write failed", -1);
		else
			user[vid] = 1;
	}
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

int fm_vlan_port_set(const char *port, int vid, int tagged, char *err, size_t n)
{
	int fp = fp_of(port), rv = 0;
	unsigned old;

	if (vdev == NULL)
		return -2;
	if (fp == 0)
		return say(err, n, "no such port", -1);
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (vid < 1 || vid >= MAX_VID || !user[vid]) {
		rv = say(err, n, "vlan does not exist", -1);
		goto out;
	}
	mem[vid] |= 1ull << (fp - 1);
	if (tagged) {
		tag[vid] |= 1ull << (fp - 1);
		if (pvid[fp] == (unsigned)vid)
			pvid[fp] = 0;
	} else {
		tag[vid] &= ~(1ull << (fp - 1));
		old = pvid[fp];
		pvid[fp] = (unsigned)vid;
		/* One native VLAN per port: an untagged membership replaces the
		 * last one, which the port leaves -- as on every other board. */
		if (old && old != (unsigned)vid && user[old]) {
			mem[old] &= ~(1ull << (fp - 1));
			tag[old] &= ~(1ull << (fp - 1));
			if (sync_vlan((int)old) != 0)
				rv = -1;
		}
	}
	if (fm_dmask_add_port(vdev, fm6000_alta_of[fp]) != FM_OK || sync_vlan(vid) != 0 ||
	    settle_port((unsigned)fp) != 0 || rv != 0)
		rv = say(err, n, "chip write failed", -1);
out:
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

/* Called with both locks held. */
static int leave(unsigned fp, int vid)
{
	mem[vid] &= ~(1ull << (fp - 1));
	tag[vid] &= ~(1ull << (fp - 1));
	if (pvid[fp] == (unsigned)vid)
		pvid[fp] = 0;
	if (sync_vlan(vid) != 0)
		return -1;
	return settle_port(fp);
}

int fm_vlan_port_del(const char *port, int vid, char *err, size_t n)
{
	int fp = fp_of(port), rv = 0;

	if (vdev == NULL)
		return -2;
	if (fp == 0)
		return say(err, n, "no such port", -1);
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (vid >= 1 && vid < MAX_VID && user[vid] && (mem[vid] >> (fp - 1) & 1) &&
	    leave((unsigned)fp, vid) != 0)
		rv = say(err, n, "chip write failed", -1);
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

int fm_vlan_del(int vid, char *err, size_t n)
{
	unsigned fp;
	int rv = 0, had_svi;

	if (vdev == NULL)
		return -2;
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (vid < 1 || vid >= MAX_VID || !user[vid])
		goto out;
	had_svi = svi[vid];
	svi[vid] = 0;
	for (fp = 1; fp <= MAX_FP; fp++)
		if (mem[vid] >> (fp - 1) & 1)
			if (leave(fp, vid) != 0)
				rv = -1;
	user[vid] = 0;
	if (sync_vlan(vid) != 0)	/* empty: nothing floods into it */
		rv = -1;
	if (had_svi && fm_vlan_svi_hook != NULL)
		fm_vlan_svi_hook(vid, 0);
	if (rv != 0)
		say(err, n, "chip write failed", -1);
out:
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

int fm_svi_add(int vid, char *err, size_t n)
{
	int rv = 0;

	if (vdev == NULL || fm_vlan_svi_hook == NULL)
		return -2;
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (vid < 1 || vid >= MAX_VID || !user[vid]) {
		rv = say(err, n, "vlan does not exist", -1);
	} else if (!svi[vid]) {
		if (fm_vlan_svi_hook(vid, 1) != 0) {
			rv = say(err, n, "could not make its interface", -1);
		} else {
			svi[vid] = 1;
			if (sync_vlan(vid) != 0)
				rv = say(err, n, "chip write failed", -1);
		}
	}
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

int fm_svi_del(int vid, char *err, size_t n)
{
	int rv = 0;

	if (vdev == NULL || fm_vlan_svi_hook == NULL)
		return -2;
	pthread_mutex_lock(&fm_cfg_lock);
	pthread_mutex_lock(&vlock);
	if (vid >= 1 && vid < MAX_VID && svi[vid]) {
		svi[vid] = 0;
		if (sync_vlan(vid) != 0)
			rv = say(err, n, "chip write failed", -1);
		fm_vlan_svi_hook(vid, 0);
	}
	pthread_mutex_unlock(&vlock);
	pthread_mutex_unlock(&fm_cfg_lock);
	return rv;
}

void fm_vlan_query(FILE *out)
{
	int vid, first = 1;
	unsigned fp;

	pthread_mutex_lock(&vlock);
	fprintf(out, "{\"ok\":true,\"result\":[");
	for (vid = 2; vid < MAX_VID; vid++) {
		int firstm = 1;

		if (!user[vid])
			continue;
		fprintf(out, "%s{\"VID\":%d,\"SVI\":%s,\"Members\":[", first ? "" : ",",
			vid, svi[vid] ? "true" : "false");
		first = 0;
		for (fp = 1; fp <= MAX_FP; fp++) {
			if (!(mem[vid] >> (fp - 1) & 1))
				continue;
			fprintf(out, "%s{\"Port\":\"et%u\",\"Tagged\":%s,\"Tunnel\":false,\"TPID\":33024}",
				firstm ? "" : ",", fp,
				(tag[vid] >> (fp - 1) & 1) ? "true" : "false");
			firstm = 0;
		}
		fprintf(out, "]}");
	}
	fprintf(out, "]}\n");
	pthread_mutex_unlock(&vlock);
}
