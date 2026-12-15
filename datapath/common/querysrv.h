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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define MAX_QUERY_CLIENTS 32

typedef void (*nosaic_query_handler_t)(FILE *out, const char *req);

static pthread_mutex_t query_lock = PTHREAD_MUTEX_INITIALIZER;
static int query_clients = 0;
static nosaic_query_handler_t query_handler = NULL;

static void *querysrv_client(void *arg)
{
	int c = *(int *)arg;
	FILE *f;
	char line[1024];

	free(arg);
	if ((f = fdopen(c, "r+")) == NULL) {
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
	 */
	while (fgets(line, sizeof(line), f) != NULL) {
		pthread_mutex_lock(&query_lock);
		query_handler(f, line);
		fflush(f);
		pthread_mutex_unlock(&query_lock);
	}
	fclose(f);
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
			if (errno == EINTR)
				continue;
			break;
		}
		pthread_mutex_lock(&query_lock);
		if (query_clients >= MAX_QUERY_CLIENTS) {
			pthread_mutex_unlock(&query_lock);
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
