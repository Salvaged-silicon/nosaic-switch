/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_CLI_SHOW_H
#define NOSAIC_CLI_SHOW_H

/* Matches NOSAIC_DMA_NAMELEN in datapath/common/dmapool.h. The CLI cannot
 * include that header -- it builds without the datapath tree -- so the two are
 * kept in step by name rather than by inclusion. */
#define NOSAIC_DMA_NAME_MAX 32

/* Text laid out the way Go's tabwriter lays it out: every column as wide as its
 * widest cell plus two, last column unpadded. Shared so that two CLIs printing
 * the same command cannot drift apart in whitespace -- which is the difference
 * between "diffed byte-for-byte" and "looks about right". */
#define NOSAIC_TABLE_ROWS 514
#define NOSAIC_TABLE_COLS 8

struct nosaic_table {
	char cell[NOSAIC_TABLE_ROWS][NOSAIC_TABLE_COLS][40];
	int  rows, cols;
};

void nosaic_table_put(struct nosaic_table *t, int r, int c, const char *s);
void nosaic_table_emit(const struct nosaic_table *t);

/* The northbound contract, asked of whatever datapath is running.
 *
 * These are the same commands the Go CLI serves on boards the Go toolchain can
 * target, answering from the same ops on the same socket and printing the same
 * columns. A switch is not supposed to be a different machine to operate
 * because of what its CPU is.
 */
int nosaic_show_caps(void);
int nosaic_show_ports(void);
int nosaic_show_routes(void);
int nosaic_show_acl(void);
int nosaic_acl_cmd(int argc, char **argv);
int nosaic_vlan_cmd(int argc, char **argv);
int nosaic_svi_cmd(int argc, char **argv);
int nosaic_switchport_cmd(int argc, char **argv);
int nosaic_port_cmd(int argc, char **argv);
int nosaic_show_vlans(void);
int nosaic_lag_cmd(int argc, char **argv);
int nosaic_lacp_cmd(int argc, char **argv);
int nosaic_mac_cmd(int argc, char **argv);
int nosaic_show_mac(void);
int nosaic_show_lags(void);
int nosaic_stp_cmd(int argc, char **argv);
int nosaic_show_stp(void);
int nosaic_mlag_cmd(int argc, char **argv);
int nosaic_show_mlag(void);
int nosaic_gateway_cmd(int argc, char **argv);
int nosaic_show_gateways(void);

/* What the datapath's DMA pool holds, and which allocation names hold it.
 *
 * Reported rather than compared, so it is a `show`. A datapath with no pool --
 * the virtual platform has none -- answers with a refusal rather than zeroes,
 * which is the capability model rather than a gap in it. */
int nosaic_show_dma(void);

/* PortCounters (switchapi 1.0): the chip's own per-port MIB. */
int nosaic_show_counters(void);

/* PortCPUCounters (switchapi 1.14): traffic to and from the control plane,
 * per port -- read straight off each port's own tap device. */
int nosaic_show_cpu(void);

#endif
