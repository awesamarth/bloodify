// What librespot asks of Windows: HTTPS through WinHTTP, WebSockets through WinHTTP's WebSocket API,
// one DPAPI-protected entry in LocalAppData, and a cache folder we may lose at any time.
// Every call takes plain bytes; a request is a handle that its owner must drop.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include <windows.h>
#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int64_t under_way;

// ---------- tiny UTF-8 / UTF-16 helpers

static wchar_t *wide_n(const uint8_t *p, size_t n, int *out_n) {
    if (!p) { p = (const uint8_t *)""; n = 0; }
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)p, (int)n, NULL, 0);
    if (need <= 0) need = MultiByteToWideChar(CP_UTF8, 0, (const char *)p, (int)n, NULL, 0);
    if (need <= 0) need = 1;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!w) return NULL;
    int got = 0;
    if (n) got = MultiByteToWideChar(CP_UTF8, 0, (const char *)p, (int)n, w, need);
    if (got < 0) got = 0;
    w[got] = 0;
    if (out_n) *out_n = got;
    return w;
}

static wchar_t *wide_z(const uint8_t *p, size_t n) { return wide_n(p, n, NULL); }

static uint64_t make_handle(void *p) { return (uint64_t)(uintptr_t)p; }
static void *from_handle(uint64_t h) { return (void *)(uintptr_t)h; }

static void error_text(DWORD err, char *out, size_t cap) {
    wchar_t *msg = NULL;
    DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                             NULL, err, 0, (LPWSTR)&msg, 0, NULL);
    if (n && msg) {
        while (n && (msg[n - 1] == L'\r' || msg[n - 1] == L'\n' || msg[n - 1] == L' ')) n--;
        char tiny[384];
        int k = WideCharToMultiByte(CP_UTF8, 0, msg, (int)n, tiny, sizeof(tiny) - 1, NULL, NULL);
        if (k < 0) k = 0;
        tiny[k] = 0;
        snprintf(out, cap, "%s (Windows %lu)", tiny, (unsigned long)err);
        LocalFree(msg);
    } else {
        snprintf(out, cap, "Windows error %lu", (unsigned long)err);
    }
}

// ---------- HTTP

typedef struct BMRequest {
    SRWLOCK lock;
    CONDITION_VARIABLE cv;
    HINTERNET request;       // protected by lock; closed by whoever takes it out first
    uint8_t *data;           // thread start args, then incoming bytes not yet taken
    size_t len, cap, taken;
    int done;
    int failed;
    int cancelled;
    DWORD status;
    char *headers;           // raw response headers, kept after the request handle is gone
    size_t headers_len;
    char why[384];
    HANDLE thread;
} BMRequest;

typedef struct HttpStart {
    uint8_t *method; size_t mn;
    uint8_t *url; size_t un;
    uint8_t *headers; size_t hn;
    uint8_t *body; size_t bn;
    uint32_t timeout;
} HttpStart;

static BMRequest *req_of(uint64_t h) { return (BMRequest *)from_handle(h); }

static int http_append(BMRequest *q, const uint8_t *p, size_t n) {
    if (!n) return 1;
    int ok = 1;
    AcquireSRWLockExclusive(&q->lock);
    if (q->len - q->taken + n > q->cap) {
        if (q->taken) {
            memmove(q->data, q->data + q->taken, q->len - q->taken);
            q->len -= q->taken;
            q->taken = 0;
        }
        if (q->len + n > q->cap) {
            size_t cap = q->cap ? q->cap : 65536;
            while (cap < q->len + n) cap *= 2;
            uint8_t *more = (uint8_t *)realloc(q->data, cap);
            if (!more) ok = 0;
            else { q->data = more; q->cap = cap; }
        }
    }
    if (ok) {
        memcpy(q->data + q->len, p, n);
        q->len += n;
    }
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
    return ok;
}

static void http_finish(BMRequest *q, int failed, DWORD why_err) {
    AcquireSRWLockExclusive(&q->lock);
    q->failed = failed;
    if (failed && why_err && !q->why[0]) error_text(why_err, q->why, sizeof(q->why));
    q->done = 1;
    InterlockedDecrement64(&under_way);
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
}

static unsigned __stdcall http_thread(void *arg) {
    BMRequest *q = (BMRequest *)arg;
    HttpStart *a = (HttpStart *)q->data;
    q->data = NULL;
    uint8_t *method = a->method, *url = a->url, *headers = a->headers, *body = a->body;
    size_t mn = a->mn, un = a->un, hn = a->hn, bn = a->bn;
    uint32_t timeout = a->timeout;
    free(a);

    HINTERNET session = NULL, connect = NULL, req = NULL;
    wchar_t *wurl = NULL, *wmethod = NULL, *wheaders = NULL, *whost = NULL, *wpath = NULL;
    int failed = 1;
    DWORD err = 0;

    wurl = wide_z(url, un);
    wmethod = wide_z(method, mn);
    if (!wurl || !wmethod) { err = ERROR_NOT_ENOUGH_MEMORY; goto done; }

    URL_COMPONENTS uc;
    memset(&uc, 0, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1;
    uc.dwUrlPathLength = (DWORD)-1;
    uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.lpszHostName || uc.dwHostNameLength == 0) {
        err = ERROR_WINHTTP_INVALID_URL;
        goto done;
    }
    int secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    whost = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1) * sizeof(wchar_t));
    if (!whost) { err = ERROR_NOT_ENOUGH_MEMORY; goto done; }
    memcpy(whost, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(wchar_t));
    whost[uc.dwHostNameLength] = 0;

    size_t pathlen = (size_t)uc.dwUrlPathLength + (size_t)uc.dwExtraInfoLength;
    wpath = (wchar_t *)malloc((pathlen + 2) * sizeof(wchar_t));
    if (!wpath) { err = ERROR_NOT_ENOUGH_MEMORY; goto done; }
    if (pathlen) {
        memcpy(wpath, uc.lpszUrlPath, pathlen * sizeof(wchar_t));
        wpath[pathlen] = 0;
    } else {
        wcscpy(wpath, L"/");
    }
    unsigned short port = uc.nPort;

    if (hn) {
        wchar_t *tmp = wide_n(headers, hn, NULL);
        if (!tmp) { err = ERROR_NOT_ENOUGH_MEMORY; goto done; }
        size_t tl = wcslen(tmp), extra = 0;
        for (size_t i = 0; i < tl; i++) if (tmp[i] == L'\n') extra++;
        wheaders = (wchar_t *)malloc((tl + extra * 2 + 4) * sizeof(wchar_t));
        if (!wheaders) { free(tmp); err = ERROR_NOT_ENOUGH_MEMORY; goto done; }
        size_t k = 0;
        for (size_t i = 0; i < tl; i++) {
            if (tmp[i] == L'\r') continue;
            if (tmp[i] == L'\n') { wheaders[k++] = L'\r'; wheaders[k++] = L'\n'; }
            else wheaders[k++] = tmp[i];
        }
        if (k == 0 || wheaders[k - 1] != L'\n') { wheaders[k++] = L'\r'; wheaders[k++] = L'\n'; }
        wheaders[k] = 0;
        free(tmp);
    }

    session = WinHttpOpen(L"Bloodify/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) session = WinHttpOpen(L"Bloodify/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) { err = GetLastError(); goto done; }
    {
        DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
        WinHttpSetOption(session, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof(features));
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    }
    if (timeout) WinHttpSetTimeouts(session, (int)timeout, (int)timeout, (int)timeout, (int)timeout);
    connect = WinHttpConnect(session, whost, port, 0);
    if (!connect) { err = GetLastError(); goto done; }
    req = WinHttpOpenRequest(connect, wmethod, wpath, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                             secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) { err = GetLastError(); goto done; }
    if (timeout) WinHttpSetTimeouts(req, (int)timeout, (int)timeout, (int)timeout, (int)timeout);

    AcquireSRWLockExclusive(&q->lock);
    if (q->cancelled) {
        ReleaseSRWLockExclusive(&q->lock);
        err = ERROR_CANCELLED;
        goto done;
    }
    q->request = req;
    ReleaseSRWLockExclusive(&q->lock);

    if (wheaders && !WinHttpAddRequestHeaders(req, wheaders, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE)) {
        err = GetLastError(); goto done;
    }
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, bn ? body : WINHTTP_NO_REQUEST_DATA, (DWORD)bn, (DWORD)bn, 0)) {
        err = GetLastError(); goto done;
    }
    if (!WinHttpReceiveResponse(req, NULL)) { err = GetLastError(); goto done; }
    // Keep the headers: by the time a header is asked for, the request handle is closed.
    {
        DWORD hlen = 0;
        WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, NULL, &hlen, WINHTTP_NO_HEADER_INDEX);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && hlen) {
            wchar_t *raw = (wchar_t *)malloc((size_t)hlen + sizeof(wchar_t));
            if (raw) {
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_RAW_HEADERS_CRLF, WINHTTP_HEADER_NAME_BY_INDEX, raw, &hlen, WINHTTP_NO_HEADER_INDEX)) {
                    int wn = (int)(hlen / sizeof(wchar_t));
                    while (wn > 0 && raw[wn - 1] == 0) wn--;
                    int need = WideCharToMultiByte(CP_UTF8, 0, raw, wn, NULL, 0, NULL, NULL);
                    if (need > 0) {
                        char *h = (char *)malloc((size_t)need + 1);
                        if (h) {
                            int got = WideCharToMultiByte(CP_UTF8, 0, raw, wn, h, need, NULL, NULL);
                            if (got > 0) {
                                h[got] = 0;
                                AcquireSRWLockExclusive(&q->lock);
                                free(q->headers);
                                q->headers = h;
                                q->headers_len = (size_t)got;
                                ReleaseSRWLockExclusive(&q->lock);
                            } else { free(h); }
                        }
                    }
                }
                free(raw);
            }
        }
    }
    {
        DWORD status = 0, sl = sizeof(status);
        if (!WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                 &status, &sl, WINHTTP_NO_HEADER_INDEX)) {
            err = GetLastError(); goto done;
        }
        AcquireSRWLockExclusive(&q->lock);
        q->status = status;
        WakeAllConditionVariable(&q->cv);
        ReleaseSRWLockExclusive(&q->lock);
    }
    for (;;) {
        uint8_t buf[16384];
        DWORD got = 0;
        AcquireSRWLockShared(&q->lock);
        int gone = q->cancelled;
        ReleaseSRWLockShared(&q->lock);
        if (gone) { err = ERROR_CANCELLED; goto done; }
        if (!WinHttpReadData(req, buf, sizeof(buf), &got)) { err = GetLastError(); goto done; }
        if (got == 0) break;
        if (!http_append(q, buf, got)) { err = ERROR_NOT_ENOUGH_MEMORY; goto done; }
    }
    failed = 0;

done:
    if (failed && err == 0) err = ERROR_GEN_FAILURE;
    {
        HINTERNET mine = NULL;
        AcquireSRWLockExclusive(&q->lock);
        if (q->request == req) { q->request = NULL; mine = req; }
        if (q->cancelled) { failed = 1; err = ERROR_CANCELLED; }
        ReleaseSRWLockExclusive(&q->lock);
        if (mine) WinHttpCloseHandle(mine);
        req = NULL;
    }
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    free(wurl); free(wmethod); free(wheaders); free(whost); free(wpath);
    free(method); free(url); free(headers); free(body);
    http_finish(q, failed, err);
    return 0;
}

// Headers are lines of "Name: value". 0 when the address can not be read.
uint64_t bm_http_start(const uint8_t *method, size_t mn, const uint8_t *url, size_t un, const uint8_t *headers, size_t hn,
                       const uint8_t *body, size_t bn, uint32_t timeout_ms, int32_t gentle) {
    (void)gentle;
    BMRequest *q = (BMRequest *)calloc(1, sizeof(*q));
    if (!q) return 0;
    InitializeSRWLock(&q->lock);
    InitializeConditionVariable(&q->cv);
    HttpStart *a = (HttpStart *)calloc(1, sizeof(*a));
    if (!a) { free(q); return 0; }
    a->method = (uint8_t *)malloc(mn ? mn : 1);
    a->url = (uint8_t *)malloc(un ? un : 1);
    a->headers = (uint8_t *)malloc(hn ? hn : 1);
    a->body = (uint8_t *)malloc(bn ? bn : 1);
    if (!a->method || !a->url || !a->headers || !a->body) {
        free(a->method); free(a->url); free(a->headers); free(a->body); free(a); free(q); return 0;
    }
    if (mn) memcpy(a->method, method, mn);
    if (un) memcpy(a->url, url, un);
    if (hn) memcpy(a->headers, headers, hn);
    if (bn) memcpy(a->body, body, bn);
    a->mn = mn; a->un = un; a->hn = hn; a->bn = bn; a->timeout = timeout_ms ? timeout_ms : 15000;
    q->data = (uint8_t *)a; // handed to the thread before anyone else sees q
    InterlockedIncrement64(&under_way);
    q->thread = (HANDLE)_beginthreadex(NULL, 0, http_thread, q, 0, NULL);
    if (!q->thread) {
        InterlockedDecrement64(&under_way);
        free(a->method); free(a->url); free(a->headers); free(a->body); free(a);
        free(q); return 0;
    }
    return make_handle(q);
}

int64_t bm_http_under_way(void) { return under_way; }

int32_t bm_http_state(uint64_t h) {
    BMRequest *q = req_of(h); if (!q) return 2;
    AcquireSRWLockShared(&q->lock);
    int32_t s = !q->done ? 0 : q->failed ? 2 : 1;
    ReleaseSRWLockShared(&q->lock);
    return s;
}

int32_t bm_http_status(uint64_t h) {
    BMRequest *q = req_of(h); if (!q) return 0;
    AcquireSRWLockShared(&q->lock);
    int32_t s = (int32_t)q->status;
    ReleaseSRWLockShared(&q->lock);
    return s;
}

static int header_name_eq(const char *line, size_t n, const uint8_t *name, size_t nn) {
    if (n != nn) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char a = (unsigned char)line[i], b = name[i];
        if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (unsigned char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return 1;
}

size_t bm_http_header(uint64_t h, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    BMRequest *q = req_of(h); if (!q) return 0;
    char *raw = NULL;
    size_t len = 0, found = 0;
    AcquireSRWLockShared(&q->lock);
    if (q->headers && q->headers_len) {
        raw = (char *)malloc(q->headers_len);
        if (raw) { memcpy(raw, q->headers, q->headers_len); len = q->headers_len; }
    }
    ReleaseSRWLockShared(&q->lock);
    if (!raw) return 0;
    size_t at = 0;
    while (at < len) {
        size_t end = at;
        while (end < len && raw[end] != '\n') end++;
        size_t stop = end;
        if (stop > at && raw[stop - 1] == '\r') stop--;
        size_t colon = at;
        while (colon < stop && raw[colon] != ':') colon++;
        if (colon < stop && header_name_eq(raw + at, colon - at, name, nn)) {
            size_t v = colon + 1;
            while (v < stop && (raw[v] == ' ' || raw[v] == '\t')) v++;
            size_t vn = stop - v;
            if (vn < cap) { if (vn) memcpy(out, raw + v, vn); found = vn; }
            break;
        }
        at = end + 1;
    }
    free(raw);
    return found;
}

size_t bm_http_why(uint64_t h, uint8_t *out, size_t cap) {
    BMRequest *q = req_of(h); if (!q) return 0;
    char tiny[384];
    AcquireSRWLockShared(&q->lock);
    memcpy(tiny, q->why, sizeof(tiny));
    tiny[sizeof(tiny) - 1] = 0;
    ReleaseSRWLockShared(&q->lock);
    size_t n = strlen(tiny);
    if (!n || n > cap) return 0;
    memcpy(out, tiny, n);
    return n;
}

size_t bm_http_take(uint64_t h, uint8_t *out, size_t cap) {
    BMRequest *q = req_of(h); if (!q) return 0;
    AcquireSRWLockExclusive(&q->lock);
    size_t avail = q->len - q->taken;
    size_t n = avail < cap ? avail : cap;
    if (n) memcpy(out, q->data + q->taken, n);
    q->taken += n;
    if (q->taken == q->len) { q->len = 0; q->taken = 0; }
    ReleaseSRWLockExclusive(&q->lock);
    return n;
}

void bm_http_wait(uint64_t h, uint32_t ms) {
    BMRequest *q = req_of(h); if (!q) return;
    AcquireSRWLockExclusive(&q->lock);
    if (!q->done && q->len == q->taken) {
        SleepConditionVariableSRW(&q->cv, &q->lock, ms == 0 ? INFINITE : ms, 0);
    }
    ReleaseSRWLockExclusive(&q->lock);
}

void bm_http_drop(uint64_t h) {
    BMRequest *q = req_of(h); if (!q) return;
    HINTERNET req = NULL;
    AcquireSRWLockExclusive(&q->lock);
    q->cancelled = 1;
    req = q->request;
    q->request = NULL;
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
    if (req) WinHttpCloseHandle(req);
    if (q->thread) { WaitForSingleObject(q->thread, INFINITE); CloseHandle(q->thread); }
    free(q->headers);
    free(q->data);
    free(q);
}

// ---------- WebSocket

typedef struct WsMessage {
    struct WsMessage *next;
    size_t len;
    uint8_t bytes[];
} WsMessage;

typedef struct BMLine {
    SRWLOCK lock;
    CONDITION_VARIABLE cv;
    HINTERNET session, connect, request, ws; // request and ws are published under lock; the rest owned by the thread
    WsMessage *head, *tail;
    uint64_t heard;
    int done, cancelled;
    HANDLE thread;
    wchar_t *start_url;
} BMLine;

static BMLine *line_of(uint64_t h) { return (BMLine *)from_handle(h); }

static void ws_enqueue(BMLine *q, const uint8_t *p, size_t n) {
    WsMessage *m = (WsMessage *)malloc(sizeof(*m) + n);
    if (!m) return;
    m->next = NULL; m->len = n;
    if (n) memcpy(m->bytes, p, n);
    AcquireSRWLockExclusive(&q->lock);
    if (q->tail) q->tail->next = m; else q->head = m;
    q->tail = m;
    q->heard = GetTickCount64();
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
}

static wchar_t *ws_https_url(const wchar_t *u) {
    if (!wcsncmp(u, L"wss://", 6)) {
        size_t n = wcslen(u + 6) + 9;
        wchar_t *r = (wchar_t *)malloc(n * sizeof(wchar_t));
        if (r) swprintf(r, n, L"https://%ls", u + 6);
        return r;
    }
    if (!wcsncmp(u, L"ws://", 5)) {
        size_t n = wcslen(u + 5) + 8;
        wchar_t *r = (wchar_t *)malloc(n * sizeof(wchar_t));
        if (r) swprintf(r, n, L"http://%ls", u + 5);
        return r;
    }
    return _wcsdup(u);
}

static unsigned __stdcall ws_thread(void *arg) {
    BMLine *q = (BMLine *)arg;
    wchar_t *wurl = q->start_url;
    q->start_url = NULL;
    HINTERNET session = NULL, connect = NULL, req = NULL, ws = NULL;

    URL_COMPONENTS uc; memset(&uc, 0, sizeof(uc)); uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.lpszHostName || uc.dwHostNameLength == 0) goto end;
    int secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    {
        wchar_t *host = (wchar_t *)malloc(((size_t)uc.dwHostNameLength + 1) * sizeof(wchar_t));
        size_t pl = (size_t)uc.dwUrlPathLength + (size_t)uc.dwExtraInfoLength;
        wchar_t *path = (wchar_t *)malloc((pl + 2) * sizeof(wchar_t));
        if (!host || !path) { free(host); free(path); goto end; }
        memcpy(host, uc.lpszHostName, (size_t)uc.dwHostNameLength * sizeof(wchar_t));
        host[uc.dwHostNameLength] = 0;
        if (pl) {
            memcpy(path, uc.lpszUrlPath, pl * sizeof(wchar_t));
            path[pl] = 0;
        } else wcscpy(path, L"/");

        session = WinHttpOpen(L"Bloodify/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!session) session = WinHttpOpen(L"Bloodify/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (session) {
            DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
            WinHttpSetOption(session, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof(features));
            DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            WinHttpSetOption(session, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
            WinHttpSetTimeouts(session, 15000, 15000, 15000, 15000);
            connect = WinHttpConnect(session, host, uc.nPort, 0);
        }
        if (connect) {
            req = WinHttpOpenRequest(connect, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                     secure ? WINHTTP_FLAG_SECURE : 0);
        }
        free(host); free(path);
    }
    if (!req) goto end;
    AcquireSRWLockExclusive(&q->lock);
    if (q->cancelled) { ReleaseSRWLockExclusive(&q->lock); goto end; }
    q->request = req;
    ReleaseSRWLockExclusive(&q->lock);

    if (!WinHttpSetOption(req, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0)) goto end;
    if (!WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto end;
    if (!WinHttpReceiveResponse(req, NULL)) goto end;
    ws = WinHttpWebSocketCompleteUpgrade(req, 0);

    {
        HINTERNET mine = NULL;
        AcquireSRWLockExclusive(&q->lock);
        if (q->request == req) { q->request = NULL; mine = req; }
        ReleaseSRWLockExclusive(&q->lock);
        if (mine) WinHttpCloseHandle(mine);
        req = NULL;
    }
    if (!ws) goto end;
    AcquireSRWLockExclusive(&q->lock);
    if (q->cancelled) { ReleaseSRWLockExclusive(&q->lock); WinHttpCloseHandle(ws); ws = NULL; goto end; }
    q->ws = ws;
    ReleaseSRWLockExclusive(&q->lock);

    for (;;) {
        uint8_t buf[16384];
        uint8_t *whole = NULL; size_t whole_len = 0, whole_cap = 0;
        int finishing = 0, closed = 0;
        for (;;) {
            DWORD got = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type = WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE;
            DWORD rc = WinHttpWebSocketReceive(ws, buf, sizeof(buf), &got, &type);
            if (rc != ERROR_SUCCESS) { closed = 1; break; }
            if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) { closed = 1; break; }
            if (got) {
                if (whole_len + got > whole_cap) {
                    size_t cap = whole_cap ? whole_cap : 65536;
                    while (cap < whole_len + got) cap *= 2;
                    if (cap > (32u << 20)) { closed = 1; break; }
                    uint8_t *more = (uint8_t *)realloc(whole, cap);
                    if (!more) { closed = 1; break; }
                    whole = more; whole_cap = cap;
                }
                memcpy(whole + whole_len, buf, got);
                whole_len += got;
            }
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) {
                finishing = 1; break;
            }
        }
        if (finishing) {
            ws_enqueue(q, whole, whole_len);
            free(whole);
            if (closed) break;
        } else {
            free(whole);
            break;
        }
    }

end:
    {
        HINTERNET mine = NULL;
        AcquireSRWLockExclusive(&q->lock);
        if (req && q->request == req) { q->request = NULL; mine = req; }
        ReleaseSRWLockExclusive(&q->lock);
        if (mine) WinHttpCloseHandle(mine);
    }
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
    AcquireSRWLockExclusive(&q->lock);
    if (q->ws) { WinHttpCloseHandle(q->ws); q->ws = NULL; }
    q->done = 1;
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
    free(wurl);
    return 0;
}

uint64_t bm_ws_start(const uint8_t *url, size_t un) {
    wchar_t *raw = wide_z(url, un);
    if (!raw) return 0;
    // WinHttpCrackUrl only knows http/https, so wss/ws are checked in their https/http spelling.
    wchar_t *wurl = ws_https_url(raw);
    free(raw);
    if (!wurl) return 0;
    URL_COMPONENTS uc; memset(&uc, 0, sizeof(uc)); uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc) || !uc.lpszHostName || uc.dwHostNameLength == 0) { free(wurl); return 0; }
    BMLine *q = (BMLine *)calloc(1, sizeof(*q));
    if (!q) { free(wurl); return 0; }
    InitializeSRWLock(&q->lock);
    InitializeConditionVariable(&q->cv);
    q->heard = GetTickCount64();
    q->start_url = wurl;
    q->thread = (HANDLE)_beginthreadex(NULL, 0, ws_thread, q, 0, NULL);
    if (!q->thread) { free(wurl); free(q); return 0; }
    return make_handle(q);
}

int64_t bm_ws_size(uint64_t h) {
    BMLine *q = line_of(h); if (!q) return -2;
    AcquireSRWLockShared(&q->lock);
    int64_t n = q->head ? (int64_t)q->head->len : q->done ? -2 : -1;
    ReleaseSRWLockShared(&q->lock);
    return n;
}

size_t bm_ws_take(uint64_t h, uint8_t *out, size_t cap) {
    BMLine *q = line_of(h); if (!q) return 0;
    AcquireSRWLockExclusive(&q->lock);
    size_t n = 0;
    if (q->head) {
        WsMessage *m = q->head;
        n = m->len < cap ? m->len : cap;
        if (n) memcpy(out, m->bytes, n);
        q->head = m->next;
        if (!q->head) q->tail = NULL;
        free(m);
    }
    ReleaseSRWLockExclusive(&q->lock);
    return n;
}

void bm_ws_send(uint64_t h, const uint8_t *p, size_t n) {
    BMLine *q = line_of(h); if (!q) return;
    AcquireSRWLockExclusive(&q->lock);
    if (q->ws && !q->done) {
        if (WinHttpWebSocketSend(q->ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE, (PVOID)p, (DWORD)n) != ERROR_SUCCESS) {
            q->cancelled = 1;
        }
        q->heard = GetTickCount64();
    }
    ReleaseSRWLockExclusive(&q->lock);
}

int64_t bm_ws_ping(uint64_t h, int32_t send) {
    (void)send; // WinHTTP's WebSocket API has no protocol ping; silence is measured from traffic.
    BMLine *q = line_of(h); if (!q) return 0;
    AcquireSRWLockShared(&q->lock);
    uint64_t now = GetTickCount64();
    int64_t ms = now >= q->heard ? (int64_t)(now - q->heard) : 0;
    ReleaseSRWLockShared(&q->lock);
    return ms;
}

void bm_ws_drop(uint64_t h) {
    BMLine *q = line_of(h); if (!q) return;
    HINTERNET ws = NULL, req = NULL;
    AcquireSRWLockExclusive(&q->lock);
    q->cancelled = 1;
    ws = q->ws; q->ws = NULL;
    req = q->request; q->request = NULL;
    WakeAllConditionVariable(&q->cv);
    ReleaseSRWLockExclusive(&q->lock);
    if (ws) WinHttpCloseHandle(ws);
    if (req) WinHttpCloseHandle(req);
    if (q->thread) { WaitForSingleObject(q->thread, INFINITE); CloseHandle(q->thread); }
    for (WsMessage *m = q->head; m;) { WsMessage *n = m->next; free(m); m = n; }
    free(q);
}

// ---------- vault: one DPAPI-protected file per service/account in LocalAppData\Bloodify

#define KEY_NOT_FOUND (-25300)
#define KEY_TOO_SMALL (-25299)

static int ensure_dir_w(const wchar_t *path) {
    wchar_t tmp[1024];
    if (wcslen(path) >= 1024) return 0;
    wcscpy(tmp, path);
    for (wchar_t *p = tmp + 3; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t saved = *p; *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = saved;
        }
    }
    if (CreateDirectoryW(tmp, NULL) || GetLastError() == ERROR_ALREADY_EXISTS) return 1;
    DWORD a = GetFileAttributesW(tmp);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static int vault_dir(wchar_t *out, size_t cap) {
    wchar_t base[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        n = GetEnvironmentVariableW(L"USERPROFILE", base, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) return 0;
        if (swprintf(out, cap, L"%ls\\AppData\\Local\\Bloodify", base) < 0) return 0;
    } else if (swprintf(out, cap, L"%ls\\Bloodify", base) < 0) return 0;
    return 1;
}

static int vault_path(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, wchar_t *out, size_t cap) {
    wchar_t dir[MAX_PATH];
    if (!vault_dir(dir, MAX_PATH)) return 0;
    if (!ensure_dir_w(dir)) return 0;
    // Hex keeps arbitrary service/account bytes safe as a filename.
    size_t max = sn * 2 + an * 2 + 16;
    wchar_t *name = (wchar_t *)malloc(max * sizeof(wchar_t));
    if (!name) return 0;
    size_t k = 0;
    name[k++] = L'v'; name[k++] = L'-';
    for (size_t i = 0; i < sn; i++) { name[k++] = L"0123456789abcdef"[s[i] >> 4]; name[k++] = L"0123456789abcdef"[s[i] & 15]; }
    name[k++] = L'-';
    for (size_t i = 0; i < an; i++) { name[k++] = L"0123456789abcdef"[a[i] >> 4]; name[k++] = L"0123456789abcdef"[a[i] & 15]; }
    wcscpy(name + k, L".bin");
    int ok = swprintf(out, cap, L"%ls\\%ls", dir, name) >= 0;
    free(name);
    return ok;
}

int32_t bm_key_set(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, const uint8_t *d, size_t dn, int32_t quiet) {
    (void)quiet;
    wchar_t path[1024], tmp[1024];
    if (!vault_path(s, sn, a, an, path, 1024)) return -1;
    swprintf(tmp, 1024, L"%ls.tmp", path);
    DATA_BLOB in = { (DWORD)dn, (BYTE *)(d ? d : (const uint8_t *)"") }, enc = { 0, NULL };
    if (!CryptProtectData(&in, L"Bloodify", NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &enc)) return -2;
    HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, NULL);
    if (f == INVALID_HANDLE_VALUE) { LocalFree(enc.pbData); return -3; }
    DWORD wrote = 0;
    int ok = WriteFile(f, enc.pbData, enc.cbData, &wrote, NULL) && wrote == enc.cbData;
    FlushFileBuffers(f);
    CloseHandle(f);
    LocalFree(enc.pbData);
    if (!ok) { DeleteFileW(tmp); return -4; }
    if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { DeleteFileW(tmp); return -5; }
    return 0;
}

int32_t bm_key_get(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, uint8_t *out, size_t cap, uint64_t *n, int32_t quiet) {
    (void)quiet;
    wchar_t path[1024];
    if (!vault_path(s, sn, a, an, path, 1024)) return -1;
    HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? KEY_NOT_FOUND : -1;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(f, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (4 << 20)) { CloseHandle(f); return KEY_NOT_FOUND; }
    DWORD len = (DWORD)sz.QuadPart, got = 0;
    BYTE *raw = (BYTE *)malloc(len);
    if (!raw) { CloseHandle(f); return -1; }
    int ok = ReadFile(f, raw, len, &got, NULL) && got == len;
    CloseHandle(f);
    if (!ok) { free(raw); return -1; }
    DATA_BLOB in = { len, raw }, dec = { 0, NULL };
    int un = CryptUnprotectData(&in, NULL, NULL, NULL, NULL, CRYPTPROTECT_UI_FORBIDDEN, &dec);
    free(raw);
    if (!un) return -1;
    if (dec.cbData > cap) { LocalFree(dec.pbData); return KEY_TOO_SMALL; }
    memcpy(out, dec.pbData, dec.cbData);
    *n = dec.cbData;
    LocalFree(dec.pbData);
    return 0;
}

int32_t bm_key_delete(const uint8_t *s, size_t sn, const uint8_t *a, size_t an, int32_t quiet) {
    (void)quiet;
    wchar_t path[1024];
    if (!vault_path(s, sn, a, an, path, 1024)) return -1;
    if (DeleteFileW(path)) return 0;
    DWORD e = GetLastError();
    return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? KEY_NOT_FOUND : -1;
}

size_t bm_os_version(uint8_t *out, size_t cap) {
    typedef LONG (WINAPI *RtlGetVersionFn)(PRTL_OSVERSIONINFOW);
    RTL_OSVERSIONINFOW v; memset(&v, 0, sizeof(v)); v.dwOSVersionInfoSize = sizeof(v);
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionFn fn = nt ? (RtlGetVersionFn)(void *)GetProcAddress(nt, "RtlGetVersion") : NULL;
    if (!fn || fn(&v) != 0) {
        v.dwMajorVersion = 10; v.dwMinorVersion = 0; v.dwBuildNumber = 0;
    }
    char s[64];
    int n = snprintf(s, sizeof(s), "%lu.%lu.%lu", (unsigned long)v.dwMajorVersion, (unsigned long)v.dwMinorVersion, (unsigned long)v.dwBuildNumber);
    if (n <= 0 || (size_t)n > cap) return 0;
    memcpy(out, s, (size_t)n);
    return (size_t)n;
}

// ---------- cache files

#define PATH_CAP 32767

typedef struct BMFile BMFile;

typedef struct DiskTask {
    struct DiskTask *next;
    int barrier;
    int note_put;
    HANDLE done_event;
    BMFile *file;
    uint64_t at, mark_at;
    uint8_t *data, *mark;
    size_t n, mn;
    wchar_t *folder, *name;
} DiskTask;

struct BMFile {
    HANDLE file;
    wchar_t *folder, *name;
    uint64_t most, own;
    volatile LONG64 waiting; // bytes queued for disk
    volatile LONG refused;
    volatile LONG refs;
};

static SRWLOCK disk_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE disk_cv = CONDITION_VARIABLE_INIT;
static DiskTask *disk_head, *disk_tail;
static int disk_started, disk_busy;
static INIT_ONCE disk_once = INIT_ONCE_STATIC_INIT;
static HANDLE disk_thread;

static int is_ours(const char *n) {
    size_t len = strlen(n);
    if (len != 45) return 0;
    for (int i = 0; i < 40; i++) {
        char c = n[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return !strcmp(n + 40, ".song") || !strcmp(n + 40, ".fact") || !strcmp(n + 40, ".temp");
}

static int is_ours_w(const wchar_t *n) {
    char tiny[64];
    int k = WideCharToMultiByte(CP_UTF8, 0, n, -1, tiny, sizeof(tiny), NULL, NULL);
    return k > 0 && is_ours(tiny);
}

typedef struct Kept {
    wchar_t name[64];
    uint64_t size;
    FILETIME used;
} Kept;

static int older(const void *a, const void *b) {
    const Kept *x = (const Kept *)a, *y = (const Kept *)b;
    LONG c = CompareFileTime(&x->used, &y->used);
    return c < 0 ? -1 : c > 0 ? 1 : 0;
}

static uint64_t file_cost(const wchar_t *path, uint64_t sz) {
    DWORD hi = 0;
    DWORD lo = GetCompressedFileSizeW(path, &hi);
    uint64_t disk = ((uint64_t)hi << 32) | lo;
    if (lo == INVALID_FILE_SIZE && GetLastError() != NO_ERROR) disk = 0;
    return disk > sz ? disk : sz;
}

static uint64_t look(const wchar_t *folder, uint64_t most, const wchar_t *spare, uint64_t own) {
    wchar_t pattern[PATH_CAP];
    if (swprintf(pattern, PATH_CAP, L"%ls\\*", folder) < 0) return 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    Kept *all = NULL; size_t n = 0, room = 0;
    uint64_t sum = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!is_ours_w(fd.cFileName)) continue;
        wchar_t path[PATH_CAP];
        if (swprintf(path, PATH_CAP, L"%ls\\%ls", folder, fd.cFileName) < 0) continue;
        if (n == room) {
            size_t nr = room * 2 + 64;
            Kept *more = (Kept *)realloc(all, nr * sizeof(Kept));
            if (!more) break;
            all = more; room = nr;
        }
        uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        wcscpy(all[n].name, fd.cFileName);
        all[n].size = (spare && !wcscmp(spare, fd.cFileName)) ? own : file_cost(path, sz);
        all[n].used = fd.ftLastWriteTime;
        sum += all[n++].size;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (sum > most) {
        qsort(all, n, sizeof(Kept), older);
        for (size_t i = 0; i < n && sum > most; i++) {
            if (spare && !wcscmp(spare, all[i].name)) continue;
            wchar_t path[PATH_CAP];
            if (swprintf(path, PATH_CAP, L"%ls\\%ls", folder, all[i].name) < 0) continue;
            if (DeleteFileW(path)) sum -= all[i].size;
        }
    }
    free(all);
    return sum;
}

static int path_for(const wchar_t *folder, const wchar_t *name, wchar_t *out, size_t cap) {
    return swprintf(out, cap, L"%ls\\%ls", folder, name) >= 0;
}

static void file_release(BMFile *f) {
    if (InterlockedDecrement(&f->refs) == 0) {
        if (f->file != INVALID_HANDLE_VALUE) CloseHandle(f->file);
        free(f->folder); free(f->name); free(f);
    }
}

static int put_at(HANDLE file, const uint8_t *p, size_t n, uint64_t at) {
    size_t done = 0;
    while (done < n) {
        DWORD chunk = (DWORD)((n - done) > (1u << 30) ? (1u << 30) : (n - done)), wrote = 0;
        OVERLAPPED ov; memset(&ov, 0, sizeof(ov));
        uint64_t off = at + done;
        ov.Offset = (DWORD)(off & 0xffffffffu); ov.OffsetHigh = (DWORD)(off >> 32);
        if (!WriteFile(file, p + done, chunk, &wrote, &ov) || wrote == 0) return 0;
        done += wrote;
    }
    return 1;
}

static int read_at(HANDLE file, uint8_t *out, size_t n, uint64_t at) {
    size_t got = 0;
    while (got < n) {
        DWORD chunk = (DWORD)((n - got) > (1u << 30) ? (1u << 30) : (n - got)), k = 0;
        OVERLAPPED ov; memset(&ov, 0, sizeof(ov));
        uint64_t off = at + got;
        ov.Offset = (DWORD)(off & 0xffffffffu); ov.OffsetHigh = (DWORD)(off >> 32);
        if (!ReadFile(file, out + got, chunk, &k, &ov) || k == 0) return 0;
        got += k;
    }
    return 1;
}

static void touch_file(HANDLE file) {
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    SetFileTime(file, NULL, NULL, &ft);
}

static void run_put(DiskTask *t) {
    BMFile *f = t->file;
    if (InterlockedCompareExchange(&f->refused, 0, 0)) return;
    static uint64_t used, since;
    static wchar_t where[PATH_CAP];
    uint64_t margin = f->most / 8; if (margin > (8u << 20)) margin = 8u << 20;
    uint64_t end = t->at + t->n;
    uint64_t own = end ? (end + 16383) / 16384 * 16384 : 0;
    if (own < f->own) own = f->own;
    uint64_t more = own - f->own;
    uint64_t limit = f->most > margin ? f->most - margin : 0;
    if (!where[0] || wcscmp(where, f->folder) || since >= (4u << 20) || used + more > limit) {
        uint64_t all = look(f->folder, limit, f->name, own);
        used = all > more ? all - more : 0;
        since = 0;
        wcscpy(where, f->folder);
        BY_HANDLE_FILE_INFORMATION bi;
        int low = !GetFileInformationByHandle(f->file, &bi) || bi.nNumberOfLinks == 0;
        ULARGE_INTEGER avail, total, freeb;
        if (!low && !GetDiskFreeSpaceExW(f->folder, &avail, &total, &freeb)) low = 1;
        if (!low && avail.QuadPart < 500000000ull) low = 1;
        if (low || used + more > limit) InterlockedExchange(&f->refused, 1);
    }
    if (!InterlockedCompareExchange(&f->refused, 0, 0)) {
        if (put_at(f->file, t->data, t->n, t->at) && put_at(f->file, t->mark, t->mn, t->mark_at)) {
            used += more;
            f->own = own;
            since += t->n;
        } else {
            InterlockedExchange(&f->refused, 1);
        }
    }
}

static void run_note_put(DiskTask *t) {
    if (!ensure_dir_w(t->folder)) return;
    wchar_t target[PATH_CAP], temp[PATH_CAP];
    if (!path_for(t->folder, t->name, target, PATH_CAP)) return;
    swprintf(temp, PATH_CAP, L"%ls\\%08lx%08lx%016llx.temp", t->folder, GetCurrentProcessId(), GetCurrentThreadId(), (unsigned long long)GetTickCount64());
    HANDLE f = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN, NULL);
    if (f == INVALID_HANDLE_VALUE) return;
    int whole = put_at(f, t->data, t->n, 0);
    CloseHandle(f);
    if (!whole || !MoveFileExW(temp, target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) DeleteFileW(temp);
}

static unsigned __stdcall disk_thread_main(void *arg) {
    (void)arg;
    for (;;) {
        AcquireSRWLockExclusive(&disk_lock);
        while (!disk_head) SleepConditionVariableSRW(&disk_cv, &disk_lock, INFINITE, 0);
        DiskTask *t = disk_head;
        disk_head = t->next; if (!disk_head) disk_tail = NULL;
        disk_busy = 1;
        ReleaseSRWLockExclusive(&disk_lock);

        if (t->barrier) {
            if (t->done_event) SetEvent(t->done_event);
        } else if (t->note_put) {
            run_note_put(t);
        } else {
            run_put(t);
            InterlockedExchangeAdd64(&t->file->waiting, -(LONG64)t->n);
            file_release(t->file);
        }
        free(t->data); free(t->mark); free(t->folder); free(t->name); free(t);

        AcquireSRWLockExclusive(&disk_lock);
        if (!disk_head) disk_busy = 0;
        WakeAllConditionVariable(&disk_cv);
        ReleaseSRWLockExclusive(&disk_lock);
    }
    return 0;
}

static BOOL CALLBACK disk_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    disk_thread = (HANDLE)_beginthreadex(NULL, 0, disk_thread_main, NULL, 0, NULL);
    disk_started = disk_thread != NULL;
    return TRUE;
}

static int disk_ensure(void) { InitOnceExecuteOnce(&disk_once, disk_init, NULL, NULL); return disk_started; }

static void disk_push(DiskTask *t) {
    AcquireSRWLockExclusive(&disk_lock);
    t->next = NULL;
    if (disk_tail) disk_tail->next = t; else disk_head = t;
    disk_tail = t;
    WakeConditionVariable(&disk_cv);
    ReleaseSRWLockExclusive(&disk_lock);
}

static void disk_drain(void) {
    AcquireSRWLockExclusive(&disk_lock);
    while (disk_head || disk_busy) SleepConditionVariableSRW(&disk_cv, &disk_lock, INFINITE, 0);
    ReleaseSRWLockExclusive(&disk_lock);
}

uint64_t bm_disk_open(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint64_t most, int32_t afresh) {
    char ntiny[64];
    if (nn >= sizeof(ntiny)) return 0;
    memcpy(ntiny, name, nn); ntiny[nn] = 0;
    if (!fn || !is_ours(ntiny)) return 0;
    wchar_t *wfolder = wide_z(folder, fn), *wname = wide_z(name, nn);
    if (!wfolder || !wname) { free(wfolder); free(wname); return 0; }
    if (!ensure_dir_w(wfolder)) { free(wfolder); free(wname); return 0; }
    wchar_t path[PATH_CAP];
    if (!path_for(wfolder, wname, path, PATH_CAP)) { free(wfolder); free(wname); return 0; }
    if (afresh) DeleteFileW(path);
    HANDLE f = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, NULL);
    if (f == INVALID_HANDLE_VALUE) { free(wfolder); free(wname); return 0; }
    touch_file(f);
    BMFile *bf = (BMFile *)calloc(1, sizeof(*bf));
    if (!bf) { CloseHandle(f); free(wfolder); free(wname); return 0; }
    bf->file = f; bf->folder = wfolder; bf->name = wname; bf->most = most; bf->refs = 1;
    LARGE_INTEGER sz; uint64_t size = GetFileSizeEx(f, &sz) ? (uint64_t)sz.QuadPart : 0;
    bf->own = file_cost(path, size);
    return make_handle(bf);
}

uint64_t bm_disk_length(uint64_t h) {
    BMFile *f = (BMFile *)from_handle(h); if (!f) return 0;
    LARGE_INTEGER sz;
    return GetFileSizeEx(f->file, &sz) ? (uint64_t)sz.QuadPart : 0;
}

int32_t bm_disk_get(uint64_t h, uint64_t at, uint8_t *out, size_t n) {
    BMFile *f = (BMFile *)from_handle(h); if (!f) return 0;
    return read_at(f->file, out, n, at) ? 1 : 0;
}

int32_t bm_disk_put(uint64_t h, uint64_t at, const uint8_t *data, size_t n, uint64_t mark_at, const uint8_t *mark, size_t mn) {
    BMFile *f = (BMFile *)from_handle(h); if (!f) return 0;
    if (InterlockedCompareExchange(&f->refused, 0, 0) ||
        InterlockedCompareExchange64(&f->waiting, 0, 0) > (1 << 20) || !disk_ensure()) return 0;
    DiskTask *t = (DiskTask *)calloc(1, sizeof(*t));
    if (!t) return 0;
    t->data = (uint8_t *)malloc(n ? n : 1);
    t->mark = (uint8_t *)malloc(mn ? mn : 1);
    if (!t->data || !t->mark) { free(t->data); free(t->mark); free(t); return 0; }
    if (n) memcpy(t->data, data, n);
    if (mn) memcpy(t->mark, mark, mn);
    t->n = n; t->mn = mn; t->at = at; t->mark_at = mark_at; t->file = f;
    InterlockedIncrement(&f->refs);
    InterlockedExchangeAdd64(&f->waiting, (LONG64)n);
    disk_push(t);
    return 1;
}

int32_t bm_disk_state(uint64_t h) {
    BMFile *f = (BMFile *)from_handle(h); if (!f) return 2;
    return InterlockedCompareExchange64(&f->waiting, 0, 0) ? 1 : InterlockedCompareExchange(&f->refused, 0, 0) ? 2 : 0;
}

void bm_disk_close(uint64_t h) {
    BMFile *f = (BMFile *)from_handle(h); if (!f) return;
    file_release(f);
}

size_t bm_disk_note(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, uint8_t *out, size_t cap) {
    char ntiny[64];
    if (nn >= sizeof(ntiny)) return 0;
    memcpy(ntiny, name, nn); ntiny[nn] = 0;
    if (!fn || !is_ours(ntiny)) return 0;
    wchar_t *wfolder = wide_z(folder, fn), *wname = wide_z(name, nn);
    if (!wfolder || !wname) { free(wfolder); free(wname); return 0; }
    wchar_t path[PATH_CAP];
    size_t got = 0;
    if (path_for(wfolder, wname, path, PATH_CAP)) {
        HANDLE f = CreateFileW(path, GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && (uint64_t)sz.QuadPart <= cap) {
                if (read_at(f, out, (size_t)sz.QuadPart, 0)) got = (size_t)sz.QuadPart;
                touch_file(f);
            }
            CloseHandle(f);
        }
    }
    free(wfolder); free(wname);
    return got;
}

void bm_disk_note_put(const uint8_t *folder, size_t fn, const uint8_t *name, size_t nn, const uint8_t *data, size_t n) {
    char ntiny[64];
    if (nn >= sizeof(ntiny)) return;
    memcpy(ntiny, name, nn); ntiny[nn] = 0;
    if (!fn || !is_ours(ntiny) || !disk_ensure()) return;
    DiskTask *t = (DiskTask *)calloc(1, sizeof(*t));
    if (!t) return;
    t->note_put = 1;
    t->data = (uint8_t *)malloc(n ? n : 1);
    if (!t->data || !(t->folder = wide_z(folder, fn)) || !(t->name = wide_z(name, nn))) {
        free(t->data); free(t->folder); free(t->name); free(t); return;
    }
    if (n) memcpy(t->data, data, n);
    t->n = n;
    disk_push(t);
}

uint64_t bm_disk_size(const uint8_t *folder, size_t fn) {
    wchar_t *wfolder = wide_z(folder, fn);
    if (!wfolder) return 0;
    uint64_t n = look(wfolder, UINT64_MAX, NULL, 0);
    free(wfolder);
    return n;
}

void bm_disk_clear(const uint8_t *folder, size_t fn) {
    wchar_t *wfolder = wide_z(folder, fn);
    if (!wfolder) return;
    if (disk_ensure()) {
        DiskTask *t = (DiskTask *)calloc(1, sizeof(*t));
        if (t) { t->barrier = 1; disk_push(t); disk_drain(); }
    }
    look(wfolder, 0, NULL, 0);
    free(wfolder);
}
