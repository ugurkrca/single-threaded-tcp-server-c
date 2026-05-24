#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#define LINE_MAX_LEN 512
#define INBUF_SIZE 2048

static volatile sig_atomic_t sigint_flag = 0;

static void on_sigint(int signo) {
    (void)signo;
    sigint_flag = 1;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s <server_ip> <tcp_port> <username>\n", prog);
}

static void out_line(const char *username, const char *fmt, ...) {
    va_list ap;
    printf("[PROFESSOR %s] ", username);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static int send_all(int fd, const char *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n > 0) sent += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

static int send_line(int fd, const char *username, const char *cmd) {
    char line[LINE_MAX_LEN + 2];
    snprintf(line, sizeof(line), "%s\n", cmd);
    if (send_all(fd, line, strlen(line)) < 0) return -1;
    out_line(username, "SENT %s", cmd);
    return 0;
}

static int connect_to_server(const char *ip, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int handle_server_data(int fd, const char *username, char *buf, size_t *len) {
    char tmp[1024];
    ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
    if (n == 0) return 0;
    if (n < 0) {
        if (errno == EINTR) return 1;
        return 0;
    }
    for (ssize_t i = 0; i < n; ++i) {
        if (tmp[i] == '\n') {
            buf[*len] = '\0';
            if (*len > 0 && buf[*len - 1] == '\r') buf[*len - 1] = '\0';
            out_line(username, "RECEIVED %s", buf);
            if (strcmp(buf, "OK APPARATE") == 0) {
                out_line(username, "DISCONNECTED reason=APPARATE");
                return 0;
            }
            if (strcmp(buf, "TIMEOUT DISCONNECT") == 0) {
                out_line(username, "DISCONNECTED reason=timeout");
                return 0;
            }
            if (strcmp(buf, "SERVER SHUTDOWN") == 0) {
                out_line(username, "DISCONNECTED reason=shutdown");
                return 0;
            }
            if (strcmp(buf, "ERR HOGWARTS_FULL") == 0) return 0;
            *len = 0;
        } else if (*len + 1 < INBUF_SIZE) {
            buf[(*len)++] = tmp[i];
        } else {
            *len = 0;
        }
    }
    return 1;
}

int main(int argc, char *argv[]) {
    if (argc != 4) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    const char *ip = argv[1];
    int port = atoi(argv[2]);
    const char *username = argv[3];
    if (port < 1024) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    int fd = connect_to_server(ip, port);
    if (fd < 0) {
        perror("connect");
        return EXIT_FAILURE;
    }
    out_line(username, "CONNECTED server=%s:%d", ip, port);
    char enroll[128];
    snprintf(enroll, sizeof(enroll), "ENROLL PROFESSOR %s", username);
    if (send_line(fd, username, enroll) < 0) {
        close(fd);
        return EXIT_FAILURE;
    }

    char srvbuf[INBUF_SIZE];
    size_t srvlen = 0;
    char input[LINE_MAX_LEN + 2];
    int running = 1;
    int appareting = 0;
    while (running) {
        if (sigint_flag && !appareting) {
            send_line(fd, username, "APPARATE");
            appareting = 1;
            sigint_flag = 0;
        }
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        FD_SET(STDIN_FILENO, &rfds);
        int maxfd = fd > STDIN_FILENO ? fd : STDIN_FILENO;
        int r = select(maxfd + 1, &rfds, NULL, NULL, NULL);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (FD_ISSET(fd, &rfds)) {
            running = handle_server_data(fd, username, srvbuf, &srvlen);
        }
        if (running && FD_ISSET(STDIN_FILENO, &rfds)) {
            if (!fgets(input, sizeof(input), stdin)) {
                if (!appareting) {
                    send_line(fd, username, "APPARATE");
                    appareting = 1;
                }
                continue;
            }
            size_t len = strlen(input);
            while (len > 0 && (input[len - 1] == '\n' || input[len - 1] == '\r')) input[--len] = '\0';
            if (len == 0) continue;
            if (send_line(fd, username, input) < 0) break;
            if (strcmp(input, "APPARATE") == 0) appareting = 1;
        }
    }
    close(fd);
    return EXIT_SUCCESS;
}
