/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * usage: gnome-software-host-relay SOCKET
 *
 * Connects to the Unix socket SOCKET and relays its data to standard output
 * and standard input to it, until either side closes.
 *
 * rpm-ostreed runs each transaction on its own socket in /run, which
 * Software in a Flatpak cannot see. Software starts this relay on the host
 * with flatpak-spawn --host, from the files of the app, and speaks D-Bus to
 * the transaction through its pipes. It runs as the user, as the daemon
 * expects of the client that started the transaction. It only needs the C
 * library, so that it runs on any host.
 */

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int
copy (int from, int to)
{
	char buf[65536];
	ssize_t n = read (from, buf, sizeof buf);

	if (n <= 0)
		return n < 0 && errno == EINTR ? 1 : 0;
	for (ssize_t done = 0; done < n;) {
		ssize_t w = write (to, buf + done, n - done);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return 0;
		done += w;
	}
	return 1;
}

int
main (int argc, char **argv)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	struct pollfd fds[2];
	int sock;

	if (argc != 2 || strlen (argv[1]) >= sizeof addr.sun_path) {
		fprintf (stderr, "usage: %s SOCKET\n", argv[0]);
		return 2;
	}
	strcpy (addr.sun_path, argv[1]);

	sock = socket (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (sock < 0 || connect (sock, (struct sockaddr *) &addr, sizeof addr) < 0) {
		fprintf (stderr, "%s: %s\n", argv[1], strerror (errno));
		return 1;
	}

	fds[0] = (struct pollfd) { .fd = STDIN_FILENO, .events = POLLIN };
	fds[1] = (struct pollfd) { .fd = sock, .events = POLLIN };
	for (;;) {
		if (poll (fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (!copy (STDIN_FILENO, sock))
				break;
		}
		if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (!copy (sock, STDOUT_FILENO))
				break;
		}
	}

	return 0;
}
