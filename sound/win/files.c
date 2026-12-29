// Sound files as stereo f32 at 44.1 kHz: WAV, AAC and ALAC through Windows (Media Foundation), MP3 and FLAC through dr_libs,
// as Windows tells their length and finds a place in them only roughly.
//
// All of them decode at the file's own rate. The change of rate is ours: each of our frames is worked out from the
// frames around its place in the file, so that a seek finds the very same samples as reading up to there.
#include "../mac/sound_mac.h"
#include <windows.h>
#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_OGG
#define DRFLAC_API static
#define DRFLAC_PRIVATE static
#include "dr/dr_flac.h"
#define DR_MP3_IMPLEMENTATION
#define DRMP3_API static
#define DRMP3_PRIVATE static
#include "dr/dr_mp3.h"
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <propvarutil.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define RATE 44100
#define MOST_CHANNELS 32
#define WIDTH 32     // zero crossings of the filter to each side
#define KEEP 65536   // frames of the file at hand
#define PIECE 4096   // frames decoded at once by dr_libs
#define RUN_UP 8192  // read again and thrown away after a jump, so that the decoder has settled

struct sm_file {
    IMFSourceReader *reader; // one of these three
    drflac *flac;
    drmp3 *mp3;
    drmp3_seek_point *places;
    uint8_t *raw; // `PIECE` frames of dr_libs
    uint32_t channels, bits;
    bool is_float;
    int64_t rate, native_frames, length, at;
    float mix[MOST_CHANNELS][2];
    // The file's frames `from` to `from + count`, already stereo; the next that is decoded comes behind them.
    float *kept;
    int64_t from, count;
    bool ended;
    // Only when the file has another rate than ours: `up` filters of `2 * half` numbers, one for each place between frames.
    int64_t up, down, half;
    float *filter;
};

static int64_t gcd(int64_t a, int64_t b) {
    while (b) { int64_t t = a % b; a = b; b = t; }
    return a;
}

// How loud each speaker of a surround file is on our left and right. Quieter, so that all at once can't pass full scale.
static void plan_mix(struct sm_file *f, uint32_t mask) {
    if (f->channels == 1) { f->mix[0][0] = f->mix[0][1] = 1; return; }
    if (!mask && f->channels == 6) mask = 0x3F;
    const float half = 0.70710678f;
    float total[2] = {0, 0};
    uint32_t c = 0;
    for (uint32_t bit = 1; bit && c < f->channels; bit <<= 1) {
        if (!(mask & bit)) continue;
        float l = 0, r = 0;
        switch (bit) {
        case 0x1: l = 1; break;
        case 0x2: r = 1; break;
        case 0x4: case 0x100: l = r = half; break;
        case 0x10: case 0x40: case 0x200: l = half; break;
        case 0x20: case 0x80: case 0x400: r = half; break;
        default: break; // the deep one, and those above
        }
        f->mix[c][0] = l; f->mix[c][1] = r;
        total[0] += l; total[1] += r;
        c++;
    }
    if (c < f->channels || total[0] == 0 || total[1] == 0) {
        // No layout: the first two are nearly always left and right.
        memset(f->mix, 0, sizeof f->mix);
        f->mix[0][0] = f->mix[1][1] = 1;
        return;
    }
    float most = total[0] > total[1] ? total[0] : total[1];
    for (c = 0; c < f->channels; c++) { f->mix[c][0] /= most; f->mix[c][1] /= most; }
}

static double bessel(double x) {
    double sum = 1, term = 1;
    for (int k = 1; k < 40; k++) { term *= x / (2 * k) * (x / (2 * k)); sum += term; }
    return sum;
}
static bool plan_filter(struct sm_file *f) {
    int64_t d = gcd(f->rate, RATE);
    f->up = RATE / d;
    f->down = f->rate / d;
    const double pi = 3.14159265358979323846, beta = 10;
    double narrow = f->down > f->up ? (double)f->up / (double)f->down : 1, cut = 0.95 * narrow;
    f->half = (int64_t)ceil(WIDTH / narrow);
    f->filter = malloc((size_t)(f->up * f->half * 2) * sizeof(float));
    if (!f->filter) return false;
    for (int64_t p = 0; p < f->up; p++) {
        float *row = f->filter + p * f->half * 2;
        double sum = 0;
        for (int pass = 0; pass < 2; pass++) for (int64_t k = 0; k < 2 * f->half; k++) {
            double t = (double)(k - f->half + 1) - (double)p / (double)f->up, x = t / (double)f->half;
            double v = fabs(x) >= 1 ? 0 : (t == 0 ? cut : sin(pi * cut * t) / (pi * t)) * bessel(beta * sqrt(1 - x * x)) / bessel(beta);
            if (pass) row[k] = (float)(v / sum); else sum += v;
        }
    }
    return true;
}

static uint32_t letters(const GUID *g) {
    if (IsEqualGUID(g, &MFAudioFormat_MP3)) return 0x2E6D7033;
    if (IsEqualGUID(g, &MFAudioFormat_AAC) || IsEqualGUID(g, &MFAudioFormat_ADTS)) return 0x61616320;
    // The MP4 reader names ALAC by its four letters, others by its number.
    if (IsEqualGUID(g, &MFAudioFormat_ALAC) || g->Data1 == 0x63616C61 || g->Data1 == 0x616C6163) return 0x616C6163;
    if (IsEqualGUID(g, &MFAudioFormat_FLAC)) return 0x666C6163;
    if (IsEqualGUID(g, &MFAudioFormat_PCM) || IsEqualGUID(g, &MFAudioFormat_Float)) return 0x6C70636D;
    return 0;
}

#define SOUND ((DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM)
static UINT32 number(IMFMediaType *t, const GUID *key) { UINT32 v = 0; return SUCCEEDED(IMFMediaType_GetUINT32(t, key, &v)) ? v : 0; }

// Asks for plain samples at the file's own rate: as they are when it has whole numbers, else as f32.
static HRESULT ask_for(struct sm_file *f, const GUID *kind, uint32_t bits) {
    IMFMediaType *t = NULL;
    HRESULT e = MFCreateMediaType(&t);
    if (SUCCEEDED(e)) e = IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
    if (SUCCEEDED(e)) e = IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, kind);
    if (SUCCEEDED(e) && bits) e = IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, bits);
    if (SUCCEEDED(e)) e = IMFSourceReader_SetCurrentMediaType(f->reader, SOUND, NULL, t);
    if (t) IMFMediaType_Release(t);
    return e;
}

static HRESULT set_up_windows(struct sm_file *f, struct sm_file_info *info, uint32_t *mask) {
    IMFMediaType *t = NULL;
    GUID kind;
    HRESULT e = IMFSourceReader_SetStreamSelection(f->reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (SUCCEEDED(e)) e = IMFSourceReader_SetStreamSelection(f->reader, SOUND, TRUE);
    if (SUCCEEDED(e)) e = IMFSourceReader_GetNativeMediaType(f->reader, SOUND, 0, &t);
    if (SUCCEEDED(e)) e = IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &kind);
    if (FAILED(e)) { if (t) IMFMediaType_Release(t); return e; }
    info->format = letters(&kind);
    info->bits = info->format == 0x2E6D7033 || info->format == 0x61616320 ? 0 : number(t, &MF_MT_AUDIO_BITS_PER_SAMPLE);
    info->bit_rate = number(t, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND) * 8;
    IMFMediaType_Release(t);
    t = NULL;
    // What is made of whole numbers comes as such, untouched by any converter of Windows'.
    e = info->bits && !IsEqualGUID(&kind, &MFAudioFormat_Float) ? ask_for(f, &MFAudioFormat_PCM, info->bits) : ask_for(f, &MFAudioFormat_Float, 0);
    if (FAILED(e)) e = ask_for(f, &MFAudioFormat_PCM, 0);
    if (SUCCEEDED(e)) e = IMFSourceReader_GetCurrentMediaType(f->reader, SOUND, &t);
    if (SUCCEEDED(e)) e = IMFMediaType_GetGUID(t, &MF_MT_SUBTYPE, &kind);
    if (FAILED(e)) { if (t) IMFMediaType_Release(t); return e; }
    f->is_float = IsEqualGUID(&kind, &MFAudioFormat_Float);
    f->bits = number(t, &MF_MT_AUDIO_BITS_PER_SAMPLE);
    f->channels = number(t, &MF_MT_AUDIO_NUM_CHANNELS);
    f->rate = number(t, &MF_MT_AUDIO_SAMPLES_PER_SECOND);
    *mask = number(t, &MF_MT_AUDIO_CHANNEL_MASK);
    IMFMediaType_Release(t);
    if (!f->channels || f->channels > MOST_CHANNELS || f->rate < 1000 || f->rate > 1000000 || (f->is_float ? f->bits != 32 : f->bits != 8 && f->bits != 16 && f->bits != 24 && f->bits != 32)) return MF_E_INVALIDMEDIATYPE;
    PROPVARIANT v;
    PropVariantInit(&v);
    e = IMFSourceReader_GetPresentationAttribute(f->reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &v);
    if (FAILED(e)) return e;
    f->native_frames = (int64_t)((double)v.uhVal.QuadPart * (double)f->rate / 1e7 + 0.5);
    return S_OK;
}

static HRESULT set_up_dr(struct sm_file *f, struct sm_file_info *info) {
    f->is_float = f->mp3 != NULL;
    f->bits = 32;
    f->channels = f->mp3 ? f->mp3->channels : f->flac->channels;
    f->rate = f->mp3 ? f->mp3->sampleRate : f->flac->sampleRate;
    info->format = f->mp3 ? 0x2E6D7033 : 0x666C6163;
    info->bits = f->mp3 ? 0 : f->flac->bitsPerSample;
    if (f->mp3) {
        drmp3_uint64 n = drmp3_get_pcm_frame_count(f->mp3);
        f->native_frames = (int64_t)n;
        // Places to begin from, one a minute: without them every step back would decode from the start.
        drmp3_uint32 many = (drmp3_uint32)(n / ((drmp3_uint64)f->rate * 60) + 1);
        f->places = malloc(many * sizeof *f->places);
        if (f->places && drmp3_calculate_seek_points(f->mp3, &many, f->places)) drmp3_bind_seek_table(f->mp3, many, f->places);
    } else f->native_frames = (int64_t)f->flac->totalPCMFrameCount;
    if (!f->channels || f->channels > MOST_CHANNELS || f->rate < 1000 || f->rate > 1000000) return MF_E_INVALIDMEDIATYPE;
    f->raw = malloc((size_t)PIECE * f->channels * 4);
    return f->raw ? S_OK : E_OUTOFMEMORY;
}

static HRESULT set_up(struct sm_file *f, struct sm_file_info *info) {
    uint32_t mask = 0;
    HRESULT e = f->reader ? set_up_windows(f, info, &mask) : set_up_dr(f, info);
    if (FAILED(e)) return e;
    f->length = (f->native_frames * RATE + f->rate - 1) / f->rate;
    plan_mix(f, mask);
    if (f->rate != RATE && !plan_filter(f)) return E_OUTOFMEMORY;
    f->kept = malloc(KEEP * 2 * sizeof(float));
    if (!f->kept) return E_OUTOFMEMORY;
    info->frames = (uint64_t)f->length;
    info->rate = (double)f->rate;
    info->channels = f->channels;
    return S_OK;
}

static bool media_there(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static HRESULT e;
    BOOL first;
    if (InitOnceBeginInitialize(&once, 0, &first, NULL) && first) {
        e = MFStartup(MF_VERSION, MFSTARTUP_LITE);
        InitOnceComplete(&once, 0, NULL);
    }
    return SUCCEEDED(e);
}

int32_t sm_file_open(const uint8_t *path, size_t len, struct sm_file_info *info, struct sm_file **out) {
    *out = NULL;
    CoInitializeEx(NULL, COINIT_MULTITHREADED); // as often as it likes: it only counts
    int k = len ? MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, NULL, 0) : 0;
    wchar_t *name = calloc((size_t)k + 1, sizeof *name);
    if (!name) return E_OUTOFMEMORY;
    MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, name, k);
    DWORD a = GetFileAttributesW(name);
    if (a == INVALID_FILE_ATTRIBUTES || (a & FILE_ATTRIBUTE_DIRECTORY)) { free(name); return SM_NO_ENTRY; }
    struct sm_file *f = calloc(1, sizeof *f);
    // What the file is stands in its first bytes. "RIFF" and "ftyp" are Windows'; an MP3 may begin with anything.
    uint8_t head[12] = {0};
    HANDLE h = CreateFileW(name, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD got = 0;
    if (h != INVALID_HANDLE_VALUE) { ReadFile(h, head, sizeof head, &got, NULL); CloseHandle(h); }
    HRESULT e = f && got == sizeof head ? S_OK : MF_E_INVALIDMEDIATYPE;
    if (SUCCEEDED(e) && (!memcmp(head, "RIFF", 4) || !memcmp(head + 4, "ftyp", 4))) e = media_there() ? MFCreateSourceReaderFromURL(name, NULL, &f->reader) : E_FAIL;
    else if (SUCCEEDED(e) && !(f->flac = drflac_open_file_w(name, NULL))) {
        f->mp3 = malloc(sizeof *f->mp3);
        if (f->mp3 && !drmp3_init_file_w(f->mp3, name, NULL)) { free(f->mp3); f->mp3 = NULL; }
        if (!f->mp3) e = MF_E_INVALIDMEDIATYPE;
    }
    free(name);
    if (SUCCEEDED(e)) e = set_up(f, info);
    if (FAILED(e)) { sm_file_close(f); return e; }
    *out = f;
    return 0;
}

void sm_file_close(struct sm_file *f) {
    if (!f) return;
    if (f->reader) IMFSourceReader_Release(f->reader);
    if (f->flac) drflac_close(f->flac);
    if (f->mp3) { drmp3_uninit(f->mp3); free(f->mp3); }
    free(f->places);
    free(f->raw);
    free(f->kept);
    free(f->filter);
    free(f);
}

static float sample(const struct sm_file *f, const uint8_t *p) {
    if (f->is_float) { float v; memcpy(&v, p, 4); return v; }
    if (f->bits == 16) return (float)(int16_t)(p[0] | p[1] << 8) / 32768.0f;
    if (f->bits == 24) return (float)((int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24) >> 8) / 8388608.0f;
    if (f->bits == 32) { int32_t v; memcpy(&v, p, 4); return (float)((double)v / 2147483648.0); }
    return ((float)p[0] - 128) / 128.0f;
}

// Puts `len` bytes of samples behind what is kept.
static HRESULT keep(struct sm_file *f, const uint8_t *p, size_t len) {
    uint32_t step = f->bits / 8, frame = step * f->channels;
    int64_t n = (int64_t)(len / frame);
    // The oldest go, but as many as possible stay for the filter and for small steps back.
    if (f->count + n > KEEP) {
        int64_t gone = f->count + n - KEEP / 2;
        if (gone > f->count) gone = f->count;
        memmove(f->kept, f->kept + 2 * gone, (size_t)(f->count - gone) * 8);
        f->from += gone;
        f->count -= gone;
    }
    if (n > KEEP - f->count) return MF_E_BUFFERTOOSMALL;
    for (float *o = f->kept + 2 * f->count, *end = o + 2 * n; o < end; o += 2, p += frame) {
        if (f->channels == 2) { o[0] = sample(f, p); o[1] = sample(f, p + step); continue; }
        o[0] = o[1] = 0;
        for (uint32_t c = 0; c < f->channels; c++) {
            float v = sample(f, p + c * step);
            o[0] += v * f->mix[c][0];
            o[1] += v * f->mix[c][1];
        }
    }
    f->count += n;
    return S_OK;
}

// Decodes the next piece. After a jump Windows says itself where it belongs.
static HRESULT more(struct sm_file *f, bool jumped) {
    if (!f->reader) {
        uint64_t n = f->mp3 ? drmp3_read_pcm_frames_f32(f->mp3, PIECE, (float *)f->raw) : drflac_read_pcm_frames_s32(f->flac, PIECE, (drflac_int32 *)f->raw);
        if (!n) f->ended = true;
        return keep(f, f->raw, (size_t)n * f->channels * 4);
    }
    DWORD flags = 0;
    LONGLONG when = 0;
    IMFSample *s = NULL;
    HRESULT e = IMFSourceReader_ReadSample(f->reader, SOUND, 0, NULL, &flags, &when, &s);
    if (SUCCEEDED(e) && (flags & MF_SOURCE_READERF_ERROR)) e = MF_E_INVALID_STREAM_DATA;
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) f->ended = true;
    if (FAILED(e) || !s) { if (s) IMFSample_Release(s); return e; }
    IMFMediaBuffer *b = NULL;
    BYTE *p = NULL;
    DWORD len = 0;
    e = IMFSample_ConvertToContiguousBuffer(s, &b);
    if (SUCCEEDED(e)) e = IMFMediaBuffer_Lock(b, &p, NULL, &len);
    if (SUCCEEDED(e)) {
        if (jumped) { f->from = (int64_t)((double)when * (double)f->rate / 1e7 + 0.5); f->count = 0; }
        e = keep(f, p, len);
        IMFMediaBuffer_Unlock(b);
    }
    if (b) IMFMediaBuffer_Release(b);
    IMFSample_Release(s);
    return e;
}

static HRESULT jump(struct sm_file *f, int64_t to) {
    if (!f->reader) {
        f->ended = false;
        f->count = 0;
        f->from = to;
        return (f->mp3 ? drmp3_seek_to_pcm_frame(f->mp3, (drmp3_uint64)to) : drflac_seek_to_pcm_frame(f->flac, (drflac_uint64)to)) ? S_OK : MF_E_INVALID_POSITION;
    }
    // Sent elsewhere between a file's last piece and the word that it was the last, Windows waits for ever: so hear it out first.
    while (!f->ended && f->from + f->count + RUN_UP > f->native_frames && SUCCEEDED(more(f, false))) {}
    for (int64_t back = RUN_UP;; back *= 8) {
        int64_t from = to > back ? to - back : 0;
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_I8;
        v.hVal.QuadPart = (LONGLONG)((double)from * 1e7 / (double)f->rate);
        HRESULT e = IMFSourceReader_SetCurrentPosition(f->reader, &GUID_NULL, &v);
        f->ended = false;
        f->count = 0;
        f->from = from;
        while (SUCCEEDED(e) && !f->count && !f->ended) e = more(f, true);
        // It may land behind the place it was sent to: then from further back.
        if (FAILED(e) || f->from <= to || from == 0) return e;
    }
}

// Sees to it that the file's frames `a` to `b` are at hand, as far as there are any.
static HRESULT have(struct sm_file *f, int64_t a, int64_t b) {
    if (a < 0) a = 0;
    if (b > f->native_frames) b = f->native_frames;
    HRESULT e = S_OK;
    if (a < b && (a < f->from || a > f->from + f->count + RUN_UP * 4)) e = jump(f, a);
    while (SUCCEEDED(e) && !f->ended && f->from + f->count < b) e = more(f, false);
    return e;
}

int64_t sm_file_read(struct sm_file *f, float *out, size_t samples) {
    int64_t want = (int64_t)(samples / 2), done = 0;
    if (want > f->length - f->at) want = f->length - f->at;
    while (done < want) {
        int64_t n = want - done < 1024 ? want - done : 1024, at = f->at;
        HRESULT e;
        if (!f->filter) {
            e = have(f, at, at + n);
            if (SUCCEEDED(e)) for (int64_t i = 0; i < n; i++) {
                int64_t k = at + i - f->from;
                bool there = k >= 0 && k < f->count;
                out[2 * (done + i)] = there ? f->kept[2 * k] : 0;
                out[2 * (done + i) + 1] = there ? f->kept[2 * k + 1] : 0;
            }
        } else {
            e = have(f, at * f->down / f->up - f->half, (at + n) * f->down / f->up + f->half + 1);
            if (SUCCEEDED(e)) for (int64_t i = 0; i < n; i++) {
                int64_t place = (at + i) * f->down, k = place / f->up - f->half + 1 - f->from;
                const float *h = f->filter + place % f->up * f->half * 2;
                float l = 0, r = 0;
                for (int64_t j = 0; j < 2 * f->half; j++, k++) if (k >= 0 && k < f->count) { l += h[j] * f->kept[2 * k]; r += h[j] * f->kept[2 * k + 1]; }
                out[2 * (done + i)] = l;
                out[2 * (done + i) + 1] = r;
            }
        }
        if (FAILED(e)) return done ? done : -(int64_t)(e & 0x7FFFFFFF);
        done += n;
        f->at += n;
    }
    return done;
}

int32_t sm_file_seek(struct sm_file *f, uint64_t to) {
    f->at = to > (uint64_t)f->length ? f->length : (int64_t)to;
    return 0;
}
