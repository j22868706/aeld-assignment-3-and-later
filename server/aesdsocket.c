#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <syslog.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <arpa/inet.h>

#define PORT "9000"
#define BACKLOG 10
#define DATA_FILE "/var/tmp/aesdsocketdata"
#define BUFFER_SIZE 1024

static volatile sig_atomic_t caught_signal = 0;

static void signal_handler(int signo) {
    if (signo == SIGINT || signo == SIGTERM) {
        caught_signal = 1;
    }
}

static int daemonize(void) {
    pid_t pid = fork();
    if (pid < 0) {
        syslog(LOG_ERR, "fork() failed: %s", strerror(errno));
        return -1;
    }
    if (pid > 0) {
        // Parent process exits successfully
        exit(EXIT_SUCCESS);
    }

    // Create a new session and become session leader
    if (setsid() == -1) {
        syslog(LOG_ERR, "setsid() failed: %s", strerror(errno));
        return -1;
    }

    // Change working directory to root
    if (chdir("/") == -1) {
        syslog(LOG_ERR, "chdir() failed: %s", strerror(errno));
        return -1;
    }

    // Redirect stdin, stdout, stderr to /dev/null
    int devnull = open("/dev/null", O_RDWR);
    if (devnull == -1) {
        syslog(LOG_ERR, "open(/dev/null) failed: %s", strerror(errno));
        return -1;
    }
    dup2(devnull, STDIN_FILENO);
    dup2(devnull, STDOUT_FILENO);
    dup2(devnull, STDERR_FILENO);
    if (devnull > STDERR_FILENO) {
        close(devnull);
    }

    return 0;
}

// Helper function to ensure all bytes are sent over the socket
static int send_all(int fd, const char *buf, size_t len) {
    size_t total_sent = 0;
    while (total_sent < len) {
        ssize_t bytes_sent = send(fd, buf + total_sent, len - total_sent, 0);
        if (bytes_sent == -1) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "send() failed: %s", strerror(errno));
            return -1;
        }
        total_sent += (size_t)bytes_sent;
    }
    return 0;
}

// Helper function to write all bytes to a file descriptor
static int write_all(int fd, const char *buf, size_t len) {
    size_t total_written = 0;
    while (total_written < len) {
        ssize_t bytes_written = write(fd, buf + total_written, len - total_written);
        if (bytes_written == -1) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "write() failed: %s", strerror(errno));
            return -1;
        }
        total_written += (size_t)bytes_written;
    }
    return 0;
}

// Read DATA_FILE in fixed-size chunks and send back to client
static int send_file_to_client(int acceptedfd) {
    int fd = open(DATA_FILE, O_RDONLY);
    if (fd == -1) {
        syslog(LOG_ERR, "open(%s) for reading failed: %s", DATA_FILE, strerror(errno));
        return -1;
    }

    char read_buf[BUFFER_SIZE];
    ssize_t bytes_read;
    while ((bytes_read = read(fd, read_buf, sizeof(read_buf))) > 0) {
        if (send_all(acceptedfd, read_buf, (size_t)bytes_read) == -1) {
            close(fd);
            return -1;
        }
    }

    if (bytes_read == -1) {
        syslog(LOG_ERR, "read(%s) failed: %s", DATA_FILE, strerror(errno));
        close(fd);
        return -1;
    }

    close(fd);
    return 0;
}

// Handle data reception, packet framing by newline, file append, and response
static void handle_client(int acceptedfd) {
    char recv_buf[BUFFER_SIZE];
    char *packet_buf = NULL;
    size_t packet_len = 0;
    ssize_t bytes_received;

    while ((bytes_received = recv(acceptedfd, recv_buf, sizeof(recv_buf), 0)) > 0) {
        // Dynamically grow packet buffer to hold incoming bytes
        char *new_buf = realloc(packet_buf, packet_len + (size_t)bytes_received);
        if (new_buf == NULL) {
            syslog(LOG_ERR, "realloc() failed, discarding over-length packet");
            free(packet_buf);
            packet_buf = NULL;
            packet_len = 0;
            return;
        }
        packet_buf = new_buf;
        memcpy(packet_buf + packet_len, recv_buf, (size_t)bytes_received);
        packet_len += (size_t)bytes_received;

        // Process all complete newline-terminated packets in packet_buf
        char *newline_pos = NULL;
        while ((newline_pos = memchr(packet_buf, '\n', packet_len)) != NULL) {
            size_t complete_len = (size_t)(newline_pos - packet_buf) + 1;

            // Append complete packet to DATA_FILE
            int fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd == -1) {
                syslog(LOG_ERR, "open(%s) for appending failed: %s", DATA_FILE, strerror(errno));
                free(packet_buf);
                return;
            }

            if (write_all(fd, packet_buf, complete_len) == -1) {
                close(fd);
                free(packet_buf);
                return;
            }
            close(fd);

            // Send full content of DATA_FILE back to client
            if (send_file_to_client(acceptedfd) == -1) {
                free(packet_buf);
                return;
            }

            // Shift any remaining bytes after the newline to the front of packet_buf
            size_t remaining_len = packet_len - complete_len;
            if (remaining_len > 0) {
                memmove(packet_buf, packet_buf + complete_len, remaining_len);
            }
            packet_len = remaining_len;
        }
    }

    if (bytes_received == -1 && errno != EINTR) {
        syslog(LOG_ERR, "recv() failed: %s", strerror(errno));
    }

    free(packet_buf);
}

int main(int argc, char *argv[]) {
    bool run_as_daemon = false;
    int sockfd = -1;
    struct addrinfo hints;
    struct addrinfo *servinfo = NULL;
    int status;
    int optval = 1;

    // Parse command line arguments for -d option
    if (argc == 2 && strcmp(argv[1], "-d") == 0) {
        run_as_daemon = true;
    } else if (argc > 1) {
        fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
        return -1;
    }

    // Open syslog for logging
    openlog("aesdsocket", LOG_PID, LOG_USER);

    // Register signal handlers for SIGINT and SIGTERM
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    // Do not set SA_RESTART so blocking calls like accept() return EINTR on signal
    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1) {
        syslog(LOG_ERR, "sigaction() failed: %s", strerror(errno));
        closelog();
        return -1;
    }

    // Configure hints structure for getaddrinfo
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;

    // Get sockaddr structure for binding to port 9000
    if ((status = getaddrinfo(NULL, PORT, &hints, &servinfo)) != 0) {
        syslog(LOG_ERR, "getaddrinfo error: %s", gai_strerror(status));
        closelog();
        return -1;
    }

    // Create socket file descriptor
    sockfd = socket(servinfo->ai_family, servinfo->ai_socktype, servinfo->ai_protocol);
    if (sockfd == -1) {
        syslog(LOG_ERR, "socket() failed: %s", strerror(errno));
        freeaddrinfo(servinfo);
        closelog();
        return -1;
    }

    // Set SO_REUSEADDR to avoid "Address Already in Use" on quick restarts
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) == -1) {
        syslog(LOG_ERR, "setsockopt(SO_REUSEADDR) failed: %s", strerror(errno));
        close(sockfd);
        freeaddrinfo(servinfo);
        closelog();
        return -1;
    }

    // Bind socket to port 9000
    if (bind(sockfd, servinfo->ai_addr, servinfo->ai_addrlen) == -1) {
        syslog(LOG_ERR, "bind() failed: %s", strerror(errno));
        close(sockfd);
        freeaddrinfo(servinfo);
        closelog();
        return -1;
    }

    // Free addrinfo linked list immediately after bind
    freeaddrinfo(servinfo);
    servinfo = NULL;

    // Fork into daemon mode only AFTER binding to port 9000 succeeds
    if (run_as_daemon) {
        if (daemonize() == -1) {
            close(sockfd);
            closelog();
            return -1;
        }
    }

    // Start listening for incoming connections
    if (listen(sockfd, BACKLOG) == -1) {
        syslog(LOG_ERR, "listen() failed: %s", strerror(errno));
        close(sockfd);
        closelog();
        return -1;
    }

    // Main loop: accept connections until SIGINT or SIGTERM is received
    while (!caught_signal) {
        struct sockaddr_storage client_addr;
        socklen_t client_addr_len = sizeof(client_addr);
        int acceptedfd = accept(sockfd, (struct sockaddr *)&client_addr, &client_addr_len);

        if (acceptedfd == -1) {
            if (errno == EINTR && caught_signal) {
                break;
            }
            syslog(LOG_ERR, "accept() failed: %s", strerror(errno));
            continue;
        }

        // Convert client IP address to readable string
        char client_ip[INET_ADDRSTRLEN];
        struct sockaddr_in *addr_in = (struct sockaddr_in *)&client_addr;
        if (inet_ntop(AF_INET, &(addr_in->sin_addr), client_ip, sizeof(client_ip)) == NULL) {
            strncpy(client_ip, "unknown", sizeof(client_ip));
        }

        syslog(LOG_INFO, "Accepted connection from %s", client_ip);

        // Process incoming packets and send responses
        handle_client(acceptedfd);

        // Close client connection socket
        close(acceptedfd);
        syslog(LOG_INFO, "Closed connection from %s", client_ip);
    }

    // Graceful shutdown cleanup
    if (caught_signal) {
        syslog(LOG_INFO, "Caught signal, exiting");
    }

    if (sockfd != -1) {
        close(sockfd);
    }

    // Delete /var/tmp/aesdsocketdata on exit
    remove(DATA_FILE);
    closelog();

    return 0;
}

