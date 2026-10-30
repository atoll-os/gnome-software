/* -*- Mode: C; tab-width: 8; indent-tabs-mode: t; c-basic-offset: 8 -*-
 * vi:set noexpandtab tabstop=8 shiftwidth=8:
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/*
 * usage: gnome-software-fusermount-relay FUSERMOUNT ARGUMENTS…
 *
 * Runs FUSERMOUNT with ARGUMENTS. When _FUSE_COMMFD is set, as when
 * libfuse mounts a file system, FUSERMOUNT gets a socket made here instead,
 * and the file descriptor of /dev/fuse it sends back is passed on to the
 * socket of _FUSE_COMMFD.
 *
 * Software in a Flatpak mounts the revokefs-fuse file system of a system
 * installation with the fusermount of the host, through flatpak-spawn
 * --host. On Ubuntu, the AppArmor profile of fusermount3 does not let it
 * inherit a socket made in the bwrap sandbox: it gets the socket of libfuse
 * closed, and every installation fails. A socket made on the host is
 * allowed, so fusermount-wrapper.sh runs this relay on the host, from the
 * files of the app. It only needs the C library, linked in statically: the
 * host may have an older one, or none where the runtime expects it.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

/* fusermount sends the file descriptor with a single byte, and libfuse
 * reads it the same way. */
static int
receive_fd (int sock, char *byte)
{
	char control[CMSG_SPACE (sizeof (int))];
	struct iovec iov = { .iov_base = byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = control,
		.msg_controllen = sizeof control,
	};
	struct cmsghdr *cmsg;
	ssize_t n;
	int fd;

	do
		n = recvmsg (sock, &msg, MSG_CMSG_CLOEXEC);
	while (n < 0 && errno == EINTR);
	if (n != 1)
		return -1;

	cmsg = CMSG_FIRSTHDR (&msg);
	if (cmsg == NULL ||
	    cmsg->cmsg_level != SOL_SOCKET ||
	    cmsg->cmsg_type != SCM_RIGHTS ||
	    cmsg->cmsg_len != CMSG_LEN (sizeof fd))
		return -1;
	memcpy (&fd, CMSG_DATA (cmsg), sizeof fd);
	return fd;
}

static int
send_fd (int sock, int fd, char byte)
{
	char control[CMSG_SPACE (sizeof fd)];
	struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
	struct msghdr msg = {
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = control,
		.msg_controllen = sizeof control,
	};
	struct cmsghdr *cmsg;
	ssize_t n;

	memset (control, 0, sizeof control);
	cmsg = CMSG_FIRSTHDR (&msg);
	cmsg->cmsg_level = SOL_SOCKET;
	cmsg->cmsg_type = SCM_RIGHTS;
	cmsg->cmsg_len = CMSG_LEN (sizeof fd);
	memcpy (CMSG_DATA (cmsg), &fd, sizeof fd);

	do
		n = sendmsg (sock, &msg, MSG_NOSIGNAL);
	while (n < 0 && errno == EINTR);
	return n == 1;
}

/* fusermount does this itself when it can't send the file descriptor, but it
 * sent it to the relay: nobody else is left to serve the mount. */
static void
lazy_unmount (const char *fusermount, const char *mountpoint)
{
	pid_t pid = fork ();

	if (pid == 0) {
		unsetenv ("_FUSE_COMMFD");
		execlp (fusermount, fusermount, "-u", "-z", "--", mountpoint, (char *) NULL);
		_exit (127);
	}
	if (pid > 0) {
		while (waitpid (pid, NULL, 0) < 0 && errno == EINTR)
			;
	}
}

int
main (int argc, char **argv)
{
	const char *commfd = getenv ("_FUSE_COMMFD");
	char fd_str[16];
	char byte = 0;
	int client_fd;
	int forward_failed = 0;
	int fds[2];
	int fuse_fd;
	int status;
	pid_t pid;

	if (argc < 2) {
		fprintf (stderr, "usage: %s FUSERMOUNT ARGUMENTS…\n", argv[0]);
		return 2;
	}

	/* unmounting, or anything else without a file descriptor to pass */
	if (commfd == NULL) {
		execvp (argv[1], argv + 1);
		fprintf (stderr, "%s: %s\n", argv[1], strerror (errno));
		return 127;
	}

	client_fd = atoi (commfd);
	if (socketpair (AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) {
		fprintf (stderr, "%s: %s\n", argv[0], strerror (errno));
		return 1;
	}

	pid = fork ();
	if (pid < 0) {
		fprintf (stderr, "%s: %s\n", argv[0], strerror (errno));
		return 1;
	}
	if (pid == 0) {
		/* fusermount only gets the socket of the relay, the one of
		 * the sandbox would be refused to it anyway */
		fcntl (client_fd, F_SETFD, FD_CLOEXEC);
		fcntl (fds[1], F_SETFD, 0);
		snprintf (fd_str, sizeof fd_str, "%d", fds[1]);
		setenv ("_FUSE_COMMFD", fd_str, 1);
		execvp (argv[1], argv + 1);
		fprintf (stderr, "%s: %s\n", argv[1], strerror (errno));
		_exit (127);
	}
	close (fds[1]);

	/* when fusermount fails it sends nothing and the socket closes, and
	 * closing ours tells libfuse the same */
	fuse_fd = receive_fd (fds[0], &byte);
	if (fuse_fd >= 0) {
		if (!send_fd (client_fd, fuse_fd, byte)) {
			fprintf (stderr, "%s: %s\n", argv[0], strerror (errno));
			forward_failed = 1;
		}
		close (fuse_fd);
	}
	close (client_fd);
	close (fds[0]);

	while (waitpid (pid, &status, 0) < 0) {
		if (errno != EINTR)
			return 1;
	}
	if (forward_failed) {
		lazy_unmount (argv[1], argv[argc - 1]);
		return 1;
	}
	return WIFEXITED (status) ? WEXITSTATUS (status) : 1;
}
