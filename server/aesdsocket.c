#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <syslog.h>
#include <unistd.h>

#define PORT "9000"
#define DATA_FILE "/var/tmp/aesdsocketdata"
#define RECV_CHUNK 1024
#define SEND_CHUNK 1024

static volatile sig_atomic_t exit_requested = 0;

static void signal_handler(int signo) {
	(void)signo;
	exit_requested = 1;
}

static int install_signal_handlers(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = signal_handler;
	sigemptyset(&sa.sa_mask);
	/* No SA_RESTART so blocking accept()/recv() return EINTR on a signal */
	sa.sa_flags = 0;
	if (sigaction(SIGINT, &sa, NULL) != 0 || sigaction(SIGTERM, &sa, NULL) != 0) {
		syslog(LOG_ERR, "sigaction failed: %s", strerror(errno));
		return -1;
	}
	return 0;
}

/* Create a stream socket bound to PORT. Returns the fd or -1 on failure. */
static int open_server_socket(void) {
	struct addrinfo hints;
	struct addrinfo *res = NULL;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = AI_PASSIVE;

	int rc = getaddrinfo(NULL, PORT, &hints, &res);
	if (rc != 0) {
		syslog(LOG_ERR, "getaddrinfo failed: %s", gai_strerror(rc));
		return -1;
	}

	int sfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
	if (sfd == -1) {
		syslog(LOG_ERR, "socket failed: %s", strerror(errno));
		freeaddrinfo(res);
		return -1;
	}

	int opt = 1;
	if (setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
		syslog(LOG_ERR, "setsockopt failed: %s", strerror(errno));
		close(sfd);
		freeaddrinfo(res);
		return -1;
	}

	if (bind(sfd, res->ai_addr, res->ai_addrlen) != 0) {
		syslog(LOG_ERR, "bind failed: %s", strerror(errno));
		close(sfd);
		freeaddrinfo(res);
		return -1;
	}

	freeaddrinfo(res);
	return sfd;
}

static int daemonize(void) {
	pid_t pid = fork();
	if (pid < 0) {
		syslog(LOG_ERR, "fork failed: %s", strerror(errno));
		return -1;
	}
	if (pid > 0) {
		/* Parent exits; child carries on as the daemon */
		exit(0);
	}

	if (setsid() == -1) {
		syslog(LOG_ERR, "setsid failed: %s", strerror(errno));
		return -1;
	}
	if (chdir("/") != 0) {
		syslog(LOG_ERR, "chdir failed: %s", strerror(errno));
		return -1;
	}

	int devnull = open("/dev/null", O_RDWR);
	if (devnull != -1) {
		dup2(devnull, STDIN_FILENO);
		dup2(devnull, STDOUT_FILENO);
		dup2(devnull, STDERR_FILENO);
		if (devnull > STDERR_FILENO) {
			close(devnull);
		}
	}
	return 0;
}

static int send_all(int fd, const char *buf, size_t len) {
	while (len > 0) {
		ssize_t n = send(fd, buf, len, 0);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			syslog(LOG_ERR, "send failed: %s", strerror(errno));
			return -1;
		}
		buf += n;
		len -= (size_t)n;
	}
	return 0;
}

/* Append one complete packet to the data file. */
static int append_packet(const char *packet, size_t len) {
	int fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd == -1) {
		syslog(LOG_ERR, "open %s failed: %s", DATA_FILE, strerror(errno));
		return -1;
	}
	size_t written = 0;
	while (written < len) {
		ssize_t n = write(fd, packet + written, len - written);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			syslog(LOG_ERR, "write failed: %s", strerror(errno));
			close(fd);
			return -1;
		}
		written += (size_t)n;
	}
	close(fd);
	return 0;
}

/* Stream the full data file back to the client in chunks so it never has to fit in RAM. */
static int send_file_contents(int client_fd) {
	int fd = open(DATA_FILE, O_RDONLY);
	if (fd == -1) {
		syslog(LOG_ERR, "open %s failed: %s", DATA_FILE, strerror(errno));
		return -1;
	}
	char buf[SEND_CHUNK];
	int rc = 0;
	for (;;) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n == 0) {
			break;
		}
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			syslog(LOG_ERR, "read failed: %s", strerror(errno));
			rc = -1;
			break;
		}
		if (send_all(client_fd, buf, (size_t)n) != 0) {
			rc = -1;
			break;
		}
	}
	close(fd);
	return rc;
}

static void handle_client(int client_fd) {
	char recv_buf[RECV_CHUNK];
	char *packet = NULL;
	size_t packet_len = 0;
	/* Set after an allocation failure: drop bytes until the next newline */
	bool discarding = false;

	for (;;) {
		ssize_t n = recv(client_fd, recv_buf, sizeof(recv_buf), 0);
		if (n == 0) {
			break;
		}
		if (n < 0) {
			if (errno == EINTR && !exit_requested) {
				continue;
			}
			if (errno != EINTR) {
				syslog(LOG_ERR, "recv failed: %s", strerror(errno));
			}
			break;
		}

		size_t offset = 0;
		while (offset < (size_t)n) {
			char *nl = memchr(recv_buf + offset, '\n', (size_t)n - offset);
			size_t seg_len = nl ? (size_t)(nl - (recv_buf + offset)) + 1 : (size_t)n - offset;

			if (!discarding) {
				char *grown = realloc(packet, packet_len + seg_len);
				if (grown == NULL) {
					syslog(LOG_ERR, "realloc of %zu bytes failed, discarding packet",
					       packet_len + seg_len);
					free(packet);
					packet = NULL;
					packet_len = 0;
					discarding = true;
				} else {
					packet = grown;
					memcpy(packet + packet_len, recv_buf + offset, seg_len);
					packet_len += seg_len;
				}
			}

			if (nl) {
				if (!discarding) {
					if (append_packet(packet, packet_len) == 0) {
						send_file_contents(client_fd);
					}
				}
				free(packet);
				packet = NULL;
				packet_len = 0;
				discarding = false;
			}
			offset += seg_len;
		}
	}

	free(packet);
}

int main(int argc, char *argv[]) {
	bool daemon_mode = false;
	int opt;
	while ((opt = getopt(argc, argv, "d")) != -1) {
		switch (opt) {
		case 'd':
			daemon_mode = true;
			break;
		default:
			fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
			return -1;
		}
	}

	openlog("aesdsocket", LOG_PID, LOG_USER);

	if (install_signal_handlers() != 0) {
		closelog();
		return -1;
	}

	int server_fd = open_server_socket();
	if (server_fd == -1) {
		closelog();
		return -1;
	}

	/* Fork only once we know the port could be bound */
	if (daemon_mode && daemonize() != 0) {
		close(server_fd);
		closelog();
		return -1;
	}

	if (listen(server_fd, 10) != 0) {
		syslog(LOG_ERR, "listen failed: %s", strerror(errno));
		close(server_fd);
		closelog();
		return -1;
	}

	while (!exit_requested) {
		struct sockaddr_in client_addr;
		socklen_t addr_len = sizeof(client_addr);
		int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);
		if (client_fd == -1) {
			if (errno != EINTR) {
				syslog(LOG_ERR, "accept failed: %s", strerror(errno));
			}
			continue;
		}

		char ip[INET_ADDRSTRLEN];
		inet_ntop(AF_INET, &client_addr.sin_addr, ip, sizeof(ip));
		syslog(LOG_INFO, "Accepted connection from %s", ip);

		handle_client(client_fd);

		close(client_fd);
		syslog(LOG_INFO, "Closed connection from %s", ip);
	}

	syslog(LOG_INFO, "Caught signal, exiting");
	close(server_fd);
	if (unlink(DATA_FILE) != 0 && errno != ENOENT) {
		syslog(LOG_ERR, "unlink %s failed: %s", DATA_FILE, strerror(errno));
	}
	closelog();
	return 0;
}
