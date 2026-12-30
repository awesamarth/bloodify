// What librespot asks of Linux: HTTPS and WebSockets through libcurl, one entry in the desktop's secret store, a folder
// of songs. The same calls as mac/mac.m. Every call takes plain bytes; a request is a handle that its owner must drop.
//
// libcurl and libsecret are opened when they are first needed: distributions give libcurl's symbols different versions, and a
// program linked against one would not start on another. Without libsecret the sign-in goes to a file only its owner reads.
#define _GNU_SOURCE
#include <curl/curl.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

// ---- small things

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000;
}
static char *text(const uint8_t *p, size_t n) {
    char *s = malloc(n + 1);
    if (!s) abort();
    if (n) memcpy(s, p, n);
    s[n] = 0;
    return s;
}
static size_t give(const char *s, uint8_t *out, size_t cap) {
    size_t n = strlen(s);
    if (n > cap) return 0;
    memcpy(out, s, n);
    return n;
}

typedef struct { uint8_t *p; size_t n, from, room; } Bytes;
static bool add(Bytes *b, const void *p, size_t n) {
    if (b->from && b->from == b->n) b->from = b->n = 0;
    if (b->n + n > b->room) {
        size_t room = (b->n + n) * 2;
        uint8_t *q = realloc(b->p, room);
        if (!q) return false;
        b->p = q;
        b->room = room;
    }
    if (n) memcpy(b->p + b->n, p, n);
    b->n += n;
    return true;
}

static void cond_new(pthread_cond_t *c) {
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
}

// ---- libcurl

#define CURL_CALLS(X) X(global_init) X(easy_init) X(easy_setopt) X(easy_cleanup) X(easy_perform) X(easy_getinfo) X(easy_strerror) \
    X(easy_send) X(easy_recv) X(slist_append) X(slist_free_all) X(multi_init) X(multi_add_handle) X(multi_remove_handle) \
    X(multi_perform) X(multi_poll) X(multi_wakeup) X(multi_info_read) X(multi_setopt)
#define FIELD(name) __typeof__(&curl_##name) name;
static struct { bool ok; CURL_CALLS(FIELD) } C;
// curl's headers check some calls with macros; ours go through the table.
#undef curl_easy_setopt
#undef curl_easy_getinfo
#undef curl_multi_setopt

static void open_curl(void) {
    void *l = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!l) l = dlopen("libcurl-gnutls.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!l) return;
#define LOAD(name) if (!(C.name = (__typeof__(C.name))dlsym(l, "curl_" #name))) return;
    CURL_CALLS(LOAD)
    C.ok = C.global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
}
static bool curl_there(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, open_curl);
    return C.ok;
}

// What every handle has: only the web, checked certificates, no signals, no redirects. A redirect is an answer like any
// other: the sign-in in the headers must not travel to another host.
static void manners(CURL *c, const char *url) {
    C.easy_setopt(c, CURLOPT_URL, url);
#if LIBCURL_VERSION_NUM >= 0x075500
    C.easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
#endif
    C.easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    C.easy_setopt(c, CURLOPT_FOLLOWLOCATION, 0L);
    C.easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
}

// ---- requests: one thread and one multi handle for all of them

typedef struct Request {
    struct Request *next;
    CURL *curl;
    struct curl_slist *headers;
    pthread_mutex_t lock;
    pthread_cond_t some;
    Bytes data, heads; // the headers of the answer, as lines
    int32_t status, coming;
    bool done, failed, added;
    char why[256];
    _Atomic bool dropped;
} Request;

static _Atomic int64_t under_way;
static struct { pthread_mutex_t lock; Request *new_; CURLM *multi; _Atomic bool drops; } net = { .lock = PTHREAD_MUTEX_INITIALIZER };

static size_t on_header(char *p, size_t one, size_t n, void *at) {
    Request *q = at;
    n *= one;
    pthread_mutex_lock(&q->lock);
    if (n > 5 && !memcmp(p, "HTTP/", 5)) {
        // Another answer begins: one before it was only "100 Continue".
        const char *s = memchr(p, ' ', n);
        q->coming = s ? atoi(s + 1) : 0;
        q->heads.n = 0;
    } else if (n <= 2) {
        if (q->coming >= 200) q->status = q->coming;
        pthread_cond_broadcast(&q->some);
    } else add(&q->heads, p, n);
    pthread_mutex_unlock(&q->lock);
    return n;
}
static size_t on_data(char *p, size_t one, size_t n, void *at) {
    Request *q = at;
    n *= one;
    if (atomic_load(&q->dropped)) return 0;
    pthread_mutex_lock(&q->lock);
    bool ok = add(&q->data, p, n);
    pthread_cond_broadcast(&q->some);
    pthread_mutex_unlock(&q->lock);
    return ok ? n : 0;
}

static void finish(Request *q, CURLcode e) {
    pthread_mutex_lock(&q->lock);
    if (!q->done) {
        q->done = true;
        q->failed = e != CURLE_OK;
        // curl's own sentence; never the address, which may hold a pass.
        if (e) snprintf(q->why, sizeof q->why, "%s (curl %d)", C.easy_strerror(e), (int)e);
        atomic_fetch_sub(&under_way, 1);
    }
    pthread_cond_broadcast(&q->some);
    pthread_mutex_unlock(&q->lock);
}
static void forget(Request *q) {
    C.easy_cleanup(q->curl);
    C.slist_free_all(q->headers);
    pthread_mutex_destroy(&q->lock);
    pthread_cond_destroy(&q->some);
    free(q->data.p);
    free(q->heads.p);
    free(q);
}

static void *net_on(void *x) {
    (void)x;
    Request *all = NULL; // those that are the thread's
    for (;;) {
        pthread_mutex_lock(&net.lock);
        Request *fresh = net.new_;
        net.new_ = NULL;
        pthread_mutex_unlock(&net.lock);
        while (fresh) {
            Request *q = fresh;
            fresh = q->next;
            q->next = all;
            all = q;
            CURLMcode e = C.multi_add_handle(net.multi, q->curl);
            q->added = e == CURLM_OK;
            if (e) finish(q, CURLE_FAILED_INIT);
        }
        int running = 0, left;
        C.multi_perform(net.multi, &running);
        for (CURLMsg *m; (m = C.multi_info_read(net.multi, &left));) {
            if (m->msg != CURLMSG_DONE) continue;
            for (Request *q = all; q; q = q->next) if (q->curl == m->easy_handle) {
                CURLcode e = m->data.result;
                C.multi_remove_handle(net.multi, q->curl);
                q->added = false;
                finish(q, e);
                break;
            }
        }
        if (atomic_exchange(&net.drops, false)) for (Request **at = &all; *at;) {
            Request *q = *at;
            if (!atomic_load(&q->dropped)) { at = &q->next; continue; }
            *at = q->next;
            if (q->added) C.multi_remove_handle(net.multi, q->curl);
            finish(q, CURLE_ABORTED_BY_CALLBACK);
            forget(q);
        }
        C.multi_poll(net.multi, NULL, 0, 60000, NULL);
    }
    return NULL;
}
static void start_net(void) {
    net.multi = C.multi_init();
    if (!net.multi) return;
    C.multi_setopt(net.multi, CURLMOPT_PIPELINING, (long)CURLPIPE_MULTIPLEX);
    C.multi_setopt(net.multi, CURLMOPT_MAX_HOST_CONNECTIONS, 6L);
    pthread_t t;
    if (pthread_create(&t, NULL, net_on, NULL)) { net.multi = NULL; return; }
    pthread_detach(t);
}

// Headers are lines of "Name: value". 0 when the address can not be read.
uint64_t bm_http_start(const uint8_t *method, size_t mn, const uint8_t *url, size_t un, const uint8_t *headers, size_t hn,
                       const uint8_t *body, size_t bn, uint32_t timeout_ms, int32_t gentle) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (!curl_there()) return 0;
    pthread_once(&once, start_net);
    if (!net.multi) return 0;
    char *u = text(url, un);
    if ((strncmp(u, "https://", 8) && strncmp(u, "http://", 7)) || strlen(u) != un) { free(u); return 0; }
    Request *q = calloc(1, sizeof *q);
    if (!q || !(q->curl = C.easy_init())) { free(q); free(u); return 0; }
    pthread_mutex_init(&q->lock, NULL);
    cond_new(&q->some);
    manners(q->curl, u);
    free(u);
    char *m = text(method, mn);
    if (!strcmp(m, "HEAD")) C.easy_setopt(q->curl, CURLOPT_NOBODY, 1L);
    else if (bn || strcmp(m, "GET")) {
        C.easy_setopt(q->curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)bn);
        C.easy_setopt(q->curl, CURLOPT_COPYPOSTFIELDS, bn ? (const char *)body : "");
        C.easy_setopt(q->curl, CURLOPT_CUSTOMREQUEST, m);
        // On a line it has used before, curl asks a second time by itself when the answer is lost. A change must not be made
        // twice, and we find out ourselves what became of it: so it gets a line of its own.
        C.easy_setopt(q->curl, CURLOPT_FRESH_CONNECT, 1L);
    }
    free(m);
    char *h = text(headers, hn);
    for (char *line = h, *end; *line; line = end) {
        end = line + strcspn(line, "\n");
        if (*end) *end++ = 0;
        // A header without a value has to be told apart from one that is to be left out.
        char *c = strstr(line, ": ");
        if (!c) continue;
        if (!c[2]) { c[0] = ';'; c[1] = 0; }
        q->headers = C.slist_append(q->headers, line);
    }
    free(h);
    q->headers = C.slist_append(q->headers, "Expect:");
    C.easy_setopt(q->curl, CURLOPT_HTTPHEADER, q->headers);
    C.easy_setopt(q->curl, CURLOPT_ACCEPT_ENCODING, "");
    C.easy_setopt(q->curl, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_2TLS);
    C.easy_setopt(q->curl, CURLOPT_PIPEWAIT, 1L);
    if (gentle) C.easy_setopt(q->curl, CURLOPT_STREAM_WEIGHT, 1L);
    // How long it may be silent, not how long it may take.
    C.easy_setopt(q->curl, CURLOPT_CONNECTTIMEOUT_MS, (long)timeout_ms);
    C.easy_setopt(q->curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    C.easy_setopt(q->curl, CURLOPT_LOW_SPEED_TIME, (long)((timeout_ms + 999) / 1000));
    C.easy_setopt(q->curl, CURLOPT_HEADERFUNCTION, on_header);
    C.easy_setopt(q->curl, CURLOPT_HEADERDATA, q);
    C.easy_setopt(q->curl, CURLOPT_WRITEFUNCTION, on_data);
    C.easy_setopt(q->curl, CURLOPT_WRITEDATA, q);
    atomic_fetch_add(&under_way, 1);
    pthread_mutex_lock(&net.lock);
    q->next = net.new_;
    net.new_ = q;
    pthread_mutex_unlock(&net.lock);
    C.multi_wakeup(net.multi);
    return (uint64_t)(uintptr_t)q;
}

static Request *of(uint64_t h) { return (Request *)(uintptr_t)h; }
int64_t bm_http_under_way(void) { return atomic_load(&under_way); }

// 0 running, 1 done, 2 failed. Bytes may still wait to be taken after the end.
int32_t bm_http_state(uint64_t h) {
    Request *q = of(h);
    pthread_mutex_lock(&q->lock);
    int32_t s = !q->done ? 0 : q->failed ? 2 : 1;
    pthread_mutex_unlock(&q->lock);
    return s;
}
int32_t bm_http_status(uint64_t h) {
    Request *q = of(h);
    pthread_mutex_lock(&q->lock);
    int32_t s = q->status;
    pthread_mutex_unlock(&q->lock);
    return s;
}
size_t bm_http_header(uint64_t h, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    Request *q = of(h);
    size_t got = 0;
    pthread_mutex_lock(&q->lock);
    const char *p = (const char *)q->heads.p, *end = p + q->heads.n;
    while (q->status && p < end) {
        const char *stop = memchr(p, '\n', (size_t)(end - p));
        if (!stop) stop = end;
        if ((size_t)(stop - p) > nn && p[nn] == ':' && !strncasecmp(p, (const char *)name, nn)) {
            const char *v = p + nn + 1, *e = stop;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            while (e > v && (e[-1] == '\r' || e[-1] == ' ')) e--;
            if ((size_t)(e - v) <= cap) { got = (size_t)(e - v); memcpy(out, v, got); }
            break;
        }
        p = stop + 1;
    }
    pthread_mutex_unlock(&q->lock);
    return got;
}
size_t bm_http_why(uint64_t h, uint8_t *out, size_t cap) {
    Request *q = of(h);
    pthread_mutex_lock(&q->lock);
    size_t n = give(q->why, out, cap);
    pthread_mutex_unlock(&q->lock);
    return n;
}
size_t bm_http_take(uint64_t h, uint8_t *out, size_t cap) {
    Request *q = of(h);
    pthread_mutex_lock(&q->lock);
    size_t n = q->data.n - q->data.from;
    if (n > cap) n = cap;
    if (n) memcpy(out, q->data.p + q->data.from, n);
    q->data.from += n;
    pthread_mutex_unlock(&q->lock);
    return n;
}
static struct timespec in_ms(uint32_t ms) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    t.tv_sec += ms / 1000;
    t.tv_nsec += (long)(ms % 1000) * 1000000;
    if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
    return t;
}
void bm_http_wait(uint64_t h, uint32_t ms) {
    Request *q = of(h);
    struct timespec until = in_ms(ms);
    pthread_mutex_lock(&q->lock);
    while (!q->done && q->data.n == q->data.from)
        if (pthread_cond_timedwait(&q->some, &q->lock, &until)) break;
    pthread_mutex_unlock(&q->lock);
}
void bm_http_drop(uint64_t h) {
    if (!h) return;
    atomic_store(&of(h)->dropped, true);
    atomic_store(&net.drops, true);
    C.multi_wakeup(net.multi);
}

// ---- WebSockets: whole text messages in, whole text messages out. curl makes the connection, the frames are ours, as many
// distributions build curl without them. A thread for each.

#define LARGEST (16u << 20)

typedef struct Message { struct Message *next; size_t n; uint8_t p[]; } Message;
typedef struct {
    char *url;
    pthread_mutex_t lock;
    Message *in, **in_end;
    Bytes out; // frames that wait to be sent
    uint64_t heard;
    int wake;
    bool done;
    _Atomic bool dropped;
} Line;

static void poke(Line *l) { uint64_t one = 1; if (write(l->wake, &one, 8) < 0) {} }

// Puts a frame into what is to be sent. What goes to a server is masked. With the lock held.
static void frame(Line *l, uint8_t kind, const uint8_t *p, size_t n) {
    uint8_t head[14], mask[4];
    size_t k = 2;
    if (getrandom(mask, 4, 0) != 4) return;
    head[0] = 0x80 | kind;
    if (n < 126) head[1] = 0x80 | (uint8_t)n;
    else if (n < 65536) { head[1] = 0x80 | 126; head[2] = (uint8_t)(n >> 8); head[3] = (uint8_t)n; k = 4; }
    else { head[1] = 0x80 | 127; for (int i = 0; i < 8; i++) head[2 + i] = (uint8_t)((uint64_t)n >> (56 - 8 * i)); k = 10; }
    memcpy(head + k, mask, 4);
    if (!add(&l->out, head, k + 4) || !add(&l->out, NULL, 0)) return;
    size_t from = l->out.n;
    if (!add(&l->out, p, n)) return;
    for (size_t i = 0; i < n; i++) l->out.p[from + i] ^= mask[i & 3];
}

static bool send_all(CURL *c, int fd, const void *p, size_t n) {
    size_t done = 0;
    for (int late = 0; done < n;) {
        size_t k = 0;
        CURLcode e = C.easy_send(c, (const char *)p + done, n - done, &k);
        done += k;
        if (e == CURLE_AGAIN) {
            struct pollfd f = { fd, POLLOUT, 0 };
            if (poll(&f, 1, 1000) == 0 && ++late > 15) return false;
        } else if (e) return false;
    }
    return true;
}

static void base64(const uint8_t *p, size_t n, char *out) {
    static const char abc[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16 | (i + 1 < n ? (uint32_t)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *out++ = abc[v >> 18]; *out++ = abc[v >> 12 & 63];
        *out++ = i + 1 < n ? abc[v >> 6 & 63] : '='; *out++ = i + 2 < n ? abc[v & 63] : '=';
    }
    *out = 0;
}

// Says hello, and leaves in `got` what came behind the answer.
static bool hello(Line *l, CURL *c, int fd, const char *rest, Bytes *got) {
    uint8_t key[16];
    char k64[32];
    if (getrandom(key, 16, 0) != 16) return false;
    base64(key, 16, k64);
    size_t host = strcspn(rest, "/?");
    char *ask;
    int n = asprintf(&ask, "GET %s%s HTTP/1.1\r\nHost: %.*s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
                     rest[host] == '/' ? "" : "/", rest + host, (int)host, rest, k64);
    if (n < 0) return false;
    bool ok = send_all(c, fd, ask, (size_t)n);
    free(ask);
    for (uint64_t until = now_ms() + 15000; ok && now_ms() < until && !atomic_load(&l->dropped);) {
        char b[4096];
        size_t m = 0;
        CURLcode e = C.easy_recv(c, b, sizeof b, &m);
        if (e == CURLE_AGAIN) { struct pollfd f = { fd, POLLIN, 0 }; poll(&f, 1, 200); continue; }
        if (e || !m || !add(got, b, m) || got->n > 65536) return false;
        uint8_t *end = memmem(got->p, got->n, "\r\n\r\n", 4);
        if (!end) continue;
        if (got->n < 12 || memcmp(got->p, "HTTP/1.1 101", 12)) return false;
        got->from = (size_t)(end + 4 - got->p);
        return true;
    }
    return false;
}

// Takes the whole frames out of `got`. False when the line is to end.
static bool frames(Line *l, Bytes *got, Bytes *whole) {
    for (;;) {
        const uint8_t *p = got->p + got->from;
        size_t have = got->n - got->from, k = 2;
        if (have < 2) return true;
        uint64_t n = p[1] & 127;
        if (p[1] & 128) return false; // a server doesn't mask
        if (n == 126) { if (have < 4) return true; n = (uint64_t)p[2] << 8 | p[3]; k = 4; }
        else if (n == 127) { if (have < 10) return true; n = 0; for (int i = 0; i < 8; i++) n = n << 8 | p[2 + i]; k = 10; }
        if (n > LARGEST || whole->n + n > LARGEST) return false;
        if (have < k + n) return true;
        uint8_t kind = p[0] & 15;
        p += k;
        pthread_mutex_lock(&l->lock);
        l->heard = now_ms();
        if (kind == 9) frame(l, 10, p, (size_t)n);
        if (kind == 8) frame(l, 8, p, n < 2 ? 0 : 2);
        pthread_mutex_unlock(&l->lock);
        if (kind == 8) return false;
        if (kind <= 2) {
            if (!add(whole, p, (size_t)n)) return false;
            if ((got->p[got->from]) & 128) {
                Message *m = malloc(sizeof *m + whole->n);
                if (!m) return false;
                m->next = NULL;
                m->n = whole->n;
                if (m->n) memcpy(m->p, whole->p, m->n);
                whole->n = 0;
                pthread_mutex_lock(&l->lock);
                *l->in_end = m;
                l->in_end = &m->next;
                pthread_mutex_unlock(&l->lock);
            }
        }
        got->from += k + (size_t)n;
        if (got->from == got->n) got->from = got->n = 0;
        else if (got->from > 65536) { memmove(got->p, got->p + got->from, got->n - got->from); got->n -= got->from; got->from = 0; }
    }
}

static void *line_on(void *x) {
    Line *l = x;
    CURL *c = C.easy_init();
    Bytes got = {0}, whole = {0};
    bool safe = !strncmp(l->url, "wss://", 6);
    const char *rest = l->url + (safe ? 6 : 5);
    char *at = NULL;
    curl_socket_t fd = CURL_SOCKET_BAD;
    if (c && asprintf(&at, "%s://%s", safe ? "https" : "http", rest) > 0) {
        manners(c, at);
        C.easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
        C.easy_setopt(c, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
        C.easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 15000L);
        if (C.easy_perform(c) == CURLE_OK) C.easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd);
    }
    bool on = fd != CURL_SOCKET_BAD && hello(l, c, fd, rest, &got);
    while (on && !atomic_load(&l->dropped)) {
        on = frames(l, &got, &whole);
        pthread_mutex_lock(&l->lock);
        Bytes out = l->out;
        l->out = (Bytes){0};
        pthread_mutex_unlock(&l->lock);
        if (out.n && !send_all(c, fd, out.p, out.n)) on = false;
        free(out.p);
        if (!on) break;
        // All that the encryption holds already comes first: the socket says nothing of it.
        uint8_t b[16384];
        size_t n = 0;
        CURLcode e = C.easy_recv(c, b, sizeof b, &n);
        if (e == CURLE_OK && n) { on = add(&got, b, n); continue; }
        if (e != CURLE_AGAIN) break;
        struct pollfd f[2] = { { fd, POLLIN, 0 }, { l->wake, POLLIN, 0 } };
        poll(f, 2, 30000);
        if (f[1].revents) { uint64_t k; if (read(l->wake, &k, 8) < 0) {} }
    }
    if (c) C.easy_cleanup(c);
    free(at);
    free(got.p);
    free(whole.p);
    pthread_mutex_lock(&l->lock);
    l->done = true;
    pthread_mutex_unlock(&l->lock);
    // Its owner may still want what came. It is ours to free once it was dropped.
    while (!atomic_load(&l->dropped)) { struct pollfd f = { l->wake, POLLIN, 0 }; poll(&f, 1, -1); uint64_t k; if (read(l->wake, &k, 8) < 0) {} }
    for (Message *m = l->in; m;) { Message *next = m->next; free(m); m = next; }
    close(l->wake);
    pthread_mutex_destroy(&l->lock);
    free(l->out.p);
    free(l->url);
    free(l);
    return NULL;
}

uint64_t bm_ws_start(const uint8_t *url, size_t un) {
    if (!curl_there()) return 0;
    char *u = text(url, un);
    if ((strncmp(u, "wss://", 6) && strncmp(u, "ws://", 5)) || strpbrk(u, "\r\n ")) { free(u); return 0; }
    Line *l = calloc(1, sizeof *l);
    if (!l) { free(u); return 0; }
    l->url = u;
    l->in_end = &l->in;
    l->heard = now_ms();
    l->wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    pthread_mutex_init(&l->lock, NULL);
    pthread_t t;
    if (l->wake < 0 || pthread_create(&t, NULL, line_on, l)) { free(u); free(l); return 0; }
    pthread_detach(t);
    return (uint64_t)(uintptr_t)l;
}
static Line *line_of(uint64_t h) { return (Line *)(uintptr_t)h; }

// The size of the next message, -1 when none waits, -2 when none can come any more.
int64_t bm_ws_size(uint64_t h) {
    Line *l = line_of(h);
    pthread_mutex_lock(&l->lock);
    int64_t n = l->in ? (int64_t)l->in->n : l->done ? -2 : -1;
    pthread_mutex_unlock(&l->lock);
    return n;
}
size_t bm_ws_take(uint64_t h, uint8_t *out, size_t cap) {
    Line *l = line_of(h);
    pthread_mutex_lock(&l->lock);
    Message *m = l->in;
    if (m && !(l->in = m->next)) l->in_end = &l->in;
    pthread_mutex_unlock(&l->lock);
    if (!m) return 0;
    size_t n = m->n < cap ? m->n : cap;
    memcpy(out, m->p, n);
    free(m);
    return n;
}
void bm_ws_send(uint64_t h, const uint8_t *p, size_t n) {
    Line *l = line_of(h);
    pthread_mutex_lock(&l->lock);
    if (!l->done) frame(l, 1, p, n);
    pthread_mutex_unlock(&l->lock);
    poke(l);
}
// Asks for a sign of life, and tells how many milliseconds ago the last one was.
int64_t bm_ws_ping(uint64_t h, int32_t send) {
    Line *l = line_of(h);
    pthread_mutex_lock(&l->lock);
    if (send && !l->done) frame(l, 9, NULL, 0);
    int64_t ms = (int64_t)(now_ms() - l->heard);
    pthread_mutex_unlock(&l->lock);
    if (send) poke(l);
    return ms;
}
void bm_ws_drop(uint64_t h) {
    if (!h) return;
    atomic_store(&line_of(h)->dropped, true);
    poke(line_of(h));
}

// ---- the sign-in: in the desktop's secret store (GNOME Keyring, KWallet, KeePassXC), or a file only its owner reads

#define NOT_FOUND (-25300) // as on the Mac: `KEY_NOT_FOUND` in mac.blood

typedef struct { const char *name; int flags; struct { const char *name; int type; } attributes[32]; int r0; void *r1, *r2, *r3, *r4, *r5, *r6, *r7; } Schema;
typedef struct { uint32_t domain; int code; char *message; } GError;
static const Schema schema = { .name = "com.awesamarth.bloodify", .attributes = { { "service", 0 }, { "account", 0 } } };
static struct {
    bool ok;
    int (*store)(const Schema *, const char *, const char *, const char *, void *, GError **, ...);
    char *(*lookup)(const Schema *, void *, GError **, ...);
    int (*clear)(const Schema *, void *, GError **, ...);
    void (*free_)(char *);
} S;
static void open_secret(void) {
    void *l = dlopen("libsecret-1.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!l) return;
    S.store = (__typeof__(S.store))dlsym(l, "secret_password_store_sync");
    S.lookup = (__typeof__(S.lookup))dlsym(l, "secret_password_lookup_sync");
    S.clear = (__typeof__(S.clear))dlsym(l, "secret_password_clear_sync");
    S.free_ = (__typeof__(S.free_))dlsym(l, "secret_password_free");
    S.ok = S.store && S.lookup && S.clear && S.free_;
}
// With `quiet` nobody may be asked anything: then it is the file.
static bool secrets(int32_t quiet) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    if (quiet || !getenv("DBUS_SESSION_BUS_ADDRESS")) return false;
    pthread_once(&once, open_secret);
    return S.ok;
}

static bool folders(char *path) {
    for (char *p = path + 1; (p = strchr(p, '/')); p++) {
        *p = 0;
        bool ok = !mkdir(path, 0700) || errno == EEXIST;
        *p = '/';
        if (!ok) return false;
    }
    return true;
}
static char *secret_file(const char *service, const char *account) {
    const char *home = getenv("HOME"), *data = getenv("XDG_DATA_HOME");
    char *p = NULL;
    if (data && *data == '/' ? asprintf(&p, "%s/bloodify/%s.%s.secret", data, service, account) < 0 : asprintf(&p, "%s/.local/share/bloodify/%s.%s.secret", home ? home : "/tmp", service, account) < 0) return NULL;
    for (char *c = strrchr(p, '/') + 1; *c; c++) if (*c == ' ') *c = '-';
    return p;
}
static bool put_all(int fd, const uint8_t *p, size_t n, uint64_t at) {
    for (size_t done = 0; done < n;) {
        ssize_t k = pwrite(fd, p + done, n - done, (off_t)(at + done));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return false;
        done += (size_t)k;
    }
    return true;
}

int32_t bm_key_set(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, const uint8_t *d, size_t dn, int32_t quiet) {
    char *service = text(s, sn), *account = text(a, an), *path = secret_file(service, account);
    int32_t r = -1;
    if (secrets(quiet)) {
        char *t = malloc(dn / 3 * 4 + 8);
        if (t) {
            base64(d, dn, t);
            GError *e = NULL;
            if (S.store(&schema, NULL, service, t, NULL, &e, "service", service, "account", account, NULL)) { r = 0; if (path) unlink(path); }
            explicit_bzero(t, strlen(t));
            free(t);
        }
    }
    if (r && path && folders(path)) {
        char *half = NULL;
        if (asprintf(&half, "%s.new", path) > 0) {
            unlink(half);
            int fd = open(half, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (fd >= 0) {
                bool ok = put_all(fd, d, dn, 0) && !fsync(fd);
                close(fd);
                if (ok && !rename(half, path)) r = 0; else { r = errno ? errno : -1; unlink(half); }
            } else r = errno;
            free(half);
        }
    }
    free(service); free(account); free(path);
    return r;
}

static int64_t unbase64(const char *t, uint8_t *out, size_t cap) {
    size_t n = 0;
    uint32_t v = 0;
    int bits = 0;
    for (; *t && *t != '='; t++) {
        int d = *t >= 'A' && *t <= 'Z' ? *t - 'A' : *t >= 'a' && *t <= 'z' ? *t - 'a' + 26 : *t >= '0' && *t <= '9' ? *t - '0' + 52 : *t == '+' ? 62 : *t == '/' ? 63 : -1;
        if (d < 0) return -1;
        v = v << 6 | (uint32_t)d;
        if ((bits += 6) >= 8) { bits -= 8; if (n == cap) return -1; out[n++] = (uint8_t)(v >> bits); }
    }
    return (int64_t)n;
}

int32_t bm_key_get(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, uint8_t *out, size_t cap, uint64_t *n, int32_t quiet) {
    char *service = text(s, sn), *account = text(a, an), *path = secret_file(service, account);
    int32_t r = NOT_FOUND;
    int fd = path ? open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
    if (fd >= 0) {
        ssize_t k = read(fd, out, cap);
        close(fd);
        if (k > 0) { *n = (uint64_t)k; r = 0; }
    } else if (secrets(quiet)) {
        GError *e = NULL;
        char *t = S.lookup(&schema, NULL, &e, "service", service, "account", account, NULL);
        if (t) {
            int64_t k = unbase64(t, out, cap);
            S.free_(t);
            if (k < 0) r = -1; else { *n = (uint64_t)k; r = 0; }
        }
        // A store that isn't there holds nothing. One that the person would not open says why.
        else if (e && e->message && strcasestr(e->message, "dismissed")) r = e->code ? e->code : -1;
    }
    free(service); free(account); free(path);
    return r;
}
int32_t bm_key_delete(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, int32_t quiet) {
    char *service = text(s, sn), *account = text(a, an), *path = secret_file(service, account);
    bool gone = path && !unlink(path);
    if (secrets(quiet)) { GError *e = NULL; if (S.clear(&schema, NULL, &e, "service", service, "account", account, NULL)) gone = true; }
    free(service); free(account); free(path);
    return gone ? 0 : NOT_FOUND;
}

size_t bm_os_version(uint8_t *out, size_t cap) {
    struct utsname u;
    return uname(&u) ? 0 : give(u.release, out, cap);
}

// ---- files that may go at any time

// One thread does all writing, making room and removing, in the order it was asked for.
typedef struct Job { struct Job *next; void (*f)(struct Job *); struct File *file; char *folder, *name; uint8_t *data; size_t n, mn; uint64_t at, mark_at; bool *over; } Job;
static struct { pthread_mutex_t lock; pthread_cond_t some, over; Job *first, **end; } disk = { .lock = PTHREAD_MUTEX_INITIALIZER, .some = PTHREAD_COND_INITIALIZER, .over = PTHREAD_COND_INITIALIZER };

static void *disk_on(void *x) {
    (void)x;
    for (;;) {
        pthread_mutex_lock(&disk.lock);
        while (!disk.first) pthread_cond_wait(&disk.some, &disk.lock);
        Job *j = disk.first;
        if (!(disk.first = j->next)) disk.end = &disk.first;
        pthread_mutex_unlock(&disk.lock);
        j->f(j);
        if (j->over) { pthread_mutex_lock(&disk.lock); *j->over = true; pthread_cond_broadcast(&disk.over); pthread_mutex_unlock(&disk.lock); }
        free(j->folder); free(j->name); free(j->data); free(j);
    }
    return NULL;
}
static void start_disk(void) {
    disk.end = &disk.first;
    pthread_t t;
    if (!pthread_create(&t, NULL, disk_on, NULL)) pthread_detach(t);
}
static void later(Job *j) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, start_disk);
    j->next = NULL;
    pthread_mutex_lock(&disk.lock);
    *disk.end = j;
    disk.end = &j->next;
    pthread_cond_signal(&disk.some);
    pthread_mutex_unlock(&disk.lock);
}

typedef struct File {
    int fd;
    char *folder, *name;
    uint64_t most, own; // what it takes up itself
    _Atomic int64_t waiting; // bytes on their way to the disk
    _Atomic bool refused;    // full, or not to be written
    _Atomic int holds;
} File;
static File *file_of(uint64_t h) { return (File *)(uintptr_t)h; }
static void let_go(File *f) {
    if (atomic_fetch_sub(&f->holds, 1) != 1) return;
    if (f->fd >= 0) close(f->fd);
    free(f->folder); free(f->name); free(f);
}

// Only these are ours: 40 digits and an ending.
static bool is_ours(const char *n) {
    return strlen(n) == 45 && strspn(n, "0123456789abcdef") == 40 && (!strcmp(n + 40, ".song") || !strcmp(n + 40, ".fact") || !strcmp(n + 40, ".temp"));
}
typedef struct { char name[46]; uint64_t size; struct timespec used; } Kept;
static int older(const void *a, const void *b) {
    const Kept *x = a, *y = b;
    if (x->used.tv_sec != y->used.tv_sec) return x->used.tv_sec < y->used.tv_sec ? -1 : 1;
    return x->used.tv_nsec < y->used.tv_nsec ? -1 : x->used.tv_nsec > y->used.tv_nsec;
}
static uint64_t max64(uint64_t a, uint64_t b) { return a > b ? a : b; }
static uint64_t cost(const struct stat *s) { return max64((uint64_t)s->st_blocks * 512, (uint64_t)s->st_size); }

// What the folder takes up. With `most`, the files used longest ago are removed until it is below that, but not `spare`,
// which will take up `own` bytes.
static uint64_t look(const char *folder, uint64_t most, const char *spare, uint64_t own) {
    DIR *d = opendir(folder);
    if (!d) return 0;
    Kept *all = NULL;
    size_t n = 0, room = 0;
    uint64_t sum = 0;
    for (struct dirent *e; (e = readdir(d));) {
        struct stat s;
        if (!is_ours(e->d_name) || fstatat(dirfd(d), e->d_name, &s, AT_SYMLINK_NOFOLLOW) || !S_ISREG(s.st_mode)) continue;
        if (n == room) {
            Kept *more = realloc(all, (room = room * 2 + 64) * sizeof(Kept));
            if (!more) break;
            all = more;
        }
        strcpy(all[n].name, e->d_name);
        all[n].size = spare && !strcmp(spare, e->d_name) ? own : cost(&s);
        all[n].used = s.st_mtim;
        sum += all[n++].size;
    }
    if (sum > most) {
        qsort(all, n, sizeof(Kept), older);
        for (size_t i = 0; i < n && sum > most; i++) {
            if (spare && !strcmp(spare, all[i].name)) continue;
            if (!unlinkat(dirfd(d), all[i].name, 0)) sum -= all[i].size;
        }
    }
    free(all);
    closedir(d);
    return sum;
}
static bool make_folder(const char *folder) {
    struct stat s;
    if (!stat(folder, &s)) return S_ISDIR(s.st_mode);
    char *p;
    if (asprintf(&p, "%s/", folder) < 0) return false;
    bool ok = folders(p);
    free(p);
    return ok;
}

// Opens or makes a file; 0 when that can not be. `afresh` puts a new one in its place.
uint64_t bm_disk_open(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint64_t most, int32_t afresh) {
    File *f = calloc(1, sizeof *f);
    if (!f) return 0;
    f->fd = -1;
    f->holds = 1;
    f->folder = text(folder, fn);
    f->name = text(name, nn);
    f->most = most;
    char *path = NULL;
    if (fn && is_ours(f->name) && make_folder(f->folder) && asprintf(&path, "%s/%s", f->folder, f->name) > 0) {
        if (afresh) unlink(path);
        f->fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        free(path);
    }
    if (f->fd < 0) { let_go(f); return 0; }
    futimens(f->fd, NULL); // used now
    struct stat s;
    f->own = fstat(f->fd, &s) ? 0 : cost(&s);
    return (uint64_t)(uintptr_t)f;
}
uint64_t bm_disk_length(uint64_t h) {
    struct stat s;
    return fstat(file_of(h)->fd, &s) ? 0 : (uint64_t)s.st_size;
}
// 1 when all of `out` was filled.
int32_t bm_disk_get(uint64_t h, uint64_t at, uint8_t *out, size_t n) {
    for (size_t got = 0; got < n;) {
        ssize_t k = pread(file_of(h)->fd, out + got, n - got, (off_t)(at + got));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) return 0;
        got += (size_t)k;
    }
    return 1;
}
static void write_song(Job *j) {
    File *f = j->file;
    // Another program may fill the folder too, so it is counted anew every four megabytes.
    static uint64_t used, since;
    static char *where;
    uint64_t margin = f->most / 8 < (8u << 20) ? f->most / 8 : 8u << 20;
    uint64_t own = max64(f->own, (j->at + j->n + 16383) / 16384 * 16384), more = own - f->own; // it ends after this piece at the least
    if (!f->refused && (!where || strcmp(where, f->folder) || since >= (4 << 20) || used + more > f->most - margin)) {
        uint64_t all = look(f->folder, f->most - margin, f->name, own);
        used = all > more ? all - more : 0;
        since = 0;
        free(where);
        where = strdup(f->folder);
        struct statvfs s;
        struct stat here;
        bool low = fstat(f->fd, &here) || !here.st_nlink || fstatvfs(f->fd, &s) || (uint64_t)s.f_bavail * s.f_frsize < 500000000;
        if (low || used + more > f->most - margin) f->refused = true;
    }
    if (!f->refused) {
        if (put_all(f->fd, j->data, j->n, j->at) && put_all(f->fd, j->data + j->n, j->mn, j->mark_at)) {
            used += more;
            f->own = own;
            since += j->n;
        } else f->refused = true;
    }
    atomic_fetch_sub(&f->waiting, (int64_t)j->n);
    let_go(f);
}
// Writes `data`, and after it `mark`, which says that the data is there. 0 when it takes no more just now.
int32_t bm_disk_put(uint64_t h, uint64_t at, const uint8_t *data, size_t n, uint64_t mark_at, const uint8_t *mark, size_t mn) {
    File *f = file_of(h);
    if (f->refused || f->waiting > (1 << 20)) return 0;
    Job *j = calloc(1, sizeof *j);
    if (!j || !(j->data = malloc(n + mn + 1))) { free(j); return 0; }
    if (n) memcpy(j->data, data, n);
    if (mn) memcpy(j->data + n, mark, mn);
    j->n = n; j->mn = mn; j->at = at; j->mark_at = mark_at; j->file = f; j->f = write_song;
    atomic_fetch_add(&f->waiting, (int64_t)n);
    atomic_fetch_add(&f->holds, 1);
    later(j);
    return 1;
}
// 0 nothing is on its way, 1 something is, 2 it takes no more.
int32_t bm_disk_state(uint64_t h) { return file_of(h)->waiting ? 1 : file_of(h)->refused ? 2 : 0; }
// What is on its way still gets there.
void bm_disk_close(uint64_t h) { if (h) let_go(file_of(h)); }

// A small file as a whole: 0 bytes when it is not there or larger than `cap`.
size_t bm_disk_note(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    char *f = text(folder, fn), *n = text(name, nn), *path = NULL;
    size_t got = 0;
    if (fn && is_ours(n) && asprintf(&path, "%s/%s", f, n) > 0) {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        struct stat s;
        if (fd >= 0) {
            if (!fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_size > 0 && (uint64_t)s.st_size <= cap) {
                ssize_t k = pread(fd, out, (size_t)s.st_size, 0);
                if (k == s.st_size) got = (size_t)k;
                futimens(fd, NULL); // used now
            }
            close(fd);
        }
        free(path);
    }
    free(f); free(n);
    return got;
}
static void write_note(Job *j) {
    char *half = NULL, *to = NULL;
    if (make_folder(j->folder) && asprintf(&half, "%s/%040x.temp", j->folder, (unsigned)getpid()) > 0 && asprintf(&to, "%s/%s", j->folder, j->name) > 0) {
        int fd = open(half, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            bool whole = put_all(fd, j->data, j->n, 0);
            close(fd);
            if (!whole || rename(half, to)) unlink(half);
        }
    }
    free(half); free(to);
}
// Writes it later, and puts it in the old one's place only when it is whole.
void bm_disk_note_put(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, const uint8_t *data, size_t n) {
    Job *j = calloc(1, sizeof *j);
    if (!j) return;
    j->folder = text(folder, fn); j->name = text(name, nn); j->data = (uint8_t *)text(data, n); j->n = n; j->f = write_note;
    if (!fn || !is_ours(j->name)) { free(j->folder); free(j->name); free(j->data); free(j); return; }
    later(j);
}
uint64_t bm_disk_size(const uint8_t *folder, size_t fn) {
    char *f = text(folder, fn);
    uint64_t n = look(f, UINT64_MAX, NULL, 0);
    free(f);
    return n;
}
static void clear_songs(Job *j) { look(j->folder, 0, NULL, 0); }
// Removes every song; open files stay readable until they are closed.
void bm_disk_clear(const uint8_t *folder, size_t fn) {
    Job *j = calloc(1, sizeof *j);
    if (!j) return;
    bool over = false;
    j->folder = text(folder, fn); j->f = clear_songs; j->over = &over;
    later(j);
    pthread_mutex_lock(&disk.lock);
    while (!over) pthread_cond_wait(&disk.over, &disk.lock);
    pthread_mutex_unlock(&disk.lock);
}
