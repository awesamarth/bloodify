// Windows sound behind the same sm_* calls as the Mac: local files through Media Foundation, a speaker
// over waveOut with the Mac's ring and fading behaviour, and a software tap ring (process capture is not
// implemented here, so a real pid reports itself as not open and plays normally).
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#define COBJMACROS
#include "sound_mac.h"
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmsystem.h>
#include <process.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <math.h>

#define RATE 44100

// ---------- local files

#define MOST_CHANNELS 32

struct sm_file {
    IMFSourceReader *reader;
    uint32_t channels;
    float mix[MOST_CHANNELS][2];
    float *pending;
    size_t pending_len, pending_at, pending_cap;
    uint64_t length, at;
    int eof;
    int restart_seek; // compressed or resampled files: seek exactly by decoding from the start
    uint64_t priming, skip_left; // encoder delay to drop before the music starts
};

// How loud each speaker of a surround file is on our left and right, as the Mac's files.c does.
static void channel_gain(uint32_t bit, float *l, float *r) {
    const float half = 0.70710678f;
    switch (bit) {
    case 0x1: *l = 1; break;            // front left
    case 0x2: *r = 1; break;            // front right
    case 0x4: *l = *r = half; break;    // front centre
    case 0x10: case 0x200: *l = half; break;   // back left, side left
    case 0x20: case 0x400: *r = half; break;   // back right, side right
    case 0x40: *l = half; break;        // front left of centre
    case 0x80: *r = half; break;        // front right of centre
    case 0x100: *l = *r = 0.5f; break;  // back centre
    default: break;                     // low frequency and what we don't know
    }
}

static void plan_mix(struct sm_file *f, uint32_t mask) {
    memset(f->mix, 0, sizeof(f->mix));
    if (f->channels == 1) { f->mix[0][0] = f->mix[0][1] = 1; return; }
    if (f->channels == 2) { f->mix[0][0] = f->mix[1][1] = 1; return; }
    int have = 0;
    for (uint32_t bit = 1; bit && bit <= 0x80000000u; bit <<= 1) {
        if (mask & bit) have++;
        if (bit == 0x80000000u) break;
    }
    if (have < (int)f->channels) {
        f->mix[0][0] = f->mix[1][1] = 1;
        return;
    }
    uint32_t c = 0;
    float total[2] = {0, 0};
    for (uint32_t bit = 1; bit && bit <= 0x80000000u && c < f->channels; bit <<= 1) {
        if (!(mask & bit)) continue;
        channel_gain(bit, &f->mix[c][0], &f->mix[c][1]);
        total[0] += f->mix[c][0];
        total[1] += f->mix[c][1];
        c++;
        if (bit == 0x80000000u) break;
    }
    if (total[0] == 0 || total[1] == 0) {
        memset(f->mix, 0, sizeof(f->mix));
        f->mix[0][0] = f->mix[1][1] = 1;
        return;
    }
    float most = total[0] > total[1] ? total[0] : total[1];
    for (uint32_t k = 0; k < f->channels; k++) { f->mix[k][0] /= most; f->mix[k][1] /= most; }
}

static INIT_ONCE mf_once = INIT_ONCE_STATIC_INIT;
static int mf_ok;

static BOOL CALLBACK mf_init(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    CoInitializeEx(NULL, COINIT_MULTITHREADED); // RPC_E_CHANGED_MODE is fine if the caller chose otherwise
    mf_ok = SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE));
    return TRUE;
}

static wchar_t *wide_path(const uint8_t *path, size_t len) {
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)len, NULL, 0);
    if (need <= 0) need = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, NULL, 0);
    if (need <= 0) return NULL;
    wchar_t *w = (wchar_t *)malloc(((size_t)need + 1) * sizeof(wchar_t));
    if (!w) return NULL;
    int got = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)len, w, need);
    if (got < 0) got = 0;
    w[got] = 0;
    return w;
}

static uint32_t format_of_name(const uint8_t *path, size_t len) {
    const char *p = (const char *)path;
    size_t e = len;
    while (e && p[e - 1] != '.' && p[e - 1] != '/' && p[e - 1] != '\\') e--;
    if (!e || p[e - 1] != '.') return 0;
    const char *x = p + e - 1;
    size_t xl = len - (e - 1);
    if (xl == 4 && !_strnicmp(x, ".mp3", 4)) return 0x2E6D7033u; // ".mp3"
    if (xl == 5 && (!_strnicmp(x, ".flac", 5))) return 0x666C6163u; // "flac"
    if (xl == 5 && (!_strnicmp(x, ".alac", 5))) return 0x616C6163u; // "alac"
    if ((xl == 4 && !_strnicmp(x, ".m4a", 4)) || (xl == 4 && !_strnicmp(x, ".aac", 4)) || (xl == 4 && !_strnicmp(x, ".m4b", 4)))
        return 0x61616320u; // "aac "
    if (xl == 4 && !_strnicmp(x, ".wav", 4)) return 0x6C70636Du; // "lpcm"
    if (xl == 4 && !_strnicmp(x, ".aif", 4)) return 0x6C70636Du;
    if (xl == 5 && !_strnicmp(x, ".aiff", 5)) return 0x6C70636Du;
    if (xl == 5 && !_strnicmp(x, ".wave", 5)) return 0x6C70636Du;
    return 0;
}

static double ieee80(const unsigned char *b) {
    int sign = b[0] & 0x80;
    int exp = ((b[0] & 0x7f) << 8) | b[1];
    uint64_t mant = 0;
    for (int i = 0; i < 8; i++) mant = (mant << 8) | b[2 + i];
    if (exp == 0 && mant == 0) return 0;
    double v = (double)mant * pow(2.0, (double)(exp - 16383 - 63));
    return sign ? -v : v;
}

// Media Foundation has no AIFF reader, so an AIFF of plain PCM is turned into a WAV in memory.
static int open_aiff_reader(const wchar_t *path, IMFSourceReader **out) {
    *out = NULL;
    FILE *fp = _wfopen(path, L"rb");
    if (!fp) return 0;
    _fseeki64(fp, 0, SEEK_END);
    long long size = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
    if (size < 12 || size > 0x40000000ll) { fclose(fp); return 0; }
    unsigned char *a = (unsigned char *)malloc((size_t)size);
    if (!a) { fclose(fp); return 0; }
    size_t got = fread(a, 1, (size_t)size, fp);
    fclose(fp);
    if (got != (size_t)size) { free(a); return 0; }

    int ok = 0;
    if (memcmp(a, "FORM", 4) == 0 && (memcmp(a + 8, "AIFF", 4) == 0 || memcmp(a + 8, "AIFC", 4) == 0)) {
        int aifc = memcmp(a + 8, "AIFC", 4) == 0;
        uint32_t channels = 0, frames = 0, bits = 0;
        double rate = 0;
        int little = 0, have_comm = 0, have_ssnd = 0;
        uint64_t data_at = 0, data_len = 0;
        uint64_t p = 12;
        while (p + 8 <= (uint64_t)size) {
            uint32_t clen = ((uint32_t)a[p + 4] << 24) | ((uint32_t)a[p + 5] << 16) | ((uint32_t)a[p + 6] << 8) | a[p + 7];
            if (p + 8 + clen > (uint64_t)size) break;
            const unsigned char *d = a + p + 8;
            if (memcmp(a + p, "COMM", 4) == 0 && clen >= 18) {
                channels = ((uint32_t)d[0] << 8) | d[1];
                frames = ((uint32_t)d[2] << 24) | ((uint32_t)d[3] << 16) | ((uint32_t)d[4] << 8) | d[5];
                bits = ((uint32_t)d[6] << 8) | d[7];
                rate = ieee80(d + 8);
                if (aifc) {
                    if (clen < 22) { free(a); return 0; }
                    if (memcmp(d + 18, "NONE", 4) == 0) little = 0;
                    else if (memcmp(d + 18, "sowt", 4) == 0) little = 1;
                    else { free(a); return 0; }
                }
                have_comm = 1;
            } else if (memcmp(a + p, "SSND", 4) == 0 && clen >= 8) {
                uint32_t off = ((uint32_t)d[0] << 24) | ((uint32_t)d[1] << 16) | ((uint32_t)d[2] << 8) | d[3];
                if ((uint64_t)clen >= 8 + (uint64_t)off) {
                    data_at = p + 8 + 8 + off;
                    data_len = (uint64_t)clen - 8 - off;
                    have_ssnd = 1;
                }
            }
            p += 8 + clen + (clen & 1);
        }
        if (have_comm && have_ssnd && channels >= 1 && channels <= MOST_CHANNELS &&
            (bits == 8 || bits == 16 || bits == 24 || bits == 32) && rate >= 1000 && rate <= 1e6 && frames > 0) {
            uint64_t frame_bytes = (uint64_t)channels * (bits / 8);
            uint64_t have = data_len / frame_bytes;
            if (have < frames) frames = (uint32_t)have;
            uint64_t pcm = (uint64_t)frames * frame_bytes;
            if (pcm > 0 && pcm <= 0x7ffffff0ull) {
                HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, (SIZE_T)(44 + pcm));
                if (mem) {
                    unsigned char *w = (unsigned char *)GlobalLock(mem);
                    if (w) {
                        uint32_t u32 = (uint32_t)(36 + pcm);
                        memcpy(w, "RIFF", 4); memcpy(w + 4, &u32, 4); memcpy(w + 8, "WAVEfmt ", 8);
                        u32 = 16; memcpy(w + 16, &u32, 4);
                        uint16_t tag = 1, ch = (uint16_t)channels, align = (uint16_t)frame_bytes;
                        uint32_t hz = (uint32_t)(rate + 0.5), br = hz * frame_bytes;
                        uint16_t b = (uint16_t)bits;
                        memcpy(w + 20, &tag, 2); memcpy(w + 22, &ch, 2); memcpy(w + 24, &hz, 4);
                        memcpy(w + 28, &br, 4); memcpy(w + 32, &align, 2); memcpy(w + 34, &b, 2);
                        memcpy(w + 36, "data", 4); u32 = (uint32_t)pcm; memcpy(w + 40, &u32, 4);
                        const unsigned char *src = a + data_at;
                        unsigned char *dst = w + 44;
                        size_t sample_bytes = bits / 8;
                        uint64_t nsamples = (uint64_t)frames * channels;
                        if (bits == 8) {
                            for (uint64_t i = 0; i < nsamples; i++) dst[i] = (unsigned char)(src[i] + 128);
                        } else if (little) {
                            memcpy(dst, src, (size_t)pcm);
                        } else {
                            for (uint64_t i = 0; i < nsamples; i++) {
                                const unsigned char *s = src + i * sample_bytes;
                                unsigned char *t = dst + i * sample_bytes;
                                for (size_t k = 0; k < sample_bytes; k++) t[k] = s[sample_bytes - 1 - k];
                            }
                        }
                        GlobalUnlock(mem);
                        IStream *stm = NULL;
                        if (SUCCEEDED(CreateStreamOnHGlobal(mem, TRUE, &stm)) && stm) {
                            IMFByteStream *bs = NULL;
                            if (SUCCEEDED(MFCreateMFByteStreamOnStream(stm, &bs)) && bs) {
                                if (SUCCEEDED(MFCreateSourceReaderFromByteStream(bs, NULL, out)) && *out) ok = 1;
                                IMFByteStream_Release(bs);
                            }
                            IStream_Release(stm);
                        }
                        if (!ok) GlobalFree(mem);
                    } else {
                        GlobalFree(mem);
                    }
                }
            }
        }
    }
    free(a);
    return ok;
}

static int flac_header(const wchar_t *path, uint64_t *rate, uint32_t *channels, uint32_t *bits, uint64_t *total, uint64_t *bytes);
static uint64_t mp4_priming(const wchar_t *path, double rate);

int32_t sm_file_open(const uint8_t *path, size_t len, struct sm_file_info *info, struct sm_file **out) {
    if (out) *out = NULL;
    wchar_t *w = wide_path(path, len);
    if (!w) return 2;
    DWORD attr = GetFileAttributesW(w);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) { free(w); return SM_NO_ENTRY; }
    InitOnceExecuteOnce(&mf_once, mf_init, NULL, NULL);
    if (!mf_ok) { free(w); return 2; }

    IMFSourceReader *reader = NULL;
    HRESULT hr = E_FAIL;
    int is_aiff = 0;
    if (len >= 4) {
        const char *tail = (const char *)path + len - 1;
        while (tail > (const char *)path && *tail != '.') tail--;
        if (*tail == '.') is_aiff = _stricmp(tail, ".aif") == 0 || _stricmp(tail, ".aiff") == 0 || _stricmp(tail, ".aifc") == 0;
    }
    if (is_aiff) {
        if (!open_aiff_reader(w, &reader)) { free(w); return 2; }
    } else {
        hr = MFCreateSourceReaderFromURL(w, NULL, &reader);
        if (FAILED(hr) || !reader) { free(w); return 2; }
    }
    free(w);

    IMFMediaType *native = NULL;
    double rate = 0; uint32_t channels = 0, bits = 0, bit_rate = 0, mask = 0;
    uint32_t file_format = format_of_name(path, len);
    if (SUCCEEDED(IMFSourceReader_GetNativeMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &native)) && native) {
        UINT32 v = 0; UINT64 v64 = 0;
        GUID subtype;
        if (SUCCEEDED(IMFMediaType_GetGUID(native, &MF_MT_SUBTYPE, &subtype)) && subtype.Data1 == 0x616C6163u)
            file_format = 0x616C6163u; // "alac": Media Foundation puts the four letters in Data1
        if (SUCCEEDED(IMFMediaType_GetUINT32(native, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &v))) rate = (double)v;
        else if (SUCCEEDED(IMFMediaType_GetUINT64(native, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &v64))) rate = (double)v64;
        if (SUCCEEDED(IMFMediaType_GetUINT32(native, &MF_MT_AUDIO_NUM_CHANNELS, &v))) channels = v;
        if (SUCCEEDED(IMFMediaType_GetUINT32(native, &MF_MT_AUDIO_BITS_PER_SAMPLE, &v))) bits = v;
        if (SUCCEEDED(IMFMediaType_GetUINT32(native, &MF_MT_AUDIO_CHANNEL_MASK, &v))) mask = v;
        if (SUCCEEDED(IMFMediaType_GetUINT32(native, &MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &v))) bit_rate = v * 8;
        IMFMediaType_Release(native);
    }
    if (!mask) {
        switch (channels) {
        case 3: mask = 0x7; break;    // left, right, centre
        case 4: mask = 0x33; break;   // quad: front and back
        case 5: mask = 0x37; break;   // front three and back two
        case 6: mask = 0x3F; break;   // 5.1
        case 7: mask = 0x70F; break;  // 6.1
        case 8: mask = 0x63F; break;  // 7.1
        default: break;
        }
    }
    if (!channels) channels = 2;
    if (channels > MOST_CHANNELS || (rate != 0 && (rate < 1000 || rate > 1e6))) {
        IMFSourceReader_Release(reader);
        return 2;
    }

    IMFSourceReader_SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    IMFSourceReader_SetStreamSelection(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);

    IMFMediaType *want = NULL;
    hr = MFCreateMediaType(&want);
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetGUID(want, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        IMFMediaType_SetGUID(want, &MF_MT_SUBTYPE, &MFAudioFormat_Float);
        // Keep the file's own channels and mix them down ourselves; let the reader change only the rate.
        IMFMediaType_SetUINT32(want, &MF_MT_AUDIO_NUM_CHANNELS, channels);
        IMFMediaType_SetUINT32(want, &MF_MT_AUDIO_SAMPLES_PER_SECOND, RATE);
        IMFMediaType_SetUINT32(want, &MF_MT_AUDIO_BITS_PER_SAMPLE, 32);
        hr = IMFSourceReader_SetCurrentMediaType(reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, want);
        IMFMediaType_Release(want);
    }
    if (FAILED(hr)) {
        if (reader) IMFSourceReader_Release(reader);
        return 2;
    }

    uint64_t hns = 0;
    PROPVARIANT var;
    PropVariantInit(&var);
    if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &var))) {
        if (var.vt == VT_UI8) hns = var.uhVal.QuadPart;
        else if (var.vt == VT_I8) hns = (uint64_t)(var.hVal.QuadPart > 0 ? var.hVal.QuadPart : 0);
        PropVariantClear(&var);
    }
    uint64_t frames = (hns * RATE + 5000000ull) / 10000000ull;
    if (file_format == 0x666C6163u) {
        uint64_t frate = 0, ftotal = 0, fbytes = 0; uint32_t fch = 0, fbits = 0;
        wchar_t *fw = wide_path(path, len);
        if (fw && flac_header(fw, &frate, &fch, &fbits, &ftotal, &fbytes)) {
            rate = (double)frate; channels = fch; bits = fbits;
            frames = (ftotal * RATE + frate - 1) / frate;
            double seconds = (double)ftotal / (double)frate;
            bit_rate = seconds > 0 ? (uint32_t)((double)fbytes * 8.0 / seconds) : 0;
        }
        free(fw);
    }

    struct sm_file *f = (struct sm_file *)calloc(1, sizeof(*f));
    if (!f) { IMFSourceReader_Release(reader); return 2; }
    f->reader = reader;
    f->channels = channels;
    f->length = frames;
    f->restart_seek = file_format != 0x6C70636Du || (rate > 0 && rate != (double)RATE);
    if (file_format == 0x61616320u) {
        int ext_mp4 = 0;
        if (len >= 4) {
            const char *dot = (const char *)path + len - 4;
            ext_mp4 = _strnicmp(dot, ".m4a", 4) == 0 || _strnicmp(dot, ".m4b", 4) == 0 || _strnicmp(dot, ".mp4", 4) == 0;
        }
        if (ext_mp4) {
            wchar_t *mw = wide_path(path, len);
            if (mw) f->priming = mp4_priming(mw, rate > 0 ? rate : (double)RATE);
            free(mw);
        }
    }
    f->skip_left = f->priming;
    plan_mix(f, mask);

    if (info) {
        info->frames = frames;
        info->rate = rate > 0 ? rate : (double)RATE;
        info->channels = channels;
        info->format = file_format;
        info->bits = bits;
        info->bit_rate = bit_rate;
    }
    if (out) *out = f; else sm_file_close(f);
    return 0;
}

void sm_file_close(struct sm_file *f) {
    if (!f) return;
    if (f->reader) IMFSourceReader_Release(f->reader);
    free(f->pending);
    free(f);
}

// Media Foundation's FLAC reader rounds its duration down to whole seconds, so the file's own
// STREAMINFO header gives the true frame count instead.
// MP4 edit lists say how many priming frames an AAC encoder put before the music; Media Foundation
// decodes them but does not drop them, so the first frames would otherwise come out late.
struct Mp4Trak {
    int audio, have_mdhd, have_elst;
    uint32_t timescale;
    int64_t media_time;
};

static uint32_t be32(const unsigned char *b) {
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}
static uint64_t be64(const unsigned char *b) {
    return ((uint64_t)be32(b) << 32) | be32(b + 4);
}

static int mp4_walk(FILE *fp, uint64_t start, uint64_t end, int depth, struct Mp4Trak *t, double rate, uint64_t *skip) {
    uint64_t p = start;
    while (p + 8 <= end) {
        unsigned char h[16];
        if (_fseeki64(fp, (long long)p, SEEK_SET) || fread(h, 1, 8, fp) != 8) break;
        uint64_t size = be32(h);
        uint32_t type = be32(h + 4);
        uint64_t head = 8;
        if (size == 1) {
            if (fread(h + 8, 1, 8, fp) != 8) break;
            size = be64(h + 8);
            head = 16;
        } else if (size == 0) {
            size = end - p;
        }
        if (size < head || p + size > end) break;
        uint64_t body = p + head, body_end = p + size;
        if (type == 0x6D6F6F76u) { // moov
            if (mp4_walk(fp, body, body_end, depth + 1, t, rate, skip)) return 1;
        } else if (type == 0x7472616Bu && depth <= 1) { // trak
            struct Mp4Trak one;
            memset(&one, 0, sizeof(one));
            if (mp4_walk(fp, body, body_end, 2, &one, rate, skip)) return 1;
            if (one.audio && one.have_elst && one.media_time > 0 && one.timescale > 0) {
                uint64_t n = (uint64_t)((double)one.media_time * rate / (double)one.timescale + 0.5);
                if (!*skip) *skip = n;
                return 0;
            }
        } else if (type == 0x6D646961u && depth <= 2) { // mdia
            if (mp4_walk(fp, body, body_end, 3, t, rate, skip)) return 1;
        } else if (type == 0x65647473u && depth <= 2) { // edts
            if (mp4_walk(fp, body, body_end, 3, t, rate, skip)) return 1;
        } else if (type == 0x68646C72u && body_end - body >= 12) { // hdlr
            unsigned char b[12];
            if (fread(b, 1, 12, fp) == 12 && be32(b + 8) == 0x736F756Eu) t->audio = 1; // soun
        } else if (type == 0x6D646864u && body_end - body >= 20) { // mdhd
            unsigned char b[24];
            size_t n = (size_t)((body_end - body) < 24 ? (body_end - body) : 24);
            if (fread(b, 1, n, fp) == n) {
                if (b[0] == 1 && n >= 24) t->timescale = be32(b + 20);
                else t->timescale = be32(b + 12);
                t->have_mdhd = 1;
            }
        } else if (type == 0x656C7374u && body_end - body >= 8) { // elst
            unsigned char b[8];
            if (fread(b, 1, 8, fp) == 8) {
                int v = b[0];
                uint32_t count = be32(b + 4);
                for (uint32_t i = 0; i < count && i < 8; i++) {
                    if (v == 1) {
                        unsigned char e[20];
                        if (fread(e, 1, 20, fp) != 20) break;
                        int64_t mt = (int64_t)be64(e + 8);
                        if (mt >= 0) { t->media_time = mt; t->have_elst = 1; break; }
                    } else {
                        unsigned char e[12];
                        if (fread(e, 1, 12, fp) != 12) break;
                        int32_t mt = (int32_t)be32(e + 4);
                        if (mt >= 0) { t->media_time = mt; t->have_elst = 1; break; }
                    }
                }
            }
        }
        p += size;
    }
    return 0;
}

static uint64_t mp4_priming(const wchar_t *path, double rate) {
    FILE *fp = _wfopen(path, L"rb");
    if (!fp) return 0;
    _fseeki64(fp, 0, SEEK_END);
    long long size = _ftelli64(fp);
    if (size < 16) { fclose(fp); return 0; }
    struct Mp4Trak t;
    memset(&t, 0, sizeof(t));
    uint64_t skip = 0;
    mp4_walk(fp, 0, (uint64_t)size, 0, &t, rate, &skip);
    fclose(fp);
    return skip;
}

static int flac_header(const wchar_t *path, uint64_t *rate, uint32_t *channels, uint32_t *bits, uint64_t *total, uint64_t *bytes) {
    FILE *fp = _wfopen(path, L"rb");
    if (!fp) return 0;
    unsigned char head[42];
    size_t got = fread(head, 1, sizeof(head), fp);
    if (got < (size_t)sizeof(head)) { fclose(fp); return 0; }
    if (memcmp(head, "fLaC", 4) != 0 || (head[4] & 0x7f) != 0) { fclose(fp); return 0; }
    unsigned char *p = head + 8; // after "fLaC" and the block header
    uint64_t sr = ((uint64_t)p[10] << 12) | ((uint64_t)p[11] << 4) | (p[12] >> 4);
    uint32_t ch = ((p[12] >> 1) & 7) + 1;
    uint32_t bp = (((uint32_t)(p[12] & 1) << 4) | (p[13] >> 4)) + 1;
    uint64_t tot = ((uint64_t)(p[13] & 0x0f) << 32) | ((uint64_t)p[14] << 24) | ((uint64_t)p[15] << 16) |
                   ((uint64_t)p[16] << 8) | (uint64_t)p[17];
    _fseeki64(fp, 0, SEEK_END);
    long long size = _ftelli64(fp);
    fclose(fp);
    if (!sr || !ch || !tot) return 0;
    *rate = sr; *channels = ch; *bits = bp; *total = tot; *bytes = size > 0 ? (uint64_t)size : 0;
    return 1;
}

// Reads one more decoded packet into the pending buffer. Returns 1 if something was added, 0 at the end, -1 on error.
static int file_fill(struct sm_file *f) {
    for (;;) {
        size_t n = 0;
        DWORD flags = 0; LONGLONG ts = 0; IMFSample *sample = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(f->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &flags, &ts, &sample);
        if (FAILED(hr)) { if (sample) IMFSample_Release(sample); return -1; }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) { if (sample) IMFSample_Release(sample); return 0; }
        if (!sample) continue;
        IMFMediaBuffer *buf = NULL;
        hr = IMFSample_ConvertToContiguousBuffer(sample, &buf);
        if (SUCCEEDED(hr) && buf) {
            BYTE *data = NULL; DWORD len = 0;
            hr = IMFMediaBuffer_Lock(buf, &data, NULL, &len);
            if (SUCCEEDED(hr)) {
                size_t frame_bytes = (size_t)f->channels * 4;
                n = len / frame_bytes;
                if (n) {
                    if (f->pending_len + n > f->pending_cap) {
                        size_t cap = f->pending_cap ? f->pending_cap : 16384;
                        while (cap < f->pending_len + n) cap *= 2;
                        float *more = (float *)realloc(f->pending, cap * frame_bytes);
                        if (!more) { IMFMediaBuffer_Unlock(buf); IMFMediaBuffer_Release(buf); IMFSample_Release(sample); return -1; }
                        f->pending = more; f->pending_cap = cap;
                    }
                    memcpy(f->pending + f->pending_len * f->channels, data, n * frame_bytes);
                    f->pending_len += n;
                }
                IMFMediaBuffer_Unlock(buf);
            }
            IMFMediaBuffer_Release(buf);
            IMFSample_Release(sample);
            if (n) return 1;
            continue;
        }
        if (buf) IMFMediaBuffer_Release(buf);
        IMFSample_Release(sample);
    }
}

int64_t sm_file_read(struct sm_file *f, float *out, size_t samples) {
    if (!f) return 0;
    size_t want = samples / 2, done = 0;
    while (f->skip_left) {
        if (f->pending_at < f->pending_len) {
            size_t avail = f->pending_len - f->pending_at;
            size_t n = avail < f->skip_left ? avail : (size_t)f->skip_left;
            f->pending_at += n;
            f->skip_left -= n;
            if (f->pending_at == f->pending_len) f->pending_len = f->pending_at = 0;
            continue;
        }
        if (f->eof) { f->skip_left = 0; break; }
        int r = file_fill(f);
        if (r < 0) return -2;
        if (r == 0) { f->eof = 1; f->skip_left = 0; break; }
    }
    if (f->at >= f->length) { f->eof = 1; return 0; }
    if ((uint64_t)want > f->length - f->at) want = (size_t)(f->length - f->at);
    uint32_t c = f->channels;
    while (done < want) {
        if (f->pending_at < f->pending_len) {
            size_t avail = f->pending_len - f->pending_at;
            size_t n = avail < want - done ? avail : want - done;
            if (out) {
                float *o = out + done * 2;
                const float *s = f->pending + f->pending_at * c;
                if (c == 2) memcpy(o, s, n * 8);
                else if (c == 1) for (size_t i = 0; i < n; i++) o[i * 2] = o[i * 2 + 1] = s[i];
                else for (size_t i = 0; i < n; i++, s += c) {
                    float l = 0, r = 0;
                    for (uint32_t k = 0; k < c; k++) { l += s[k] * f->mix[k][0]; r += s[k] * f->mix[k][1]; }
                    o[i * 2] = l;
                    o[i * 2 + 1] = r;
                }
            }
            f->pending_at += n;
            if (f->pending_at == f->pending_len) f->pending_len = f->pending_at = 0;
            done += n;
            continue;
        }
        if (f->eof) break;
        int r = file_fill(f);
        if (r < 0) { f->at += done; return done ? (int64_t)done : -2; }
        if (r == 0) { f->eof = 1; break; }
    }
    f->at += done;
    return (int64_t)done;
}

// Returns to the start and decodes up to frame, so that what is read next is bit for bit what
// reading straight through would have given. Compressed and resampled files seek this way on Windows:
// Media Foundation's own seeks can land on a nearby packet.
static int32_t seek_from_start(struct sm_file *f, uint64_t frame) {
    PROPVARIANT start;
    PropVariantInit(&start);
    start.vt = VT_I8;
    start.hVal.QuadPart = 0;
    HRESULT hr = IMFSourceReader_SetCurrentPosition(f->reader, &GUID_NULL, &start);
    PropVariantClear(&start);
    if (FAILED(hr)) return (int32_t)(hr & 0x7fffffff);
    f->pending_len = f->pending_at = 0;
    f->eof = 0;
    f->at = 0;
    f->skip_left = f->priming;
    uint64_t left = frame;
    while (left) {
        uint64_t want = left > 8192 ? 8192 : left;
        int64_t d = sm_file_read(f, NULL, (size_t)want * 2);
        if (d <= 0) return d < 0 ? (int32_t)(-d) : 0;
        left -= (uint64_t)d;
    }
    return 0;
}

int32_t sm_file_seek(struct sm_file *f, uint64_t frame) {
    if (!f) return 1;
    if (frame >= f->length) {
        f->pending_len = f->pending_at = 0;
        f->eof = 1;
        f->at = f->length;
        return 0;
    }
    if (f->restart_seek) return seek_from_start(f, frame);
    LONGLONG hns = (LONGLONG)((frame * 10000000ull + RATE / 2) / RATE);
    PROPVARIANT var;
    PropVariantInit(&var);
    var.vt = VT_I8;
    var.hVal.QuadPart = hns;
    HRESULT hr = IMFSourceReader_SetCurrentPosition(f->reader, &GUID_NULL, &var);
    PropVariantClear(&var);
    if (FAILED(hr)) return seek_from_start(f, frame);
    f->pending_len = f->pending_at = 0;
    f->eof = 0;
    f->at = frame;
    f->skip_left = f->priming;
    return 0;
}

// ---------- tap: software ring for tests and pid 0; real process capture is not available

#define TAP_RING (1u << 16)
#define NS_PER_MS 1000000ull

struct sm_tap {
    int32_t pid;
    bool mute;
    bool real;
    float *ring;
    _Atomic uint64_t written, read, sounded, opened;
    _Atomic int32_t error;
};

static uint64_t now_ns(void) {
    static LARGE_INTEGER freq;
    static int have;
    if (!have) { QueryPerformanceFrequency(&freq); have = 1; }
    LARGE_INTEGER at;
    QueryPerformanceCounter(&at);
    uint64_t sec = (uint64_t)(at.QuadPart / freq.QuadPart), rem = (uint64_t)(at.QuadPart % freq.QuadPart);
    return sec * 1000000000ull + rem * 1000000000ull / (uint64_t)freq.QuadPart;
}

struct sm_tap *sm_tap_new(int32_t pid, bool mute) {
    struct sm_tap *t = (struct sm_tap *)calloc(1, sizeof(*t));
    if (!t) return NULL;
    t->pid = pid; t->mute = mute;
    t->ring = (float *)calloc(TAP_RING * 2, sizeof(float));
    if (!t->ring) { free(t); return NULL; }
    t->real = pid > 0;
    t->opened = t->real ? 0 : now_ns();
    t->error = t->real ? -1 : 0; // no process loopback capture on this build
    return t;
}

void sm_tap_free(struct sm_tap *t) {
    if (!t) return;
    free(t->ring);
    free(t);
}

void sm_tap_put(struct sm_tap *t, const float *in, size_t samples) {
    if (!t || !in) return;
    uint64_t w = atomic_load_explicit(&t->written, memory_order_relaxed);
    uint64_t r = atomic_load_explicit(&t->read, memory_order_acquire);
    uint64_t n = samples / 2;
    uint64_t room = TAP_RING - (w - r);
    if (n > room) n = room;
    int sounded = 0;
    for (uint64_t i = 0; i < 2 * n; i++) if (in[i] != 0) { sounded = 1; break; }
    if (sounded) atomic_store_explicit(&t->sounded, now_ns(), memory_order_relaxed);
    uint64_t slot = w % TAP_RING, piece = TAP_RING - slot < n ? TAP_RING - slot : n;
    memcpy(t->ring + 2 * slot, in, piece * 8);
    memcpy(t->ring, in + 2 * piece, (n - piece) * 8);
    atomic_store_explicit(&t->written, w + n, memory_order_release);
}

uint64_t sm_tap_read(struct sm_tap *t, float *out, size_t samples) {
    if (!t || !out) return 0;
    uint64_t r = atomic_load_explicit(&t->read, memory_order_relaxed);
    uint64_t w = atomic_load_explicit(&t->written, memory_order_acquire);
    uint64_t n = w - r, most = samples / 2;
    if (n > most) n = most;
    if (n > TAP_RING) { r = w - TAP_RING; n = TAP_RING; }
    uint64_t slot = r % TAP_RING, piece = TAP_RING - slot < n ? TAP_RING - slot : n;
    memcpy(out, t->ring + 2 * slot, piece * 8);
    memcpy(out + 2 * piece, t->ring, (n - piece) * 8);
    atomic_store_explicit(&t->read, r + n, memory_order_release);
    return n;
}

void sm_tap_state(struct sm_tap *t, struct sm_tap_state *out) {
    memset(out, 0, sizeof(*out));
    if (!t) { out->error = -1; return; }
    uint64_t now = now_ns();
    uint64_t w = atomic_load_explicit(&t->written, memory_order_acquire);
    uint64_t r = atomic_load_explicit(&t->read, memory_order_acquire);
    uint64_t sounded = atomic_load_explicit(&t->sounded, memory_order_relaxed);
    uint64_t opened = atomic_load_explicit(&t->opened, memory_order_relaxed);
    out->waiting = w - r;
    out->quiet_ms = !sounded ? UINT64_MAX : now > sounded ? (now - sounded) / NS_PER_MS : 0;
    out->open_ms = opened && now > opened ? (now - opened) / NS_PER_MS : 0;
    out->error = atomic_load(&t->error);
    out->open = false; // no Windows process tap yet
}

// ---------- speaker: the Mac's ring and render, with waveOut feeding the default device

#define FADE 441
#define SWEEP 882
#define TAIL 220
#define MOMENTS 256
#define KEPT (3 * RATE)
#define APART _Alignas(128)
#define NS 1000000000ull

struct moment {
    _Atomic uint64_t stamp;
    _Atomic uint64_t first, count, at;
};

#define PCM_BUFS 3
#define PCM_FRAMES 1024

struct sm_speaker {
    float *ring;
    uint64_t mask;
    uint64_t room;

    APART _Atomic uint64_t written;
    _Atomic uint64_t flushed;
    _Atomic uint64_t last;
    _Atomic bool playing;
    _Atomic float volume;
    _Atomic uint64_t floor;

    APART _Atomic uint64_t read;
    _Atomic uint64_t moment_count;
    _Atomic uint64_t underruns, missing;
    _Atomic bool quiet;
    _Atomic bool inside;
    _Atomic uint64_t beats;
    float fade;
    float level;
    float before[2];
    float tail[2];
    uint32_t tail_left;
    bool starved;
    uint64_t dropped;
    uint64_t stamp_seen, stamp_frames;
    struct moment moments[MOMENTS];

    APART _Atomic bool gate;
    _Atomic bool hold;
    _Atomic uint64_t forgotten;
    _Atomic bool closing, unplugged;
    _Atomic int32_t error;
    _Atomic uint64_t latency;

    // Windows device side, owned by the speaker thread.
    HANDLE thread, wake, stop;
    HWAVEOUT hwo;
    WAVEHDR hdr[PCM_BUFS];
    int16_t *pcm[PCM_BUFS];
    int inflight[PCM_BUFS];
    int pending_frames;
    int have_device;
    int connected;
};

static uint64_t now_speaker_ns(void) { return now_ns(); }

static void remember(struct sm_speaker *s, uint64_t first, uint64_t count, uint64_t at) {
    if (!count) return;
    uint64_t n = atomic_load_explicit(&s->moment_count, memory_order_relaxed);
    struct moment *m = &s->moments[n % MOMENTS];
    atomic_store_explicit(&m->stamp, 2 * n + 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_release);
    atomic_store_explicit(&m->first, first, memory_order_relaxed);
    atomic_store_explicit(&m->count, count, memory_order_relaxed);
    atomic_store_explicit(&m->at, at, memory_order_relaxed);
    atomic_store_explicit(&m->stamp, 2 * n + 2, memory_order_release);
    atomic_store_explicit(&s->moment_count, n + 1, memory_order_release);
}

static float step_fade(struct sm_speaker *s, bool open) {
    const float step = 1.0f / FADE;
    if (open) s->fade = s->fade + step < 1 ? s->fade + step : 1;
    else s->fade = s->fade - step > 0.5f * step ? s->fade - step : 0;
    return s->fade * s->fade * (3 - 2 * s->fade);
}

static float step_level(struct sm_speaker *s, float want) {
    const float step = 1.0f / SWEEP;
    if (s->level < want) s->level = s->level + step < want ? s->level + step : want;
    else if (s->level > want) s->level = s->level - step > want ? s->level - step : want;
    return s->level;
}

static uint32_t play_frames(struct sm_speaker *s, float *out, uint64_t from, uint32_t n, bool open) {
    float want = atomic_load_explicit(&s->volume, memory_order_relaxed);
    if (s->fade == 0) s->level = want;
    uint32_t i = 0;
    while (i < n) {
        if (open && s->fade == 1 && s->level == want) {
            uint64_t at = (from + i) & s->mask;
            uint64_t piece = s->mask + 1 - at < n - i ? s->mask + 1 - at : n - i;
            if (want == 1) memcpy(out + 2 * i, s->ring + 2 * at, piece * 8);
            else for (uint64_t k = 0; k < 2 * piece; k++) out[2 * i + k] = s->ring[2 * at + k] * want;
            i += (uint32_t)piece;
            continue;
        }
        if (!open && s->fade == 0) break;
        float gain = step_fade(s, open) * step_level(s, want);
        const float *in = s->ring + 2 * ((from + i) & s->mask);
        out[2 * i] = in[0] * gain;
        out[2 * i + 1] = in[1] * gain;
        i++;
    }
    return i;
}

static void add_tail(struct sm_speaker *s, float *out, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to && s->tail_left; i++) {
        float gain = (float)--s->tail_left / TAIL;
        out[2 * i] += s->tail[0] * gain;
        out[2 * i + 1] += s->tail[1] * gain;
    }
}

static void break_off(struct sm_speaker *s, const float *out, uint32_t i) {
    if (s->fade == 0) return;
    s->tail[0] = i ? out[2 * i - 2] : s->before[0];
    s->tail[1] = i ? out[2 * i - 1] : s->before[1];
    s->tail_left = TAIL;
    s->fade = 0;
}

static void render(struct sm_speaker *s, float *out, uint32_t n, uint64_t at) {
    uint64_t read = atomic_load_explicit(&s->read, memory_order_relaxed);
    bool playing = atomic_load_explicit(&s->playing, memory_order_acquire) &&
                   !atomic_load_explicit(&s->hold, memory_order_acquire);
    uint64_t flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
    uint64_t written = atomic_load_explicit(&s->written, memory_order_acquire);

    uint32_t done = 0;
    bool dropping = flushed != s->dropped;
    if (dropping) {
        uint64_t old = flushed - read;
        uint32_t k = play_frames(s, out, read, old < n ? (uint32_t)old : n, false);
        remember(s, read, k, at);
        add_tail(s, out, 0, k);
        done = k;
        if (s->fade == 0 || k == old) {
            break_off(s, out, k);
            read = s->dropped = flushed;
            dropping = s->starved = false;
        } else {
            read += k;
        }
    }
    if (done < n && !dropping) {
        uint64_t have = written - read;
        uint32_t want = have < n - done ? (uint32_t)have : n - done;
        uint32_t k = play_frames(s, out + 2 * done, read, want, playing);
        remember(s, read, k, at + (uint64_t)done * NS / RATE);
        add_tail(s, out, done, done + k);
        if (k) s->starved = false;
        read += k;
        done += k;
        bool finished = atomic_load_explicit(&s->last, memory_order_relaxed) == written;
        if (done < n && playing && !finished && read > flushed) {
            if (!s->starved) atomic_fetch_add_explicit(&s->underruns, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&s->missing, n - done, memory_order_relaxed);
            s->starved = true;
        }
    }
    if (done < n) {
        break_off(s, out, done);
        memset(out + 2 * done, 0, (size_t)(n - done) * 8);
        add_tail(s, out, done, n);
    }
    if (n) memcpy(s->before, out + 2 * n - 2, sizeof(s->before));
    atomic_store_explicit(&s->quiet, s->fade == 0 && s->tail_left == 0, memory_order_relaxed);
    atomic_store_explicit(&s->read, read, memory_order_release);
}

struct sm_speaker *sm_speaker_new(uint64_t room) {
    uint64_t size = 1024;
    while (size < room + KEPT) size *= 2;
    struct sm_speaker *s = (struct sm_speaker *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->ring = (float *)calloc((size_t)size * 2, sizeof(float));
    if (!s->ring) { free(s); return NULL; }
    s->mask = size - 1;
    s->room = room;
    s->last = UINT64_MAX;
    s->volume = 1;
    s->quiet = true;
    return s;
}

static void speaker_wake(struct sm_speaker *s) {
    if (s->wake) SetEvent(s->wake);
}

uint64_t sm_speaker_write(struct sm_speaker *s, const float *in, size_t samples) {
    uint64_t written = atomic_load_explicit(&s->written, memory_order_relaxed);
    uint64_t used = written - atomic_load_explicit(&s->read, memory_order_acquire);
    uint64_t n = samples / 2;
    if (used >= s->room) return 0;
    if (n > s->room - used) n = s->room - used;
    uint64_t at = written & s->mask, piece = s->mask + 1 - at < n ? s->mask + 1 - at : n;
    memcpy(s->ring + 2 * at, in, (size_t)piece * 8);
    memcpy(s->ring, in + 2 * piece, (size_t)(n - piece) * 8);
    atomic_store_explicit(&s->written, written + n, memory_order_release);
    speaker_wake(s);
    return n;
}

void sm_speaker_play(struct sm_speaker *s, bool on) {
    if (on) { atomic_store(&s->unplugged, false); atomic_store(&s->error, 0); }
    atomic_store(&s->playing, on);
    speaker_wake(s);
}

void sm_speaker_flush(struct sm_speaker *s) {
    atomic_store_explicit(&s->flushed, atomic_load_explicit(&s->written, memory_order_relaxed), memory_order_release);
    speaker_wake(s);
}

void sm_speaker_finish(struct sm_speaker *s) { atomic_store(&s->last, atomic_load_explicit(&s->written, memory_order_relaxed)); }

void sm_speaker_volume(struct sm_speaker *s, float volume) {
    atomic_store(&s->volume, volume > 1 ? 1 : volume > 0 ? volume : 0);
}

static uint64_t sounding(struct sm_speaker *s, uint64_t now) {
    uint64_t late = atomic_load_explicit(&s->latency, memory_order_relaxed);
    now = now > late ? now - late : 0;
    uint64_t count = atomic_load_explicit(&s->moment_count, memory_order_acquire), oldest = 0;
    uint64_t forgotten = atomic_load_explicit(&s->forgotten, memory_order_acquire);
    for (uint64_t k = 1; k + forgotten <= count && k < MOMENTS - 8; k++) {
        struct moment *m = &s->moments[(count - k) % MOMENTS];
        uint64_t stamp = atomic_load_explicit(&m->stamp, memory_order_acquire);
        uint64_t first = atomic_load_explicit(&m->first, memory_order_relaxed);
        uint64_t frames = atomic_load_explicit(&m->count, memory_order_relaxed);
        uint64_t at = atomic_load_explicit(&m->at, memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire);
        if (stamp != 2 * (count - k) + 2 || atomic_load_explicit(&m->stamp, memory_order_relaxed) != stamp) break;
        if (at <= now) {
            uint64_t gone = (now - at) >= 10000000000ull ? frames : (now - at) * RATE / NS;
            return first + (gone < frames ? gone : frames);
        }
        oldest = first;
    }
    return oldest;
}

static uint64_t heard_by(struct sm_speaker *s, uint64_t now) {
    uint64_t floor = atomic_load(&s->floor), at;
    do {
        at = sounding(s, now);
        if (at < floor) at = floor;
    } while (!atomic_compare_exchange_strong(&s->floor, &floor, at));
    return at;
}

void sm_speaker_state(struct sm_speaker *s, uint64_t now, struct sm_speaker_state *out) {
    uint64_t at = heard_by(s, now ? now : now_speaker_ns()), flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
    uint64_t read = atomic_load_explicit(&s->read, memory_order_acquire);
    uint64_t written = atomic_load_explicit(&s->written, memory_order_acquire);
    out->heard = at > flushed ? at - flushed : 0;
    out->queued = written - (read > flushed ? read : flushed);
    if (out->queued > s->mask + 1) out->queued = s->mask + 1;
    out->underruns = atomic_load_explicit(&s->underruns, memory_order_relaxed);
    out->missing = atomic_load_explicit(&s->missing, memory_order_relaxed);
    out->latency_ns = atomic_load_explicit(&s->latency, memory_order_relaxed);
    out->error = atomic_load_explicit(&s->error, memory_order_relaxed);
    out->playing = atomic_load_explicit(&s->playing, memory_order_relaxed);
    out->unplugged = atomic_load_explicit(&s->unplugged, memory_order_relaxed);
}

void sm_speaker_pull(struct sm_speaker *s, float *out, size_t samples, uint64_t at) {
    render(s, out, (uint32_t)(samples / 2), at);
}

static void go_back(struct sm_speaker *s, uint64_t heard) {
    uint64_t read = atomic_load_explicit(&s->read, memory_order_relaxed), most = s->mask + 1 - s->room;
    if (heard + most < read) heard = read - most;
    if (heard > read) heard = read;
    if (heard < s->dropped) heard = s->dropped;
    uint64_t mc = atomic_load_explicit(&s->moment_count, memory_order_relaxed);
    atomic_store(&s->forgotten, mc);
    atomic_store(&s->floor, heard);
    uint64_t flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
    if (s->dropped != flushed) heard = s->dropped = flushed;
    atomic_store_explicit(&s->read, heard, memory_order_release);
    s->fade = 0;
    s->tail_left = 0;
    s->before[0] = s->before[1] = 0;
    s->starved = false;
    atomic_store(&s->quiet, true);
}

void sm_speaker_unplug(struct sm_speaker *s) {
    atomic_store(&s->playing, false);
    atomic_store(&s->unplugged, true);
    go_back(s, heard_by(s, now_speaker_ns()));
}

static int open_waveout(struct sm_speaker *s) {
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = RATE * 4;
    MMRESULT r = waveOutOpen(&s->hwo, WAVE_MAPPER, &fmt, (DWORD_PTR)s->wake, 0, CALLBACK_EVENT);
    if (r != MMSYSERR_NOERROR) { s->hwo = NULL; return 0; }
    for (int i = 0; i < PCM_BUFS; i++) {
        s->pcm[i] = (int16_t *)calloc((size_t)PCM_FRAMES * 2, sizeof(int16_t));
        if (!s->pcm[i]) { waveOutClose(s->hwo); s->hwo = NULL; return 0; }
        memset(&s->hdr[i], 0, sizeof(WAVEHDR));
        s->hdr[i].lpData = (LPSTR)s->pcm[i];
        s->hdr[i].dwBufferLength = PCM_FRAMES * 4;
        if (waveOutPrepareHeader(s->hwo, &s->hdr[i], sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
            for (int k = 0; k < i; k++) { waveOutUnprepareHeader(s->hwo, &s->hdr[k], sizeof(WAVEHDR)); free(s->pcm[k]); s->pcm[k] = NULL; }
            free(s->pcm[i]); s->pcm[i] = NULL;
            waveOutClose(s->hwo); s->hwo = NULL; return 0;
        }
        s->inflight[i] = 0;
    }
    s->pending_frames = 0;
    s->have_device = 1;
    return 1;
}

static void close_waveout(struct sm_speaker *s) {
    if (!s->hwo) return;
    waveOutReset(s->hwo);
    for (int i = 0; i < PCM_BUFS; i++) {
        if (s->pcm[i]) {
            waveOutUnprepareHeader(s->hwo, &s->hdr[i], sizeof(WAVEHDR));
            free(s->pcm[i]); s->pcm[i] = NULL;
        }
        s->inflight[i] = 0;
    }
    waveOutClose(s->hwo);
    s->hwo = NULL;
    s->have_device = 0;
    s->pending_frames = 0;
}

static unsigned __stdcall speaker_thread_main(void *arg) {
    struct sm_speaker *s = (struct sm_speaker *)arg;
    int running = 0; // waveOut restarted and buffers being fed
    for (;;) {
        if (WaitForSingleObject(s->stop, 0) == WAIT_OBJECT_0) break;
        WaitForSingleObject(s->wake, 4);
        ResetEvent(s->wake);
        if (atomic_load(&s->closing)) break;

        bool want = atomic_load_explicit(&s->playing, memory_order_acquire) && !atomic_load(&s->hold);
        if (!want) {
            if (s->have_device && running) {
                waveOutReset(s->hwo);
                for (int i = 0; i < PCM_BUFS; i++) s->inflight[i] = 0;
                s->pending_frames = 0;
                running = 0;
                go_back(s, heard_by(s, now_speaker_ns()));
            } else if (!s->have_device) {
                uint64_t flushed = atomic_load_explicit(&s->flushed, memory_order_acquire);
                if (s->dropped != flushed) go_back(s, flushed);
            }
            continue;
        }
        if (!s->have_device) {
            if (!open_waveout(s)) {
                atomic_store(&s->error, -2000);
                atomic_store(&s->playing, false);
                continue;
            }
            running = 0;
        }
        if (!running) {
            MMRESULT r = waveOutRestart(s->hwo);
            if (r != MMSYSERR_NOERROR) r = waveOutPause(s->hwo), waveOutRestart(s->hwo);
            running = 1;
        }
        // Count headers the device has finished; their frames have really sounded.
        for (int i = 0; i < PCM_BUFS; i++) {
            if (s->inflight[i] && (s->hdr[i].dwFlags & WHDR_DONE)) {
                s->inflight[i] = 0;
                if (s->pending_frames >= PCM_FRAMES) s->pending_frames -= PCM_FRAMES;
            }
        }
        // Feed every free buffer, keeping a few in flight.
        for (int i = 0; i < PCM_BUFS; i++) {
            if (s->inflight[i]) continue;
            float mix[2 * PCM_FRAMES];
            uint64_t at = now_speaker_ns() + (uint64_t)s->pending_frames * NS / RATE;
            render(s, mix, PCM_FRAMES, at);
            int16_t *dst = s->pcm[i];
            for (int k = 0; k < 2 * PCM_FRAMES; k++) {
                float v = mix[k];
                if (v > 1.0f) v = 1.0f; else if (v < -1.0f) v = -1.0f;
                dst[k] = (int16_t)(v * 32767.0f);
            }
            s->hdr[i].dwBufferLength = PCM_FRAMES * 4;
            s->hdr[i].dwFlags &= ~WHDR_DONE;
            s->inflight[i] = 1;
            s->pending_frames += PCM_FRAMES;
            MMRESULT r = waveOutWrite(s->hwo, &s->hdr[i], sizeof(WAVEHDR));
            if (r != MMSYSERR_NOERROR) {
                s->inflight[i] = 0;
                s->pending_frames -= PCM_FRAMES;
                // Device vanished: keep what was not heard and report an unplug, as the Mac speaker does.
                close_waveout(s);
                atomic_store(&s->playing, false);
                atomic_store(&s->unplugged, true);
                go_back(s, heard_by(s, now_speaker_ns()));
                running = 0;
                break;
            }
        }
    }
    close_waveout(s);
    return 0;
}

int32_t sm_speaker_connect(struct sm_speaker *s) {
    if (!s) return -1;
    if (waveOutGetNumDevs() == 0) return -2000;
    HWAVEOUT test = NULL;
    WAVEFORMATEX fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.wFormatTag = WAVE_FORMAT_PCM; fmt.nChannels = 2; fmt.nSamplesPerSec = RATE;
    fmt.wBitsPerSample = 16; fmt.nBlockAlign = 4; fmt.nAvgBytesPerSec = RATE * 4;
    MMRESULT r = waveOutOpen(&test, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL);
    if (r != MMSYSERR_NOERROR) return -(2000 + (int32_t)r);
    waveOutClose(test);
    s->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    s->stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!s->wake || !s->stop) return -2001;
    s->thread = (HANDLE)_beginthreadex(NULL, 0, speaker_thread_main, s, 0, NULL);
    if (!s->thread) return -2002;
    s->connected = 1;
    return 0;
}

void sm_speaker_free(struct sm_speaker *s) {
    if (!s) return;
    if (s->thread) {
        atomic_store(&s->playing, false);
        atomic_store(&s->closing, true);
        SetEvent(s->stop);
        if (s->wake) SetEvent(s->wake);
        WaitForSingleObject(s->thread, INFINITE);
        CloseHandle(s->thread);
        s->thread = NULL;
    }
    if (s->wake) CloseHandle(s->wake);
    if (s->stop) CloseHandle(s->stop);
    free(s->ring);
    free(s);
}
