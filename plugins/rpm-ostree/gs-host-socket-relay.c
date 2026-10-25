/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * usage: gnome-software-host-relay SOCKET
 *
 * Connects to the Unix socket SOCKET and relays its data to the socket on
 * file descriptor 3 and back, until either side closes.
 *
 * rpm-ostreed runs each transaction on its own socket in /run, which
 * Software in a Flatpak cannot see. Software starts this relay on the host
 * with flatpak-spawn --host --forward-fd=3, from the files of the app,
 * passing one end of a socket pair, and speaks D-Bus to the transaction
 * over the other end. It runs as the user, as the daemon expects of the
 * client that started the transaction. It only needs the C library, so
 * that it runs on any host.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CLIENT_FD 3

static int
copy (int from, int to)
{
	char buf[65536];
	ssize_t n = read (from, buf, sizeof buf);

	if (n <= 0)
		return n < 0 && errno == EINTR ? 1 : 0;
	for (ssize_t done = 0; done < n;) {
		ssize_t w = send (to, buf + done, n - done, MSG_NOSIGNAL);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return 0;
		done += w;
	}
	return 1;
}

/* A D-Bus client starts with a single nul byte, which carries its
 * credentials: the server takes the user of the client from them. Pass the
 * nul byte of Software on with the credentials of the relay, which runs as
 * the same user, as a client on the socket would. */
static int
send_credentials_byte (int sock)
{
	char byte;
	struct ucred cred = { .pid = getpid (), .uid = getuid (), .gid = getgid () };
	char control[CMSG_SPACE (sizeof cred)];
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = control,
		.msg_controllen = sizeof control,
	};
	struct cmsghdr *cmsg;
	ssize_t n;

	do
		n = read (CLIENT_FD, &byte, 1);
	while (n < 0 && errno == EINTR);
	if (n != 1)
		return 0;

	memset (control, 0, sizeof control);
	cmsg = CMSG_FIRSTHDR (&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_CREDENTIALS;
	cmsg->cmsg_len = CMSG_LEN (sizeof cred);
	memcpy (CMSG_DATA (cmsg), &cred, sizeof cred);

	do
		n = sendmsg (sock, &msg, MSG_NOSIGNAL);
	while (n < 0 && errno == EINTR);
	return n == 1;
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
	if (!send_credentials_byte (sock))
		return 1;

	fds[0] = (struct pollfd) { .fd = CLIENT_FD, .events = POLLIN };
	fds[1] = (struct pollfd) { .fd = sock, .events = POLLIN };
	for (;;) {
		if (poll (fds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			return 1;
		}
		if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (!copy (CLIENT_FD, sock))
				break;
		}
		if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
			if (!copy (sock, CLIENT_FD))
				break;
		}
	}

	return 0;
}
