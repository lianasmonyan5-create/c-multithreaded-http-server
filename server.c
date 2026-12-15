#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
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

#define DEFAULT_PORT 8080
#define BACKLOG 64
#define MAX_HEADER_BYTES 8192
#define MAX_BODY_BYTES (1024 * 1024)
#define DOC_ROOT "./public"

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;

static void log_msg(const char *tag, const char *msg) {
    pthread_mutex_lock(&log_mutex);
    time_t now = time(NULL);
    fprintf(stderr, "[%ld] [%s] %s\n", (long)now, tag, msg);
    pthread_mutex_unlock(&log_mutex);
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
    if (!is_safe_relative_path(path)) {
        send_response(fd, 403, "Forbidden", "Invalid path\n", 13);
        return;
    }

    char info[512];
    snprintf(info, sizeof(info), "POST on %s (%zu bytes): %.*s",
             path, body_len, (int)(body_len > 120 ? 120 : body_len),
             body ? body : "");
    log_msg("POST", info);

    char msg[128];
    int m = snprintf(msg, sizeof(msg), "Received %zu bytes on %s", body_len, path);
    if (m < 0) m = 0;
    send_response(fd, 200, "OK", msg, (size_t)m);
}

static void *client_thread(void *arg) {
    pthread_detach(pthread_self());
    int fd = *(int *)arg;
    free(arg);

    size_t cap = 4096, used = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }

    size_t sep_len = 0;
    const char *hdr_end = NULL;

    while (!hdr_end) {
        if (used + 1024 > cap) {
            if (cap * 2 > MAX_HEADER_BYTES + 1024) {
                send_response(fd, 400, "Bad Request", "Header too large\n", 17);
                free(buf);
                close(fd);
                return NULL;
            }
            cap *= 2;
            char *next = realloc(buf, cap);
            if (!next) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = next;
        }

        ssize_t n = recv(fd, buf + used, cap - used - 1, 0);
        if (n <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        used += (size_t)n;
        buf[used] = '\0';
        hdr_end = find_header_end(buf, used, &sep_len);
    }

    size_t header_block_len = (size_t)(hdr_end - buf);
    size_t body_size = parse_body_size(buf, hdr_end);
    size_t body_offset = header_block_len + sep_len;
    size_t total_needed = body_offset + body_size;

    if (total_needed > cap) {
        char *next = realloc(buf, total_needed + 1);
        if (!next) {
            send_response(fd, 500, "Internal Server Error", "Out of memory\n", 14);
            free(buf);
            close(fd);
            return NULL;
        }
        buf = next;
        cap = total_needed + 1;
    }

    while (used < total_needed) {
        ssize_t n = recv(fd, buf + used, total_needed - used, 0);
        if (n <= 0) {
            free(buf);
            close(fd);
            return NULL;
        }
        used += (size_t)n;
    }
    buf[total_needed] = '\0';

    char *first_line = malloc(header_block_len + 1);
    if (!first_line) {
        free(buf);
        close(fd);
        return NULL;
    }
    memcpy(first_line, buf, header_block_len);
    first_line[header_block_len] = '\0';

    char *eol = strpbrk(first_line, "\r\n");
    if (eol) *eol = '\0';

    char method[32] = {0}, path[256] = {0}, version[32] = {0};
    if (sscanf(first_line, "%31s %255s %31s", method, path, version) != 3 ||
        strcmp(version, "MHTTP/1.0") != 0) {
        send_response(fd, 400, "Bad Request", "Malformed MHTTP/1.0 request\n", 28);
        free(first_line);
        free(buf);
        close(fd);
        return NULL;
    }
    free(first_line);

    const char *body_ptr = buf + body_offset;
    if (strcmp(method, "GET") == 0) {
        handle_get(fd, path);
    } else if (strcmp(method, "POST") == 0) {
        handle_post(fd, path, body_ptr, body_size);
    } else if (strcmp(method, "ECHO") == 0) {
        send_response(fd, 200, "OK", body_ptr, body_size);
    } else {
        send_response(fd, 405, "Method Not Allowed", "Unsupported method\n", 19);
    }

    free(buf);
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    int port = (argc > 1) ? atoi(argv[1]) : DEFAULT_PORT;
    signal(SIGPIPE, SIG_IGN);

    mkdir(DOC_ROOT, 0755);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        perror("socket");
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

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

    char start_msg[128];
    snprintf(start_msg, sizeof(start_msg),
             "MHTTP/1.0 server listening on port %d (root: %s)", port, DOC_ROOT);
    log_msg("SERVER", start_msg);

    while (1) {
        int *client_fd = malloc(sizeof(int));
        if (!client_fd) continue;

        *client_fd = accept(server_fd, NULL, NULL);
        if (*client_fd < 0) {
            free(client_fd);
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }

        pthread_t tid;
        if (pthread_create(&tid, NULL, client_thread, client_fd) != 0) {
            perror("pthread_create");
            close(*client_fd);
            free(client_fd);
        }
    }

    close(server_fd);
    return 0;
}
