#define _GNU_SOURCE
#include "stream.h"
#include "net.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { EMPTY, LOADING, READY, FAILED };
enum { AHEAD = 4, CHUNK = 65536, SEG_MAX = 96 << 20, STALL_MS = 40000, MAX_SEGMENTS = 20000 };

struct seg {
    char *url;
    unsigned char *data;
    long long total;            /* -1 until the server said */
    int len, cap, readers, state;
};

struct film {
    int id, refs;
    char *index;                /* the playlist the player gets */
    struct seg *seg;
    int n, want;                /* want: asked for last */
    long long rest_until;       /* reading ahead failed: leave the server alone for a while */
    char *aux[8];               /* keys and init sections */
    int aux_n;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t moved;
static struct film *cur;
static long long budget = 40LL << 20;
static int last_id;

/* ------------------------------------------------------------------ memory */

static void film_free(struct film *f) {
    for (int i = 0; i < f->n; i++) { free(f->seg[i].url); free(f->seg[i].data); }
    for (int i = 0; i < f->aux_n; i++) free(f->aux[i]);
    free(f->seg);
    free(f->index);
    free(f);
}

static void film_put(struct film *f) {
    if (--f->refs == 0) film_free(f);
}

static void seg_drop(struct seg *s) {
    free(s->data);
    s->data = NULL;
    s->len = s->cap = 0;
    s->total = -1;
    s->state = EMPTY;
}

static int in_window(const struct film *f, int i) { return i >= f->want - 1 && i <= f->want + AHEAD; }

/* ---------------------------------------------------------------- fetching */

/* What to load now: a segment somebody waits for, else the next one ahead. */
static int pick(struct film *f) {
    long long held = 0, biggest = 0;
    int waited = -1;
    for (int i = 0; i < f->n; i++) {
        struct seg *s = &f->seg[i];
        if (s->readers && s->state == EMPTY && waited < 0) waited = i;
        if (s->data && !s->readers && !in_window(f, i)) seg_drop(s);
        held += s->cap;
        if (s->cap > biggest) biggest = s->cap;
    }
    if (waited >= 0) return waited;
    if (f->want < 0 || ms_now() < f->rest_until || held + biggest > budget) return -1;
    for (int i = f->want; i <= f->want + AHEAD && i < f->n; i++)
        if (f->seg[i].state == EMPTY) return i;
    return -1;
}

static int others_wait(const struct film *f, int mine) {
    for (int i = 0; i < f->n; i++)
        if (i != mine && f->seg[i].readers && f->seg[i].state == EMPTY) return 1;
    return 0;
}

/* under the lock: nobody needs this segment any more */
static int unwanted(const struct film *f, int i) {
    return f != cur || (!f->seg[i].readers && (others_wait(f, i) || !in_window(f, i)));
}

static int append(struct seg *s, const unsigned char *buf, int n) {
    if (s->len + n > s->cap) {
        long long cap = s->total > 0 ? s->total : s->cap ? s->cap * 2LL : 2 << 20;
        while (cap < s->len + n) cap *= 2;
        unsigned char *next = cap <= SEG_MAX ? realloc(s->data, (size_t)cap) : NULL;
        if (!next) return -1;
        s->data = next;
        s->cap = (int)cap;
    }
    memcpy(s->data + s->len, buf, (size_t)n);
    s->len += n;
    return 0;
}

/* Under the lock. For complaints about a stuttering film: how fast the network was, how much
 * of the film was ready in advance. */
static void log_loaded(const struct film *f, int i, long long answer, long long took, int tries) {
    int ready = 0;
    while (f->want + 1 + ready < f->n && f->seg[f->want + 1 + ready].state == READY) ready++;
    if (i == f->want + 1 + ready) ready++;      /* this one is marked a moment later */
    logf_("segment %d: %d KB in %lld ms, answer after %lld ms, tries %d, player at %d, %d ready ahead",
          i, f->seg[i].len >> 10, took, answer, tries, f->want, ready);
}

static void fetch(struct film *f, int i, unsigned char *buf) {
    struct seg *s = &f->seg[i];
    long long progress = ms_now();
    long long begun = progress, first = 0;
    int failures = 0, refused = 0, tries = 0;
    for (;;) {
        struct hstream h;
        struct hresp r;
        char range[64] = "";
        int skip = 0, state = LOADING;
        if (s->len) snprintf(range, sizeof range, "Range: bytes=%d-\r\n", s->len);   /* only this thread changes len */
        int rc = http_open(s->url, range, 12000, &h, &r);
        tries++;
        if (rc == 0) {
            if (!first) first = ms_now();
            if (s->len && r.status == 200) skip = s->len;      /* from the start again */
            pthread_mutex_lock(&lock);
            if (r.length >= 0) s->total = r.status == 206 ? s->len + r.length : r.length;
            pthread_mutex_unlock(&lock);
            while (state == LOADING) {
                h.deadline = ms_now() + 12000;
                int n = http_read(&h, buf, CHUNK);
                if (n < 0) break;
                pthread_mutex_lock(&lock);
                if (unwanted(f, i)) state = EMPTY;
                else if (n == 0) {
                    if (s->total >= 0 && s->len != s->total) n = -1;
                    else state = READY;
                } else {
                    int off = skip < n ? skip : n;
                    skip -= off;
                    if (n > off) {
                        progress = ms_now();
                        failures = 0;
                        if (append(s, buf + off, n - off) != 0) state = FAILED;
                    }
                }
                pthread_cond_broadcast(&moved);
                pthread_mutex_unlock(&lock);
                if (n < 0) break;
            }
            http_close(&h);
        } else if (rc == -2 && r.status >= 400 && r.status < 500) refused++;
        pthread_mutex_lock(&lock);
        if (state == LOADING) {
            failures++;
            int waits = s->readers > 0;
            if (refused >= 2 || (waits ? ms_now() - progress > STALL_MS : failures >= 3)) state = FAILED;
            else if (!unwanted(f, i)) cond_wait_ms(&moved, &lock, failures > 3 ? 2000 : 300 * failures);
            if (state == LOADING && unwanted(f, i)) state = EMPTY;
        }
        if (state != LOADING) {
            if (state == READY) log_loaded(f, i, first - begun, ms_now() - begun, tries);
            if (state == FAILED) {
                logf_("segment %d: gave up (http %d)", i, rc == -2 ? r.status : 0);
                if (!s->readers) { state = EMPTY; f->rest_until = ms_now() + 5000; }
            }
            if (state == EMPTY) seg_drop(s);
            s->state = state;
            pthread_cond_broadcast(&moved);
            pthread_mutex_unlock(&lock);
            return;
        }
        pthread_mutex_unlock(&lock);
    }
}

static void *fetcher(void *arg) {
    unsigned char *buf = malloc(CHUNK);
    (void)arg;
    if (!buf) return NULL;
    pthread_mutex_lock(&lock);
    for (;;) {
        struct film *f = cur;
        int i = f ? pick(f) : -1;
        if (i < 0) { cond_wait_ms(&moved, &lock, 1000); continue; }
        f->refs++;
        f->seg[i].state = LOADING;
        pthread_mutex_unlock(&lock);
        fetch(f, i, buf);
        pthread_mutex_lock(&lock);
        film_put(f);
    }
}

/* --------------------------------------------------------------- playlists */

static char *get_text(const char *url, char *final, size_t cap, int *status) {
    struct hstream h;
    struct hresp r;
    *status = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int rc = http_open(url, NULL, 10000, &h, &r);
        if (rc == -2) { *status = r.status; return NULL; }
        if (rc != 0) continue;
        char *text = http_body(&h, 4 << 20, NULL);
        http_close(&h);
        if (text) { snprintf(final, cap, "%s", r.url); return text; }
    }
    return NULL;
}

/* the next line, trimmed; the text is cut up on the way */
static char *next_line(char **p) {
    char *line = *p;
    if (!line || !*line) return NULL;
    char *end = line + strcspn(line, "\r\n");
    *p = *end ? end + 1 : end;
    *end = 0;
    while (*line == ' ' || *line == '\t') line++;
    return line;
}

/* H.264 8-bit and HEVC Main up to 1080p: anything else the decoder hangs on or refuses */
static int playable(const char *tag, int w, int h) {
    if (w > 1920 || h > 1088) return 0;
    const char *c = strstr(tag, "CODECS=\"");
    if (!c) return 1;
    char list[160];
    snprintf(list, sizeof list, "%.*s", (int)strcspn(c + 8, "\""), c + 8);
    if (strstr(list, "avc1.6e") || strstr(list, "avc1.6E")) return 0;     /* High 10 */
    return strstr(list, "avc1") || strstr(list, "avc3") || strstr(list, "hvc1.1.") || strstr(list, "hev1.1.");
}

/* 0 = url holds the chosen variant */
static int choose(char *master, const char *base, int max_lines, char *url, size_t cap, int *lines, int *seen) {
    char tag[1024] = "", *p = master, *line;
    int best = 0, lowest = 1 << 20;
    char low[2048] = "";
    url[0] = 0;
    *seen = 0;
    while ((line = next_line(&p))) {
        if (!strncmp(line, "#EXT-X-STREAM-INF", 17)) { snprintf(tag, sizeof tag, "%s", line); continue; }
        if (!*line || *line == '#' || !tag[0]) continue;
        int w = 0, h = 0;
        const char *size = strstr(tag, "RESOLUTION=");
        if (size) sscanf(size + 11, "%dx%d", &w, &h);
        ++*seen;
        /* wide films are cut in height (1920x804), so the width counts as well */
        int l = (w * 9 + 8) / 16 > h ? (w * 9 + 8) / 16 : h;
        if (playable(tag, w, h)) {
            if (l <= max_lines && l >= best) { best = l; url_resolve(base, line, url, cap); }
            if (l < lowest) { lowest = l; url_resolve(base, line, low, sizeof low); }
        }
        tag[0] = 0;
    }
    if (!url[0]) snprintf(url, cap, "%s", low);
    *lines = best ? best : lowest;
    return url[0] ? 0 : -1;
}

/* Our own playlist: the same tags, segments by number. */
static struct film *film_make(char *text, const char *base) {
    size_t room = strlen(text) + 4096, used = 0;
    int whole = !strstr(text, "#EXT-X-BYTERANGE");      /* else the player is left to fetch by itself */
    for (const char *q = text; (q = strstr(q, "#EXTINF")); q++) room += whole ? 16 : 2048;
    struct film *f = calloc(1, sizeof *f);
    char *out = malloc(room), *line, *p = text;
    if (!f || !out) { free(f); free(out); return NULL; }
    f->index = out;
    f->refs = 1;
    f->want = -1;
    int cap = 0, ok = 1;
    while (ok && (line = next_line(&p))) {
        char full[2048], *uri;
        if (!*line) continue;
        if (*line == '#') {
            if ((!strncmp(line, "#EXT-X-KEY", 10) || !strncmp(line, "#EXT-X-MAP", 10)) &&
                (uri = strstr(line, "URI=\"")) && f->aux_n < 8 && strchr(uri + 5, '"')) {
                char *end = strchr(uri + 5, '"');
                *end = 0;
                url_resolve(base, uri + 5, full, sizeof full);
                f->aux[f->aux_n] = strdup(full);
                used += (size_t)snprintf(out + used, room - used, "%.*sk%d\"%s\n", (int)(uri + 5 - line), line, f->aux_n++, end + 1);
            } else used += (size_t)snprintf(out + used, room - used, "%s\n", line);
        } else {
            url_resolve(base, line, full, sizeof full);
            if (!whole) used += (size_t)snprintf(out + used, room - used, "%s\n", full);
            else {
                if (f->n == cap) {
                    struct seg *next = realloc(f->seg, (size_t)(cap = cap ? cap * 2 : 512) * sizeof *next);
                    if (!next || f->n >= MAX_SEGMENTS) { if (next) f->seg = next; ok = 0; break; }
                    f->seg = next;
                }
                memset(&f->seg[f->n], 0, sizeof *f->seg);
                f->seg[f->n].total = -1;
                f->seg[f->n].url = strdup(full);
                used += (size_t)snprintf(out + used, room - used, "%d.ts\n", f->n++);
            }
        }
        if (used >= room) ok = 0;
    }
    if (!ok || (whole && !f->n)) { film_free(f); return NULL; }
    return f;
}

int stream_open(const char *master, int max_lines, int *id, char *err, size_t cap) {
    char base[2048], url[2048];
    int status, lines = 0, seen = 0;
    stream_close();
    char *text = get_text(master, base, sizeof base, &status);
    if (text && strstr(text, "#EXT-X-STREAM-INF")) {
        int rc = choose(text, base, max_lines, url, sizeof url, &lines, &seen);
        free(text);
        if (rc != 0) {
            snprintf(err, cap, "Есть только 4K или HDR. Очки показывают видео до 1080p без HDR,\nпоищите этот фильм в обычном качестве.");
            return -1;
        }
        text = get_text(url, base, sizeof base, &status);
    }
    if (!text) {
        if (status) snprintf(err, cap, "Сервер видео ответил отказом (%d).\nПопробуйте позже.", status);
        else snprintf(err, cap, "Сервер видео не отвечает.\nПроверьте интернет.");
        return -1;
    }
    struct film *f = strncmp(text, "#EXTM3U", 7) ? NULL : film_make(text, base);
    free(text);
    if (!f) { snprintf(err, cap, "Сервер видео прислал не то, что ожидалось."); return -1; }
    pthread_mutex_lock(&lock);
    f->id = *id = ++last_id;
    cur = f;
    if (f->n) f->want = 0;             /* the first segment is always asked for (probing) */
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&lock);
    logf_("film %d: %d lines of %d qualities, %d segments", f->id, lines, seen, f->n);
    return 0;
}

void stream_close(void) {
    pthread_mutex_lock(&lock);
    struct film *f = cur;
    cur = NULL;
    if (f) film_put(f);
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&lock);
}

void stream_init(int buffer_mb) {
    if (buffer_mb >= 8 && buffer_mb <= 96) budget = (long long)buffer_mb << 20;
    cond_init(&moved);
    if (spawn(fetcher, NULL) != 0) { logf_("no thread for the segments"); exit(1); }
}

/* ------------------------------------------------------------ to the player */

static void serve_aux(int fd, const char *url) {
    struct hstream h;
    struct hresp r;
    char *body = NULL;
    size_t len = 0;
    if (http_open(url, NULL, 10000, &h, &r) == 0) { body = http_body(&h, 4 << 20, &len); http_close(&h); }
    if (body) send_text(fd, 200, "application/octet-stream", body, len);
    else send_text(fd, 502, "text/plain", "", 0);
    free(body);
}

/* f is held, the lock is not */
static void serve_segment(int fd, struct film *f, int i, const char *range, int head_only) {
    struct seg *s = &f->seg[i];
    unsigned char *buf = malloc(CHUNK);
    long long from = 0, to = -1, total;
    if (!buf) return;
    if (range && sscanf(range, "bytes=%lld-%lld", &from, &to) < 1) range = NULL;
    if (from < 0) from = 0;
    pthread_mutex_lock(&lock);
    s->readers++;
    f->want = i;
    if (s->state == FAILED) seg_drop(s);
    pthread_cond_broadcast(&moved);
    long long since = ms_now();
    int early = i > 0 && s->state != READY;      /* the player came before the segment was here */
    while (f == cur && s->state != FAILED && s->state != READY && !(s->state == LOADING && s->len) &&
           ms_now() - since < STALL_MS + 5000)
        cond_wait_ms(&moved, &lock, 1000);
    int usable = f == cur && (s->state == READY || (s->state == LOADING && s->len));
    total = s->state == READY ? s->len : s->total;
    pthread_mutex_unlock(&lock);

    char head[320];
    int n = 0;
    if (!usable) n = snprintf(head, sizeof head, "HTTP/1.1 503 Not now\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    else if (total >= 0 && from >= total && range)
        n = snprintf(head, sizeof head, "HTTP/1.1 416 Range\r\nContent-Range: bytes */%lld\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", total);
    else if (total >= 0) {
        if (to < 0 || to >= total) to = total - 1;
        char part[96] = "";
        if (range) snprintf(part, sizeof part, "Content-Range: bytes %lld-%lld/%lld\r\n", from, to, total);
        n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: video/mp2t\r\nAccept-Ranges: bytes\r\n%sContent-Length: %lld\r\n"
                     "Connection: close\r\n\r\n", range ? "206 Partial Content" : "200 OK", part, to - from + 1);
    } else {
        from = 0;                       /* length unknown: all of it, up to the end of the connection */
        n = snprintf(head, sizeof head, "HTTP/1.1 200 OK\r\nContent-Type: video/mp2t\r\nConnection: close\r\n\r\n");
    }
    int ok = send_all(fd, head, (size_t)n) == 0 && usable && !head_only && (total < 0 || from < total);
    long long pos = from, idle = ms_now(), waited = idle - since;
    pthread_mutex_lock(&lock);
    while (ok) {
        long long left = s->len - pos;
        if (total >= 0 && left > to + 1 - pos) left = to + 1 - pos;
        if (left > 0) {
            int part = left > CHUNK ? CHUNK : (int)left;
            memcpy(buf, s->data + pos, (size_t)part);
            pthread_mutex_unlock(&lock);
            ok = send_all(fd, buf, (size_t)part) == 0;   /* a paused player holds us here */
            pos += part;
            idle = ms_now();
            pthread_mutex_lock(&lock);
            continue;
        }
        if (s->state != LOADING || (total >= 0 && pos > to) || f != cur || ms_now() - idle > STALL_MS + 5000) break;
        long long before = ms_now();
        cond_wait_ms(&moved, &lock, 1000);
        waited += ms_now() - before;
    }
    if (early && waited > 200) logf_("segment %d: the player waited %lld ms for data", i, waited);
    s->readers--;
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&lock);
    free(buf);
}

void stream_serve(int fd, const char *path, const char *range, int head_only) {
    int id = 0, i = -1, used = 0;
    pthread_mutex_lock(&lock);
    struct film *f = cur;
    if (sscanf(path, "%d/%n", &id, &used) < 1 || !used || !f || f->id != id) f = NULL;
    else f->refs++;
    pthread_mutex_unlock(&lock);
    const char *name = path + used;
    if (f && !strcmp(name, "index.m3u8")) send_text(fd, 200, "application/vnd.apple.mpegurl", f->index, strlen(f->index));
    else if (f && name[0] == 'k' && sscanf(name + 1, "%d", &i) == 1 && i >= 0 && i < f->aux_n) serve_aux(fd, f->aux[i]);
    else if (f && sscanf(name, "%d.ts", &i) == 1 && i >= 0 && i < f->n) serve_segment(fd, f, i, range, head_only);
    else send_text(fd, 404, "text/plain", "", 0);
    if (!f) return;
    pthread_mutex_lock(&lock);
    film_put(f);
    pthread_mutex_unlock(&lock);
}
