/* sniff IFACE COUNT SECS: print first 40 bytes of each frame seen on IFACE (promisc) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <net/ethernet.h>
#include <arpa/inet.h>
#include <sys/time.h>
int main(int c, char **v) {
	if (c < 2) return 1;
	int n = c > 2 ? atoi(v[2]) : 20, secs = c > 3 ? atoi(v[3]) : 20;
	int s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (s < 0) { perror("socket"); return 1; }
	struct sockaddr_ll sl = {0}; sl.sll_family = AF_PACKET; sl.sll_protocol = htons(ETH_P_ALL);
	sl.sll_ifindex = if_nametoindex(v[1]);
	if (bind(s, (void *)&sl, sizeof sl) < 0) { perror("bind"); return 1; }
	struct packet_mreq mr = {0}; mr.mr_ifindex = sl.sll_ifindex; mr.mr_type = PACKET_MR_PROMISC;
	setsockopt(s, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof mr);
	struct timeval tv = {1, 0}; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	time_t end = time(0) + secs; unsigned char b[2048]; int k = 0;
	while (k < n && time(0) < end) {
		struct sockaddr_ll from; socklen_t fl = sizeof from;
		int r = recvfrom(s, b, sizeof b, 0, (void *)&from, &fl);
		if (r <= 0) continue;
		printf("%s len=%d:", from.sll_pkttype == PACKET_OUTGOING ? "TX" : "RX", r);
		for (int i = 0; i < r && i < 128; i++) printf(" %02x", b[i]);
		printf("\n"); fflush(stdout); k++;
	}
	return 0;
}
