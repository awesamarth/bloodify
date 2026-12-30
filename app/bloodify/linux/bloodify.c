// What the window toolkit leaves out, for Linux: media keys and "now playing" (MPRIS), choosing a folder (the desktop's
// portal), the right mouse button, the visuals' pictures. The same calls as mac/bloodify.m; what only a Mac has does nothing.
// All of it is called on the window's thread but bl_wake, bl_visible, bl_browse, bl_step and the textures. D-Bus has a
// thread of its own.
#define _GNU_SOURCE
#include <dbus/dbus.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fontconfig/fontconfig.h>
#include <hb.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xcb/xcb.h>

uint64_t blood_ui_post_event(uint64_t host, uint64_t kind, uint64_t mods, int64_t a, int64_t b);
float blood_ui_ui_scale(uint64_t host);
uint64_t blood_ui_toggle_fullscreen(uint64_t host);
uint64_t blood_linux_image(uint64_t host, uint64_t image, const uint8_t *rgba, uint64_t len, uint64_t w, uint64_t h);
int32_t vl_sheets(uint64_t w, uint64_t h, uint64_t *out, uint64_t n);
void vl_sheet_free(uint64_t id);
void vl_sheet_use(uint64_t id, void (*f)(void *, const uint8_t *, uint32_t, uint32_t), void *x);

extern char **environ;
static _Atomic uint64_t g_host;
static _Atomic bool g_pending;

static double secs(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static char *text(const uint8_t *p, uint64_t n) { char *s = malloc(n + 1); if (!s) abort(); if (n) memcpy(s, p, n); s[n] = 0; return s; }

// One wake at a time is enough: the window looks at everything when it comes round.
void bl_wake(void) {
    uint64_t h = atomic_load(&g_host);
    if (h && !atomic_exchange(&g_pending, true)) blood_ui_post_event(h, 0x5001, 0, 0, 0);
}
void bl_awake(void) { atomic_store(&g_pending, false); }
void bl_host(uint64_t host) { atomic_store(&g_host, host); }
int32_t bl_visible(void) { return 1; }

// ---- what the media keys, the mouse and the folder dialog say, for the window to fetch

typedef struct { int32_t what; double value; } Said;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static Said g_said[64];
static uint32_t g_head, g_tail;
static char *g_paths[64];
static uint32_t g_path_n;

static void say(int32_t what, double value) {
    pthread_mutex_lock(&g_lock);
    if (g_tail - g_head < 64) g_said[g_tail++ % 64] = (Said){ what, value };
    pthread_mutex_unlock(&g_lock);
    bl_wake();
}
int32_t bl_next(double *value) {
    int32_t what = 0;
    pthread_mutex_lock(&g_lock);
    if (g_head != g_tail) { Said s = g_said[g_head++ % 64]; *value = s.value; what = s.what; }
    pthread_mutex_unlock(&g_lock);
    return what;
}
uint64_t bl_path(uint8_t *out, uint64_t room) {
    uint64_t n = 0;
    pthread_mutex_lock(&g_lock);
    if (g_path_n) {
        char *p = g_paths[0];
        memmove(g_paths, g_paths + 1, --g_path_n * sizeof *g_paths);
        n = strlen(p);
        if (n > room) n = 0;
        memcpy(out, p, n);
        free(p);
    }
    pthread_mutex_unlock(&g_lock);
    return n;
}
static void got_path(const char *p) {
    pthread_mutex_lock(&g_lock);
    bool ok = g_path_n < 64;
    if (ok) g_paths[g_path_n++] = strdup(p);
    pthread_mutex_unlock(&g_lock);
    if (ok) say(40, 0);
}

// ---- other programs

static void *reap(void *pid) { while (waitpid((pid_t)(intptr_t)pid, NULL, 0) < 0 && errno == EINTR) {} return NULL; }
static void run(char *const argv[], const char *in, size_t n) {
    int p[2] = { -1, -1 };
    if (in && pipe2(p, O_CLOEXEC)) return;
    posix_spawn_file_actions_t a;
    posix_spawn_file_actions_init(&a);
    if (in) posix_spawn_file_actions_adddup2(&a, p[0], 0);
    else posix_spawn_file_actions_addopen(&a, 0, "/dev/null", O_RDONLY, 0);
    posix_spawnattr_t t;
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_init(&t);
    posix_spawnattr_setsigmask(&t, &none);
    posix_spawnattr_setflags(&t, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSID);
    pid_t pid = 0;
    int e = posix_spawnp(&pid, argv[0], &a, &t, argv, environ);
    posix_spawn_file_actions_destroy(&a);
    posix_spawnattr_destroy(&t);
    if (in) {
        close(p[0]);
        if (!e) while (n) { ssize_t k = write(p[1], in, n); if (k <= 0) break; in += k; n -= (size_t)k; }
        close(p[1]);
    }
    if (!e) { pthread_t w; if (!pthread_create(&w, NULL, reap, (void *)(intptr_t)pid)) pthread_detach(w); }
}
// Only a web page: nothing else is opened, whatever the text says.
void bl_browse(const uint8_t *s, uint64_t n) {
    char *u = text(s, n);
    if (!strncmp(u, "https://", 8)) run((char *[]){ "xdg-open", u, NULL }, NULL, 0);
    free(u);
}
void bl_copy(const uint8_t *s, uint64_t n) {
    if (getenv("WAYLAND_DISPLAY")) run((char *[]){ "wl-copy", "--type", "text/plain;charset=utf-8", NULL }, (const char *)s, n);
    else run((char *[]){ "xclip", "-selection", "clipboard", NULL }, (const char *)s, n);
}
void bl_reveal(const uint8_t *s, uint64_t n) {
    char *p = text(s, n);
    struct stat st;
    if (*p == '/') {
        if (stat(p, &st) || !S_ISDIR(st.st_mode)) { char *c = strrchr(p, '/'); c[c == p] = 0; }
        run((char *[]){ "xdg-open", p, NULL }, NULL, 0);
    }
    free(p);
}

// ---- MPRIS: what the media keys, waybar and playerctl talk to

#define NAME "org.mpris.MediaPlayer2.bloodify"
#define PATH_ "/org/mpris/MediaPlayer2"
#define ROOT "org.mpris.MediaPlayer2"
#define PLAYER "org.mpris.MediaPlayer2.Player"
#define PROPS "org.freedesktop.DBus.Properties"

static DBusConnection *g_bus;
static int g_bus_wake = -1;
static bool g_changed, g_ask_folder;
static struct { char *name, *by, *album, *art; double length, at, since; int32_t state; uint64_t n; } g_now;

static const char ABOUT[] = DBUS_INTROSPECT_1_0_XML_DOCTYPE_DECL_NODE
    "<node><interface name='" ROOT "'><method name='Raise'/><method name='Quit'/><property name='CanQuit' type='b' access='read'/><property name='CanRaise' type='b' access='read'/>"
    "<property name='HasTrackList' type='b' access='read'/><property name='Identity' type='s' access='read'/><property name='DesktopEntry' type='s' access='read'/>"
    "<property name='SupportedUriSchemes' type='as' access='read'/><property name='SupportedMimeTypes' type='as' access='read'/></interface>"
    "<interface name='" PLAYER "'><method name='Next'/><method name='Previous'/><method name='Pause'/><method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
    "<method name='Seek'><arg direction='in' type='x'/></method><method name='SetPosition'><arg direction='in' type='o'/><arg direction='in' type='x'/></method>"
    "<signal name='Seeked'><arg type='x'/></signal><property name='PlaybackStatus' type='s' access='read'/><property name='Rate' type='d' access='read'/>"
    "<property name='Metadata' type='a{sv}' access='read'/><property name='Volume' type='d' access='read'/><property name='Position' type='x' access='read'/>"
    "<property name='MinimumRate' type='d' access='read'/><property name='MaximumRate' type='d' access='read'/><property name='CanGoNext' type='b' access='read'/>"
    "<property name='CanGoPrevious' type='b' access='read'/><property name='CanPlay' type='b' access='read'/><property name='CanPause' type='b' access='read'/>"
    "<property name='CanSeek' type='b' access='read'/><property name='CanControl' type='b' access='read'/></interface>"
    "<interface name='" PROPS "'><method name='Get'><arg direction='in' type='s'/><arg direction='in' type='s'/><arg direction='out' type='v'/></method>"
    "<method name='GetAll'><arg direction='in' type='s'/><arg direction='out' type='a{sv}'/></method>"
    "<signal name='PropertiesChanged'><arg type='s'/><arg type='a{sv}'/><arg type='as'/></signal></interface>"
    "<interface name='org.freedesktop.DBus.Introspectable'><method name='Introspect'><arg direction='out' type='s'/></method></interface></node>";

// D-Bus ends a program that hands it text which is not UTF-8.
static const char *clean(const char *s) { return s && dbus_validate_utf8(s, NULL) ? s : ""; }
static void put(DBusMessageIter *to, int type, const void *v) {
    DBusMessageIter i;
    char sig[2] = { (char)type, 0 };
    dbus_message_iter_open_container(to, DBUS_TYPE_VARIANT, sig, &i);
    dbus_message_iter_append_basic(&i, type, v);
    dbus_message_iter_close_container(to, &i);
}
static void put_list(DBusMessageIter *to, const char *one) {
    DBusMessageIter v, a;
    dbus_message_iter_open_container(to, DBUS_TYPE_VARIANT, "as", &v);
    dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "s", &a);
    if (one) dbus_message_iter_append_basic(&a, DBUS_TYPE_STRING, &one);
    dbus_message_iter_close_container(&v, &a);
    dbus_message_iter_close_container(to, &v);
}
static void entry(DBusMessageIter *dict, const char *key, int type, const void *v) {
    DBusMessageIter e;
    dbus_message_iter_open_container(dict, DBUS_TYPE_DICT_ENTRY, NULL, &e);
    dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &key);
    if (type == 'a') put_list(&e, *(const char *const *)v); else put(&e, type, v);
    dbus_message_iter_close_container(dict, &e);
}
static int64_t position(void) {
    double at = g_now.at + (g_now.state == 1 ? secs() - g_now.since : 0);
    if (at > g_now.length) at = g_now.length;
    return (int64_t)(at * 1e6);
}
static void metadata(DBusMessageIter *to) {
    DBusMessageIter v, d;
    dbus_message_iter_open_container(to, DBUS_TYPE_VARIANT, "a{sv}", &v);
    dbus_message_iter_open_container(&v, DBUS_TYPE_ARRAY, "{sv}", &d);
    char track[64];
    const char *t = "/org/mpris/MediaPlayer2/TrackList/NoTrack";
    if (g_now.state) { snprintf(track, sizeof track, "/com/awesamarth/bloodify/track/%llu", (unsigned long long)g_now.n); t = track; }
    entry(&d, "mpris:trackid", DBUS_TYPE_OBJECT_PATH, &t);
    if (g_now.state) {
        int64_t us = (int64_t)(g_now.length * 1e6);
        const char *name = clean(g_now.name), *by = clean(g_now.by), *album = clean(g_now.album);
        entry(&d, "mpris:length", DBUS_TYPE_INT64, &us);
        entry(&d, "xesam:title", DBUS_TYPE_STRING, &name);
        entry(&d, "xesam:artist", 'a', &by);
        entry(&d, "xesam:album", DBUS_TYPE_STRING, &album);
        if (g_now.art) entry(&d, "mpris:artUrl", DBUS_TYPE_STRING, &g_now.art);
    }
    dbus_message_iter_close_container(&v, &d);
    dbus_message_iter_close_container(to, &v);
}

static const char *const ROOT_PROPS[] = { "CanQuit", "CanRaise", "HasTrackList", "Identity", "DesktopEntry", "SupportedUriSchemes", "SupportedMimeTypes", NULL };
static const char *const PLAYER_PROPS[] = { "PlaybackStatus", "Metadata", "CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek", "CanControl", "Position", "Rate", "MinimumRate", "MaximumRate", "Volume", NULL };

static bool property(DBusMessageIter *to, const char *name) {
    dbus_bool_t yes = TRUE, no = FALSE, on = g_now.state != 0;
    double one = 1;
    if (!strcmp(name, "Metadata")) { metadata(to); return true; }
    if (!strcmp(name, "PlaybackStatus")) { const char *s = g_now.state == 1 ? "Playing" : g_now.state == 2 ? "Paused" : "Stopped"; put(to, DBUS_TYPE_STRING, &s); return true; }
    if (!strcmp(name, "Position")) { int64_t at = position(); put(to, DBUS_TYPE_INT64, &at); return true; }
    if (!strcmp(name, "Identity")) { const char *s = "Bloodify"; put(to, DBUS_TYPE_STRING, &s); return true; }
    if (!strcmp(name, "DesktopEntry")) { const char *s = "bloodify"; put(to, DBUS_TYPE_STRING, &s); return true; }
    if (!strncmp(name, "Supported", 9)) { put_list(to, NULL); return true; }
    if (strstr(name, "Rate") || !strcmp(name, "Volume")) { put(to, DBUS_TYPE_DOUBLE, &one); return true; }
    if (!strcmp(name, "HasTrackList") || !strcmp(name, "CanRaise")) { put(to, DBUS_TYPE_BOOLEAN, &no); return true; }
    if (!strcmp(name, "CanQuit") || !strcmp(name, "CanControl") || !strcmp(name, "CanPlay")) { put(to, DBUS_TYPE_BOOLEAN, &yes); return true; }
    if (!strncmp(name, "Can", 3)) { put(to, DBUS_TYPE_BOOLEAN, &on); return true; }
    return false;
}
static void properties(DBusMessageIter *to, const char *const *names) {
    DBusMessageIter d, e;
    dbus_message_iter_open_container(to, DBUS_TYPE_ARRAY, "{sv}", &d);
    for (; *names; names++) {
        dbus_message_iter_open_container(&d, DBUS_TYPE_DICT_ENTRY, NULL, &e);
        dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, names);
        property(&e, *names);
        dbus_message_iter_close_container(&d, &e);
    }
    dbus_message_iter_close_container(to, &d);
}
static const char *const *names_of(const char *interface) { return !strcmp(interface, ROOT) ? ROOT_PROPS : !strcmp(interface, PLAYER) ? PLAYER_PROPS : NULL; }

// ---- choosing a folder

static char g_request[256]; // the portal's object for our question

static void ask_folder(void) {
    static uint32_t n;
    char token[64];
    snprintf(token, sizeof token, "bloodify%d_%u", getpid(), ++n);
    DBusMessage *m = dbus_message_new_method_call("org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.FileChooser", "OpenFile");
    if (!m) return;
    DBusMessageIter i, d;
    const char *window = "", *title = "Choose folders with songs", *t = token;
    dbus_bool_t yes = TRUE;
    dbus_message_iter_init_append(m, &i);
    dbus_message_iter_append_basic(&i, DBUS_TYPE_STRING, &window);
    dbus_message_iter_append_basic(&i, DBUS_TYPE_STRING, &title);
    dbus_message_iter_open_container(&i, DBUS_TYPE_ARRAY, "{sv}", &d);
    entry(&d, "handle_token", DBUS_TYPE_STRING, &t);
    entry(&d, "directory", DBUS_TYPE_BOOLEAN, &yes);
    entry(&d, "multiple", DBUS_TYPE_BOOLEAN, &yes);
    dbus_message_iter_close_container(&i, &d);
    // Where the answer will come from is known beforehand, so it can't come too early.
    char who[128];
    snprintf(who, sizeof who, "%s", dbus_bus_get_unique_name(g_bus) + 1);
    for (char *c = who; *c; c++) if (*c == '.') *c = '_';
    snprintf(g_request, sizeof g_request, "/org/freedesktop/portal/desktop/request/%s/%s", who, token);
    dbus_message_set_no_reply(m, TRUE);
    dbus_connection_send(g_bus, m, NULL);
    dbus_message_unref(m);
}
// "file:///a%20b" as a path.
static void take_uri(const char *u) {
    if (strncmp(u, "file:///", 8)) return;
    char *p = strdup(u + 7), *o = p;
    for (const char *c = p; *c; c++) {
        unsigned x;
        if (*c == '%' && sscanf(c + 1, "%2x", &x) == 1 && x) { *o++ = (char)x; c += 2; } else *o++ = *c;
    }
    *o = 0;
    got_path(p);
    free(p);
}
static void folder_answer(DBusMessage *m) {
    DBusMessageIter i, d, e, v, a;
    if (!dbus_message_iter_init(m, &i) || dbus_message_iter_get_arg_type(&i) != DBUS_TYPE_UINT32) return;
    uint32_t code;
    dbus_message_iter_get_basic(&i, &code);
    if (code || !dbus_message_iter_next(&i) || dbus_message_iter_get_arg_type(&i) != DBUS_TYPE_ARRAY) return;
    for (dbus_message_iter_recurse(&i, &d); dbus_message_iter_get_arg_type(&d) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(&d)) {
        const char *key;
        dbus_message_iter_recurse(&d, &e);
        dbus_message_iter_get_basic(&e, &key);
        dbus_message_iter_next(&e);
        dbus_message_iter_recurse(&e, &v);
        if (strcmp(key, "uris") || dbus_message_iter_get_arg_type(&v) != DBUS_TYPE_ARRAY) continue;
        for (dbus_message_iter_recurse(&v, &a); dbus_message_iter_get_arg_type(&a) == DBUS_TYPE_STRING; dbus_message_iter_next(&a)) {
            const char *u;
            dbus_message_iter_get_basic(&a, &u);
            take_uri(u);
        }
    }
}
void bl_folder(void) {
    pthread_mutex_lock(&g_lock);
    g_ask_folder = true;
    pthread_mutex_unlock(&g_lock);
    uint64_t one = 1;
    if (write(g_bus_wake, &one, 8) < 0) {}
}

// ---- the bus

static DBusHandlerResult on_bus(DBusConnection *c, DBusMessage *m, void *x) {
    (void)x;
    if (dbus_message_is_signal(m, "org.freedesktop.portal.Request", "Response")) {
        if (g_request[0] && dbus_message_has_path(m, g_request)) { g_request[0] = 0; folder_answer(m); }
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (dbus_message_get_type(m) != DBUS_MESSAGE_TYPE_METHOD_CALL || !dbus_message_has_path(m, PATH_)) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    const char *f = dbus_message_get_member(m), *of = dbus_message_get_interface(m);
    DBusMessage *r = NULL;
    DBusMessageIter i;
    if (!of) of = "";
    if (!strcmp(f, "Introspect")) {
        const char *s = ABOUT;
        r = dbus_message_new_method_return(m);
        dbus_message_append_args(r, DBUS_TYPE_STRING, &s, DBUS_TYPE_INVALID);
    } else if (!strcmp(of, PROPS)) {
        const char *in = NULL, *name = NULL;
        pthread_mutex_lock(&g_lock);
        if (!strcmp(f, "Get") && dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &in, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID)) {
            bool known = false;
            for (const char *const *p = names_of(in); p && *p; p++) known |= !strcmp(*p, name);
            if (known) { r = dbus_message_new_method_return(m); dbus_message_iter_init_append(r, &i); property(&i, name); }
        } else if (!strcmp(f, "GetAll") && dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &in, DBUS_TYPE_INVALID) && names_of(in)) {
            r = dbus_message_new_method_return(m);
            dbus_message_iter_init_append(r, &i);
            properties(&i, names_of(in));
        }
        pthread_mutex_unlock(&g_lock);
        if (!r) r = dbus_message_new_error(m, DBUS_ERROR_INVALID_ARGS, "no such property");
    } else {
        static const struct { const char *name; int what; } does[] = { { "PlayPause", 1 }, { "Next", 2 }, { "Previous", 3 }, { "Play", 4 }, { "Pause", 5 }, { "Stop", 5 }, { "Raise", 0 } };
        int64_t us;
        const char *track;
        for (size_t k = 0; k < sizeof does / sizeof *does; k++) if (!strcmp(f, does[k].name)) { if (does[k].what) say(does[k].what, 0); r = dbus_message_new_method_return(m); }
        if (!strcmp(f, "Seek") && dbus_message_get_args(m, NULL, DBUS_TYPE_INT64, &us, DBUS_TYPE_INVALID)) {
            pthread_mutex_lock(&g_lock);
            double to = (double)(position() + us) / 1e6, all = g_now.length;
            pthread_mutex_unlock(&g_lock);
            if (to >= all) say(2, 0); else say(6, to > 0 ? to : 0);
            r = dbus_message_new_method_return(m);
        } else if (!strcmp(f, "SetPosition") && dbus_message_get_args(m, NULL, DBUS_TYPE_OBJECT_PATH, &track, DBUS_TYPE_INT64, &us, DBUS_TYPE_INVALID)) {
            pthread_mutex_lock(&g_lock);
            bool ok = us >= 0 && (double)us / 1e6 <= g_now.length;
            pthread_mutex_unlock(&g_lock);
            if (ok) say(6, (double)us / 1e6);
            r = dbus_message_new_method_return(m);
        } else if (!strcmp(f, "Quit")) { kill(getpid(), SIGTERM); r = dbus_message_new_method_return(m); }
    }
    if (!r) return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    if (!dbus_message_get_no_reply(m)) dbus_connection_send(c, r, NULL);
    dbus_message_unref(r);
    return DBUS_HANDLER_RESULT_HANDLED;
}

static void tell_bus(void) {
    static const char *const what[] = { "PlaybackStatus", "Metadata", "CanGoNext", "CanGoPrevious", "CanPause", "CanSeek", NULL };
    DBusMessage *m = dbus_message_new_signal(PATH_, PROPS, "PropertiesChanged"), *s = dbus_message_new_signal(PATH_, PLAYER, "Seeked");
    DBusMessageIter i, none;
    const char *of = PLAYER;
    dbus_message_iter_init_append(m, &i);
    dbus_message_iter_append_basic(&i, DBUS_TYPE_STRING, &of);
    pthread_mutex_lock(&g_lock);
    properties(&i, what);
    int64_t at = position();
    pthread_mutex_unlock(&g_lock);
    dbus_message_iter_open_container(&i, DBUS_TYPE_ARRAY, "s", &none);
    dbus_message_iter_close_container(&i, &none);
    dbus_message_append_args(s, DBUS_TYPE_INT64, &at, DBUS_TYPE_INVALID);
    dbus_connection_send(g_bus, m, NULL);
    dbus_connection_send(g_bus, s, NULL);
    dbus_message_unref(m);
    dbus_message_unref(s);
}
static void *bus_on(void *x) {
    (void)x;
    int fd = -1;
    dbus_connection_get_unix_fd(g_bus, &fd);
    while (dbus_connection_get_is_connected(g_bus)) {
        while (dbus_connection_dispatch(g_bus) == DBUS_DISPATCH_DATA_REMAINS) {}
        pthread_mutex_lock(&g_lock);
        bool changed = g_changed, folder = g_ask_folder;
        g_changed = g_ask_folder = false;
        pthread_mutex_unlock(&g_lock);
        if (changed) tell_bus();
        if (folder) ask_folder();
        dbus_connection_flush(g_bus);
        struct pollfd f[2] = { { fd, POLLIN, 0 }, { g_bus_wake, POLLIN, 0 } };
        poll(f, 2, -1);
        uint64_t k;
        if (f[1].revents && read(g_bus_wake, &k, 8) < 0) {}
        if (f[0].revents) dbus_connection_read_write(g_bus, 0);
    }
    return NULL;
}

// Takes our name on the bus: 0 when another Bloodify has it.
int32_t bl_alone(void) {
    dbus_threads_init_default();
    g_bus_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    DBusError e;
    dbus_error_init(&e);
    g_bus = dbus_bus_get_private(DBUS_BUS_SESSION, &e);
    dbus_error_free(&e);
    if (!g_bus) return 1; // no bus, no media keys
    dbus_connection_set_exit_on_disconnect(g_bus, FALSE);
    int r = dbus_bus_request_name(g_bus, NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &e);
    dbus_error_free(&e);
    if (r == DBUS_REQUEST_NAME_REPLY_EXISTS) { fprintf(stderr, "Bloodify is running already\n"); return 0; }
    return 1;
}

void bl_now(const uint8_t *name, uint64_t nn, const uint8_t *by, uint64_t bn, const uint8_t *album, uint64_t an, double length, double at, int32_t state) {
    char *a = text(name, nn), *b = text(by, bn), *c = text(album, an);
    pthread_mutex_lock(&g_lock);
    if (!g_now.name || strcmp(g_now.name, a) || strcmp(g_now.by, b) || strcmp(g_now.album, c)) g_now.n++;
    free(g_now.name); free(g_now.by); free(g_now.album);
    g_now.name = a; g_now.by = b; g_now.album = c;
    g_now.length = length; g_now.at = at; g_now.since = secs(); g_now.state = state;
    g_changed = true;
    pthread_mutex_unlock(&g_lock);
    uint64_t one = 1;
    if (g_bus_wake >= 0 && write(g_bus_wake, &one, 8) < 0) {}
}

// The cover as a PNG that is not packed: those who show it read a file.
static uint32_t crc(uint32_t c, const uint8_t *p, size_t n) {
    static uint32_t t[256];
    if (!t[1]) for (uint32_t i = 0; i < 256; i++) { uint32_t v = i; for (int k = 0; k < 8; k++) v = v & 1 ? 0xedb88320u ^ v >> 1 : v >> 1; t[i] = v; }
    for (c = ~c; n--; p++) c = t[(c ^ *p) & 255] ^ c >> 8;
    return ~c;
}
static uint8_t *be(uint8_t *o, uint32_t v) { o[0] = (uint8_t)(v >> 24); o[1] = (uint8_t)(v >> 16); o[2] = (uint8_t)(v >> 8); o[3] = (uint8_t)v; return o + 4; }
static void piece(FILE *f, const char *kind, const uint8_t *p, size_t n) {
    uint8_t b[4];
    fwrite(be(b, (uint32_t)n) - 4, 1, 4, f);
    fwrite(kind, 1, 4, f);
    if (n) fwrite(p, 1, n, f);
    fwrite(be(b, crc(crc(0, (const uint8_t *)kind, 4), p, n)) - 4, 1, 4, f);
}
void bl_art(const uint8_t *rgba, uint64_t n, uint32_t side) {
    static uint32_t turn;
    const char *run_ = getenv("XDG_RUNTIME_DIR");
    if (!run_ || !side || side > 4096 || n != (uint64_t)side * side * 4) return;
    char path[512], *url = NULL;
    // Two names in turns: a bar that sees the same address shows the old picture.
    snprintf(path, sizeof path, "%s/bloodify-cover-%u.png", run_, ++turn % 2);
    size_t row = (size_t)side * 4 + 1;
    uint8_t *z = malloc(side * (row + 5) + 6), *o = z, head[13];
    if (!z) return;
    uint32_t a = 1, b = 0;
    *o++ = 0x78; *o++ = 1;
    for (uint32_t y = 0; y < side; y++) {
        *o++ = y + 1 == side;
        *o++ = (uint8_t)row; *o++ = (uint8_t)(row >> 8); *o++ = (uint8_t)~row; *o++ = (uint8_t)(~row >> 8);
        *o = 0;
        memcpy(o + 1, rgba + (size_t)y * side * 4, row - 1);
        for (size_t i = 0; i < row; i++) { a = (a + o[i]) % 65521; b = (b + a) % 65521; }
        o += row;
    }
    o = be(o, b << 16 | a);
    memcpy(be(be(head, side), side), (uint8_t[]){ 8, 6, 0, 0, 0 }, 5);
    unlink(path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (f) {
        fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
        piece(f, "IHDR", head, 13);
        piece(f, "IDAT", z, (size_t)(o - z));
        piece(f, "IEND", NULL, 0);
        if (!fclose(f) && asprintf(&url, "file://%s", path) > 0) { pthread_mutex_lock(&g_lock); free(g_now.art); g_now.art = url; pthread_mutex_unlock(&g_lock); }
    }
    free(z);
}

// ---- the mouse's other buttons
//
// The toolkit drops all but the left one. So we stand between it and the libraries it hears of them from: a press of the
// right one goes the way of the left, as the toolkit reads it: 4 is down, 5 is up, the place in sixteenths of a point, the
// button from bit 16 on. The two on the side go back and forward.

static double g_x, g_y;
static void button(int which, bool down) {
    uint64_t h = atomic_load(&g_host);
    if (!h) return;
    double k = 16.0 / fmax(blood_ui_ui_scale(h), 0.1);
    if (which == 3) blood_ui_post_event(h, down ? 4 : 5, 1u << 16, lround(g_x * k), lround(g_y * k));
    else if (down && which == 8) say(42, 0);
    else if (down && which == 9) say(43, 0);
}

static struct wl_pointer_listener g_ours;
static const struct wl_pointer_listener *g_theirs;
static void on_enter(void *d, struct wl_pointer *p, uint32_t n, struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) { g_x = wl_fixed_to_double(x); g_y = wl_fixed_to_double(y); g_theirs->enter(d, p, n, s, x, y); }
static void on_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) { g_x = wl_fixed_to_double(x); g_y = wl_fixed_to_double(y); g_theirs->motion(d, p, t, x, y); }
static void on_button(void *d, struct wl_pointer *p, uint32_t n, uint32_t t, uint32_t b, uint32_t s) {
    g_theirs->button(d, p, n, t, b, s);
    if (b == 0x111) button(3, s == 1);
    if (b == 0x113 || b == 0x116) button(8, s == 1);
    if (b == 0x114 || b == 0x115) button(9, s == 1);
}
__attribute__((visibility("default"))) int wl_proxy_add_listener(struct wl_proxy *p, void (**f)(void), void *data) {
    static int (*real)(struct wl_proxy *, void (**)(void), void *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "wl_proxy_add_listener");
    if (!strcmp(wl_proxy_get_class(p), "wl_pointer")) {
        g_theirs = (const struct wl_pointer_listener *)(void *)f;
        g_ours = *g_theirs;
        g_ours.enter = on_enter;
        g_ours.motion = on_motion;
        g_ours.button = on_button;
        f = (void (**)(void))(void *)&g_ours;
    }
    return real(p, f, data);
}
__attribute__((visibility("default"))) xcb_generic_event_t *xcb_poll_for_event(xcb_connection_t *c) {
    static xcb_generic_event_t *(*real)(xcb_connection_t *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "xcb_poll_for_event");
    xcb_generic_event_t *e = real(c);
    uint8_t kind = e ? e->response_type & 0x7f : 0;
    if (kind == XCB_BUTTON_PRESS || kind == XCB_BUTTON_RELEASE) {
        const xcb_button_press_event_t *b = (const xcb_button_press_event_t *)e;
        g_x = b->event_x; g_y = b->event_y;
        if (b->detail == 3 || b->detail == 8 || b->detail == 9) button(b->detail, kind == XCB_BUTTON_PRESS);
    }
    return e;
}

// ---- the window

int32_t bl_setup(uint64_t host) {
    bl_host(host);
    if (g_bus) {
        static const DBusObjectPathVTable table = { .message_function = on_bus };
        dbus_connection_register_object_path(g_bus, PATH_, &table, NULL);
        dbus_connection_add_filter(g_bus, on_bus, NULL, NULL);
        dbus_bus_add_match(g_bus, "type='signal',interface='org.freedesktop.portal.Request',member='Response'", NULL);
        pthread_t t;
        if (!pthread_create(&t, NULL, bus_on, NULL)) pthread_detach(t);
    }
    return 1;
}
void bl_fullscreen(void) { blood_ui_toggle_fullscreen(atomic_load(&g_host)); }
void bl_drag(int32_t twice) { if (twice) bl_fullscreen(); }

int32_t bl_textures(uint64_t w, uint64_t h, uint64_t *out, uint64_t n) { return vl_sheets(w, h, out, n); }
void bl_texture_free(uint64_t t) { if (t) vl_sheet_free(t); }
static void send_off(void *x, const uint8_t *p, uint32_t w, uint32_t h) { *(uint64_t *)x = blood_linux_image(atomic_load(&g_host), 0x80000001u, p, (uint64_t)w * h * 4, w, h); }
// Puts a finished picture into the toolkit's first outside slot.
int32_t bl_picture(uint64_t t) { uint64_t did = 0; vl_sheet_use(t, send_off, &did); return did != 0; }

// ---- itself

int32_t bl_pid(void) { return getpid(); }

// The last steps on the way to a song, and when: any thread may tell one.
static struct { double at; char *what; } g_steps[40];
static uint32_t g_step_n;
void bl_step(const uint8_t *s, uint64_t n) {
    char *t = text(s, n), *from = strstr(t, " ms: ");
    from = from ? from + 5 : t + strspn(t, "+ ");
    pthread_mutex_lock(&g_lock);
    free(g_steps[g_step_n % 40].what);
    g_steps[g_step_n % 40].at = secs();
    g_steps[g_step_n++ % 40].what = strdup(from);
    pthread_mutex_unlock(&g_lock);
    free(t);
}
// Only what helps: no names, no account, no songs.
void bl_details(const uint8_t *why, uint64_t n) {
    char *out = NULL, *w = text(why, n);
    size_t len = 0;
    FILE *f = open_memstream(&out, &len);
    struct utsname u;
    if (f) {
        const char *desk = getenv("XDG_CURRENT_DESKTOP");
        uname(&u);
        fprintf(f, "Bloodify for Linux, %s, %s\n%s\nSteps, in seconds before now:\n", u.release, desk ? desk : "no desktop's name", w);
        double now = secs();
        pthread_mutex_lock(&g_lock);
        for (uint32_t i = g_step_n > 40 ? g_step_n - 40 : 0; i < g_step_n; i++) fprintf(f, "%8.1f  %s\n", now - g_steps[i % 40].at, g_steps[i % 40].what);
        pthread_mutex_unlock(&g_lock);
        fclose(f);
        bl_copy((const uint8_t *)out, len);
        free(out);
    }
    free(w);
}
// Where the fonts lie: beside the program, or in share/bloodify next to its bin. "" when it runs from the sources.
uint64_t bl_resources(uint8_t *out, uint64_t room) {
    char exe[4000], p[4096];
    ssize_t k = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (k <= 0) return 0;
    exe[k] = 0;
    *strrchr(exe, '/') = 0;
    for (int i = 0; i < 2; i++) {
        snprintf(p, sizeof p, "%s%s", exe, i ? "/../share/bloodify" : "/share");
        size_t n = strlen(p);
        char fonts[4200];
        snprintf(fonts, sizeof fonts, "%s/fonts/icons.ttf", p);
        if (!access(fonts, R_OK) && n <= room) { memcpy(out, p, n); return n; }
    }
    return 0;
}
// The toolkit has one font, DejaVu Sans, for all letters that ours lacks, and that one has no Hindi and no Japanese. We
// answer for Fontconfig when it asks for it, and name `world.ttf`, which has.
__attribute__((visibility("default"))) FcPattern *FcFontMatch(FcConfig *c, FcPattern *p, FcResult *r) {
    static FcPattern *(*real)(FcConfig *, FcPattern *, FcResult *);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "FcFontMatch");
    FcChar8 *family = NULL;
    if (FcPatternGetString(p, FC_FAMILY, 0, &family) == FcResultMatch && family && !strcmp((const char *)family, "DejaVu Sans")) {
        char at[4200];
        uint64_t n = bl_resources((uint8_t *)at, 4096);
        snprintf(at + n, sizeof at - n, "%s", n ? "/fonts/world.ttf" : "app/bloodify/linux/fonts/world.ttf");
        if (!access(at, R_OK)) {
            *r = FcResultMatch;
            return FcPatternBuild(NULL, FC_FAMILY, FcTypeString, "DejaVu Sans", FC_FILE, FcTypeString, at, FC_INDEX, FcTypeInteger, 0, (char *)NULL);
        }
    }
    return real(c, p, r);
}

// The toolkit shapes a text as if all of it were of the script that comes first in it: "Tum Hi Ho" and Hindi behind it would
// be Latin, and the Hindi signs would stay apart. Here every stretch of one script is shaped by itself.
__attribute__((visibility("default"))) void hb_shape(hb_font_t *font, hb_buffer_t *b, const hb_feature_t *features, unsigned int n) {
    static void (*real)(hb_font_t *, hb_buffer_t *, const hb_feature_t *, unsigned int);
    if (!real) real = (__typeof__(real))dlsym(RTLD_NEXT, "hb_shape");
    unsigned int len = 0;
    const hb_glyph_info_t *in = hb_buffer_get_glyph_infos(b, &len);
    hb_unicode_funcs_t *u = hb_unicode_funcs_get_default();
    // Marks and signs belong to the letters before them.
    hb_script_t first = HB_SCRIPT_INVALID;
    bool mixed = false;
    for (unsigned int i = 0; i < len && !mixed; i++) {
        if (in[i].codepoint < 0x300 && first == HB_SCRIPT_LATIN) continue;
        hb_script_t s = hb_unicode_script(u, in[i].codepoint);
        if (s == HB_SCRIPT_COMMON || s == HB_SCRIPT_INHERITED || s == HB_SCRIPT_UNKNOWN) continue;
        if (first == HB_SCRIPT_INVALID) first = s; else mixed = s != first;
    }
    if (!mixed) { real(font, b, features, n); return; }
    hb_glyph_info_t *all = malloc(len * sizeof *all);
    hb_buffer_t *part = hb_buffer_create(), *out = hb_buffer_create();
    if (!all || !hb_buffer_allocation_successful(part) || !hb_buffer_allocation_successful(out)) { free(all); hb_buffer_destroy(part); hb_buffer_destroy(out); real(font, b, features, n); return; }
    memcpy(all, in, len * sizeof *all);
    for (unsigned int from = 0, to; from < len; from = to) {
        hb_script_t is = HB_SCRIPT_INVALID;
        for (to = from; to < len; to++) {
            hb_script_t s = hb_unicode_script(u, all[to].codepoint);
            if (s == HB_SCRIPT_COMMON || s == HB_SCRIPT_INHERITED || s == HB_SCRIPT_UNKNOWN) continue;
            if (is == HB_SCRIPT_INVALID) is = s; else if (s != is) break;
        }
        hb_buffer_clear_contents(part);
        for (unsigned int i = from; i < to; i++) hb_buffer_add(part, all[i].codepoint, all[i].cluster);
        hb_buffer_set_content_type(part, HB_BUFFER_CONTENT_TYPE_UNICODE);
        hb_buffer_set_script(part, is);
        hb_direction_t d = hb_script_get_horizontal_direction(is);
        hb_buffer_set_direction(part, d == HB_DIRECTION_INVALID ? HB_DIRECTION_LTR : d);
        hb_buffer_set_language(part, hb_language_get_default());
        real(font, part, features, n);
        hb_buffer_append(out, part, 0, (unsigned int)-1);
    }
    hb_buffer_clear_contents(b);
    hb_buffer_append(b, out, 0, (unsigned int)-1);
    hb_buffer_destroy(part);
    hb_buffer_destroy(out);
    free(all);
}

double bl_memory(void) {
    long all = 0, here = 0, shared = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    if (fscanf(f, "%ld %ld %ld", &all, &here, &shared) != 3) here = shared = 0;
    fclose(f);
    return (double)(here - shared) * (double)sysconf(_SC_PAGESIZE) / 1048576.0;
}
double bl_cpu(void) {
    struct rusage r;
    getrusage(RUSAGE_SELF, &r);
    return (double)(r.ru_utime.tv_sec + r.ru_stime.tv_sec) + (double)(r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e6;
}
void bl_give_back(void) { malloc_trim(0); }
// Everything is saved: the threads that wait for the network need not be waited for.
void bl_leave(void) { _exit(0); }

// ---- what only a Mac has

void bl_before(void) { signal(SIGPIPE, SIG_IGN); }
int32_t bl_follow(void) { return 0; }
int32_t bl_live(void) { return 0; }
void bl_size(double *w, double *h) { *w = *h = 0; }
void bl_lights(int32_t on) { (void)on; }
void bl_hide_pointer(void) {}
void bl_key_watch(void) {}
uint64_t bl_key_copied(uint8_t *out, uint64_t n) { (void)out; (void)n; return 0; }
int32_t bl_still(void) { return 0; }
void bl_busy(int32_t on) { (void)on; }
void bl_playing(void) {}
void bl_line(int32_t what, double at, double total, double wake, double zoom, const uint8_t *font, uint64_t n) { (void)what; (void)at; (void)total; (void)wake; (void)zoom; (void)font; (void)n; }
double bl_pointer_up(void) { return -1; }
