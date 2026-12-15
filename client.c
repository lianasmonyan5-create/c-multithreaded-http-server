#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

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

static size_t extract_body_size(const char *start, const char *end) {
    size_t hlen = (size_t)(end - start);
    char *copy = malloc(hlen + 1);
    if (!copy) return 0;
    memcpy(copy, start, hlen);
    copy[hlen] = '\0';

    size_t size = 0;
    char *line = strtok(copy, "\r\n");
    while (line) {
        char *colon = strchr(line, ':');
        if (colon) {
            *colon = '\0';
            if (strcasecmp(trim_ws(line), "Body-Size") == 0) {
                size = (size_t)strtoull(trim_ws(colon + 1), NULL, 10);
            }
        }
        line = strtok(NULL, "\r\n");
    }
    free(copy);
    return size;
}

int main(int argc, char **argv) {
    if (argc < 5) {
        fprintf(stderr, "Usage: %s <host> <port> <METHOD> <path> [body]\n", argv[0]);
        return 1;
    }

    const char *host = argv[1];
    int port = atoi(argv[2]);
    const char *method = argv[3];
    const char *path = argv[4];
    const char *body = (argc > 5) ? argv[5] : "";
    size_t body_len = strlen(body);

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return 1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
        fprintf(stderr, "Invalid IPv4 address: %s\n", host);
        close(fd);
        return 1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return 1;
    }

    char req_hdr[512];
    int hlen = snprintf(req_hdr, sizeof(req_hdr),
                        "%s %s MHTTP/1.0\r\n"
                        "Body-Size: %zu\r\n"
                        "\r\n",
                        method, path, body_len);

    send_all(fd, req_hdr, (size_t)hlen);
    if (body_len > 0) {
        send_all(fd, body, body_len);
    }

    size_t cap = 4096, used = 0;
    char *resp = malloc(cap);
    if (!resp) {
        close(fd);
        return 1;
    }

    size_t sep_len = 0;
    const char *hdr_end = NULL;
    while (!hdr_end) {
        if (used + 1024 > cap) {
            cap *= 2;
            char *next = realloc(resp, cap);
            if (!next) {
                free(resp);
                close(fd);
                return 1;
            }
            resp = next;
        }
        ssize_t n = recv(fd, resp + used, cap - used - 1, 0);
        if (n <= 0) break;
        used += (size_t)n;
        resp[used] = '\0';
        hdr_end = find_header_end(resp, used, &sep_len);
    }

    if (hdr_end) {
        size_t r_body_size = extract_body_size(resp, hdr_end);
        size_t body_start = (size_t)(hdr_end - resp) + sep_len;
        size_t total_len = body_start + r_body_size;

        if (total_len + 1 > cap) {
            char *next = realloc(resp, total_len + 1);
            if (next) {
                resp = next;
                cap = total_len + 1;
            }
        }
        while (used < total_len && used + 1 < cap) {
            ssize_t n = recv(fd, resp + used, total_len - used, 0);
            if (n <= 0) break;
            used += (size_t)n;
        }
        resp[used < cap ? used : cap - 1] = '\0';

        printf("--- Headers ---\n%.*s\n",
               (int)(hdr_end - resp), resp);
        printf("--- Body (%zu bytes) ---\n%.*s\n",
               r_body_size, (int)r_body_size, resp + body_start);
    } else {
        printf("Raw response:\n%s\n", resp);
    }

    free(resp);
    close(fd);
    return 0;
}
