// Another process's sound can't be taken here yet: every try fails, and Soloist is heard by itself.
#include "sound_mac.h"
#include <string.h>
struct sm_tap *sm_tap_new(int32_t pid, bool mute) { (void)pid; (void)mute; return NULL; }
void sm_tap_free(struct sm_tap *t) { (void)t; }
uint64_t sm_tap_read(struct sm_tap *t, float *out, size_t samples) { (void)t; (void)out; (void)samples; return 0; }
void sm_tap_state(struct sm_tap *t, struct sm_tap_state *out) { (void)t; memset(out, 0, sizeof *out); }
void sm_tap_put(struct sm_tap *t, const float *in, size_t samples) { (void)t; (void)in; (void)samples; }
