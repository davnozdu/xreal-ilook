/* ilook: the bridge between the subscriber's film portal and the player on the glasses.
 *
 * The portal answers everything at one address: a POST with the key and a request copied
 * from an earlier answer. This server keeps what it was told, and speaks to the screen
 * client (client/, xreal_plex --ilook) in the small Plex-like XML that client reads.
 *
 *   ilook [--config FILE] [--dir DIR] [--port N]
 */
#define _GNU_SOURCE
#include "json.h"
#include "net.h"
#include "stream.h"
#include "util.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char config_path[300] = "/media_data/ilook.txt";
static char state_dir[300] = "/usrdata/ilook/cache";
static char log_path[300];
static int port = 8140;

/* the launcher's switch "Debug Logs": without it no log is written */
#define DEBUG_LOGS_FLAG "/usrdata/opt/var/debug-logs"

/* ------------------------------------------------------------------- basics */

static char secret[256];

long long ms_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000;
}

void log_secret(const char *key) { snprintf(secret, sizeof secret, "%s", key); }

void logf_(const char *fmt, ...) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    char line[700];
    va_list ap;
    /* in RAM even when it is on: the internal storage wears out */
    const char *path = log_path[0] ? log_path : "/tmp/ilook.log";
    if (!log_path[0] && access(DEBUG_LOGS_FLAG, F_OK) != 0) return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&m);
    size_t n = strlen(secret);
    for (char *at; n && (at = strstr(line, secret));) memset(at, '*', n);
    struct stat st;
    FILE *f = fopen(path, stat(path, &st) == 0 && st.st_size > 256 * 1024 ? "w" : "a");
    if (f) { fprintf(f, "[t %lld] %s\n", ms_now(), line); fclose(f); }
    pthread_mutex_unlock(&m);
}

void cond_init(pthread_cond_t *c) {
#ifdef __APPLE__
    pthread_cond_init(c, NULL);
#else
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
#endif
}

void cond_wait_ms(pthread_cond_t *c, pthread_mutex_t *m, int ms) {
    struct timespec ts;
#ifdef __APPLE__
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = ms % 1000 * 1000000L;
    pthread_cond_timedwait_relative_np(c, m, &ts);
#else
    clock_gettime(CLOCK_MONOTONIC, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += ms % 1000 * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
    pthread_cond_timedwait(c, m, &ts);
#endif
}

int spawn(void *(*fn)(void *), void *arg) {
    pthread_attr_t a;
    pthread_t t;
    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 512 * 1024);      /* musl gives 128 KB */
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&t, &a, fn, arg);
    pthread_attr_destroy(&a);
    return rc;
}

int send_all(int fd, const void *data, size_t len) {
    const char *p = data;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int send_text(int fd, int status, const char *type, const char *body, size_t len) {
    char head[200];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                     status, status == 200 ? "OK" : "Error", type, len);
    return send_all(fd, head, (size_t)n) || send_all(fd, body, len) ? -1 : 0;
}

/* growing text */
struct sb { char *s; size_t n, cap; };

static void sb_add(struct sb *b, const char *s, size_t n) {
    if (b->n + n + 1 > b->cap) {
        size_t cap = (b->n + n + 1) * 2;
        char *next = realloc(b->s, cap);
        if (!next) return;
        b->s = next;
        b->cap = cap;
    }
    memcpy(b->s + b->n, s, n);
    b->s[b->n += n] = 0;
}

static void sb_put(struct sb *b, const char *s) { sb_add(b, s, strlen(s)); }

static void __attribute__((format(printf, 2, 3))) sb_fmt(struct sb *b, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) sb_add(b, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

/*  name="value"; quotes and spaces the font has no picture for become plain ones */
static void sb_attr(struct sb *b, const char *name, const char *value) {
    static const struct { const char *from, *to; } plain[] = {
        {"\xe2\x80\x9c", "&quot;"}, {"\xe2\x80\x9d", "&quot;"}, {"\xe2\x80\x9e", "&quot;"}, {"\xe2\x80\x98", "'"},
        {"\xe2\x80\x99", "'"}, {"\xe2\x80\x91", "-"}, {"\xe2\x80\x92", "-"}, {"\xe2\x80\x95", "-"}, {"\xe2\x80\xaf", " "},
        {"\xe2\x80\x89", " "}, {"\xc2\xa0", " "}, {"\xe2\x80\x8b", ""}, {"\xef\xbb\xbf", ""}, {"\xcc\x81", ""}, {"\xd2\x91", "г"}, {"\xd2\x90", "Г"},
    };
    sb_fmt(b, " %s=\"", name);
    for (const char *p = value ? value : ""; *p;) {
        size_t i, count = sizeof plain / sizeof *plain;
        for (i = 0; i < count && strncmp(p, plain[i].from, strlen(plain[i].from)); i++) {}
        if (i < count) { sb_put(b, plain[i].to); p += strlen(plain[i].from); continue; }
        unsigned char c = (unsigned char)*p;
        if (c == '&') sb_put(b, "&amp;");
        else if (c == '<') sb_put(b, "&lt;");
        else if (c == '>') sb_put(b, "&gt;");
        else if (c == '"') sb_put(b, "&quot;");
        else if (c < 0x20) sb_put(b, " ");
        else sb_add(b, p, 1);
        p++;
    }
    sb_put(b, "\"");
}

static void sb_json(struct sb *b, const char *s) {
    sb_put(b, "\"");
    for (; s && *s; s++) {
        if (*s == '"' || *s == '\\') { sb_put(b, "\\"); sb_add(b, s, 1); }
        else if ((unsigned char)*s < 0x20) sb_fmt(b, "\\u%04x", *s);
        else sb_add(b, s, 1);
    }
    sb_put(b, "\"");
}

static void set(char **p, const char *v) {
    free(*p);
    *p = v && *v ? strdup(v) : NULL;
}

static uint32_t fnv(const char *s) {
    uint32_t h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return h;
}

static int utf8_len(const char *s) {
    int n = 0;
    for (; *s; s++) n += ((unsigned char)*s & 0xc0) != 0x80;
    return n;
}

/* the portal writes "фильмы" */
static void capital(char *s) {
    unsigned char *p = (unsigned char *)s;
    if (*p >= 'a' && *p <= 'z') *p -= 32;
    else if (p[0] == 0xd0 && p[1] >= 0xb0 && p[1] <= 0xbf) p[1] -= 0x20;
    else if (p[0] == 0xd1 && p[1] >= 0x80 && p[1] <= 0x8f) { p[0] = 0xd0; p[1] += 0x20; }
}

/* ----------------------------------------------------------------- the link */

enum { LINK_OK, LINK_NONE, LINK_BAD };
static char portal_url[1024], portal_key[200];
static int link_state = LINK_NONE, quality = 1080, dp_quality = 720;

/* portal::[key:KEY]http://host/path - as the provider hands it out */
static int link_parse(const char *s, char *key, size_t kcap, char *url, size_t ucap) {
    if (!strncasecmp(s, "portal::", 8)) s += 8;
    while (*s == ' ' || *s == '\t') s++;
    if (*s++ != '[') return -1;
    while (*s == ' ') s++;
    if (strncasecmp(s, "key", 3)) return -1;
    for (s += 3; *s == ' '; s++) {}
    if (*s++ != ':') return -1;
    while (*s == ' ') s++;
    size_t n = strcspn(s, "] \t");
    if (!n || n >= kcap) return -1;
    memcpy(key, s, n);
    key[n] = 0;
    for (size_t i = 0; i < n; i++) if ((unsigned char)key[i] < 0x21 || key[i] == '"' || key[i] == '\\') return -1;
    for (s += n; *s == ' '; s++) {}
    if (*s++ != ']') return -1;
    while (*s == ' ' || *s == '\t') s++;
    if (strncmp(s, "http://", 7) && strncmp(s, "https://", 8)) return -1;
    n = strcspn(s, " \t\"'");
    if (s[n] || n >= ucap || !isalnum((unsigned char)strstr(s, "://")[3])) return -1;
    memcpy(url, s, n + 1);
    return 0;
}

static char *trimmed(char *s) {
    while (isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = 0;
    if (n > 1 && (*s == '"' || *s == '\'') && s[n - 1] == *s) { s[n - 1] = 0; s++; }
    return s;
}

/* /media_data is a directory of the system partition until the storage is mounted over it */
static int storage_there(void) {
    struct stat here, root;
    if (strncmp(config_path, "/media_data/", 12)) return 1;
    return stat("/media_data", &here) == 0 && stat("/", &root) == 0 && here.st_dev != root.st_dev;
}

/* 1 = the link is another one now. The file is typed in by hand, in any editor. */
static int config_load(void) {
    char text[16384], link[1400] = "", bare[1400] = "", key[200] = "", url[1024] = "";
    size_t n = 0;
    FILE *f = fopen(config_path, "rb");
    if (f) { n = fread(text, 1, sizeof text - 1, f); fclose(f); }
    text[n] = 0;
    if (n > 1 && (!memcmp(text, "\xff\xfe", 2) || !memcmp(text, "\xfe\xff", 2))) {   /* Notepad's "Unicode" */
        size_t o = 0;
        for (size_t i = 2; i < n; i++) if (text[i]) text[o++] = text[i];
        text[o] = 0;
    }
    int q = 1080, dq = 720;
    char *save = NULL;
    for (char *line = strtok_r(text, "\r\n", &save); line; line = strtok_r(NULL, "\r\n", &save)) {
        if (!strncmp(line, "\xef\xbb\xbf", 3)) line += 3;
        line = trimmed(line);
        if (*line == '#' || !*line) continue;
        size_t name = strspn(line, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_");
        char *eq = line + name + strspn(line + name, " \t");
        if (name && *eq == '=') {
            char *value = trimmed(eq + 1);
            if (!strncasecmp(line, "PORTAL", name) && name == 6) { if (*value) snprintf(link, sizeof link, "%s", value); }
            else if (!strncasecmp(line, "QUALITY", name) && name == 7) q = atoi(value);
            else if (!strncasecmp(line, "DP_QUALITY", name) && name == 10) dq = atoi(value);
        } else if (!bare[0]) snprintf(bare, sizeof bare, "%s", line);          /* just the link, nothing else */
    }
    const char *use = link[0] ? link : bare;
    link_state = !*use ? LINK_NONE : link_parse(use, key, sizeof key, url, sizeof url) ? LINK_BAD : LINK_OK;
    if (link_state != LINK_OK) key[0] = url[0] = 0;
    quality = q >= 240 ? q : 1080;
    dp_quality = dq >= 240 ? dq : 720;
    int changed = strcmp(key, portal_key) || strcmp(url, portal_url);
    snprintf(portal_key, sizeof portal_key, "%s", key);
    snprintf(portal_url, sizeof portal_url, "%s", url);
    log_secret(key);
    return changed;
}

/* ------------------------------------------------------------ asking the portal */

enum { ASK_OK, ASK_OFFLINE, ASK_REFUSED, ASK_ODD };
static char refusal[200];

/* inner: the request without its braces, key and offsets */
static int ask(const char *inner, int offset, int limit, int patience_ms, struct jdoc *d) {
    struct sb b = {0};
    sb_put(&b, "{\"key\":");
    sb_json(&b, portal_key);
    if (inner && *inner) { sb_put(&b, ","); sb_put(&b, inner); }
    if (offset >= 0) sb_fmt(&b, ",\"offset\":%d,\"limit\":%d", offset, limit);
    sb_put(&b, "}");
    memset(d, 0, sizeof *d);
    int rc = ASK_OFFLINE;
    for (int attempt = 0; attempt < 2 && rc == ASK_OFFLINE; attempt++) {
        struct hstream h;
        struct hresp r = {.stage = "url"};
        long long t = ms_now();
        if (attempt) usleep(500000);
        int got = b.s ? http_post(portal_url, b.s, patience_ms, &h, &r) : -1;
        char *text = NULL;
        size_t n = 0;
        if (got == 0) { text = http_body(&h, 8 << 20, &n); http_close(&h); }
        if (text) {
            rc = json_parse(d, text) == 0 && d->root->type == J_OBJ ? ASK_OK : ASK_ODD;
            char type[24];
            json_text(d->root, "type", type, sizeof type);
            if (rc == ASK_OK && !strcmp(type, "error")) {
                json_text(d->root, "description", refusal, sizeof refusal);
                rc = ASK_REFUSED;
            }
            if (rc != ASK_OK) json_free(d);
        }
        logf_("portal {%s} +%d: %s, %zu bytes, %lld ms", inner ? inner : "", offset,
              rc == ASK_OK ? "ok" : rc == ASK_REFUSED ? refusal : got == 0 ? (text ? "not JSON" : "cut off") : r.stage, n, ms_now() - t);
    }
    free(b.s);
    return rc;
}

/* a request as it can be sent again: what identifies the subscriber and the place in the list is added each time */
static char *inner_of(const struct jv *request) {
    struct sb b = {0};
    if (request && request->type == J_OBJ)
        for (const struct jv *v = request->child; v; v = v->next) {
            if (!strcmp(v->key, "key") || !strcmp(v->key, "offset") || !strcmp(v->key, "limit")) continue;
            if (b.n) sb_put(&b, ",");
            sb_json(&b, v->key);
            sb_put(&b, ":");
            sb_add(&b, v->raw, (size_t)v->raw_len);
        }
    return b.s;
}

/* ----------------------------------------------------------------- the catalog */

enum kind { FILM, SERIES, FOLDER };
struct audio { char name[48]; char *url; int main; };

struct item {
    char key[16];
    enum kind kind;
    char *title, *poster, *small, *url, *about, *request;
    int year, minutes, age, full_hd, uhd, hdr;
    double kp, imdb;
    struct item *season;        /* of an episode */
    int index;
    struct audio audio[16];
    int audio_n;
    long long asked_at;         /* the film's own card was read */
    struct item *next;
};

struct list {
    char id[16];
    char *title, *request;
    struct item *season;        /* the episodes of this one */
    struct item **items;
    int cap, total;             /* total: -1 while unknown */
    long long loaded_at;
    struct list *next;
};

/* Items and lists live as long as the program, which is as long as the menu entry is open. */
static pthread_mutex_t db = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t net = PTHREAD_MUTEX_INITIALIZER;     /* one request at a time; taken before db */
static struct item *items[4096];
static struct list *lists;
static struct { struct list *l[32]; int n; } categories;
static struct { struct list *l[160]; int n; } genres, years;
static long long menu_at;

static struct item *item_find(const char *key) {
    for (struct item *i = items[fnv(key) % 4096]; i; i = i->next) if (!strcmp(i->key, key)) return i;
    return NULL;
}

static struct list *list_find(const char *id) {
    for (struct list *l = lists; l; l = l->next) if (!strcmp(l->id, id)) return l;
    return NULL;
}

static struct list *list_put(const char *title, char *request /* taken */, struct item *season) {
    char id[16];
    if (season) snprintf(id, sizeof id, "%s", season->key);
    else snprintf(id, sizeof id, "l%08x", fnv(request ? request : ""));
    struct list *l = list_find(id);
    if (!l) {
        l = calloc(1, sizeof *l);
        if (!l) { free(request); return NULL; }
        memcpy(l->id, id, sizeof id);
        l->total = -1;
        l->season = season;
        l->next = lists;
        lists = l;
    }
    free(l->request);
    l->request = request;
    set(&l->title, title);
    if (l->title) capital(l->title);
    return l;
}

static struct item *item_put(const struct jv *j, struct item *season, int index) {
    char type[24], title[300], key[16];
    json_text(j, "type", type, sizeof type);
    json_text(j, "title", title, sizeof title);
    enum kind kind;
    if (!strcmp(type, "stream")) kind = FILM;
    else if (!strcmp(type, "multistream")) kind = SERIES;
    else if (!strcmp(type, "category")) kind = FOLDER;
    else return NULL;
    char *request = inner_of(json_get(j, "request"));
    const char *url = json_str(j, "url");
    if (kind == FILM ? !request && !url : !request) { free(request); return NULL; }    /* a dead card */
    if (kind == FOLDER) {
        struct list *l = list_put(title, strdup(request), NULL);
        if (!l) { free(request); return NULL; }
        memcpy(key, l->id, sizeof key);
    } else {
        long long fid = (long long)json_num(j, "fid");
        char letter = kind == SERIES ? 's' : season ? 'e' : 'f';
        if (fid > 0 && fid < 1000000000000LL) snprintf(key, sizeof key, "%c%lld", letter, fid);
        else snprintf(key, sizeof key, "%cx%08x", letter, fnv(request ? request : url));
    }
    struct item *it = item_find(key);
    if (!it) {
        it = calloc(1, sizeof *it);
        if (!it) { free(request); return NULL; }
        memcpy(it->key, key, sizeof key);
        struct item **slot = &items[fnv(key) % 4096];
        it->next = *slot;
        *slot = it;
    }
    it->kind = kind;
    set(&it->title, title);
    if (kind == FOLDER && it->title) capital(it->title);
    free(it->request);
    it->request = request;
    if (url) set(&it->url, url);
    set(&it->poster, json_str(j, "img"));
    set(&it->small, json_str(j, "imglr"));
    set(&it->about, json_str(j, "description"));
    it->year = (int)json_num(j, "year");
    it->minutes = (int)json_num(j, "duration");
    it->age = (int)json_num(j, "agelimit");
    it->full_hd = json_true(j, "fhd");
    it->uhd = json_true(j, "4k");
    it->hdr = json_true(j, "hdr");
    it->kp = json_num(j, "rating_kp");
    it->imdb = json_num(j, "rating_imdb");
    if (season) { it->season = season; it->index = index; }
    return it;
}

static void list_forget(struct list *l) {
    if (l->items) memset(l->items, 0, (size_t)l->cap * sizeof *l->items);
    l->total = -1;
}

/* Loads what is missing between start and start+size. */
static int list_fill(struct list *l, int start, int size) {
    int rc = ASK_OK;
    pthread_mutex_lock(&net);
    for (int round = 0; round < 12; round++) {
        pthread_mutex_lock(&db);
        int end = start + size, i = start;
        if (l->total >= 0 && end > l->total) end = l->total;
        while (i < end && i < l->cap && l->items[i]) i++;
        char *inner = i < end && l->request ? strdup(l->request) : NULL;
        int whole = l->season != NULL;
        pthread_mutex_unlock(&db);
        if (!inner) break;
        struct jdoc d;
        /* a season comes in one piece */
        rc = ask(inner, whole ? -1 : i, 60, 9000, &d);
        free(inner);
        if (rc != ASK_OK) break;
        pthread_mutex_lock(&db);
        int got = 0, more = 0;
        const struct jv *arr = json_get(d.root, "items");
        for (const struct jv *j = arr ? arr->child : NULL; j; j = j->next) {
            char type[24];
            json_text(j, "type", type, sizeof type);
            if (!strcmp(type, "next")) { more = 1; continue; }
            struct item *it = item_put(j, l->season, got + 1);
            if (!it) continue;
            int at = i + got;
            if (at >= l->cap) {
                int cap = at + 256;
                struct item **next = realloc(l->items, (size_t)cap * sizeof *next);
                if (!next) break;
                memset(next + l->cap, 0, (size_t)(cap - l->cap) * sizeof *next);
                l->items = next;
                l->cap = cap;
            }
            l->items[at] = it;
            got++;
        }
        int count = (int)json_num(d.root, "count");
        /* no count: all there is (a season, a search), unless a next page is offered */
        l->total = !got || !more ? i + got : count > i + got ? count : -1;
        l->loaded_at = ms_now();
        pthread_mutex_unlock(&db);
        json_free(&d);
        if (!got) break;
    }
    pthread_mutex_unlock(&net);
    return rc;
}

struct ahead { struct list *l; int start; };

static void *fill_ahead(void *arg) {
    struct ahead a = *(struct ahead *)arg;
    free(arg);
    list_fill(a.l, a.start, 60);
    return NULL;
}

/* An empty section is not worth a tab. A probe that fails says nothing. */
static void *probe(void *arg) {
    struct list *l = arg;
    pthread_mutex_lock(&db);
    char *inner = strdup(l->request ? l->request : "");
    pthread_mutex_unlock(&db);
    struct jdoc d;
    if (ask(inner, 0, 1, 5000, &d) == ASK_OK) {
        const struct jv *arr = json_get(d.root, "items");
        if (arr && !arr->child) {
            pthread_mutex_lock(&db);
            l->total = 0;
            pthread_mutex_unlock(&db);
        }
        json_free(&d);
    }
    free(inner);
    return NULL;
}

static int menu_load(void) {
    struct jdoc d;
    pthread_mutex_lock(&net);
    int rc = ask("", -1, 0, 9000, &d);
    pthread_t threads[32];
    int started = 0;
    if (rc == ASK_OK) {
        pthread_mutex_lock(&db);
        categories.n = genres.n = years.n = 0;
        const struct jv *arr = json_get(d.root, "items");
        for (const struct jv *j = arr ? arr->child : NULL; j && categories.n < 32; j = j->next) {
            struct item *it = item_put(j, NULL, 0);
            if (it && it->kind == FOLDER) categories.l[categories.n++] = list_find(it->key);
        }
        arr = json_get(json_get(d.root, "controls"), "filters");
        for (const struct jv *f = arr ? arr->child : NULL; f; f = f->next) {
            const struct jv *options = json_get(f, "items");
            for (const struct jv *o = options ? options->child : NULL; o; o = o->next) {
                const struct jv *request = json_get(o, "request");
                char title[100];
                json_text(o, "title", title, sizeof title);
                if (!title[0]) continue;
                if (json_get(request, "genre") && genres.n < 160) genres.l[genres.n++] = list_put(title, inner_of(request), NULL);
                else if (json_get(request, "years") && years.n < 160) years.l[years.n++] = list_put(title, inner_of(request), NULL);
            }
        }
        menu_at = ms_now();
        logf_("menu: %d sections, %d genres, %d years", categories.n, genres.n, years.n);
        struct list *all[32];
        int n = categories.n;
        memcpy(all, categories.l, sizeof all);
        pthread_mutex_unlock(&db);
        json_free(&d);
        for (int i = 0; i < n; i++) if (pthread_create(&threads[started], NULL, probe, all[i]) == 0) started++;
    }
    for (int i = 0; i < started; i++) pthread_join(threads[i], NULL);
    pthread_mutex_unlock(&net);
    return rc;
}

/* ------------------------------------------------------- what the viewer did */

enum { MOST_PLACES = 5000, MOST_RECENT = 40, GLANCE_MS = 30000, PLACE_SAVE_MS = 60000 };
struct place { char key[16]; int ms, length; int seen; };
static struct place *places;
static int places_n;
static struct { char key[16]; char name[48]; } voices[500];
static int voices_n;
static struct { struct item *item, *episode; } recent[MOST_RECENT + 1];
static int recent_n;

/* The glasses are switched off by pulling the cable. */
static void save_file(const char *name, const struct sb *b) {
    char path[340], tmp[360];
    snprintf(path, sizeof path, "%s/%s", state_dir, name);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    int ok = !b->n || write(fd, b->s, b->n) == (ssize_t)b->n;
    if (fsync(fd) != 0) ok = 0;
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); logf_("cannot save %s", name); }
}

static char *read_state(const char *name) {
    char path[340];
    snprintf(path, sizeof path, "%s/%s", state_dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *text = malloc((1 << 20) + 1);
    size_t n = text ? fread(text, 1, 1 << 20, f) : 0;
    if (text) text[n] = 0;
    fclose(f);
    return text;
}

static struct place *place_find(const char *key) {
    for (int i = places_n - 1; i >= 0; i--) if (!strcmp(places[i].key, key)) return &places[i];
    return NULL;
}

/* the newest at the end, so that the oldest go when there are too many */
static void place_set(const char *key, int ms, int length, int seen, int playing) {
    static long long saved;
    static char last[sizeof ((struct place *)0)->key];
    struct place p = {.ms = ms, .length = length, .seen = seen};
    snprintf(p.key, sizeof p.key, "%s", key);
    struct place *old = place_find(key);
    if (old) {
        if (!length) p.length = old->length;
        memmove(old, old + 1, (size_t)(places + places_n - old - 1) * sizeof *old);
        places_n--;
    } else if (places_n == MOST_PLACES) memmove(places, places + 1, (size_t)--places_n * sizeof *places);
    places[places_n++] = p;
    /* The player tells the place every few seconds. Each save wears the internal storage, so a
     * running film is saved once a minute, and at once when it is paused or closed. */
    if (playing && !strcmp(last, key) && ms_now() - saved < PLACE_SAVE_MS) return;
    saved = ms_now();
    snprintf(last, sizeof last, "%s", key);
    struct sb b = {0};
    for (int i = 0; i < places_n; i++) sb_fmt(&b, "%s\t%d\t%d\t%d\n", places[i].key, places[i].ms, places[i].length, places[i].seen);
    save_file("places.tsv", &b);
    free(b.s);
}

static void item_json(struct sb *b, const struct item *it) {
    sb_fmt(b, "{\"type\":\"%s\",\"fid\":%s", it->kind == SERIES ? "multistream" : "stream", isdigit((unsigned char)it->key[1]) ? it->key + 1 : "0");
    /* the addresses of films are left out: they hold the key and are asked for anew anyway */
    const struct { const char *name, *value; } text[] = {
        {"title", it->title}, {"img", it->poster}, {"imglr", it->small}, {"description", it->about}};
    for (int i = 0; i < 4; i++) if (text[i].value) { sb_fmt(b, ",\"%s\":", text[i].name); sb_json(b, text[i].value); }
    sb_fmt(b, ",\"year\":%d,\"duration\":%d,\"agelimit\":%d,\"fhd\":%d,\"4k\":%d,\"hdr\":%d,\"rating_kp\":%.1f,\"rating_imdb\":%.1f,\"request\":{",
           it->year, it->minutes, it->age, it->full_hd, it->uhd, it->hdr, it->kp, it->imdb);
    sb_put(b, it->request ? it->request : "");
    sb_put(b, "}}");
}

static void recent_save(void) {
    struct sb b = {0};
    for (int i = 0; i < recent_n; i++) {
        sb_put(&b, "{\"item\":");
        item_json(&b, recent[i].item);
        if (recent[i].episode) {
            sb_fmt(&b, ",\"index\":%d,\"episode\":", recent[i].episode->index);
            item_json(&b, recent[i].episode);
        }
        sb_put(&b, "}\n");
    }
    save_file("recent.json", &b);
    free(b.s);
}

/* episode NULL for a film; drop: it is over */
static void recent_put(struct item *it, struct item *episode, int drop) {
    if (!it->request || (!drop && recent_n && recent[0].item == it && recent[0].episode == episode)) return;
    int o = 0;
    for (int i = 0; i < recent_n; i++) if (recent[i].item != it) recent[o++] = recent[i];
    recent_n = o;
    if (!drop) {
        if (recent_n == MOST_RECENT) recent_n--;
        memmove(recent + 1, recent, (size_t)recent_n * sizeof *recent);
        recent[0].item = it;
        recent[0].episode = episode;
        recent_n++;
    }
    recent_save();
}

static void state_load(void) {
    char *save = NULL, *text = read_state("places.tsv");
    places = calloc(MOST_PLACES, sizeof *places);
    if (!places) exit(1);
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line && places_n < MOST_PLACES; line = strtok_r(NULL, "\n", &save)) {
        struct place *p = &places[places_n];
        if (sscanf(line, "%15s\t%d\t%d\t%d", p->key, &p->ms, &p->length, &p->seen) == 4) places_n++;
    }
    free(text);
    text = read_state("voices.tsv");
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line && voices_n < 500; line = strtok_r(NULL, "\n", &save))
        if (sscanf(line, "%15[^\t]\t%47[^\n]", voices[voices_n].key, voices[voices_n].name) == 2) voices_n++;
    free(text);
    text = read_state("recent.json");
    for (char *line = text ? strtok_r(text, "\n", &save) : NULL; line && recent_n < MOST_RECENT; line = strtok_r(NULL, "\n", &save)) {
        struct jdoc d;
        if (json_parse(&d, strdup(line)) == 0) {
            struct item *it = item_put(json_get(d.root, "item"), NULL, 0);
            struct item *ep = it && it->kind == SERIES ? item_put(json_get(d.root, "episode"), it, (int)json_num(d.root, "index")) : NULL;
            if (it && (it->kind == FILM || ep)) { recent[recent_n].item = it; recent[recent_n++].episode = ep; }
        }
        json_free(&d);
    }
    free(text);
}

static struct list *episodes_of(struct item *season) {
    return list_put(season->title, season->request ? strdup(season->request) : NULL, season);
}

/* seen to the end: the film leaves "go on watching", a series moves to its next episode */
static void finished(const char *key) {
    pthread_mutex_lock(&db);
    struct item *it = item_find(key);
    struct item *season = it ? it->season : NULL;
    struct list *l = season ? episodes_of(season) : NULL;
    pthread_mutex_unlock(&db);
    if (!it) return;
    if (l) list_fill(l, 0, 2000);
    pthread_mutex_lock(&db);
    struct item *next = NULL;
    for (int i = 0; l && i < l->cap && l->items[i]; i++)
        if (l->items[i] == it && i + 1 < l->cap) next = l->items[i + 1];
    place_set(key, 0, 0, 1, 0);
    recent_put(season ? season : it, next, !next);
    pthread_mutex_unlock(&db);
}

static void watched(const char *key, long long ms, long long length, int playing) {
    if (ms < 0 || ms > 1000000000 || length < 0 || length > 1000000000) return;
    if (length > 300000 && ms > length - length / 25) { finished(key); return; }   /* only the credits are left */
    if (ms < GLANCE_MS) return;
    pthread_mutex_lock(&db);
    struct item *it = item_find(key);
    if (it) {
        place_set(key, (int)ms, (int)length, 0, playing);
        recent_put(it->season ? it->season : it, it->season ? it : NULL, 0);
    }
    pthread_mutex_unlock(&db);
}

/* ------------------------------------------------------------------ one film */

/* The voices and a fresh address are only on the film's own card. */
static int card_load(const char *key) {
    pthread_mutex_lock(&db);
    struct item *it = item_find(key);
    char *inner = it && it->request && (!it->asked_at || ms_now() - it->asked_at > 600000) ? strdup(it->request) : NULL;
    int have = it && it->url;
    pthread_mutex_unlock(&db);
    if (!it) return ASK_ODD;
    if (!inner) return ASK_OK;
    struct jdoc d;
    int rc = ask(inner, -1, 0, 9000, &d);
    free(inner);
    if (rc != ASK_OK) return have ? ASK_OK : rc;
    pthread_mutex_lock(&db);
    const char *url = json_str(d.root, "url");
    if (url) set(&it->url, url);
    for (int i = 0; i < it->audio_n; i++) free(it->audio[i].url);
    it->audio_n = 0;
    const struct jv *arr = json_get(d.root, "audio");
    for (const struct jv *a = arr ? arr->child : NULL; a && it->audio_n < 16; a = a->next) {
        struct audio *v = &it->audio[it->audio_n];
        char name[100];
        url = json_str(a, "url");
        if (!url) continue;
        json_text(a, "name", name, sizeof name);
        if (!name[0] || !strncmp(name, "und", 3)) snprintf(name, sizeof name, "Дорожка %d", it->audio_n + 1);
        size_t n = strlen(name);
        if (n >= sizeof v->name) for (n = sizeof v->name - 1; n && ((unsigned char)name[n] & 0xc0) == 0x80; n--) {}
        name[n] = 0;
        snprintf(v->name, sizeof v->name, "%s", name);
        capital(v->name);
        v->url = strdup(url);
        v->main = json_true(a, "default");
        it->audio_n++;
    }
    if (it->url) it->asked_at = ms_now();
    have = it->url != NULL;
    pthread_mutex_unlock(&db);
    json_free(&d);
    return have ? ASK_OK : ASK_ODD;
}

/* the voice chosen for this film, or for any episode of the series */
static int voice_of(const struct item *it) {
    const char *key = it->season ? it->season->key : it->key;
    int first = 0;
    for (int i = 0; i < it->audio_n; i++) if (it->audio[i].main) { first = i; break; }
    for (int v = 0; v < voices_n; v++) {
        if (strcmp(voices[v].key, key)) continue;
        for (int i = 0; i < it->audio_n; i++) if (!strcmp(it->audio[i].name, voices[v].name)) return i;
    }
    return first;
}

static void voice_set(const struct item *it, int index) {
    const char *key = it->season ? it->season->key : it->key;
    int v = 0;
    while (v < voices_n && strcmp(voices[v].key, key)) v++;
    if (v == 500) { memmove(voices, voices + 1, 499 * sizeof *voices); v = --voices_n; }
    if (v == voices_n) voices_n++;
    snprintf(voices[v].key, sizeof voices[v].key, "%s", key);
    snprintf(voices[v].name, sizeof voices[v].name, "%s", it->audio[index].name);
    struct sb b = {0};
    for (int i = 0; i < voices_n; i++) sb_fmt(&b, "%s\t%s\n", voices[i].key, voices[i].name);
    save_file("voices.tsv", &b);
    free(b.s);
}

/* ------------------------------------------------------------------- answers */

static void dot(char *out, size_t cap, const char *fmt, ...) {
    size_t n = strlen(out);
    if (n && n < cap) n += (size_t)snprintf(out + n, cap - n, " · ");
    if (n >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(out + n, cap - n, fmt, ap);
    va_end(ap);
}

static void facts(const struct item *it, char *out, size_t cap, int full) {
    const struct item *s = it->season ? it->season : it;
    out[0] = 0;
    if (it->season && full) dot(out, cap, "Серия %d", it->index);
    if (s->year > 0) dot(out, cap, "%d", s->year);
    if (it->minutes >= 60) dot(out, cap, "%d ч %02d мин", it->minutes / 60, it->minutes % 60);
    else if (it->minutes > 0) dot(out, cap, "%d мин", it->minutes);
    if (s->kp > 0) dot(out, cap, "КП %.1f", s->kp);
    if (s->imdb > 0 && (full || s->kp <= 0)) dot(out, cap, "IMDb %.1f", s->imdb);
    if (full && s->age > 0) dot(out, cap, "%d+", s->age);
    if (it->hdr) dot(out, cap, "HDR");
    else if (full && it->full_hd) dot(out, cap, "Full HD");
}

/* mode: 0 in a list, 1 in "go on watching", 2 the film's page */
static void item_xml(struct sb *b, const struct item *it, int mode) {
    char text[300];
    const struct item *s = it->season;
    if (it->kind != FILM) {
        sb_fmt(b, "<Directory type=\"show\" ratingKey=\"%s\"", it->key);
        snprintf(text, sizeof text, it->kind == SERIES ? "/library/metadata/%s/children" : "/library/list/%s", it->key);
        sb_attr(b, "key", text);
    } else {
        sb_fmt(b, "<Video type=\"%s\" ratingKey=\"%s\"", s ? "episode" : "movie", it->key);
        if (s) sb_fmt(b, " parentRatingKey=\"%s\" index=\"%d\"", s->key, it->index);
    }
    sb_attr(b, "title", s && mode == 1 ? s->title : it->title);
    if (s && mode == 1) sb_attr(b, "sub", it->title);
    else if (it->kind != FOLDER) {
        facts(it, text, sizeof text, 0);
        sb_attr(b, "sub", s ? "" : text);
    }
    const struct item *p = it->poster || it->small || !s ? it : s;
    if (p->poster || p->small) { snprintf(text, sizeof text, "/img/%s", p->key); sb_attr(b, "thumb", text); }
    const struct place *at = it->kind == FILM ? place_find(it->key) : NULL;
    long long length = at && at->length > 0 ? at->length : it->minutes * 60000LL;
    if (length > 0) sb_fmt(b, " duration=\"%lld\"", length);
    if (at && at->seen) sb_put(b, " viewCount=\"1\"");
    else if (at) sb_fmt(b, " viewOffset=\"%d\"", at->ms);
    if (mode != 2) { sb_put(b, "/>\n"); return; }

    if (s) snprintf(text, sizeof text, "%s %s", s->title ? s->title : "", it->title ? it->title : "");
    sb_attr(b, "heading", s ? text : it->title);
    if (s) sb_attr(b, "parentTitle", s->title);
    facts(it, text, sizeof text, 1);
    sb_attr(b, "details", text);
    const char *about = it->about ? it->about : s && s->about ? s->about : "";
    /* the ratings are shown already */
    if ((!strncmp(about, "Кинопоиск:", strlen("Кинопоиск:")) || !strncmp(about, "IMDb:", 5)) && strchr(about, '\n')) about = strchr(about, '\n') + 1;
    sb_attr(b, "summary", about);
    sb_fmt(b, ">\n<Media><Part id=\"%s\">", it->key);
    int voice = voice_of(it);
    for (int i = 0; it->audio_n > 1 && i < it->audio_n; i++) {
        sb_fmt(b, "<Stream streamType=\"2\" id=\"%d\"%s", i, i == voice ? " selected=\"1\"" : "");
        sb_attr(b, "title", it->audio[i].name);
        sb_put(b, "/>");
    }
    sb_put(b, "</Part></Media>\n</Video>\n");
}

static void failure(struct sb *b, const char *title, const char *text) {
    b->n = 0;
    sb_put(b, "<MediaContainer size=\"0\"");
    sb_attr(b, "title", title);
    /* line breaks survive as an entity */
    sb_put(b, " error=\"");
    for (const char *p = text; *p; p++) {
        if (*p == '\n') sb_put(b, "&#10;");
        else if (*p == '"') sb_put(b, "&quot;");
        else if (*p == '&') sb_put(b, "&amp;");
        else if (*p == '<') sb_put(b, "&lt;");
        else sb_add(b, p, 1);
    }
    sb_put(b, "\"/>\n");
}

static void refused(struct sb *b, int rc) {
    char text[400];
    if (rc == ASK_REFUSED) {
        snprintf(text, sizeof text, "Проверьте ссылку и подписку.%s%s\nALT - ещё раз.", refusal[0] ? "\nОтвет портала: " : "", refusal);
        failure(b, "Портал не принял ключ", text);
    } else failure(b, "Портал не отвечает", "Проверьте интернет: он идёт через телефон.\nALT - ещё раз.");
}

static void status_xml(struct sb *b) {
    pthread_mutex_lock(&net);
    int changed = config_load();
    pthread_mutex_unlock(&net);
    if (changed) {
        stream_close();
        pthread_mutex_lock(&db);
        for (struct list *l = lists; l; l = l->next) list_forget(l);
        for (int i = 0; i < 4096; i++) for (struct item *it = items[i]; it; it = it->next) it->asked_at = 0;
        menu_at = 0;
        pthread_mutex_unlock(&db);
        logf_("link: %s", link_state == LINK_OK ? "ok" : link_state == LINK_BAD ? "not understood" : "none");
    }
    if (link_state == LINK_NONE && !storage_there()) {
        failure(b, "Память очков ещё не подключена", "На ней лежит файл со ссылкой, ilook.txt.\nПодождите немного и нажмите ALT.");
        return;
    }
    if (link_state == LINK_NONE) {
        failure(b, "Нужна ссылка на портал",
                "Впишите её в файл ilook.txt (память очков, media_data)\n"
                "или на WEB-портале: вкладка «Очки», раздел iLook.\n"
                "Потом нажмите ALT.");
        return;
    }
    if (link_state == LINK_BAD) {
        failure(b, "Ссылка на портал не распознана",
                "Она должна выглядеть так:\nportal::[key:ВАШ_КЛЮЧ]http://адрес/api/v1/\n"
                "Исправьте её в ilook.txt или на WEB-портале и нажмите ALT.");
        return;
    }
    int rc = menu_at && ms_now() - menu_at < 3600000 ? ASK_OK : menu_load();
    if (rc != ASK_OK) refused(b, rc);
    else sb_put(b, "<MediaContainer size=\"1\"/>\n");
}

static void folder_xml(struct sb *b, const struct list *l) {
    char path[60];
    snprintf(path, sizeof path, "/library/list/%s", l->id);
    sb_put(b, "<Directory type=\"show\"");
    sb_attr(b, "key", path);
    sb_attr(b, "title", l->title);
    sb_put(b, "/>\n");
}

/* The tab bar is as wide as the screen: what does not fit goes under "Ещё". */
enum { BAR = 1900, BAR_START = 60 + 5 * 24 + 40, MOST_TABS = 11 };
static int tab_width(const char *title) { return utf8_len(title) * 16 + 52; }

static int tabs_that_fit(void) {
    int used = BAR_START + tab_width("Продолжить") + tab_width("Поиск"), n = 2, fixed = 0;
    if (genres.n) { used += tab_width("Жанры"); n++; }
    if (years.n) { used += tab_width("Годы"); n++; }
    int rest = 0, live = 0;
    for (int i = 0; i < categories.n; i++) if (categories.l[i]->total) { rest += tab_width(categories.l[i]->title); live++; }
    if (used + rest <= BAR && n + live <= MOST_TABS + 1) return categories.n;
    used += tab_width("Ещё");
    n++;
    for (int i = 0; i < categories.n; i++) {
        if (!categories.l[i]->total) continue;
        used += tab_width(categories.l[i]->title);
        if (used > BAR || ++n > MOST_TABS + 1) return i;
        fixed = i + 1;
    }
    return fixed;
}

static void tabs_xml(struct sb *b) {
    pthread_mutex_lock(&db);
    int fit = tabs_that_fit(), more = 0;
    sb_put(b, "<MediaContainer>\n<Directory key=\"/library/recent\" title=\"Продолжить\"/>\n");
    for (int i = 0; i < categories.n; i++) {
        if (!categories.l[i]->total) continue;              /* nothing in it */
        if (i < fit) folder_xml(b, categories.l[i]);
        else more = 1;
    }
    if (genres.n) sb_put(b, "<Directory key=\"/library/genres\" title=\"Жанры\"/>\n");
    if (years.n) sb_put(b, "<Directory key=\"/library/years\" title=\"Годы\"/>\n");
    if (more) sb_put(b, "<Directory key=\"/library/more\" title=\"Ещё\"/>\n");
    sb_put(b, "</MediaContainer>\n");
    pthread_mutex_unlock(&db);
}

static void folders_xml(struct sb *b, struct list **l, int n, int from, int start, int size) {
    pthread_mutex_lock(&db);
    int total = 0;
    struct sb body = {0};
    for (int i = from; i < n; i++) {
        if (!l[i] || !l[i]->total) continue;
        if (total >= start && total < start + size) folder_xml(&body, l[i]);
        total++;
    }
    sb_fmt(b, "<MediaContainer totalSize=\"%d\" size=\"%d\">\n", total, total);
    if (body.s) sb_put(b, body.s);
    sb_put(b, "</MediaContainer>\n");
    free(body.s);
    pthread_mutex_unlock(&db);
}

static void list_xml(struct sb *b, struct list *l, int start, int size) {
    pthread_mutex_lock(&db);
    if (start == 0 && l->total >= 0 && ms_now() - l->loaded_at > 1800000) list_forget(l);
    pthread_mutex_unlock(&db);
    int rc = list_fill(l, start, size);
    pthread_mutex_lock(&db);
    int n = 0;
    struct sb body = {0};
    for (int i = start; i < start + size && i < l->cap && l->items[i]; i++, n++) item_xml(&body, l->items[i], 0);
    int left = l->total < 0 || start + n < l->total;
    if (!n && rc != ASK_OK) refused(b, rc);
    else {
        sb_put(b, "<MediaContainer");
        if (l->total >= 0) sb_fmt(b, " totalSize=\"%d\"", l->total);
        sb_fmt(b, " size=\"%d\">\n", n);
        if (body.s) sb_put(b, body.s);
        sb_put(b, "</MediaContainer>\n");
    }
    pthread_mutex_unlock(&db);
    free(body.s);
    struct ahead *a = n && left && !l->season ? malloc(sizeof *a) : NULL;
    if (a) {
        a->l = l;
        a->start = start + n;
        if (spawn(fill_ahead, a) != 0) free(a);
    }
}

static void recent_xml(struct sb *b, int start, int size) {
    pthread_mutex_lock(&db);
    sb_fmt(b, "<MediaContainer totalSize=\"%d\" size=\"%d\">\n", recent_n, recent_n);
    for (int i = start; i < start + size && i < recent_n; i++)
        item_xml(b, recent[i].episode ? recent[i].episode : recent[i].item, 1);
    sb_put(b, "</MediaContainer>\n");
    pthread_mutex_unlock(&db);
}

/* a picture coming in over DP keeps part of the video memory busy */
static int dp_active(void) {
    int fps = 0;
    FILE *f = fopen("/sys/devices/platform/soc/a0a0000.dp/dprx_video_attrs/fps", "r");
    if (f) { if (fscanf(f, "%d", &fps) != 1) fps = 0; fclose(f); }
    return fps > 0;
}

static void film_xml(struct sb *b, const char *key, int play) {
    int rc = card_load(key);
    if (rc != ASK_OK) {
        if (rc == ASK_ODD) failure(b, "Не открывается", "Портал не отдал этот фильм.");
        else refused(b, rc);
        return;
    }
    int id = 0;
    if (play) {
        char err[300] = "";
        pthread_mutex_lock(&db);
        struct item *it = item_find(key);
        int voice = voice_of(it);
        char *url = strdup(voice < it->audio_n && !it->audio[voice].main && it->audio[voice].url ? it->audio[voice].url : it->url);
        pthread_mutex_unlock(&db);
        int lines = quality;
        if (dp_active() && dp_quality < lines) lines = dp_quality;
        int bad = !url || stream_open(url, lines, &id, err, sizeof err) != 0;
        free(url);
        if (bad) {
            pthread_mutex_lock(&db);
            it->asked_at = 0;           /* a stale address: a fresh one next time */
            pthread_mutex_unlock(&db);
            logf_("play %s: %s", key, err);
            failure(b, "Не открывается", err);
            return;
        }
        sb_fmt(b, "<MediaContainer size=\"1\"><Video ratingKey=\"%s\"><Media>"
               "<Part key=\"http://127.0.0.1:%d/play/%d/index.m3u8\"/></Media></Video></MediaContainer>\n", key, port, id);
        return;
    }
    pthread_mutex_lock(&db);
    sb_put(b, "<MediaContainer size=\"1\">\n");
    item_xml(b, item_find(key), 2);
    sb_put(b, "</MediaContainer>\n");
    pthread_mutex_unlock(&db);
}

static void serve_poster(int fd, const char *key, int width) {
    pthread_mutex_lock(&db);
    struct item *it = item_find(key);
    const char *best = !it ? NULL : width <= 300 && it->small ? it->small : it->poster ? it->poster : it->small;
    char *url = best ? strdup(best) : NULL;
    pthread_mutex_unlock(&db);
    struct hstream h;
    struct hresp r;
    char *body = NULL;
    size_t len = 0;
    /* asked otherwise the portal sends WebP, which the client cannot read */
    if (url && http_open(url, "Accept: image/jpeg, image/png\r\n", 7000, &h, &r) == 0) {
        body = http_body(&h, 6 << 20, &len);
        http_close(&h);
    }
    if (body && len) send_text(fd, 200, "image/jpeg", body, len);
    else send_text(fd, 404, "text/plain", "", 0);
    free(body);
    free(url);
}

/* ------------------------------------------------------------------ requests */

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        int v;
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2]) && sscanf(s + 1, "%2x", &v) == 1) { *o++ = (char)v; s += 2; }
        else *o++ = *s == '+' ? ' ' : *s;
    }
    *o = 0;
}

static int query(const char *q, const char *name, char *out, size_t cap) {
    size_t n = strlen(name);
    out[0] = 0;
    for (const char *p = q; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL)
        if (!strncmp(p, name, n) && p[n] == '=') {
            snprintf(out, cap, "%.*s", (int)strcspn(p + n + 1, "&"), p + n + 1);
            url_decode(out);
            return 1;
        }
    return 0;
}

static long long query_num(const char *q, const char *name, long long missing) {
    char v[32];
    return query(q, name, v, sizeof v) && v[0] ? atoll(v) : missing;
}

static void answer(int fd, const char *method, char *path, const char *range) {
    char *q = strchr(path, '?'), value[600];
    if (q) *q++ = 0;
    else q = path + strlen(path);
    int head = !strcmp(method, "HEAD");
    if (!strncmp(path, "/play/", 6)) { stream_serve(fd, path + 6, range, head); return; }
    if (!strncmp(path, "/img/", 5)) { serve_poster(fd, path + 5, (int)query_num(q, "w", 0)); return; }

    struct sb b = {0};
    int start = (int)query_num(q, "X-Plex-Container-Start", 0), size = (int)query_num(q, "X-Plex-Container-Size", 60);
    if (start < 0 || start > 1000000) start = 0;
    if (size < 1 || size > 300) size = 60;
    char key[16] = "";
    const char *rest = "";
    if (!strncmp(path, "/library/metadata/", 18)) {
        const char *k = path + 18;
        size_t n = strcspn(k, "/");
        if (n < sizeof key) memcpy(key, k, n);
        rest = k + n;
    }
    if (!strcmp(path, "/status")) status_xml(&b);
    else if (!strcmp(path, "/library/sections")) tabs_xml(&b);
    else if (!strcmp(path, "/library/recent")) recent_xml(&b, start, size);
    else if (!strcmp(path, "/library/genres")) folders_xml(&b, genres.l, genres.n, 0, start, size);
    else if (!strcmp(path, "/library/years")) folders_xml(&b, years.l, years.n, 0, start, size);
    else if (!strcmp(path, "/library/more")) folders_xml(&b, categories.l, categories.n, tabs_that_fit(), start, size);
    else if (!strncmp(path, "/library/list/", 14) || !strcmp(path, "/search")) {
        pthread_mutex_lock(&db);
        struct list *l = NULL;
        if (path[1] == 'l') l = list_find(path + 14);
        else if (query(q, "query", value, sizeof value) && value[0]) {
            struct sb r = {0};
            sb_put(&r, "\"cmd\":\"search\",\"query\":");
            sb_json(&r, value);
            l = list_put(value, r.s, NULL);
        }
        pthread_mutex_unlock(&db);
        if (l) list_xml(&b, l, start, size);
    } else if (key[0] && !strcmp(rest, "/children")) {
        pthread_mutex_lock(&db);
        struct item *it = item_find(key);
        struct list *l = it && it->kind == SERIES ? episodes_of(it) : NULL;
        pthread_mutex_unlock(&db);
        if (l) list_xml(&b, l, start, size);
    } else if (key[0] && !*rest) {
        pthread_mutex_lock(&db);
        struct item *it = item_find(key);
        int film = it && it->kind == FILM;
        if (it && !film) { sb_put(&b, "<MediaContainer size=\"1\">\n"); item_xml(&b, it, 0); sb_put(&b, "</MediaContainer>\n"); }
        pthread_mutex_unlock(&db);
        if (film) film_xml(&b, key, (int)query_num(q, "play", 0));
    } else if (!strncmp(path, "/library/parts/", 15) && !strcmp(method, "PUT")) {
        int voice = (int)query_num(q, "audioStreamID", -1);
        pthread_mutex_lock(&db);
        struct item *it = item_find(path + 15);
        if (it && voice >= 0 && voice < it->audio_n) { voice_set(it, voice); sb_put(&b, "<ok/>\n"); }
        pthread_mutex_unlock(&db);
    } else if (!strcmp(path, "/:/timeline")) {
        query(q, "ratingKey", value, sizeof value);
        char state[16];
        query(q, "state", state, sizeof state);
        watched(value, query_num(q, "time", 0), query_num(q, "duration", 0), !strcmp(state, "playing"));
        sb_put(&b, "<ok/>\n");
    } else if (!strcmp(path, "/:/scrobble")) {
        query(q, "key", value, sizeof value);
        finished(value);
        sb_put(&b, "<ok/>\n");
    } else if (!strncmp(path, "/video/:/transcode/universal/stop", 33)) {
        stream_close();
        sb_put(&b, "<ok/>\n");
    }
    if (b.s) send_text(fd, 200, "text/xml; charset=utf-8", b.s, b.n);
    else send_text(fd, 404, "text/plain", "", 0);
    free(b.s);
}

static void *connection(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[8192], method[8], path[4096], range[80], *end = NULL;
    size_t n = 0;
    long long until = ms_now() + 10000;
    while (n < sizeof buf - 1 && !end) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int left = (int)(until - ms_now());
        if (left <= 0 || poll(&p, 1, left) <= 0) break;
        ssize_t got = recv(fd, buf + n, sizeof buf - 1 - n, 0);
        if (got <= 0) break;
        n += (size_t)got;
        buf[n] = 0;
        end = strstr(buf, "\r\n\r\n");
    }
    if (end && sscanf(buf, "%7s %4095s", method, path) == 2) {
        const char *r = strcasestr(buf, "\r\nRange:");
        int has = r && sscanf(r + 8, " %79[^\r\n]", range) == 1;
        answer(fd, method, path, has ? range : NULL);
    }
    shutdown(fd, SHUT_WR);
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--config")) snprintf(config_path, sizeof config_path, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--log")) snprintf(log_path, sizeof log_path, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--dir")) snprintf(state_dir, sizeof state_dir, "%s", argv[i + 1]);
        else if (!strcmp(argv[i], "--port")) port = atoi(argv[i + 1]);
        else { fprintf(stderr, "ilook: unknown option %s\n", argv[i]); return 2; }
    }
    signal(SIGPIPE, SIG_IGN);
    for (char *p = state_dir + 1; ; p++)
        if (*p == '/' || !*p) { char c = *p; *p = 0; mkdir(state_dir, 0755); *p = c; if (!c) break; }
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 64) != 0) {
        fprintf(stderr, "ilook: port %d: %s\n", port, strerror(errno));
        return 1;
    }
    fcntl(s, F_SETFD, FD_CLOEXEC);
    state_load();
    config_load();
    stream_init(getenv("ILOOK_BUFFER_MB") ? atoi(getenv("ILOOK_BUFFER_MB")) : 40);
    logf_("start: %d places, %d to go on with", places_n, recent_n);
    for (;;) {
        int fd = accept(s, NULL, NULL);
        if (fd < 0) { if (errno != EINTR && errno != ECONNABORTED) usleep(100000); continue; }
        if (spawn(connection, (void *)(intptr_t)fd) != 0) close(fd);
    }
}
