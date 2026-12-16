/* SPDX-License-Identifier: Apache-2.0 */
#ifndef NOSAIC_QUERYSRV_H
#define NOSAIC_QUERYSRV_H

/*
 * Multi-client Unix-domain socket loop for nosd's control socket
 * (/run/nosd.sock).
 *
 * Kept in a standalone pure-POSIX header (no Broadcom SDK types) so both
 * datapath/common/query.c and datapath/common/query_test.c compile and
 * exercise the exact same accept/thread/locking logic.
 */
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_QUERY_CLIENTS 32
#define QUERY_SEND_TIMEOUT_SEC 5

typedef void (*nosaic_query_handler_t)(FILE *out, const char *req);

static pthread_mutex_t query_lock = PTHREAD_MUTEX_INITIALIZER;
static int query_clients = 0;
static nosaic_query_handler_t query_handler = NULL;

static int querysrv_send_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static void *querysrv_client(void *arg)
{
	int c = *(int *)arg;
	struct timeval tv = { QUERY_SEND_TIMEOUT_SEC, 0 };
	FILE *in;
	char line[1024];

	free(arg);
	/* Bound socket writes so a wedged reader cannot hold a client slot
	 * indefinitely; reads stay unbounded for idle long-lived clients. */
	(void)setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	if ((in = fdopen(c, "r")) == NULL) {
		close(c);
		goto done;
	}
	/*
	 * MANY requests per connection, until the client hangs up.
	 *
	 * Each client runs on its own detached thread while the handler stays
	 * serialized under query_lock, so long-lived clients (such as
	 * `nosaic gnmi run` or `nosaic serve`) never starve the CLI, thermal,
	 * or `nosaic upgrade confirm` waiting on accept().
	 *
	 * The response is rendered into a memory stream under query_lock and
	 * written to the socket only after releasing the lock, so a slow or
	 * stalled reader on one connection can never block other clients.
	 */
	while (fgets(line, sizeof(line), in) != NULL) {
		char *buf = NULL;
		size_t len = 0;
		FILE *mem = open_memstream(&buf, &len);
		int rc = 0;

		if (mem == NULL)
			break;

		pthread_mutex_lock(&query_lock);
		query_handler(mem, line);
		pthread_mutex_unlock(&query_lock);

		fclose(mem);
		if (len > 0)
			rc = querysrv_send_all(c, buf, len);
		free(buf);
		if (rc != 0)
			break;
	}
	fclose(in);
done:
	pthread_mutex_lock(&query_lock);
	if (query_clients > 0)
		query_clients--;
	pthread_mutex_unlock(&query_lock);
	return NULL;
}

static void *querysrv_accept(void *arg)
{
	int fd = *(int *)arg;

	free(arg);
	for (;;) {
		int c = accept(fd, NULL, NULL);
		int *carg;
		pthread_t cth;

		if (c < 0) {
			int err = errno;
			struct timespec ts = { 0, 50000000L }; /* 50 ms */

			if (err == EINTR || err == ECONNABORTED ||
			    err == EAGAIN || err == EWOULDBLOCK)
				continue;
			if (err == EBADF || err == EINVAL)
				break;
			/* Transient resource exhaustion (e.g. EMFILE/ENFILE):
			 * keep /run/nosd.sock alive instead of killing the
			 * diagnostics interface until nosd restarts. */
			fprintf(stderr, "query: accept: %s (retrying)\n",
				strerror(err));
			nanosleep(&ts, NULL);
			continue;
		}
		pthread_mutex_lock(&query_lock);
		if (query_clients >= MAX_QUERY_CLIENTS) {
			static const char busy[] =
				"{\"ok\":false,\"error\":\"too many clients\"}\n";
			pthread_mutex_unlock(&query_lock);
			(void)send(c, busy, sizeof(busy) - 1,
				   MSG_NOSIGNAL | MSG_DONTWAIT);
			close(c);
			continue;
		}
		query_clients++;
		pthread_mutex_unlock(&query_lock);

		carg = malloc(sizeof(int));
		if (carg == NULL) {
			close(c);
			pthread_mutex_lock(&query_lock);
			query_clients--;
			pthread_mutex_unlock(&query_lock);
			continue;
		}
		*carg = c;
		if (pthread_create(&cth, NULL, querysrv_client, carg) == 0) {
			pthread_detach(cth);
		} else {
			free(carg);
			close(c);
			pthread_mutex_lock(&query_lock);
			query_clients--;
			pthread_mutex_unlock(&query_lock);
		}
	}
	close(fd);
	return NULL;
}

static int nosaic_query_listen(const char *path, nosaic_query_handler_t fn)
{
	struct sockaddr_un a;
	pthread_t th;
	int fd, *arg;

	/* A client disconnecting mid-response must never kill nosd with SIGPIPE. */
	signal(SIGPIPE, SIG_IGN);

	query_handler = fn;
	if ((fd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) {
		fprintf(stderr, "query: socket: %s\n", strerror(errno));
		return -1;
	}
	/* A socket left behind by a daemon that did not shut down cleanly would
	 * make bind fail for ever, and the switch would run with no way to ask it
	 * anything. Nothing else owns this path. */
	unlink(path);

	memset(&a, 0, sizeof(a));
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof(a.sun_path), "%s", path);
	if (bind(fd, (struct sockaddr *)&a, sizeof(a)) != 0) {
		fprintf(stderr, "query: bind %s: %s\n", path, strerror(errno));
		close(fd);
		return -1;
	}
	/* Root only: this reports the chip's state and nothing else on the box
	 * needs it. */
	chmod(path, 0600);
	if (listen(fd, 16) != 0) {
		fprintf(stderr, "query: listen: %s\n", strerror(errno));
		close(fd);
		return -1;
	}

	arg = malloc(sizeof(int));
	if (arg == NULL) {
		close(fd);
		return -1;
	}
	*arg = fd;
	if (pthread_create(&th, NULL, querysrv_accept, arg) != 0) {
		fprintf(stderr, "query: no thread; nothing can ask this daemon "
			"what the chip holds\n");
		free(arg);
		close(fd);
		return -1;
	}
	pthread_detach(th);
	return 0;
}

#endif
