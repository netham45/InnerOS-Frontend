#include "manager_page.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define MANAGER_PORT 9640       /* IO_PORT of the manager */
#define CONNECT_MS 500

bool ps5wl_manager_page_open(void) {
	static const char request[] = "POST /api/open HTTP/1.1\r\nHost: 127.0.0.1:9640\r\nX-InnerOS: 1\r\n"
		"Content-Length: 0\r\nConnection: close\r\n\r\n";
	struct sockaddr_in at = { .sin_family = AF_INET, .sin_port = htons(MANAGER_PORT),
		.sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	bool sent = false;

#ifndef PS5WL_PS5
	if (getenv("PS5WL_TEST_MANAGER_PORT") != NULL)
		at.sin_port = htons((in_port_t)atoi(getenv("PS5WL_TEST_MANAGER_PORT")));
#endif
	if (fd < 0)
		return false;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (fcntl(fd, F_SETFL, O_NONBLOCK) == 0) {
		int error = connect(fd, (struct sockaddr *)&at, sizeof(at)) == 0 ? 0 : errno;

		if (error == EINPROGRESS) {
			struct pollfd ready = { .fd = fd, .events = POLLOUT };
			socklen_t size = sizeof(error);

			if (poll(&ready, 1, CONNECT_MS) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0)
				error = ETIMEDOUT;
		}
		sent = error == 0 && send(fd, request, sizeof(request) - 1, MSG_NOSIGNAL) == (ssize_t)sizeof(request) - 1;
	}
	close(fd);
	return sent;
}
