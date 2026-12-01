/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Front-panel port LEDs: a lamp is lit green while its port is up.
 *
 * On the 7150S-52 the port lamps are on the Arista SCD, not the switch chip:
 * one register per port, `portLinkLed`, at SCD BAR0 0x60d0 + 0x10 * (port - 1)
 * (board.yml port_leds). Nothing lights them unless nosd does.
 *
 * The colour encoding is the SCD's own, the same as on the 7050SX2. It was
 * confirmed on this panel (2026-12-01) by writing each value and looking:
 *
 *   bit 28  green        bit 27  amber, and amber wins when both are set
 *
 * with 0x0006ff00 set in every word, as the SCD's LED driver writes it (Arista's
 * GPL scd-led.c, legacy mode, read for the fact only).
 *
 * The register reads back 0 whatever was written, so this keeps its own idea
 * of each lamp and writes a lamp only when that changes -- and every lamp once
 * at start, so the panel never shows a state left over from before.
 *
 * Green means admin up and link up -- the same test as `nosaic show ports`'
 * OPER (sock.c fm_port_link_up). There is no spanning tree on this board, so
 * no amber "up but blocking"; a port that is down, or not one the datapath
 * drives, is dark. Ports outside the SerDes table are never read: reading an
 * EPL that was not brought up can take the chip off the bus.
 */
#include <dirent.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "led.h"

#define SCD_VENDOR	0x3475u
#define SCD_DEVICE	0x0001u
#define LED_BASE	0x60d0u
#define LED_STRIDE	0x10u
#define LED_PORTS	52
#define LED_FIXED	0x0006ff00u
#define LED_GREEN	(LED_FIXED | 1u << 28)
#define LED_OFF		LED_FIXED

static volatile uint32_t *scd;
static size_t scd_len;
static uint32_t lamp[LED_PORTS + 1];
static int started;

static unsigned long sysfs_hex(const char *dev, const char *file)
{
	char path[300], buf[32];
	unsigned long v = 0;
	FILE *f;

	snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/%s", dev, file);
	if ((f = fopen(path, "r")) == NULL)
		return 0;
	if (fgets(buf, sizeof buf, f) != NULL)
		v = strtoul(buf, NULL, 0);
	fclose(f);
	return v;
}

int fm_led_open(void)
{
	DIR *dir;
	struct dirent *e;
	char path[300];
	int fd = -1;
	off_t len;

	if (scd != NULL)
		return 0;
	if ((dir = opendir("/sys/bus/pci/devices")) == NULL)
		return -1;
	while ((e = readdir(dir)) != NULL) {
		if (e->d_name[0] == '.')
			continue;
		if (sysfs_hex(e->d_name, "vendor") == SCD_VENDOR &&
		    sysfs_hex(e->d_name, "device") == SCD_DEVICE) {
			snprintf(path, sizeof path, "/sys/bus/pci/devices/%s/resource0", e->d_name);
			fd = open(path, O_RDWR | O_SYNC);
			break;
		}
	}
	closedir(dir);
	if (fd < 0)
		return -1;
	len = lseek(fd, 0, SEEK_END);
	if (len < (off_t)(LED_BASE + LED_STRIDE * LED_PORTS)) {
		close(fd);
		return -1;
	}
	scd = mmap(NULL, (size_t)len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (scd == MAP_FAILED) {
		scd = NULL;
		return -1;
	}
	scd_len = (size_t)len;
	return 0;
}

static void set_lamp(int port, uint32_t word)
{
	if (started && lamp[port] == word)
		return;
	scd[(LED_BASE + LED_STRIDE * (unsigned)(port - 1)) / 4u] = word;
	lamp[port] = word;
}

int fm_led_poll(int (*link_up)(int port))
{
	int port, lit = 0;

	if (scd == NULL)
		return -1;
	for (port = 1; port <= LED_PORTS; port++) {
		int up = link_up(port) == 1;

		set_lamp(port, up ? LED_GREEN : LED_OFF);
		lit += up;
	}
	started = 1;
	return lit;
}

void fm_led_close(void)
{
	int port;

	if (scd == NULL)
		return;
	for (port = 1; port <= LED_PORTS; port++)	/* a lamp must not stay lit for nothing */
		scd[(LED_BASE + LED_STRIDE * (unsigned)(port - 1)) / 4u] = LED_OFF;
	munmap((void *)scd, scd_len);
	scd = NULL;
	started = 0;
}
