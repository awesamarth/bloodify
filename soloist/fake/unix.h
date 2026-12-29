// What the pretended Soloist needs of a Unix, on Windows.
#pragma once
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <direct.h>
#include <io.h>
#include <process.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define PLATFORM "windows/x86_64"
#define F_OK 0
#define SIGHUP 101
#define SIGPIPE 102
#define SIGKILL 103
#define strcasestr(a, b) stristr_(a, b)
#define mkdir(p, m) _mkdir(p)
#define getpid _getpid
#define access _access
#define unlink _unlink
#define fopen(p, m) fopen_(p, m)
// Only sockets are read and written.
#define read(s, p, n) recv(s, (char *)(p), (int)(n), 0)
#define write(s, p, n) send(s, (const char *)(p), (int)(n), 0)
#define close(s) closesocket(s)
#define gettimeofday(t, z) now_(t)
#define signal(s, f) signal_(s, f)
#define raise(s) TerminateProcess(GetCurrentProcess(), 0xC0000005)
typedef intptr_t ssize_t;

// As it is, without another kind of line end.
static FILE *fopen_(const char *p, const char *m) { char b[4]; snprintf(b, sizeof b, "%sb", m); return _fsopen(p, b, _SH_DENYNO); }
static void now_(struct timeval *t) { FILETIME f; GetSystemTimeAsFileTime(&f); uint64_t n = ((uint64_t)f.dwHighDateTime << 32 | f.dwLowDateTime) / 10 - 11644473600000000ull; t->tv_sec = (long)(n / 1000000); t->tv_usec = (long)(n % 1000000); }
static char *stristr_(char *a, const char *b) { for (; *a; a++) if (!_strnicmp(a, b, strlen(b))) return a; return NULL; }
static void sha1(const char *p, size_t n, unsigned char *d) { BCryptHash(BCRYPT_SHA1_ALG_HANDLE, NULL, 0, (PUCHAR)p, (ULONG)n, d, 20); }
static int is_locked(const char *p) { return CreateFileA(p, GENERIC_WRITE, 0, NULL, OPEN_ALWAYS, 0, NULL) == INVALID_HANDLE_VALUE; }
// Ctrl-C is what asks it to end.
static void (*asked_)(int);
static BOOL WINAPI ctrl_(DWORD what) { (void)what; if (asked_) asked_(SIGTERM); return TRUE; }
static void signal_(int s, void (*f)(int)) {
    WSADATA w;
    if (s == SIGTERM) { asked_ = f; SetConsoleCtrlHandler(ctrl_, TRUE); }
    if (s == SIGPIPE) WSAStartup(MAKEWORD(2, 2), &w);
}
