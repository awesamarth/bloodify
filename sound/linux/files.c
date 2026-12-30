// Sound files through the `ffmpeg` and `ffprobe` programs: any format they read, as stereo f32 at 44.1 kHz. They are run,
// not linked, as every distribution has another version of their libraries.
#define _GNU_SOURCE
#include "sound_mac.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define RATE 44100.0
// One channel goes to both sides as it is; ffmpeg by itself would make it quieter.
#define RESAMPLE "aresample=44100:osf=flt:filter_size=64:cutoff=0.95"
extern char **environ;

struct sm_file {
    char *url;    // "file:" and the path, so that no name is taken for an option or an address
    int64_t length;
    pid_t pid;
    int fd;
    uint8_t part[8]; // of a frame that came in two
    size_t parts;
    bool mono;
    int64_t left; // frames until the end
    bool sure;    // the length is no guess, as it may be for an MP3
};

static int run(char *const argv[], pid_t *pid) {
    int p[2];
    if (pipe2(p, O_CLOEXEC)) return -1;
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    posix_spawn_file_actions_addopen(&a, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&a, p[1], 1);
    posix_spawn_file_actions_addopen(&a, 2, "/dev/null", O_WRONLY, 0);
    // Whatever we ignore, it must end when nobody reads any more.
    posix_spawnattr_t t;
    sigset_t none, usual;
    sigemptyset(&none);
    sigemptyset(&usual);
    sigaddset(&usual, SIGPIPE);
    posix_spawnattr_init(&t);
    posix_spawnattr_setsigmask(&t, &none);
    posix_spawnattr_setsigdefault(&t, &usual);
    posix_spawnattr_setflags(&t, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    int e = posix_spawnp(pid, argv[0], &a, &t, argv, environ);
    posix_spawn_file_actions_destroy(&a);
    posix_spawnattr_destroy(&t);
    close(p[1]);
    if (e) { close(p[0]); return -1; }
    return p[0];
}
static int wait_for(pid_t pid) {
    int s = 0;
    while (waitpid(pid, &s, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(s) ? WEXITSTATUS(s) : -1;
}
static void stop(struct sm_file *f) {
    if (f->fd >= 0) close(f->fd);
    if (f->pid > 0) { kill(f->pid, SIGKILL); wait_for(f->pid); }
    f->fd = -1;
    f->pid = 0;
    f->parts = 0;
}
static int32_t start(struct sm_file *f, uint64_t second) {
    char at[40];
    snprintf(at, sizeof at, "%llu", (unsigned long long)second);
    stop(f);
    f->fd = run((char *[]){ "ffmpeg", "-v", "error", "-nostdin", "-protocol_whitelist", "file", "-ss", at, "-i", f->url, "-map", "0:a:0", "-af", (char *)(f->mono ? RESAMPLE ",pan=stereo|c0=c0|c1=c0" : RESAMPLE ":ochl=stereo:rematrix_maxval=1"), "-f", "f32le", "-ac", "2", "-", NULL }, &f->pid);
    f->left = f->length - (int64_t)second * 44100;
    return f->fd < 0 ? 2 : 0;
}

static bool has(const char *line, const char *name, const char **value) {
    size_t n = strlen(name);
    if (strncmp(line, name, n) || line[n] != '=') return false;
    *value = line + n + 1;
    return true;
}

// Core Audio's four letters for it, which `File.format` reads.
static uint32_t letters(const char *codec) {
    static const struct { const char *name; uint32_t is; } known[] = { { "mp3", '.mp3' }, { "aac", 'aac ' }, { "alac", 'alac' }, { "flac", 'flac' }, { "pcm", 'lpcm' } };
    for (size_t i = 0; i < sizeof known / sizeof *known; i++) if (!strncmp(codec, known[i].name, strlen(known[i].name))) return known[i].is;
    return 0;
}

int32_t sm_file_open(const uint8_t *path, size_t len, struct sm_file_info *info, struct sm_file **out) {
    *out = NULL;
    memset(info, 0, sizeof *info);
    struct sm_file *f = calloc(1, sizeof *f);
    if (!f) return 2;
    f->fd = -1;
    if (memchr(path, 0, len) || asprintf(&f->url, "file:%.*s", (int)len, (const char *)path) < 0) { free(f); return SM_NO_ENTRY; }
    if (access(f->url + 5, R_OK)) { sm_file_close(f); return SM_NO_ENTRY; }
    pid_t pid;
    int fd = run((char *[]){ "ffprobe", "-v", "error", "-protocol_whitelist", "file", "-select_streams", "a:0", "-show_entries", "stream=codec_name,sample_rate,channels,bits_per_raw_sample,bits_per_sample,bit_rate,duration:format=duration,bit_rate", "-of", "default=nw=1", f->url, NULL }, &pid);
    if (fd < 0) { sm_file_close(f); return 2; }
    FILE *in = fdopen(fd, "r");
    double seconds = 0;
    char line[512];
    while (in && fgets(line, sizeof line, in)) {
        const char *v;
        if (has(line, "codec_name", &v)) info->format = letters(v);
        else if (has(line, "sample_rate", &v)) info->rate = atof(v);
        else if (has(line, "channels", &v)) info->channels = (uint32_t)atoi(v);
        else if (has(line, "bits_per_raw_sample", &v) || has(line, "bits_per_sample", &v)) { if (atoi(v) > 0) info->bits = (uint32_t)atoi(v); }
        else if (has(line, "bit_rate", &v)) { if (!info->bit_rate) info->bit_rate = (uint32_t)atoi(v); }
        else if (has(line, "duration", &v)) { if (seconds <= 0) seconds = atof(v); }
    }
    if (in) fclose(in); else close(fd);
    if (wait_for(pid) || info->rate <= 0 || !info->channels) { sm_file_close(f); return 2; }
    f->length = (int64_t)(seconds * RATE + 0.5);
    info->frames = (uint64_t)f->length;
    f->mono = info->channels == 1;
    f->sure = info->format != '.mp3' && f->length > 0;
    int32_t e = start(f, 0);
    if (e) { sm_file_close(f); return e; }
    *out = f;
    return 0;
}
void sm_file_close(struct sm_file *f) {
    if (!f) return;
    stop(f);
    free(f->url);
    free(f);
}
int64_t sm_file_read(struct sm_file *f, float *out, size_t samples) {
    uint8_t *to = (uint8_t *)out;
    size_t want = samples / 2 * 8, got = f->parts;
    // What some codecs pad their last block with is no part of the song.
    if (f->sure && (int64_t)(want / 8) > f->left) want = (size_t)f->left * 8;
    if (f->fd < 0 || !want) return 0;
    memcpy(to, f->part, got);
    while (got < want) {
        ssize_t k = read(f->fd, to + got, want - got);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;
        got += (size_t)k;
    }
    f->parts = got % 8;
    memcpy(f->part, to + got - f->parts, f->parts);
    if (f->sure) f->left -= (int64_t)(got / 8);
    return (int64_t)(got / 8);
}
// ffmpeg rounds a time to a millionth of a second, which may be the frame beside the one asked for. So it begins at a whole
// second, one early for the codecs that need a run-up, and what comes before the frame is thrown away.
int32_t sm_file_seek(struct sm_file *f, uint64_t to) {
    if (f->length > 0 && to > (uint64_t)f->length) to = (uint64_t)f->length;
    uint64_t second = to / 44100;
    if (second) second--;
    int32_t e = start(f, second);
    for (uint64_t left = to - second * 44100; !e && left;) {
        float waste[2048];
        int64_t k = sm_file_read(f, waste, left < 1024 ? left * 2 : 2048);
        if (k <= 0) break;
        left -= (uint64_t)k;
    }
    return e;
}
