#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAX_INGREDIENTS 256
#define NAME_LEN 32
#define TYPE_LEN 16
#define ING_LEN 17
#define LINE_MAX_LEN 512
#define OUTBUF_SIZE 8192
#define BACKLOG 64

#define CLIENT_EMPTY 0
#define CLIENT_WIZARD 1
#define CLIENT_PROFESSOR 2

typedef struct {
    char name[ING_LEN];
    int qty;
} ingredient_t;

typedef struct {
    int fd;
    char username[NAME_LEN];
    char type[TYPE_LEN];
    char ip[INET_ADDRSTRLEN];
    char line_buf[LINE_MAX_LEN + 1];
    size_t line_len;
    time_t last_active;
    int kind;
    int enrolled;
    int *spellbook;
    char outbuf[OUTBUF_SIZE];
    size_t out_start;
    size_t out_len;
    int close_after_write;
    char close_reason[16];
} client_t;

static volatile sig_atomic_t sigint_flag = 0;
static ingredient_t ingredients[MAX_INGREDIENTS];
static int ingredient_count = 0;
static client_t *clients = NULL;
static int max_clients = 0;
static int timeout_secs = 0;
static int listen_fd = -1;
static FILE *log_file = NULL;

static void on_sigint(int signo) {
    (void)signo;
    sigint_flag = 1;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s -p <tcp_port> -s <ingredients.txt> -l <logfile> -n <max_clients> -t <timeout>\n", prog);
}

static int set_nonblock(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static bool valid_name(const char *s, size_t max_len) {
    size_t len = strlen(s);
    if (len == 0 || len >= max_len) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!isalnum((unsigned char)s[i]) && s[i] != '_') return false;
    }
    return true;
}

static bool valid_ingredient_name(const char *s) {
    size_t len = strlen(s);
    if (len == 0 || len > 16) return false;
    for (size_t i = 0; i < len; ++i) {
        if (!(isupper((unsigned char)s[i]) || isdigit((unsigned char)s[i]) || s[i] == '_')) return false;
    }
    return true;
}

static void trim_newline(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r')) {
        s[--len] = '\0';
    }
}

static void log_event(const char *fmt, ...) {
    char tbuf[32];
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);

    va_list ap1;
    va_start(ap1, fmt);
    printf("[%s] [SERVER] ", tbuf);
    vprintf(fmt, ap1);
    printf("\n");
    fflush(stdout);
    va_end(ap1);

    if (log_file) {
        va_list ap2;
        va_start(ap2, fmt);
        fprintf(log_file, "[%s] [SERVER] ", tbuf);
        vfprintf(log_file, fmt, ap2);
        fprintf(log_file, "\n");
        fflush(log_file);
        va_end(ap2);
    }
}

static int parse_positive_int(const char *s, int *out) {
    char *end = NULL;
    long v;
    if (!s || *s == '\0') return 0;
    errno = 0;
    v = strtol(s, &end, 10);
    if (errno || *end != '\0' || v <= 0 || v > 1000000000L) return 0;
    *out = (int)v;
    return 1;
}

static int find_ingredient(const char *name) {
    for (int i = 0; i < ingredient_count; ++i) {
        if (strcmp(ingredients[i].name, name) == 0) return i;
    }
    return -1;
}

static int load_ingredients(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        char name[128], extra[128];
        int qty;
        if (sscanf(line, "%127s %d %127s", name, &qty, extra) != 2) continue;
        if (!valid_ingredient_name(name) || qty <= 0) continue;
        if (ingredient_count >= MAX_INGREDIENTS) continue;
        if (find_ingredient(name) >= 0) continue;
        strncpy(ingredients[ingredient_count].name, name, ING_LEN - 1);
        ingredients[ingredient_count].name[ING_LEN - 1] = '\0';
        ingredients[ingredient_count].qty = qty;
        ingredient_count++;
    }
    fclose(fp);
    return 0;
}

static void reset_client(client_t *c) {
    if (c->fd >= 0) close(c->fd);
    free(c->spellbook);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int active_clients(void) {
    int count = 0;
    for (int i = 0; i < max_clients; ++i) if (clients[i].fd >= 0) count++;
    return count;
}

static int username_taken(const char *username) {
    for (int i = 0; i < max_clients; ++i) {
        if (clients[i].fd >= 0 && clients[i].enrolled && strcmp(clients[i].username, username) == 0) return 1;
    }
    return 0;
}

static void queue_text(client_t *c, const char *text) {
    size_t len = strlen(text);
    if (len > OUTBUF_SIZE - c->out_len) {
        c->close_after_write = 1;
        snprintf(c->close_reason, sizeof(c->close_reason), "%s", "hangup");
        return;
    }
    size_t pos = (c->out_start + c->out_len) % OUTBUF_SIZE;
    size_t first = OUTBUF_SIZE - pos;
    if (first > len) first = len;
    memcpy(c->outbuf + pos, text, first);
    if (first < len) memcpy(c->outbuf, text + first, len - first);
    c->out_len += len;
}

static void queue_line(client_t *c, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    queue_text(c, msg);
    queue_text(c, "\n");
}

static void flush_client_output(client_t *c) {
    while (c->out_len > 0) {
        size_t chunk = OUTBUF_SIZE - c->out_start;
        if (chunk > c->out_len) chunk = c->out_len;
        ssize_t n = send(c->fd, c->outbuf + c->out_start, chunk, MSG_NOSIGNAL);
        if (n > 0) {
            c->out_start = (c->out_start + (size_t)n) % OUTBUF_SIZE;
            c->out_len -= (size_t)n;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            return;
        } else {
            snprintf(c->close_reason, sizeof(c->close_reason), "%s", "hangup");
            c->close_after_write = 1;
            c->out_len = 0;
            return;
        }
    }
}

static void disconnect_client(int idx, const char *reason) {
    client_t *c = &clients[idx];
    if (c->fd < 0) return;
    char username[NAME_LEN];
    snprintf(username, sizeof(username), "%s", c->enrolled ? c->username : "unknown");
    log_event("CLIENT_DISCONNECTED username=%s reason=%s", username, reason);
    reset_client(c);
}

static void mark_close(client_t *c, const char *reason) {
    c->close_after_write = 1;
    snprintf(c->close_reason, sizeof(c->close_reason), "%s", reason);
}

static void build_ingredient_list(char *buf, size_t size) {
    buf[0] = '\0';
    for (int i = 0; i < ingredient_count; ++i) {
        char part[64];
        snprintf(part, sizeof(part), "%s%s:%d", i == 0 ? "" : ",", ingredients[i].name, ingredients[i].qty);
        strncat(buf, part, size - strlen(buf) - 1);
    }
}

static void build_spellbook(client_t *c, char *buf, size_t size) {
    int first = 1;
    buf[0] = '\0';
    for (int i = 0; i < ingredient_count; ++i) {
        if (c->spellbook[i] > 0) {
            char part[64];
            snprintf(part, sizeof(part), "%s%s:%d", first ? "" : ",", ingredients[i].name, c->spellbook[i]);
            strncat(buf, part, size - strlen(buf) - 1);
            first = 0;
        }
    }
}

static void handle_enroll(client_t *c, char **tok, int ntok) {
    if (ntok != 3 || c->enrolled) {
        queue_line(c, "ERR UNKNOWN ENROLL");
        return;
    }
    if (!valid_name(tok[2], NAME_LEN) || (strcmp(tok[1], "WIZARD") != 0 && strcmp(tok[1], "PROFESSOR") != 0)) {
        queue_line(c, "ERR UNKNOWN ENROLL");
        return;
    }
    if (username_taken(tok[2])) {
        queue_line(c, "ERR ENROLL name_taken");
        return;
    }
    snprintf(c->username, sizeof(c->username), "%s", tok[2]);
    snprintf(c->type, sizeof(c->type), "%s", tok[1]);
    c->kind = strcmp(tok[1], "WIZARD") == 0 ? CLIENT_WIZARD : CLIENT_PROFESSOR;
    c->enrolled = 1;
    if (c->kind == CLIENT_WIZARD) {
        c->spellbook = calloc((size_t)ingredient_count, sizeof(int));
        if (!c->spellbook) {
            queue_line(c, "ERR SERVER");
            mark_close(c, "hangup");
            return;
        }
    }
    queue_line(c, "OK ENROLL %s", c->username);
    log_event("ENROLL username=%s type=%s fd=%d", c->username, c->type, c->fd);
}

static void handle_command(client_t *c, const char *line) {
    char work[LINE_MAX_LEN + 1];
    char *tok[8];
    int ntok = 0;
    snprintf(work, sizeof(work), "%s", line);
    for (char *p = strtok(work, " \t"); p && ntok < 8; p = strtok(NULL, " \t")) tok[ntok++] = p;
    if (ntok == 0) return;

    c->last_active = time(NULL);

    if (strcmp(tok[0], "ENROLL") == 0) {
        handle_enroll(c, tok, ntok);
        return;
    }
    if (!c->enrolled) {
        queue_line(c, "ERR NOT_ENROLLED");
        return;
    }
    if (strcmp(tok[0], "APPARATE") == 0) {
        queue_line(c, "OK APPARATE");
        mark_close(c, "APPARATE");
        return;
    }
    if (strcmp(tok[0], "BREW") == 0 || strcmp(tok[0], "CONSUME") == 0) {
        int is_brew = strcmp(tok[0], "BREW") == 0;
        if (c->kind != CLIENT_WIZARD) {
            queue_line(c, "ERR UNAUTHORIZED");
            return;
        }
        if (ntok != 3) {
            queue_line(c, "ERR UNKNOWN %s", tok[0]);
            return;
        }
        int idx = find_ingredient(tok[1]);
        int qty;
        if (idx < 0) {
            queue_line(c, "ERR UNKNOWN_INGREDIENT");
            return;
        }
        if (!parse_positive_int(tok[2], &qty)) {
            queue_line(c, "ERR UNKNOWN %s", tok[0]);
            return;
        }
        int old_qty = ingredients[idx].qty;
        if (!is_brew) {
            if (ingredients[idx].qty < qty || c->spellbook[idx] < qty) {
                queue_line(c, "ERR INSUFFICIENT_INGREDIENTS");
                return;
            }
            ingredients[idx].qty -= qty;
            c->spellbook[idx] -= qty;
            queue_line(c, "OK CONSUME %s %d %d", ingredients[idx].name, qty, ingredients[idx].qty);
            log_event("CONSUME wizard=%s ingredient=%s qty=%d old_qty=%d new_qty=%d", c->username, ingredients[idx].name, qty, old_qty, ingredients[idx].qty);
        } else {
            if (ingredients[idx].qty > 1000000000 - qty || c->spellbook[idx] > 1000000000 - qty) {
                queue_line(c, "ERR UNKNOWN BREW");
                return;
            }
            ingredients[idx].qty += qty;
            c->spellbook[idx] += qty;
            queue_line(c, "OK BREW %s %d %d", ingredients[idx].name, qty, ingredients[idx].qty);
            log_event("BREW wizard=%s ingredient=%s qty=%d old_qty=%d new_qty=%d", c->username, ingredients[idx].name, qty, old_qty, ingredients[idx].qty);
        }
        return;
    }
    if (strcmp(tok[0], "SPELLBOOK") == 0) {
        if (c->kind != CLIENT_WIZARD) {
            queue_line(c, "ERR UNAUTHORIZED");
            return;
        }
        char list[4096];
        build_spellbook(c, list, sizeof(list));
        if (list[0] == '\0') queue_line(c, "OK SPELLBOOK EMPTY");
        else queue_line(c, "OK SPELLBOOK %s", list);
        return;
    }
    if (strcmp(tok[0], "INSPECT") == 0) {
        if (c->kind != CLIENT_PROFESSOR) {
            queue_line(c, "ERR UNAUTHORIZED");
            return;
        }
        if (ntok != 2) {
            queue_line(c, "ERR UNKNOWN INSPECT");
            return;
        }
        int idx = find_ingredient(tok[1]);
        if (idx < 0) queue_line(c, "ERR UNKNOWN_INGREDIENT");
        else {
            queue_line(c, "OK INSPECT %s %d", ingredients[idx].name, ingredients[idx].qty);
            log_event("INSPECT professor=%s ingredient=%s qty=%d", c->username, ingredients[idx].name, ingredients[idx].qty);
        }
        return;
    }
    if (strcmp(tok[0], "SCROLL") == 0) {
        if (c->kind != CLIENT_PROFESSOR) {
            queue_line(c, "ERR UNAUTHORIZED");
            return;
        }
        char list[4096];
        build_ingredient_list(list, sizeof(list));
        queue_line(c, "OK SCROLL %s", list);
        log_event("SCROLL professor=%s ingredients=%d", c->username, ingredient_count);
        return;
    }
    if (strcmp(tok[0], "ROSTER") == 0) {
        if (c->kind != CLIENT_PROFESSOR) {
            queue_line(c, "ERR UNAUTHORIZED");
            return;
        }
        char list[4096] = "";
        int count = 0;
        for (int i = 0; i < max_clients; ++i) {
            if (clients[i].fd >= 0 && clients[i].enrolled) {
                if (count > 0) strncat(list, ",", sizeof(list) - strlen(list) - 1);
                strncat(list, clients[i].username, sizeof(list) - strlen(list) - 1);
                count++;
            }
        }
        queue_line(c, "OK ROSTER %s", list);
        log_event("ROSTER professor=%s clients=%d", c->username, count);
        return;
    }
    queue_line(c, "ERR UNKNOWN %s", tok[0]);
}

static void process_read(int idx) {
    client_t *c = &clients[idx];
    char buf[1024];
    while (1) {
        ssize_t n = recv(c->fd, buf, sizeof(buf), 0);
        if (n > 0) {
            for (ssize_t i = 0; i < n; ++i) {
                char ch = buf[i];
                if (ch == '\n') {
                    c->line_buf[c->line_len] = '\0';
                    trim_newline(c->line_buf);
                    handle_command(c, c->line_buf);
                    c->line_len = 0;
                } else {
                    if (c->line_len >= LINE_MAX_LEN) {
                        queue_line(c, "ERR TOOLONG");
                        c->line_len = 0;
                        while (i + 1 < n && buf[i + 1] != '\n') i++;
                    } else {
                        c->line_buf[c->line_len++] = ch;
                    }
                }
            }
        } else if (n == 0) {
            mark_close(c, "hangup");
            c->out_len = 0;
            return;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            return;
        } else {
            mark_close(c, "hangup");
            c->out_len = 0;
            return;
        }
    }
}

static void accept_client(void) {
    while (1) {
        struct sockaddr_in addr;
        socklen_t alen = sizeof(addr);
        int fd = accept(listen_fd, (struct sockaddr *)&addr, &alen);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
            return;
        }
        char ip[INET_ADDRSTRLEN];
        inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip));
        if (active_clients() >= max_clients) {
            const char *msg = "ERR HOGWARTS_FULL\n";
            (void)send(fd, msg, strlen(msg), MSG_NOSIGNAL);
            log_event("REJECTED fd=%d ip=%s reason=HOGWARTS_FULL", fd, ip);
            close(fd);
            continue;
        }
        int slot = -1;
        for (int i = 0; i < max_clients; ++i) if (clients[i].fd < 0) { slot = i; break; }
        if (slot < 0) {
            close(fd);
            continue;
        }
        set_nonblock(fd);
        memset(&clients[slot], 0, sizeof(clients[slot]));
        clients[slot].fd = fd;
        snprintf(clients[slot].ip, sizeof(clients[slot].ip), "%s", ip);
        clients[slot].last_active = time(NULL);
        log_event("CLIENT_CONNECTED fd=%d ip=%s", fd, ip);
    }
}

static int disconnect_timeouts(void) {
    time_t now = time(NULL);
    int min_remaining = timeout_secs;
    for (int i = 0; i < max_clients; ++i) {
        client_t *c = &clients[i];
        if (c->fd < 0 || c->close_after_write) continue;
        int elapsed = (int)(now - c->last_active);
        if (elapsed >= timeout_secs) {
            log_event("TIMEOUT username=%s fd=%d elapsed=%ds", c->enrolled ? c->username : "unknown", c->fd, elapsed);
            queue_line(c, "TIMEOUT DISCONNECT");
            mark_close(c, "timeout");
        } else {
            int rem = timeout_secs - elapsed;
            if (rem < min_remaining) min_remaining = rem;
        }
    }
    if (min_remaining < 0) min_remaining = 0;
    return min_remaining;
}

static void cleanup_all(void) {
    for (int i = 0; i < max_clients; ++i) {
        if (clients[i].fd >= 0) reset_client(&clients[i]);
    }
    if (listen_fd >= 0) {
        close(listen_fd);
        listen_fd = -1;
    }
    log_event("CLEANUP_DONE clients=0");
    if (log_file) {
        fclose(log_file);
        log_file = NULL;
    }
    free(clients);
    clients = NULL;
}

static int create_listener(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { close(fd); return -1; }
    if (listen(fd, BACKLOG) < 0) { close(fd); return -1; }
    if (set_nonblock(fd) < 0) { close(fd); return -1; }
    return fd;
}

int main(int argc, char *argv[]) {
    int port = -1;
    char *ing_path = NULL;
    char *log_path = NULL;
    int opt;
    while ((opt = getopt(argc, argv, "p:s:l:n:t:")) != -1) {
        switch (opt) {
            case 'p': port = atoi(optarg); break;
            case 's': ing_path = optarg; break;
            case 'l': log_path = optarg; break;
            case 'n': max_clients = atoi(optarg); break;
            case 't': timeout_secs = atoi(optarg); break;
            default: usage(argv[0]); return EXIT_FAILURE;
        }
    }
    if (port < 1024 || !ing_path || !log_path || max_clients < 1 || timeout_secs < 1) {
        usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (load_ingredients(ing_path) < 0) {
        fprintf(stderr, "Cannot read ingredients file: %s\n", ing_path);
        return EXIT_FAILURE;
    }
    log_file = fopen(log_path, "w");
    if (!log_file) {
        perror("fopen logfile");
        return EXIT_FAILURE;
    }
    clients = calloc((size_t)max_clients, sizeof(client_t));
    if (!clients) return EXIT_FAILURE;
    for (int i = 0; i < max_clients; ++i) clients[i].fd = -1;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    listen_fd = create_listener(port);
    if (listen_fd < 0) {
        perror("listen");
        cleanup_all();
        return EXIT_FAILURE;
    }

    log_event("SERVER_STARTED port=%d max_clients=%d timeout=%d ingredients=%d", port, max_clients, timeout_secs, ingredient_count);
    printf("Hogwarts is ready. Port: %d | Max Clients: %d | Timeout: %ds\n", port, max_clients, timeout_secs);
    fflush(stdout);

    while (!sigint_flag) {
        int rem = disconnect_timeouts();
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        int maxfd = listen_fd;
        FD_SET(listen_fd, &rfds);
        for (int i = 0; i < max_clients; ++i) {
            if (clients[i].fd >= 0) {
                FD_SET(clients[i].fd, &rfds);
                if (clients[i].out_len > 0) FD_SET(clients[i].fd, &wfds);
                if (clients[i].fd > maxfd) maxfd = clients[i].fd;
            }
        }
        struct timeval tv;
        tv.tv_sec = rem;
        tv.tv_usec = 0;
        int ready = select(maxfd + 1, &rfds, &wfds, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (FD_ISSET(listen_fd, &rfds)) accept_client();
        for (int i = 0; i < max_clients; ++i) {
            client_t *c = &clients[i];
            if (c->fd < 0) continue;
            if (FD_ISSET(c->fd, &rfds)) process_read(i);
            if (c->fd >= 0 && FD_ISSET(c->fd, &wfds)) flush_client_output(c);
        }
        for (int i = 0; i < max_clients; ++i) {
            client_t *c = &clients[i];
            if (c->fd >= 0 && c->out_len == 0 && c->close_after_write) disconnect_client(i, c->close_reason[0] ? c->close_reason : "hangup");
        }
    }

    log_event("SHUTDOWN signal=SIGINT");
    for (int i = 0; i < max_clients; ++i) {
        if (clients[i].fd >= 0) {
            queue_line(&clients[i], "SERVER SHUTDOWN");
            flush_client_output(&clients[i]);
        }
    }
    cleanup_all();
    return EXIT_SUCCESS;
}
