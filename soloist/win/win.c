// Runs a program with pipes of its own. Its lines come as they are written, no secret need stand among its
// arguments, and it ends with us: closing the pipe hangs it up, and a job object takes the rest when we exit.
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <process.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

typedef struct ChildIo {
    int32_t fd;
    int32_t pid;
    HANDLE rd; // child's stdout/stderr
    HANDLE wr; // child's stdin
} ChildIo;

typedef struct Proc {
    int32_t pid;
    HANDLE h;
} Proc;

#define MAX_CHILDREN 64
static SRWLOCK lock = SRWLOCK_INIT;
static ChildIo ios[MAX_CHILDREN];
static Proc procs[MAX_CHILDREN];
static int32_t next_fd = 100;
static INIT_ONCE job_once = INIT_ONCE_STATIC_INIT;
static HANDLE job;

static BOOL CALLBACK make_job(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    job = CreateJobObjectW(NULL, NULL);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
        memset(&li, 0, sizeof(li));
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    return TRUE;
}

static wchar_t *wide_n(const uint8_t *p, size_t n) {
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
    return w;
}

// Append one argument to a Windows command line, quoted the way CommandLineToArgvW reads it.
static int add_quoted(wchar_t **buf, size_t *len, size_t *cap, const wchar_t *a) {
    size_t need = wcslen(a) * 2 + 4;
    if (*len + need + 1 > *cap) {
        size_t nc = *cap ? *cap * 2 : 256;
        while (nc < *len + need + 1) nc *= 2;
        wchar_t *more = (wchar_t *)realloc(*buf, nc * sizeof(wchar_t));
        if (!more) return 0;
        *buf = more; *cap = nc;
    }
    int quote = !*a || wcspbrk(a, L" \t\n\v\"") != NULL;
    if (*len) (*buf)[(*len)++] = L' ';
    if (!quote) {
        wcscpy(*buf + *len, a);
        *len += wcslen(a);
        return 1;
    }
    (*buf)[(*len)++] = L'"';
    for (const wchar_t *p = a;; p++) {
        size_t slashes = 0;
        while (*p == L'\\') { slashes++; p++; }
        if (!*p) {
            for (size_t k = 0; k < slashes * 2; k++) (*buf)[(*len)++] = L'\\';
            break;
        }
        if (*p == L'"') {
            for (size_t k = 0; k < slashes * 2 + 1; k++) (*buf)[(*len)++] = L'\\';
            (*buf)[(*len)++] = L'"';
        } else {
            for (size_t k = 0; k < slashes; k++) (*buf)[(*len)++] = L'\\';
            (*buf)[(*len)++] = *p;
        }
    }
    (*buf)[(*len)++] = L'"';
    (*buf)[*len] = 0;
    return 1;
}

// words: the program and its arguments, each ended by a 0. Answers the process, and its pipe in fd; -1 on failure.
int32_t so_start(const uint8_t *words, size_t n, int32_t *fd) {
    if (!words || !n || words[n - 1] != 0) return -1;
    wchar_t *args[64];
    int argc = 0;
    for (size_t i = 0; i < n && argc < 63;) {
        size_t l = strlen((const char *)words + i);
        if (i + l >= n) break;
        args[argc] = wide_n(words + i, l);
        if (!args[argc]) break;
        argc++;
        i += l + 1;
    }
    args[argc] = NULL;
    if (argc == 0) return -1;

    wchar_t *cmd = NULL; size_t cmd_len = 0, cmd_cap = 0;
    int ok = 1;
    for (int i = 0; i < argc; i++) if (!add_quoted(&cmd, &cmd_len, &cmd_cap, args[i])) { ok = 0; break; }
    for (int i = 0; i < argc; i++) free(args[i]);
    if (!ok) { free(cmd); return -1; }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) {
        if (in_r) CloseHandle(in_r); if (in_w) CloseHandle(in_w);
        if (out_r) CloseHandle(out_r); if (out_w) CloseHandle(out_w);
        free(cmd);
        return -1;
    }
    // Only the child's two pipe ends travel across CreateProcess; the parent's ends stay private.
    HANDLE inherit[2] = { in_r, out_w };
    SIZE_T attr_size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
    LPPROC_THREAD_ATTRIBUTE_LIST attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(attr_size);
    if (!attrs || !InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
        !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof(inherit), NULL, NULL)) {
        if (attrs) { DeleteProcThreadAttributeList(attrs); free(attrs); }
        CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w); free(cmd);
        return -1;
    }

    STARTUPINFOEXW si;
    memset(&si, 0, sizeof(si));
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.StartupInfo.wShowWindow = SW_HIDE;
    si.StartupInfo.hStdInput = in_r;
    si.StartupInfo.hStdOutput = out_w;
    si.StartupInfo.hStdError = out_w;
    si.lpAttributeList = attrs;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW | CREATE_SUSPENDED;
    BOOL made = CreateProcessW(args[0], cmd, NULL, NULL, TRUE, flags, NULL, NULL, &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(attrs);
    free(attrs);
    CloseHandle(in_r); // child's copies
    CloseHandle(out_w);
    free(cmd);
    if (!made) {
        CloseHandle(in_w); CloseHandle(out_r);
        return -1;
    }
    InitOnceExecuteOnce(&job_once, make_job, NULL, NULL);
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);

    int32_t got_fd = -1, got_pid = (int32_t)pi.dwProcessId;
    AcquireSRWLockExclusive(&lock);
    int slot = -1, pslot = -1;
    for (int i = 0; i < MAX_CHILDREN; i++) if (ios[i].fd == 0) { slot = i; break; }
    for (int i = 0; i < MAX_CHILDREN; i++) if (!procs[i].h) { pslot = i; break; }
    if (slot >= 0 && pslot >= 0) {
        got_fd = next_fd++;
        if (next_fd < 100) next_fd = 100;
        ios[slot].fd = got_fd; ios[slot].pid = got_pid;
        ios[slot].rd = out_r; ios[slot].wr = in_w;
        procs[pslot].pid = got_pid; procs[pslot].h = pi.hProcess;
        out_r = NULL; in_w = NULL; pi.hProcess = NULL;
    }
    ReleaseSRWLockExclusive(&lock);
    if (got_fd < 0) TerminateProcess(pi.hProcess, 1);
    if (pi.hProcess) CloseHandle(pi.hProcess);
    if (out_r) CloseHandle(out_r);
    if (in_w) CloseHandle(in_w);
    if (got_fd < 0) return -1;
    if (fd) *fd = got_fd;
    return got_pid;
}

size_t so_read(int32_t fd, uint8_t *out, size_t cap) {
    HANDLE rd = NULL;
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (ios[i].fd == fd) { rd = ios[i].rd; break; }
    ReleaseSRWLockShared(&lock);
    if (!rd || !cap) return 0;
    DWORD avail = 0;
    if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) || avail == 0) return 0;
    DWORD want = (DWORD)(avail < cap ? avail : cap), got = 0;
    if (!ReadFile(rd, out, want, &got, NULL)) return 0;
    return (size_t)got;
}

int32_t so_write(int32_t fd, const uint8_t *p, size_t n) {
    HANDLE wr = NULL;
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (ios[i].fd == fd) { wr = ios[i].wr; break; }
    ReleaseSRWLockShared(&lock);
    if (!wr) return 0;
    size_t done = 0;
    while (done < n) {
        DWORD chunk = (DWORD)((n - done) > (1u << 30) ? (1u << 30) : (n - done)), wrote = 0;
        if (!WriteFile(wr, p + done, chunk, &wrote, NULL) || wrote == 0) return 0;
        done += wrote;
    }
    return 1;
}

void so_close(int32_t fd) {
    ChildIo io; memset(&io, 0, sizeof(io));
    Proc pr; memset(&pr, 0, sizeof(pr));
    AcquireSRWLockExclusive(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (ios[i].fd == fd) { io = ios[i]; ios[i].fd = 0; ios[i].rd = ios[i].wr = NULL; break; }
    if (io.fd) {
        for (int i = 0; i < MAX_CHILDREN; i++) if (procs[i].h && procs[i].pid == io.pid) { pr = procs[i]; procs[i].h = NULL; procs[i].pid = 0; break; }
    }
    ReleaseSRWLockExclusive(&lock);
    // Closing the terminal hung the child up on macOS; if it still runs, end it the same way.
    if (pr.h) {
        if (WaitForSingleObject(pr.h, 0) == WAIT_TIMEOUT) TerminateProcess(pr.h, 15);
        CloseHandle(pr.h);
    }
    if (io.rd) CloseHandle(io.rd);
    if (io.wr) CloseHandle(io.wr);
}

// -1 while it runs, else its exit code.
int32_t so_ended(int32_t pid) {
    HANDLE h = NULL;
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (procs[i].h && procs[i].pid == pid) { h = procs[i].h; break; }
    ReleaseSRWLockShared(&lock);
    int opened = 0;
    if (!h) {
        h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h) return 255;
        opened = 1;
    }
    int32_t r = -1;
    if (WaitForSingleObject(h, 0) != WAIT_TIMEOUT) {
        DWORD code = 255;
        if (GetExitCodeProcess(h, &code) && code != STILL_ACTIVE) r = (int32_t)code;
        else r = 255;
    }
    if (opened) CloseHandle(h);
    return r;
}

void so_kill(int32_t pid, int32_t sig) {
    if (pid <= 1) return;
    HANDLE h = NULL; int opened = 0;
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (procs[i].h && procs[i].pid == pid) { h = procs[i].h; break; }
    ReleaseSRWLockShared(&lock);
    if (!h) {
        h = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)pid);
        if (!h) return;
        opened = 1;
    }
    TerminateProcess(h, sig == 9 ? 9 : 15);
    if (opened) CloseHandle(h);
}

// Whether that process runs the program at path, which must be a real path.
int32_t so_runs(int32_t pid, const uint8_t *path, size_t n) {
    if (pid <= 1 || !path || !n) return 0;
    HANDLE h = NULL; int opened = 0;
    AcquireSRWLockShared(&lock);
    for (int i = 0; i < MAX_CHILDREN; i++) if (procs[i].h && procs[i].pid == pid) { h = procs[i].h; break; }
    ReleaseSRWLockShared(&lock);
    if (!h) {
        h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
        if (!h) return 0;
        opened = 1;
    }
    wchar_t img[32768];
    DWORD cap = 32768;
    int r = 0;
    if (QueryFullProcessImageNameW(h, 0, img, &cap)) {
        wchar_t *want = wide_n(path, n);
        if (want && !_wcsicmp(img, want)) r = 1;
        free(want);
    }
    if (opened) CloseHandle(h);
    return r;
}

// Whether the program at path carries a valid Authenticode signature of Spotify AB's, as Windows checks it.
int32_t so_verify(const uint8_t *path, size_t n) {
    if (!path || !n) return 0;
    wchar_t *wpath = wide_n(path, n);
    if (!wpath) return 0;
    int32_t ok = 0;
    WINTRUST_FILE_INFO fi;
    memset(&fi, 0, sizeof(fi));
    fi.cbStruct = sizeof(fi);
    fi.pcwszFilePath = wpath;
    WINTRUST_DATA wd;
    memset(&wd, 0, sizeof(wd));
    wd.cbStruct = sizeof(wd);
    wd.dwUIChoice = WTD_UI_NONE;
    wd.fdwRevocationChecks = WTD_REVOKE_NONE;
    wd.dwUnionChoice = WTD_CHOICE_FILE;
    wd.pFile = &fi;
    wd.dwStateAction = WTD_STATEACTION_VERIFY;
    GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    LONG r = WinVerifyTrust(NULL, &policy, &wd);
    if (r == ERROR_SUCCESS) {
        HCERTSTORE store = NULL;
        HCRYPTMSG msg = NULL;
        DWORD enc = 0, content = 0, fmt = 0;
        if (CryptQueryObject(CERT_QUERY_OBJECT_FILE, wpath, CERT_QUERY_CONTENT_FLAG_PKCS7_SIGNED_EMBED,
                             CERT_QUERY_FORMAT_FLAG_BINARY, 0, &enc, &content, &fmt, &store, &msg, NULL)) {
            DWORD size = 0;
            if (msg) CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, NULL, &size);
            if (size > 0) {
                PCMSG_SIGNER_INFO si = (PCMSG_SIGNER_INFO)malloc(size);
                if (si && CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, si, &size)) {
                    CERT_INFO ci;
                    memset(&ci, 0, sizeof(ci));
                    ci.Issuer = si->Issuer;
                    ci.SerialNumber = si->SerialNumber;
                    PCCERT_CONTEXT cert = CertFindCertificateInStore(store, X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0,
                                                                     CERT_FIND_SUBJECT_CERT, &ci, NULL);
                    if (cert) {
                        wchar_t cn[256], org[256];
                        DWORD cn_n = CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void *)szOID_COMMON_NAME, cn, 256);
                        DWORD org_n = CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void *)szOID_ORGANIZATION_NAME, org, 256);
                        if (cn_n > 1 && org_n > 1 && !wcscmp(cn, L"Spotify AB") && !wcscmp(org, L"Spotify AB")) ok = 1;
                        CertFreeCertificateContext(cert);
                    }
                    free(si);
                }
            }
        }
        if (msg) CryptMsgClose(msg);
        if (store) CertCloseStore(store, 0);
    }
    wd.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(NULL, &policy, &wd);
    free(wpath);
    return ok;
}
