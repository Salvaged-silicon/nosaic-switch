/* Regression test for multi-client /run/nosd.sock serving (querysrv.h).
 *
 * Build and run:
 *     cc -Wall -Wextra -I. -pthread -o /tmp/query_test query_test.c && /tmp/query_test
 *
 * Proves that a long-lived persistent client (such as `nosaic gnmi run`
 * holding its socket open idle) never blocks subsequent clients (CLI,
 * `nosaic upgrade confirm`, `nosaic serve`), and that closing clients frees
 * slots cleanly past MAX_QUERY_CLIENTS total connections.
 */
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "querysrv.h"

static int failures;
static int handled_count;

static void stub_handle(FILE *out, const char *req)
{
	handled_count++;
	fprintf(out, "{\"ok\":true,\"echo\":%d,\"len\":%zu}\n", handled_count, strlen(req));
}

static void check(int ok, const char *what)
{
	printf("%-60s %s\n", what, ok ? "ok" : "FAIL");
	if (!ok)
		failures++;
}

static int dial_sock(const char *path)
{
	struct sockaddr_un a;
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);

	if (fd < 0)
		return -1;
	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	if (connect(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int roundtrip(int fd, const char *req, char *resp, size_t rlen)
{
	struct pollfd pfd;
	ssize_t n;

	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req))
		return -1;
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 2000) <= 0 || !(pfd.revents & POLLIN))
		return -1;
	n = read(fd, resp, rlen - 1);
	if (n <= 0)
		return -1;
	resp[n] = '\0';
	return 0;
}

int main(void)
{
	char sock[128];
	char buf[256];
	int persistent, i;

	snprintf(sock, sizeof(sock), "/tmp/nosaic-query-test-%d.sock", (int)getpid());
	check(nosaic_query_listen(sock, stub_handle) == 0, "listen on test unix socket");

	/* Client 1: long-lived persistent client (like `nosaic gnmi run`). */
	persistent = dial_sock(sock);
	check(persistent >= 0, "persistent client connects");
	check(roundtrip(persistent, "{\"op\":\"capabilities\"}\n", buf, sizeof(buf)) == 0 &&
	      strstr(buf, "\"ok\":true") != NULL,
	      "persistent client gets initial reply");

	/* While client 1 stays open idle, 8 concurrent clients must all succeed. */
	{
		int fds[8], ok_all = 1;
		for (i = 0; i < 8; i++) {
			fds[i] = dial_sock(sock);
			if (fds[i] < 0) {
				ok_all = 0;
				continue;
			}
			if (roundtrip(fds[i], "{\"op\":\"ports\"}\n", buf, sizeof(buf)) != 0 ||
			    strstr(buf, "\"ok\":true") == NULL) {
				ok_all = 0;
			}
		}
		for (i = 0; i < 8; i++) {
			if (fds[i] >= 0)
				close(fds[i]);
		}
		check(ok_all, "8 concurrent clients succeed while persistent client is idle");
	}

	/* Persistent client still works after concurrent clients close. */
	check(roundtrip(persistent, "{\"op\":\"ports\"}\n", buf, sizeof(buf)) == 0 &&
	      strstr(buf, "\"ok\":true") != NULL,
	      "persistent client still gets replies afterward");

	/* More than MAX_QUERY_CLIENTS sequential connections verify slot cleanup. */
	{
		int ok_seq = 1;
		for (i = 0; i < MAX_QUERY_CLIENTS + 10; i++) {
			int fd = dial_sock(sock);
			if (fd < 0 || roundtrip(fd, "{\"op\":\"caps\"}\n", buf, sizeof(buf)) != 0) {
				ok_seq = 0;
				if (fd >= 0)
					close(fd);
				break;
			}
			close(fd);
		}
		check(ok_seq, "sequential connections past MAX_QUERY_CLIENTS clean up slots");
	}

	close(persistent);
	unlink(sock);
	return failures ? 1 : 0;
}
