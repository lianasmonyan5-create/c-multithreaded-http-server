#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_PORT 18080
#define BACKLOG 64
#define MAX_CLIENTS 256
#define MAX_HEADER_BYTES 8192
#define MAX_BODY_BYTES (1024 * 1024)
#define DOC_ROOT "./public"

static volatile sig_atomic_t running = 1;
static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

typedef struct {
    int fd;
    char *buf;
    size_t cap;
    size_t used;
    size_t sep_len;
    const char *hdr_end;
    size_t body_size;
    size_t body_offset;
    size_t total_needed;
    int headers_done;
} conn_ctx_t;

static void handle_sigint(int sig) {
    (void)sig;
    running = 0;
}

static void log_msg(const char *tag, const char *msg) {
    pthread_mutex_lock(&log_mutex);
    time_t now = time(NULL);
    fprintf(stderr, "[%ld] [%s] %s\n", (long)now, tag, msg);
    fflush(stderr);
    pthread_mutex_unlock(&log_mutex);
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void set_blocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
    }
}

static ssize_t send_all(int fd, const char *buf, size_t len) {
    size_t total = 0;
    while (total < len) {
        ssize_t n = send(fd, buf + total, len - total, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        total += (size_t)n;
    }
    return (ssize_t)total;
}

static void send_response(int fd, int code, const char *reason,
                          const char *body, size_t body_len) {
    char header[512];
    long ts = (long)time(NULL);
    int hlen = snprintf(header, sizeof(header),
                        "MHTTP/1.0 %d %s\r\n"
                        "Body-Size: %zu\r\n"
                        "Server-Time: %ld\r\n"
                        "\r\n",
                        code, reason, body_len, ts);
    if (hlen < 0 || (size_t)hlen >= sizeof(header)) return;

    send_all(fd, header, (size_t)hlen);
    if (body && body_len > 0) {
        send_all(fd, body, body_len);
    }
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
    return s;
}

static const char *find_header_end(const char *buf, size_t len, size_t *sep_len) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            *sep_len = 4;
            return buf + i;
        }
    }
    for (size_t i = 0; i + 1 < len; i++) {
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            *sep_len = 2;
            return buf + i;
        }
    }
    return NULL;
}

static size_t parse_body_size(const char *headers_start, const char *headers_end) {
    size_t hlen = (size_t)(headers_end - headers_start);
    char *copy = malloc(hlen + 1);
    if (!copy) return 0;
    memcpy(copy, headers_start, hlen);
    copy[hlen] = '\0';

    size_t body_size = 0;
    char *line = strtok(copy, "\r\n");
    while (line) {
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            char *key = trim_ws(line);
            char *val = trim_ws(colon + 1);
            if (strcasecmp(key, "Body-Size") == 0) {
                char *endptr = NULL;
                errno = 0;
                unsigned long long parsed = strtoull(val, &endptr, 10);
                if (errno == 0 && endptr != val && *endptr == '\0' &&
                    parsed <= MAX_BODY_BYTES) {
                    body_size = (size_t)parsed;
                }
            }
        }
        line = strtok(NULL, "\r\n");
    }

    free(copy);
    return body_size;
}

static int is_safe_relative_path(const char *path) {
    if (!path || path[0] != '/') return 0;
    if (strstr(path, "..") != NULL) return 0;
    if (strchr(path, '\\') != NULL) return 0;
    return 1;
}

static void handle_get(int fd, const char *path) {
    if (!is_safe_relative_path(path)) {
        send_response(fd, 403, "Forbidden", "Invalid path\n", 13);
        return;
    }

    const char *rel = strcmp(path, "/") == 0 ? "/index.txt" : path;
    char full_path[512];
    int n = snprintf(full_path, sizeof(full_path), "%s%s", DOC_ROOT, rel);
    if (n < 0 || (size_t)n >= sizeof(full_path)) {
        send_response(fd, 400, "Bad Request", "Path too long\n", 14);
        return;
    }

    struct stat st;
    if (stat(full_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        send_response(fd, 404, "Not Found", "File not found\n", 15);
        return;
    }

    FILE *fp = fopen(full_path, "rb");
    if (!fp) {
        send_response(fd, 500, "Internal Server Error", "Cannot open file\n", 17);
        return;
    }

    size_t fsize = (size_t)st.st_size;
    char *content = malloc(fsize ? fsize : 1);
    if (!content) {
        fclose(fp);
        send_response(fd, 500, "Internal Server Error", "Out of memory\n", 14);
        return;
    }

    size_t read_bytes = fsize > 0 ? fread(content, 1, fsize, fp) : 0;
    fclose(fp);

    send_response(fd, 200, "OK", content, read_bytes);
    free(content);
}

static void handle_post(int fd, const char *path, const char *body, size_t body_len) {
    (void)body;
    if (!is_safe_relative_path(path)) {
        send_response(fd, 403, "Forbidden", "Invalid path\n", 13);
        return;
    }

    char info[256];
    snprintf(info, sizeof(info), "POST on %s (%zu bytes)", path, body_len);
    log_msg("POST", info);

    char msg[128];
    int m = snprintf(msg, sizeof(msg), "Received %zu bytes on %s", body_len, path);
    if (m < 0) m = 0;
    send_response(fd, 200, "OK", msg, (size_t)m);
}

static void free_conn(conn_ctx_t *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c->buf);
    free(c);
}

static conn_ctx_t *create_conn(int fd) {
    conn_ctx_t *c = calloc(1, sizeof(conn_ctx_t));
    if (!c) return NULL;
    c->fd = fd;
    c->cap = 4096;
    c->buf = malloc(c->cap);
    if (!c->buf) {
        free(c);
        return NULL;
    }
    return c;
}

static void *worker_thread(void *arg) {
    pthread_detach(pthread_self());
    conn_ctx_t *c = (conn_ctx_t *)arg;
    set_blocking(c->fd);

    size_t header_block_len = (size_t)(c->hdr_end - c->buf);
    char *first_line = malloc(header_block_len + 1);
    if (!first_line) {
        free_conn(c);
        return NULL;
    }
    memcpy(first_line, c->buf, header_block_len);
    first_line[header_block_len] = '\0';

    char *eol = strpbrk(first_line, "\r\n");
    if (eol) *eol = '\0';

    char method[32] = {0}, path[256] = {0}, version[32] = {0};
    if (sscanf(first_line, "%31s %255s %31s", method, path, version) != 3 ||
        strcmp(version, "MHTTP/1.0") != 0) {
        send_response(c->fd, 400, "Bad Request", "Malformed MHTTP/1.0 request\n", 28);
        free(first_line);
        free_conn(c);
        return NULL;
    }
    free(first_line);

    const char *body_ptr = c->buf + c->body_offset;
    if (strcmp(method, "GET") == 0) {
        handle_get(c->fd, path);
    } else if (strcmp(method, "POST") == 0) {
        handle_post(c->fd, path, body_ptr, c->body_size);
    } else if (strcmp(method, "ECHO") == 0) {
        send_response(c->fd, 200, "OK", body_ptr, c->body_size);
    } else {
        send_response(c->fd, 405, "Method Not Allowed", "Unsupported method\n", 19);
    }

    free_conn(c);
    return NULL;
}

static int read_conn_step(conn_ctx_t *c) {
    while (1) {
        size_t target = c->headers_done ? c->total_needed : (c->cap - 1);
        if (c->headers_done && c->used >= c->total_needed) {
            return 1;
        }

        if (!c->headers_done && c->used + 1024 > c->cap) {
            if (c->cap * 2 > MAX_HEADER_BYTES + 1024) {
                send_response(c->fd, 400, "Bad Request", "Header too large\n", 17);
                return -1;
            }
            size_t new_cap = c->cap * 2;
            char *next = realloc(c->buf, new_cap);
            if (!next) return -1;
            c->buf = next;
            c->cap = new_cap;
        }

        if (c->headers_done && c->total_needed + 1 > c->cap) {
            size_t new_cap = c->total_needed + 1;
            char *next = realloc(c->buf, new_cap);
            if (!next) return -1;
            c->buf = next;
            c->cap = new_cap;
        }

        size_t to_read = c->headers_done ? (c->total_needed - c->used) : (target - c->used);
        if (to_read == 0) return 0;

        ssize_t n = recv(c->fd, c->buf + c->used, to_read, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;
            return -1;
        }
        if (n == 0) {
            return -1;
        }

        c->used += (size_t)n;
        c->buf[c->used] = '\0';

        if (!c->headers_done) {
            c->hdr_end = find_header_end(c->buf, c->used, &c->sep_len);
            if (c->hdr_end) {
                c->headers_done = 1;
                c->body_size = parse_body_size(c->buf, c->hdr_end);
                c->body_offset = (size_t)(c->hdr_end - c->buf) + c->sep_len;
                c->total_needed = c->body_offset + c->body_size;
                if (c->used >= c->total_needed) {
                    return 1;
                }
            }
        } else if (c->used >= c->total_needed) {
            return 1;
        }
    }
}

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sigint;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    mkdir(DOC_ROOT, 0755);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (set_nonblocking(server_fd) < 0) {
        perror("fcntl nonblocking");
        close(server_fd);
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(server_fd);
        return 1;
    }

    if (listen(server_fd, BACKLOG) < 0) {
        perror("listen");
        close(server_fd);
        return 1;
    }

    conn_ctx_t *conns[MAX_CLIENTS] = {0};

    char start_msg[128];
    snprintf(start_msg, sizeof(start_msg),
             "MHTTP/1.0 poll() server listening on port %d (root: %s)", port, DOC_ROOT);
    log_msg("SERVER", start_msg);

    while (running) {
        struct pollfd pfds[MAX_CLIENTS + 1];
        int nfds = 0;

        pfds[nfds].fd = server_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        nfds++;

        for (int i = 0; i < MAX_CLIENTS; i++) {
            if (conns[i] != NULL) {
                pfds[nfds].fd = conns[i]->fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }

        int ready = poll(pfds, (nfds_t)nfds, 250);
        if (ready < 0) {
            if (errno == EINTR) break;
            perror("poll");
            break;
        }
        if (ready == 0) continue;

        if (pfds[0].revents & POLLIN) {
            while (running) {
                int cfd = accept(server_fd, NULL, NULL);
                if (cfd < 0) {
                    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
                    perror("accept");
                    break;
                }
                if (set_nonblocking(cfd) < 0) {
                    close(cfd);
                    continue;
                }
                int slot = -1;
                for (int i = 0; i < MAX_CLIENTS; i++) {
                    if (conns[i] == NULL) {
                        slot = i;
                        break;
                    }
                }
                if (slot < 0) {
                    close(cfd);
                    continue;
                }
                conn_ctx_t *c = create_conn(cfd);
                if (!c) {
                    close(cfd);
                    continue;
                }
                conns[slot] = c;
            }
        }

        int p_idx = 1;
        for (int i = 0; i < MAX_CLIENTS && running; i++) {
            if (conns[i] == NULL) continue;
            short rev = pfds[p_idx++].revents;
            if (rev == 0) continue;

            if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
                free_conn(conns[i]);
                conns[i] = NULL;
                continue;
            }

            if (rev & POLLIN) {
                int status = read_conn_step(conns[i]);
                if (status < 0) {
                    free_conn(conns[i]);
                    conns[i] = NULL;
                } else if (status == 1) {
                    conn_ctx_t *ready_conn = conns[i];
                    conns[i] = NULL;

                    pthread_t tid;
                    if (pthread_create(&tid, NULL, worker_thread, ready_conn) != 0) {
                        perror("pthread_create");
                        free_conn(ready_conn);
                    }
                }
            }
        }
    }

    log_msg("SERVER", "SIGINT/SIGTERM received, shutting down gracefully...");
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (conns[i] != NULL) {
            free_conn(conns[i]);
            conns[i] = NULL;
        }
    }
    close(server_fd);
    log_msg("SERVER", "Server stopped cleanly.");
    return 0;
}
