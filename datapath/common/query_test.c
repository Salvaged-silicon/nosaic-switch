/* Regression test for multi-client /run/nosd.sock serving (querysrv.h).
 *
 * Build and run:
 *     cc -Wall -Wextra -I. -pthread -o /tmp/query_test query_test.c && /tmp/query_test
 *
 * Verifies:
 *  - a long-lived persistent idle client never blocks subsequent clients;
 *  - a slow/stalled reader with a full receive buffer never stalls query_lock
 *    for other clients;
 *  - a client disconnecting before reading its reply never kills the process
 *    with SIGPIPE;
 *  - exceeding MAX_QUERY_CLIENTS returns a JSON "too many clients" error;
 *  - closing clients frees slots cleanly past MAX_QUERY_CLIENTS total clients.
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
	if (strstr(req, "\"big\"") != NULL) {
		/* Emit a response much larger than a minimal socket buffer so a
		 * non-reading client blocks in send(). */
		int i;
		fprintf(out, "{\"ok\":true,\"pad\":\"");
		for (i = 0; i < 65536; i++)
			fputs("0123456789abcdef", out); /* 1 MiB */
		fprintf(out, "\"}\n");
		return;
	}
	fprintf(out, "{\"ok\":true,\"echo\":%d,\"len\":%zu}\n",
		handled_count, strlen(req));
}

static void check(int ok, const char *what)
{
	printf("%-64s %s\n", what, ok ? "ok" : "FAIL");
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

static int read_reply(int fd, char *resp, size_t rlen, int timeout_ms)
{
	struct pollfd pfd;
	ssize_t n;

	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, timeout_ms) <= 0 || !(pfd.revents & POLLIN))
		return -1;
	n = read(fd, resp, rlen - 1);
	if (n <= 0)
		return -1;
	resp[n] = '\0';
	return 0;
}

static int roundtrip(int fd, const char *req, char *resp, size_t rlen)
{
	if (write(fd, req, strlen(req)) != (ssize_t)strlen(req))
		return -1;
	return read_reply(fd, resp, rlen, 2000);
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

	/* Slow/stalled reader must not hold query_lock and block other clients. */
	{
		int slow = dial_sock(sock);
		int rcvbuf = 4096;
		int ok_fast = 0;

		if (slow >= 0) {
			(void)setsockopt(slow, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
			if (write(slow, "{\"op\":\"big\"}\n", 13) == 13) {
				struct timespec ts = { 0, 50000000L }; /* let handler enter send() */
				nanosleep(&ts, NULL);
				if (roundtrip(persistent, "{\"op\":\"ports\"}\n", buf, sizeof(buf)) == 0 &&
				    strstr(buf, "\"ok\":true") != NULL)
					ok_fast = 1;
			}
			close(slow);
		}
		check(ok_fast, "slow/stalled reader does not block fast client");
	}

	/* Abrupt client disconnect mid-response must not kill process via SIGPIPE. */
	{
		int drop = dial_sock(sock);
		int ok_after = 0;

		if (drop >= 0) {
			(void)write(drop, "{\"op\":\"big\"}\n", 13);
			close(drop);
			if (roundtrip(persistent, "{\"op\":\"ports\"}\n", buf, sizeof(buf)) == 0 &&
			    strstr(buf, "\"ok\":true") != NULL)
				ok_after = 1;
		}
		check(ok_after, "client disconnect mid-response does not trigger SIGPIPE");
	}

	/* Exceeding MAX_QUERY_CLIENTS returns a JSON error instead of silent EOF. */
	{
		int pool[MAX_QUERY_CLIENTS];
		int extra, ok_cap = 0;
		/* persistent already holds 1 slot; open MAX_QUERY_CLIENTS - 1 more. */
		int n = MAX_QUERY_CLIENTS - 1;

		for (i = 0; i < n; i++) {
			pool[i] = dial_sock(sock);
			if (pool[i] >= 0)
				(void)roundtrip(pool[i], "{\"op\":\"caps\"}\n", buf, sizeof(buf));
		}
		extra = dial_sock(sock);
		if (extra >= 0) {
			if (read_reply(extra, buf, sizeof(buf), 2000) == 0 &&
			    strstr(buf, "\"ok\":false") != NULL &&
			    strstr(buf, "too many clients") != NULL)
				ok_cap = 1;
			close(extra);
		}
		for (i = 0; i < n; i++) {
			if (pool[i] >= 0)
				close(pool[i]);
		}
		check(ok_cap, "past MAX_QUERY_CLIENTS replies with JSON too many clients error");
	}

	/* Give detached client threads a moment to release their slots, then
	 * run more than MAX_QUERY_CLIENTS sequential connections. */
	{
		struct timespec ts = { 0, 50000000L };
		int ok_seq = 1;

		nanosleep(&ts, NULL);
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
