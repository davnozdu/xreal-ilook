/* net.c - HTTP/1.1 GET и POST (http и https) с потоковым чтением тела.
 * HTTPS — BearSSL, корни вшиты (trust_anchors.h), как в xreal-iptv.
 * ILOOK_PROXY=хост:порт в окружении — http-адреса через прокси (проверка очков без интернета). */
#include "net.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "bearssl.h"
#include "trust_anchors.h"

#ifndef BUILD_EPOCH
#define BUILD_EPOCH 1796140800LL
#endif

static long long ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

struct tls_sess {
    br_ssl_client_context sc;
    br_x509_minimal_context xc;
    br_sslio_context io;
    unsigned char iobuf[BR_SSL_BUFSIZE_BIDI];
};

static int wait_fd(int fd, short events, long long deadline) {
    struct pollfd p = { fd, events, 0 };
    for (;;) {
        long long left = deadline - ms_now();
        if (left <= 0) return 0;
        int rc = poll(&p, 1, (int)(left > 1000 ? 1000 : left));
        if (rc == 0 || (rc < 0 && errno == EINTR)) continue;
        return rc > 0;
    }
}

static int sock_read_raw(struct hstream *s, unsigned char *buf, int len) {
    if (s->tls) {
        struct tls_sess *t = s->ssl;
        int r = br_sslio_read(&t->io, buf, (size_t)len);
        return r;
    }
    while (wait_fd(s->fd, POLLIN, s->deadline)) {
        ssize_t n = recv(s->fd, buf, (size_t)len, 0);
        if (n > 0) return (int)n;
        if (n == 0) return 0;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    }
    return -1;
}

static int sock_write_all(struct hstream *s, const char *buf, int len) {
    int done = 0;
    while (done < len) {
        if (s->tls) {
            struct tls_sess *t = s->ssl;
            if (br_sslio_write_all(&t->io, buf + done, (size_t)(len - done)) < 0) return -1;
            if (br_sslio_flush(&t->io) < 0) return -1;
            return 0;
        }
        if (!wait_fd(s->fd, POLLOUT, s->deadline)) return -1;
        ssize_t n = send(s->fd, buf + done, (size_t)(len - done), 0);
        if (n > 0) { done += (int)n; continue; }
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        return -1;
    }
    return 0;
}

/* BearSSL io callbacks */
static int br_read_cb(void *ctx, unsigned char *buf, size_t len) {
    struct hstream *s = ctx;
    while (wait_fd(s->fd, POLLIN, s->deadline)) {
        ssize_t n = recv(s->fd, buf, len, 0);
        if (n > 0) return (int)n;
        if (n == 0) return -1;
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    }
    return -1;
}

static int br_write_cb(void *ctx, const unsigned char *buf, size_t len) {
    struct hstream *s = ctx;
    while (wait_fd(s->fd, POLLOUT, s->deadline)) {
        ssize_t n = send(s->fd, buf, len, 0);
        if (n > 0) return (int)n;
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        break;
    }
    return -1;
}

static int parse_url(const char *url, int *tls, char *host, size_t hcap, int *port,
                     char *path, size_t pcap) {
    *tls = 0;
    const char *p;
    if (!strncmp(url, "http://", 7)) { p = url + 7; }
    else if (!strncmp(url, "https://", 8)) { p = url + 8; *tls = 1; }
    else return -1;
    size_t hl = strcspn(p, ":/?#");
    if (hl == 0 || hl >= hcap) return -1;
    memcpy(host, p, hl);
    host[hl] = 0;
    p += hl;
    *port = *tls ? 443 : 80;
    if (*p == ':') {
        *port = atoi(p + 1);
        p = strpbrk(p, "/?#");
        if (!p) p = "/";
    }
    if (*p == '?' || *p == '#') {
        snprintf(path, pcap, "/%s", p);
    } else if (*p != '/') {
        snprintf(path, pcap, "/");
    } else {
        snprintf(path, pcap, "%s", p);
    }
    return 0;
}

/* Адреса последних серверов. DNS очков идёт через телефон: getaddrinfo ждёт ответа до 10 с,
 * сколько бы ни оставалось у запроса, и ждёт ответа и про IPv6, которого у порталов нет.
 * Поэтому: сначала только IPv4, а если DNS молчит - прошлый адрес. */
static pthread_mutex_t dns_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { char host[256]; struct sockaddr_storage a; socklen_t len; long long at; } dns[8];

static int resolve(const char *host, int port, struct sockaddr_storage *a, socklen_t *len) {
    int slot = -1, oldest = 0;
    pthread_mutex_lock(&dns_lock);
    for (int i = 0; i < 8; i++) {
        if (dns[i].len && !strcmp(dns[i].host, host)) slot = i;
        if (dns[i].at < dns[oldest].at) oldest = i;
    }
    int fresh = slot >= 0 && ms_now() - dns[slot].at < 300000;
    if (slot >= 0) { *a = dns[slot].a; *len = dns[slot].len; }
    pthread_mutex_unlock(&dns_lock);
    if (!fresh) {
        struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM }, *res = NULL;
        int rc = getaddrinfo(host, NULL, &hints, &res);
        if (rc != 0 && rc != EAI_AGAIN && slot < 0) {
            hints.ai_family = AF_INET6;
            rc = getaddrinfo(host, NULL, &hints, &res);
        }
        if (rc == 0 && res) {
            memcpy(a, res->ai_addr, res->ai_addrlen);
            *len = res->ai_addrlen;
            pthread_mutex_lock(&dns_lock);
            if (slot < 0 || strcmp(dns[slot].host, host)) slot = oldest;
            snprintf(dns[slot].host, sizeof dns[slot].host, "%s", host);
            dns[slot].a = *a;
            dns[slot].len = *len;
            dns[slot].at = ms_now();
            pthread_mutex_unlock(&dns_lock);
            freeaddrinfo(res);
        } else if (slot < 0) return -1;
    }
    if (a->ss_family == AF_INET6) ((struct sockaddr_in6 *)a)->sin6_port = htons((uint16_t)port);
    else ((struct sockaddr_in *)a)->sin_port = htons((uint16_t)port);
    return 0;
}

/* адрес не ответил: в следующий раз спросить DNS заново */
static void dns_doubt(const char *host) {
    pthread_mutex_lock(&dns_lock);
    for (int i = 0; i < 8; i++) if (!strcmp(dns[i].host, host)) dns[i].at = -300000;
    pthread_mutex_unlock(&dns_lock);
}

static int http_connect(const char *host, int port, long long deadline, const char **stage) {
    struct sockaddr_storage a;
    socklen_t alen = 0;
    *stage = "dns";
    if (resolve(host, port, &a, &alen) != 0) return -1;
    *stage = "connect";
    int fd = socket(a.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    fcntl(fd, F_SETFL, O_NONBLOCK);
    int ok = connect(fd, (struct sockaddr *)&a, alen) == 0;
    if (!ok && errno == EINPROGRESS && wait_fd(fd, POLLOUT, deadline)) {
        int err = 0;
        socklen_t len = sizeof err;
        ok = getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
    }
    if (!ok) {
        close(fd);
        dns_doubt(host);
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static int hdr_value(const char *head, const char *end, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    for (const char *line = strstr(head, "\r\n"); line && line < end; ) {
        line += 2;
        if (line >= end) break;
        if (!strncasecmp(line, name, n) && line[n] == ':') {
            const char *v = line + n + 1;
            while (*v == ' ' || *v == '\t') v++;
            size_t len = strcspn(v, "\r\n");
            if (len >= cap) len = cap - 1;
            memcpy(out, v, len);
            out[len] = 0;
            return 1;
        }
        line = strstr(line, "\r\n");
    }
    return 0;
}

static void stream_free(struct hstream *s) {
    if (s->fd >= 0) close(s->fd);
    free(s->ssl);
    free(s->x509);
    free(s->ioc);
    free(s->iobuf);
    s->ssl = s->x509 = s->ioc = s->iobuf = NULL;
    s->fd = -1;
}

void http_close(struct hstream *s) { stream_free(s); }

static int do_open(const char *url, const char *extra, const char *body, int timeout_ms, struct hstream *s,
                   struct hresp *r, int depth) {
    memset(s, 0, sizeof(*s));
    memset(r, 0, sizeof(*r));
    r->stage = "url";
    s->fd = -1;
    s->remaining = -1;
    r->length = -1;
    s->deadline = ms_now() + timeout_ms;

    char host[256], path[2048];
    int tls = 0, port = 0;
    if (parse_url(url, &tls, host, sizeof host, &port, path, sizeof path) != 0) return -1;
    snprintf(r->url, sizeof r->url, "%s", url);
    s->tls = tls;
    char via[128];
    int via_port = 0;
    const char *proxy = tls ? NULL : getenv("ILOOK_PROXY");
    if (proxy && sscanf(proxy, "%127[^:]:%d", via, &via_port) == 2)
        s->fd = http_connect(via, via_port, s->deadline, &r->stage);
    else
        s->fd = http_connect(host, port, s->deadline, &r->stage);
    if (s->fd < 0) return -1;

    if (tls) {
        struct tls_sess *t = calloc(1, sizeof(*t));
        if (!t) { stream_free(s); return -1; }
        s->ssl = t;
        br_ssl_client_init_full(&t->sc, &t->xc, TAs, TAs_NUM);
        long long now = (long long)time(NULL);
        if (now < BUILD_EPOCH) now = BUILD_EPOCH;
        uint32_t secs = (uint32_t)(now % 86400);
        uint32_t days = (uint32_t)(now / 86400 + 719528);
        br_x509_minimal_set_time(&t->xc, days, secs);
        br_ssl_engine_set_buffer(&t->sc.eng, t->iobuf, sizeof t->iobuf, 1);
        br_ssl_client_reset(&t->sc, host, 0);
        br_sslio_init(&t->io, &t->sc.eng, br_read_cb, s, br_write_cb, s);
    }

    r->stage = "send";
    char req[4096], where[300], more[80] = "";
    if (port == (tls ? 443 : 80)) snprintf(where, sizeof where, "%s", host);
    else snprintf(where, sizeof where, "%s:%d", host, port);
    if (body) snprintf(more, sizeof more, "Content-Type: application/json\r\nContent-Length: %zu\r\n", strlen(body));
    int n = snprintf(req, sizeof req,
                     "%s %s%s%s HTTP/1.1\r\nHost: %s\r\nUser-Agent: xreal-ilook/1.0\r\n"
                     "%sAccept-Encoding: identity\r\n%s%sConnection: close\r\n\r\n",
                     body ? "POST" : "GET", via_port ? "http://" : "", via_port ? where : "", path, where,
                     extra && strstr(extra, "Accept:") ? "" : "Accept: */*\r\n", more, extra ? extra : "");
    if (n <= 0 || n >= (int)sizeof req || sock_write_all(s, req, n) != 0 ||
        (body && sock_write_all(s, body, (int)strlen(body)) != 0)) { stream_free(s); return -1; }

    /* заголовки ответа */
    r->stage = "reply";
    char head[8192];
    int hn = 0;
    char *hend = NULL;
    while (hn < (int)sizeof head - 1) {
        int got = sock_read_raw(s, (unsigned char *)head + hn, (int)sizeof head - 1 - hn);
        if (got <= 0) { stream_free(s); return -1; }
        int start = hn > 3 ? hn - 3 : 0;
        hn += got;
        head[hn] = 0;
        hend = strstr(head + start, "\r\n\r\n");
        if (hend) break;
    }
    if (!hend) { stream_free(s); return -1; }
    int status = 0;
    if (sscanf(head, "HTTP/%*s %d", &status) != 1) { stream_free(s); return -1; }
    r->status = status;
    r->stage = "http";
    char v[600];
    if (hdr_value(head, hend, "Content-Length", v, sizeof v)) {
        char *end;
        errno = 0;
        r->length = strtoll(v, &end, 10);
        if (end == v || errno || r->length < 0) { stream_free(s); return -1; }
        s->remaining = r->length;
    }
    if (hdr_value(head, hend, "Transfer-Encoding", v, sizeof v) && !strncasecmp(v, "chunked", 7)) {
        r->chunked = 1;
        r->length = -1;
        s->chunked = 1;
        s->remaining = -1;
        s->chunk_left = 0;
    }
    if (hdr_value(head, hend, "Content-Type", v, sizeof v)) snprintf(r->ctype, sizeof r->ctype, "%s", v);
    if (hdr_value(head, hend, "Content-Range", v, sizeof v)) snprintf(r->content_range, sizeof r->content_range, "%s", v);
    if (hdr_value(head, hend, "Content-Encoding", v, sizeof v) && strstr(v, "gzip")) r->gzip = 1;
    int has_loc = hdr_value(head, hend, "Location", v, sizeof v);
    if (has_loc) snprintf(r->location, sizeof r->location, "%s", v);

    /* хвост после заголовков */
    int after = hn - (int)(hend + 4 - head);
    if (after > 0) {
        int copy = after > (int)sizeof s->stash ? (int)sizeof s->stash : after;
        memcpy(s->stash, hend + 4, (size_t)copy);
        s->stash_len = copy;
        s->stash_pos = 0;
        /* http_read counts these bytes when the caller consumes them. */
    }

    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        if (depth < 4 && has_loc) {
            char next[2048];
            url_resolve(url, r->location, next, sizeof next);
            http_close(s);
            return do_open(next, extra, body, timeout_ms, s, r, depth + 1);
        }
        stream_free(s);
        return -2;
    }
    if (status != 200 && status != 206) { stream_free(s); return -2; }
    r->stage = "ok";
    return 0;
}

int http_open(const char *url, const char *extra, int timeout_ms, struct hstream *s, struct hresp *r) {
    return do_open(url, extra, NULL, timeout_ms, s, r, 0);
}

int http_post(const char *url, const char *json, int timeout_ms, struct hstream *s, struct hresp *r) {
    return do_open(url, NULL, json, timeout_ms, s, r, 0);
}

static int read_exact(struct hstream *s, void *buf, int len) {
    char *p = buf;
    int got = 0;
    while (got < len) {
        if (s->stash_pos < s->stash_len) {
            int n = s->stash_len - s->stash_pos;
            if (n > len - got) n = len - got;
            memcpy(p + got, s->stash + s->stash_pos, (size_t)n);
            s->stash_pos += n;
            got += n;
            continue;
        }
        int n = sock_read_raw(s, (unsigned char *)p + got, len - got);
        if (n <= 0) return got > 0 ? got : n;
        got += n;
    }
    return got;
}

static int read_line(struct hstream *s, char *out, int cap) {
    int n = 0;
    for (;;) {
        char c;
        int r = read_exact(s, &c, 1);
        if (r <= 0) return -1;
        if (c == '\n') break;
        if (c != '\r' && n < cap - 1) out[n++] = c;
    }
    out[n] = 0;
    return n;
}

int http_read(struct hstream *s, void *buf, int len) {
    if (s->eof || len <= 0) return 0;
    if (!s->chunked) {
        int want = len;
        if (s->remaining >= 0) {
            if (s->remaining == 0) { s->eof = 1; return 0; }
            if (want > (long long)s->remaining) want = (int)s->remaining;
        }
        if (s->stash_pos < s->stash_len) {
            int n = s->stash_len - s->stash_pos;
            if (n > want) n = want;
            memcpy(buf, s->stash + s->stash_pos, (size_t)n);
            s->stash_pos += n;
            if (s->remaining >= 0) s->remaining -= n;
            return n;
        }
        int n = sock_read_raw(s, buf, want);
        if (n > 0 && s->remaining >= 0) s->remaining -= n;
        if (n == 0 && s->remaining > 0) return -1;
        if (n == 0) s->eof = 1;
        return n;
    }
    for (;;) {
        if (s->chunk_crlf) {
            char crlf[2];
            if (read_exact(s, crlf, 2) != 2 || memcmp(crlf, "\r\n", 2)) return -1;
            s->chunk_crlf = 0;
        }
        if (s->chunk_done) { s->eof = 1; return 0; }
        if (s->chunk_left > 0) {
            int want = len;
            if (want > (long long)s->chunk_left) want = (int)s->chunk_left;
            int n;
            if (s->stash_pos < s->stash_len) {
                n = s->stash_len - s->stash_pos;
                if (n > want) n = want;
                memcpy(buf, s->stash + s->stash_pos, (size_t)n);
                s->stash_pos += n;
            } else {
                n = sock_read_raw(s, buf, want);
            }
            if (n <= 0) return -1;
            s->chunk_left -= n;
            if (s->chunk_left == 0) s->chunk_crlf = 1;
            return n;
        }
        /* начало следующего куска */
        char line[64];
        if (read_line(s, line, sizeof line) < 0) return -1;
        char *end;
        errno = 0;
        long long size = strtoll(line, &end, 16);
        if (errno || end == line || size < 0 || (*end && *end != ';')) return -1;
        if (size == 0) {
            s->chunk_done = 1;
            s->eof = 1;
            return 0;
        }
        s->chunk_left = (long long)size;
    }
}

char *http_body(struct hstream *s, size_t cap, size_t *len) {
    size_t used = 0, size = 32768;
    char *buf = malloc(size);
    while (buf) {
        if (used + 1 == size) {
            char *next = size < cap ? realloc(buf, size * 2) : NULL;
            if (!next) break;
            buf = next;
            size *= 2;
        }
        int n = http_read(s, buf + used, (int)(size - used - 1));
        if (n < 0) break;
        if (n == 0) {
            buf[used] = 0;
            if (len) *len = used;
            return buf;
        }
        used += (size_t)n;
    }
    free(buf);
    return NULL;
}

void url_resolve(const char *base, const char *ref, char *out, size_t cap) {
    if (!ref || !*ref) { snprintf(out, cap, "%s", base); return; }
    if (!strncmp(ref, "http://", 7) || !strncmp(ref, "https://", 8)) {
        snprintf(out, cap, "%s", ref);
        return;
    }
    /* схема + host из base */
    const char *p = strstr(base, "://");
    if (!p) { snprintf(out, cap, "%s", ref); return; }
    const char *host_start = p + 3;
    const char *slash = strchr(host_start, '/');
    size_t origin = slash ? (size_t)(slash - base) : strlen(base);
    if (ref[0] == '/') {
        snprintf(out, cap, "%.*s%s", (int)origin, base, ref);
        return;
    }
    /* относительный путь: каталог base */
    const char *q = strchr(host_start, '?');
    size_t end = strlen(base);
    if (q) end = (size_t)(q - base);
    size_t dir = end;
    while (dir > origin && base[dir - 1] != '/') dir--;
    snprintf(out, cap, "%.*s%s", (int)dir, base, ref);
}
