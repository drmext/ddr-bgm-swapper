#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <locale.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef BGM_SMOKE
#include "MinHook.h"
#endif

/*
 * Spice -k hook (64-bit):
 *  When the game opens a bank named in the ini, serve a rewritten copy.
 *  A cue section is file.xwb:WAVE. [bgm] is only the settings.
 *  Those sections are read from the file. The profile API splits on ':'.
 *  Each bank has its own cache file and sidecar. regenerate=0 loads
 *  cache\<stem>.bin. bgm_menu.xwb still accepts the old cache\bgm_pcm.bin.
 *  Opening stem.arc serves cache\stem.arc, the patched xwb wrapped in that arc.
 *  A | list keeps every file that decodes. random=1 chooses the first song.
 *  shuffle=1 then plays every other file once, in random order, before any
 *  file repeats. Otherwise the list order is used. start is seconds into
 *  the file; a file may override it with a trailing @time.
 *
 *  x64: bgm_64bit.dll + bgm_64bit.ini + ffmpeg.exe + tracks\
 */

#define PATH_N 1024
#define MAX_REPS 32
#define MAX_FILES 32
#define MAX_PCM (256u * 1024u * 1024u)
#define NAME_SLOT 64

#define INI_NAME L"bgm_64bit.ini"
#define LOG_NAME L"bgm_64bit.log"

struct PcmRep {
    char name[NAME_SLOT];
    const unsigned char *pcm;
    size_t pcm_bytes;
    size_t reserve_bytes; /* file span for later tracks; 0 means pcm_bytes */
    int loop;
    int out_ok;
    uint32_t out_play_off;
    uint32_t out_wave_off;
    uint32_t out_entry_off;
};

struct XwbSeg {
    uint32_t off;
    uint32_t len;
};

struct XwbEntry {
    uint32_t flags_duration;
    uint32_t format;
    uint32_t play_off;
    uint32_t play_len;
    uint32_t loop_off;
    uint32_t loop_len;
};

#ifndef BGM_SMOKE
typedef HANDLE (WINAPI *CreateFileAFn)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef HANDLE (WINAPI *CreateFileWFn)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL (WINAPI *ReadFileFn)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);

/* x64 layout matches the NT ones. Used only to retarget an open. */
typedef struct BgmUnicode {
    USHORT Length;
    USHORT MaximumLength;
    PWSTR Buffer;
} BgmUnicode;

typedef struct BgmObjAttr {
    ULONG Length;
    HANDLE RootDirectory;
    BgmUnicode *ObjectName;
    ULONG Attributes;
    PVOID SecurityDescriptor;
    PVOID SecurityQualityOfService;
} BgmObjAttr;

typedef struct BgmIoStatus {
    union { LONG Status; void *Pointer; };
    ULONG_PTR Information;
} BgmIoStatus;

typedef LONG (NTAPI *NtCreateFileFn)(HANDLE *, ULONG, BgmObjAttr *, BgmIoStatus *, LARGE_INTEGER *,
                                     ULONG, ULONG, ULONG, ULONG, void *, ULONG);
typedef LONG (NTAPI *NtReadFileFn)(HANDLE, HANDLE, void *, void *, BgmIoStatus *, void *, ULONG,
                                   LARGE_INTEGER *, ULONG *);
typedef LONG (NTAPI *NtCloseFn)(HANDLE);

#define MAX_CUES MAX_REPS
#define MAX_BANKS 8
#define MAX_HANDLES 8
#define LEAF_N 260
#define IDLE_MS 1000

struct Track {
    wchar_t leaf[LEAF_N];
    unsigned char *pcm;
    uint32_t bytes;
    uint32_t frames;
};

struct Cue {
    char name[NAME_SLOT];
    int bank;
    int loop;
    int count;
    int index;
    int playing;
    uint32_t played; /* bits already heard this shuffle pass */
    uint32_t reserve;
    uint32_t play_off;
    uint32_t wave_off;
    uint32_t entry_off;
    struct XwbEntry current;
    DWORD last_read_ms;
    struct Track tracks[MAX_FILES];
};

struct Bank {
    wchar_t leaf[LEAF_N];
    wchar_t cache_path[PATH_N];
    wchar_t arc_cache[PATH_N]; /* cache\stem.arc; empty unless the leaf is stem.xwb */
    int decided;
    int use_cache;
    int in_memory; /* tag 2 cues: file bytes are ADPCM, so do not splice PCM */
    int arc_ready; /* cache arc already written; do not rebuild while the game holds it */
    HANDLE self_read;
};

struct Held {
    HANDLE h;
    int bank;
};

static HMODULE g_self;
static CreateFileWFn g_orig_w;
static ReadFileFn g_orig_read;
static CreateFileAFn g_tramp_a[2];
static CreateFileWFn g_tramp_w[2];
static ReadFileFn g_tramp_read[2];
static NtCreateFileFn g_tramp_ntcreate;
static NtReadFileFn g_tramp_ntread;
static NtCloseFn g_tramp_ntclose;
static DWORD g_tls = TLS_OUT_OF_INDEXES;
static volatile LONG g_ready;
static int g_log_enabled;
static int g_enabled = 1;
static int g_random = 1;
static int g_shuffle;
static int g_loop = 1;
static int g_regenerate = 1;
static CRITICAL_SECTION g_log_cs;
static CRITICAL_SECTION g_build_cs;
static CRITICAL_SECTION g_cue_cs;
static CRITICAL_SECTION g_self_cs;
static wchar_t g_dir[PATH_N];
static FILE *g_log;
static struct Cue g_cues[MAX_CUES];
static int g_cue_count;
static struct Bank g_banks[MAX_BANKS];
static int g_bank_count;
static struct Held g_held[MAX_HANDLES];
static int g_handle_count;
static HANDLE g_idle_thread;
#endif

static void log_msg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
#ifdef BGM_SMOKE
    vprintf(fmt, ap);
    printf("\n");
    fflush(stdout);
#else
    if (g_log_enabled && g_log) {
        SYSTEMTIME st;
        GetLocalTime(&st);
        EnterCriticalSection(&g_log_cs);
        fprintf(g_log, "%02u:%02u:%02u.%03u ",
                st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        vfprintf(g_log, fmt, ap);
        fputc('\n', g_log);
        fflush(g_log);
        LeaveCriticalSection(&g_log_cs);
    }
#endif
    va_end(ap);
}

static int read_at(HANDLE h, unsigned long long off, void *buf, DWORD n)
{
    LARGE_INTEGER li;
    DWORD got = 0;
    li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN))
        return 0;
    if (!ReadFile(h, buf, n, &got, NULL) || got != n)
        return 0;
    return 1;
}

static int write_at(HANDLE h, unsigned long long off, const void *buf, size_t n)
{
    const unsigned char *p = (const unsigned char *)buf;
    LARGE_INTEGER li;
    li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(h, li, NULL, FILE_BEGIN))
        return 0;
    while (n) {
        DWORD chunk = n > (1u << 20) ? (1u << 20) : (DWORD)n;
        DWORD got = 0;
        if (!WriteFile(h, p, chunk, &got, NULL) || got != chunk)
            return 0;
        p += got;
        n -= got;
    }
    return 1;
}

static uint32_t align_up(uint32_t v, uint32_t a, int *overflow)
{
    uint32_t m;
    uint32_t add;
    *overflow = 0;
    if (a <= 1)
        return v;
    m = v % a;
    if (m == 0)
        return v;
    add = a - m;
    if (v > 0xFFFFFFFFu - add) {
        *overflow = 1;
        return 0;
    }
    return v + add;
}

/* PCM 16-bit stereo 44100. Bits match xact3 WAVEBANKMINIWAVEFORMAT. */
static uint32_t pcm_mini_format(void)
{
    uint32_t tag = 0;
    uint32_t channels = 2;
    uint32_t rate = 44100;
    uint32_t block = 4;
    uint32_t bits = 1;
    return tag | (channels << 2) | (rate << 5) | (block << 23) | (bits << 31);
}

static int slot_name_eq(const char *slot, uint32_t slot_len, const char *want)
{
    char tmp[NAME_SLOT];
    uint32_t n = 0;
    if (!want || !want[0])
        return 0;
    while (n < slot_len && n + 1 < NAME_SLOT && slot[n])
        n++;
    memcpy(tmp, slot, n);
    tmp[n] = 0;
    return _stricmp(tmp, want) == 0;
}

static void fill_entry_fmt(struct XwbEntry *ent, uint32_t format, uint32_t frames, uint32_t nbytes,
                           uint32_t play_off, int loop)
{
    memset(ent, 0, sizeof(*ent));
    ent->flags_duration = frames << 4;
    if (!loop)
        ent->flags_duration |= 8; /* IGNORELOOP */
    ent->format = format;
    ent->play_off = play_off;
    ent->play_len = nbytes ? nbytes - 1 : 0;
    ent->loop_off = 0;
    ent->loop_len = (loop && frames >= 2) ? (frames - 1) : 0;
}

static void fill_entry(struct XwbEntry *ent, uint32_t frames, uint32_t nbytes, uint32_t play_off, int loop)
{
    fill_entry_fmt(ent, pcm_mini_format(), frames, nbytes, play_off, loop);
}

/* MS ADPCM. XACT tag 2 stores block align as (bytes / channels) - 22. */
static const int k_ms_adapt[16] = {
    230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230
};
static const int k_ms_coeff1[7] = { 256, 512, 0, 192, 240, 460, 392 };
static const int k_ms_coeff2[7] = { 0, -256, 0, 64, 0, -208, -232 };

struct MsState {
    int h0;
    int h1;
    int delta;
    int c0;
    int c1;
};

static int ms_nibble(struct MsState *c, int sample)
{
    int pred = (c->h0 * c->c0 + c->h1 * c->c1) / 256;
    int err = sample - pred;
    int n;
    int stored;
    int recon;
    if (c->delta < 16)
        c->delta = 16;
    if (err >= 0)
        n = (err + c->delta / 2) / c->delta;
    else
        n = (err - c->delta / 2) / c->delta;
    if (n > 7)
        n = 7;
    if (n < -8)
        n = -8;
    stored = n & 15;
    recon = pred + n * c->delta;
    if (recon > 32767)
        recon = 32767;
    if (recon < -32768)
        recon = -32768;
    c->h1 = c->h0;
    c->h0 = recon;
    {
        long long step = (long long)k_ms_adapt[stored] * c->delta / 256;
        if (step < 16)
            step = 16;
        if (step > 32767)
            step = 32767;
        c->delta = (int)step;
    }
    return stored;
}

static int pcm_ch_sample(const int16_t *s, uint32_t frames, uint32_t i, int ch, int channels)
{
    int l;
    int r;
    if (i >= frames)
        return 0;
    l = s[(size_t)i * 2];
    r = s[(size_t)i * 2 + 1];
    if (channels == 1)
        return (l + r) / 2;
    return ch == 0 ? l : r;
}

static int ms_initial_delta(const int16_t *s, uint32_t frames, uint32_t frame0, int ch, int channels)
{
    int d = pcm_ch_sample(s, frames, frame0 + 1, ch, channels) - pcm_ch_sample(s, frames, frame0, ch, channels);
    if (d < 0)
        d = -d;
    if (d < 16)
        return 16;
    if (d > 32767)
        return 32767;
    return d;
}

static int ms_pick_predictor(const int16_t *s, uint32_t frames, uint32_t frame0, int spb, int ch, int channels, int idelta)
{
    int best = 0;
    long best_err = 0x7fffffff;
    int pi;
    int s2 = pcm_ch_sample(s, frames, frame0, ch, channels);
    int s1 = pcm_ch_sample(s, frames, frame0 + 1, ch, channels);
    for (pi = 0; pi < 7; pi++) {
        struct MsState st;
        long err = 0;
        int i;
        st.h0 = s1;
        st.h1 = s2;
        st.delta = idelta;
        st.c0 = k_ms_coeff1[pi];
        st.c1 = k_ms_coeff2[pi];
        for (i = 2; i < spb; i++) {
            int sample = pcm_ch_sample(s, frames, frame0 + (uint32_t)i, ch, channels);
            int d;
            ms_nibble(&st, sample);
            d = st.h0 - sample;
            if (d < 0)
                d = -d;
            err += d;
        }
        if (err < best_err) {
            best_err = err;
            best = pi;
        }
    }
    return best;
}

/* pcm is stereo s16le. block is the byte size, (stored align + 22) * channels. */
static unsigned char *encode_ms_adpcm(const unsigned char *pcm, uint32_t pcm_bytes, int channels, int block,
                                      uint32_t *out_bytes, uint32_t *out_frames)
{
    const int16_t *s = (const int16_t *)pcm;
    int spb;
    int header;
    int nibbles;
    uint32_t frames;
    uint32_t blocks;
    uint32_t total;
    uint32_t b;
    unsigned char *out;
    if (!pcm || pcm_bytes < 4 || (pcm_bytes & 3))
        return NULL;
    if (channels < 1 || channels > 2 || block < 7 * channels)
        return NULL;
    spb = block * 2 / channels - 12;
    header = 7 * channels;
    nibbles = (channels == 1) ? (block - header) * 2 : (block - header);
    if (spb < 2 || nibbles != spb - 2)
        return NULL;
    frames = pcm_bytes / 4;
    blocks = (frames + (uint32_t)spb - 1) / (uint32_t)spb;
    if (blocks == 0 || blocks > 0xFFFFFFFFu / (uint32_t)block)
        return NULL;
    total = blocks * (uint32_t)spb;
    if (total > 0x0FFFFFFFu)
        return NULL;
    out = (unsigned char *)calloc(blocks, (size_t)block);
    if (!out)
        return NULL;
    for (b = 0; b < blocks; b++) {
        unsigned char *dst = out + (size_t)b * (size_t)block;
        uint32_t frame0 = b * (uint32_t)spb;
        struct MsState st[2];
        int pred[2];
        int delta[2];
        int sample1[2];
        int sample2[2];
        int ch;
        int i;
        unsigned char *p;
        for (ch = 0; ch < channels; ch++) {
            delta[ch] = ms_initial_delta(s, frames, frame0, ch, channels);
            pred[ch] = ms_pick_predictor(s, frames, frame0, spb, ch, channels, delta[ch]);
            sample2[ch] = pcm_ch_sample(s, frames, frame0, ch, channels);
            sample1[ch] = pcm_ch_sample(s, frames, frame0 + 1, ch, channels);
            st[ch].h0 = sample1[ch];
            st[ch].h1 = sample2[ch];
            st[ch].delta = delta[ch];
            st[ch].c0 = k_ms_coeff1[pred[ch]];
            st[ch].c1 = k_ms_coeff2[pred[ch]];
        }
        p = dst;
        for (ch = 0; ch < channels; ch++)
            *p++ = (unsigned char)pred[ch];
        for (ch = 0; ch < channels; ch++) {
            *p++ = (unsigned char)(delta[ch] & 0xff);
            *p++ = (unsigned char)((delta[ch] >> 8) & 0xff);
        }
        for (ch = 0; ch < channels; ch++) {
            *p++ = (unsigned char)(sample1[ch] & 0xff);
            *p++ = (unsigned char)((sample1[ch] >> 8) & 0xff);
        }
        for (ch = 0; ch < channels; ch++) {
            *p++ = (unsigned char)(sample2[ch] & 0xff);
            *p++ = (unsigned char)((sample2[ch] >> 8) & 0xff);
        }
        if (channels == 1) {
            for (i = 2; i < spb; i += 2) {
                int n0 = ms_nibble(&st[0], pcm_ch_sample(s, frames, frame0 + (uint32_t)i, 0, channels));
                int n1 = ms_nibble(&st[0], pcm_ch_sample(s, frames, frame0 + (uint32_t)i + 1, 0, channels));
                *p++ = (unsigned char)((n0 << 4) | n1);
            }
        } else {
            for (i = 2; i < spb; i++) {
                int n0 = ms_nibble(&st[0], pcm_ch_sample(s, frames, frame0 + (uint32_t)i, 0, channels));
                int n1 = ms_nibble(&st[1], pcm_ch_sample(s, frames, frame0 + (uint32_t)i, 1, channels));
                *p++ = (unsigned char)((n0 << 4) | n1);
            }
        }
    }
    *out_bytes = blocks * (uint32_t)block;
    *out_frames = total;
    return out;
}

static int write_zeros(HANDLE h, unsigned long long off, uint32_t n)
{
    unsigned char buf[65536];
    memset(buf, 0, sizeof(buf));
    while (n) {
        uint32_t chunk = n > sizeof(buf) ? (uint32_t)sizeof(buf) : n;
        if (!write_at(h, off, buf, chunk))
            return 0;
        off += chunk;
        n -= chunk;
    }
    return 1;
}

/*
 * Copy src to dst and append PCM for each rep. Play-region and loop-region
 * lengths use the bank's stored-length-minus-one encoding. The file span is
 * reserve_bytes (at least the PCM) so a later track can use the same offset.
 * Play offsets stay aligned to the bank alignment (2048 in bgm_menu.xwb).
 */
static int patch_xwb(const wchar_t *src, const wchar_t *dst, struct PcmRep *reps, int nrep, int *in_memory)
{
    HANDLE h = INVALID_HANDLE_VALUE;
    unsigned char hdr[52];
    unsigned char bank[96];
    struct XwbSeg segs[5];
    char *names = NULL;
    unsigned char *used = NULL;
    unsigned char *adpcm = NULL;
    uint32_t count, meta, name_sz, align;
    uint32_t wave_off, wave_len;
    LARGE_INTEGER file_sz;
    int patched = 0;
    int i;

    if (!src || !dst || !reps || nrep <= 0)
        return 0;

    DeleteFileW(dst);
    if (!CopyFileW(src, dst, FALSE)) {
        log_msg("CopyFile failed (%lu)", GetLastError());
        return 0;
    }

    h = CreateFileW(dst, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        log_msg("open rewritten bank failed (%lu)", GetLastError());
        goto fail;
    }
    if (!read_at(h, 0, hdr, sizeof(hdr)) || memcmp(hdr, "WBND", 4) != 0) {
        log_msg("not a wave bank");
        goto fail;
    }
    memcpy(segs, hdr + 12, sizeof(segs));
    if (segs[0].len < 84 || segs[0].off > 0x100000u) {
        log_msg("bad bankdata region");
        goto fail;
    }
    if (!read_at(h, segs[0].off, bank, 84))
        goto fail;
    count = *(uint32_t *)(bank + 4);
    /* bit 0 clear: in-memory bank. Those cues stay ADPCM; streaming banks take PCM. */
    meta = *(uint32_t *)(bank + 72);
    name_sz = *(uint32_t *)(bank + 76);
    align = *(uint32_t *)(bank + 80);
    /* voice.xwb has 935 entries. Same 24-byte meta and 64-byte names as bgm_menu. */
    if (count == 0 || count > 2048 || meta != sizeof(struct XwbEntry) || name_sz == 0 || name_sz > 256) {
        log_msg("unsupported entry layout count=%u meta=%u name=%u", count, meta, name_sz);
        goto fail;
    }
    if (segs[1].len < count * meta || segs[3].len < count * name_sz) {
        log_msg("entry tables shorter than count");
        goto fail;
    }
    if (align == 0)
        align = 1;
    if (align > 65536) {
        log_msg("alignment %u is too large", align);
        goto fail;
    }
    wave_off = segs[4].off;
    wave_len = segs[4].len;
    if (!GetFileSizeEx(h, &file_sz))
        goto fail;
    if ((unsigned long long)file_sz.QuadPart != (unsigned long long)wave_off + wave_len) {
        log_msg("wave data is not the tail of the file");
        goto fail;
    }

    names = (char *)malloc((size_t)count * name_sz);
    used = (unsigned char *)calloc(count, 1);
    if (!names || !used)
        goto fail;
    if (!read_at(h, segs[3].off, names, count * name_sz))
        goto fail;

    for (i = 0; i < nrep; i++) {
        uint32_t index;
        uint32_t frames;
        uint32_t nbytes;
        uint32_t region;
        uint32_t play;
        uint32_t pad;
        int overflow = 0;
        struct XwbEntry ent;
        struct XwbEntry old_ent;
        unsigned char zeros[4096];
        const unsigned char *payload;
        uint32_t payload_bytes;
        uint32_t payload_frames;
        int found = 0;

        free(adpcm);
        adpcm = NULL;
        reps[i].out_ok = 0;
        if (!reps[i].pcm || reps[i].pcm_bytes < 4 || reps[i].pcm_bytes > 0xFFFFFFFFu)
            continue;
        nbytes = (uint32_t)(reps[i].pcm_bytes & ~(size_t)3);
        frames = nbytes / 4;
        if (frames == 0 || frames > 0x0FFFFFFFu)
            continue;
        region = nbytes;
        if (reps[i].reserve_bytes >= nbytes && reps[i].reserve_bytes <= 0xFFFFFFFFu)
            region = (uint32_t)reps[i].reserve_bytes;
        {
            int region_ov = 0;
            uint32_t aligned = align_up(region, align, &region_ov);
            if (!region_ov)
                region = aligned;
        }

        for (index = 0; index < count; index++) {
            if (slot_name_eq(names + (size_t)index * name_sz, name_sz, reps[i].name)) {
                found = 1;
                break;
            }
        }
        if (!found) {
            log_msg("no wave named %s", reps[i].name);
            continue;
        }
        if (used[index]) {
            log_msg("duplicate replacement for %s", reps[i].name);
            continue;
        }

        payload = reps[i].pcm;
        payload_bytes = nbytes;
        payload_frames = frames;
        if ((*(uint32_t *)bank & 1) == 0 &&
            read_at(h, (unsigned long long)segs[1].off + (unsigned long long)index * meta,
                    &old_ent, sizeof(old_ent)) &&
            (old_ent.format & 3) == 2) {
            int ch = (int)((old_ent.format >> 2) & 7);
            int stored_ba = (int)((old_ent.format >> 23) & 0xff);
            int block = (stored_ba + 22) * ch;
            uint32_t adpcm_bytes = 0;
            uint32_t adpcm_frames = 0;
            int region_ov = 0;
            uint32_t aligned;
            adpcm = encode_ms_adpcm(reps[i].pcm, nbytes, ch, block, &adpcm_bytes, &adpcm_frames);
            if (!adpcm) {
                log_msg("adpcm encode failed %s", reps[i].name);
                continue;
            }
            if (in_memory)
                *in_memory = 1;
            payload = adpcm;
            payload_bytes = adpcm_bytes;
            payload_frames = adpcm_frames;
            region = adpcm_bytes;
            aligned = align_up(region, align, &region_ov);
            if (!region_ov)
                region = aligned;
        }

        play = align_up(wave_len, align, &overflow);
        if (overflow || (unsigned long long)wave_off + play > 0xFFFFFFFFull) {
            log_msg("alignment overflow for %s", reps[i].name);
            continue;
        }
        if (play > 0xFFFFFFFFu - region ||
            (unsigned long long)wave_off + play + region > 0xFFFFFFFFull) {
            log_msg("pcm does not fit for %s", reps[i].name);
            continue;
        }
        pad = play - wave_len;
        if (pad) {
            unsigned long long at = (unsigned long long)wave_off + wave_len;
            uint32_t left = pad;
            memset(zeros, 0, sizeof(zeros));
            while (left) {
                uint32_t nwrite = left > sizeof(zeros) ? (uint32_t)sizeof(zeros) : left;
                if (!write_at(h, at, zeros, nwrite))
                    goto fail;
                at += nwrite;
                left -= nwrite;
            }
        }
        if (!write_at(h, (unsigned long long)wave_off + play, payload, payload_bytes))
            goto fail;
        if (region > payload_bytes &&
            !write_zeros(h, (unsigned long long)wave_off + play + payload_bytes, region - payload_bytes))
            goto fail;

        if (adpcm)
            fill_entry_fmt(&ent, old_ent.format, payload_frames, payload_bytes, play, reps[i].loop);
        else
            fill_entry(&ent, payload_frames, payload_bytes, play, reps[i].loop);
        if (!write_at(h, (unsigned long long)segs[1].off + (unsigned long long)index * meta,
                      &ent, sizeof(ent)))
            goto fail;

        reps[i].out_ok = 1;
        reps[i].out_play_off = play;
        reps[i].out_wave_off = wave_off;
        reps[i].out_entry_off = segs[1].off + index * meta;
        reps[i].reserve_bytes = region;
        wave_len = play + region;
        used[index] = 1;
        patched++;
        log_msg("replaced %s offset=%u bytes=%u reserve=%u frames=%u loop=%d%s",
                reps[i].name, play, payload_bytes, region, payload_frames, reps[i].loop ? 1 : 0,
                adpcm ? " msadpcm" : "");
    }
    free(adpcm);
    adpcm = NULL;

    if (patched > 0) {
        uint32_t pair[2];
        pair[0] = wave_off;
        pair[1] = wave_len;
        if (!write_at(h, 12 + 4 * 8, pair, sizeof(pair)))
            goto fail;
        FlushFileBuffers(h);
    }

    CloseHandle(h);
    h = INVALID_HANDLE_VALUE;
    free(names);
    free(used);
    if (!patched) {
        DeleteFileW(dst);
        return 0;
    }
    log_msg("wrote %d replacement(s)", patched);
    return patched;

fail:
    free(adpcm);
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    free(names);
    free(used);
    DeleteFileW(dst);
    return 0;
}

/* Print a non-negative number with a '.' so ffmpeg filters ignore the CRT locale. */
static void format_dot(wchar_t *dst, size_t n, double v)
{
    unsigned long whole;
    unsigned long frac;
    if (v < 0)
        v = 0;
    if (v > 1.0e9)
        v = 1.0e9;
    whole = (unsigned long)v;
    frac = (unsigned long)((v - (double)whole) * 10000.0 + 0.5);
    if (frac >= 10000) {
        frac -= 10000;
        whole++;
    }
    _snwprintf_s(dst, n, _TRUNCATE, L"%lu.%04lu", whole, frac);
}

static int parse_number(const wchar_t *s, double *out)
{
    _locale_t loc;
    wchar_t *end = NULL;
    double v;
    if (!s || !s[0] || !out)
        return 0;
    loc = _create_locale(LC_NUMERIC, "C");
    if (!loc)
        return 0;
    v = _wcstod_l(s, &end, loc);
    _free_locale(loc);
    if (end == s)
        return 0;
    while (*end == L' ' || *end == L'\t')
        end++;
    if (*end)
        return 0;
    if (v != v)
        return 0;
    *out = v;
    return 1;
}

static int decode_pcm(const wchar_t *ffmpeg, const wchar_t *input, unsigned char **out, size_t *out_len,
                      double start_sec)
{
    SECURITY_ATTRIBUTES sa;
    HANDLE nul_in = INVALID_HANDLE_VALUE;
    HANDLE nul_err = INVALID_HANDLE_VALUE;
    HANDLE rd = NULL;
    HANDLE wr = NULL;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    wchar_t cmd[8192];
    wchar_t ss[64];
    wchar_t num[32];
    unsigned char *buf = NULL;
    size_t cap = 0;
    size_t len = 0;
    DWORD code = 1;
    int ok = 0;

    *out = NULL;
    *out_len = 0;
    memset(&pi, 0, sizeof(pi));
    ss[0] = 0;
    if (start_sec > 0.0000001) {
        format_dot(num, 32, start_sec);
        _snwprintf_s(ss, _TRUNCATE, L"-ss %s ", num);
    }

    if (_snwprintf_s(cmd, _TRUNCATE,
                     L"\"%s\" -nostdin -hide_banner -loglevel error %s-i \"%s\" -f s16le -ac 2 -ar 44100 -acodec pcm_s16le -",
                     ffmpeg, ss, input) < 0) {
        log_msg("ffmpeg command too long");
        return 0;
    }

    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         &sa, OPEN_EXISTING, 0, NULL);
    nul_err = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          &sa, OPEN_EXISTING, 0, NULL);
    if (nul_in == INVALID_HANDLE_VALUE || nul_err == INVALID_HANDLE_VALUE)
        goto done;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 20))
        goto done;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul_in;
    si.hStdOutput = wr;
    si.hStdError = nul_err;
    if (!CreateProcessW(ffmpeg, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        log_msg("ffmpeg start failed (%lu)", GetLastError());
        goto done;
    }
    CloseHandle(wr);
    wr = NULL;

    cap = 1 << 20;
    buf = (unsigned char *)malloc(cap);
    if (!buf)
        goto done;
    for (;;) {
        DWORD chunk;
        DWORD got = 0;
        if (len == cap) {
            size_t next = cap * 2;
            unsigned char *grown;
            if (next > MAX_PCM)
                goto done;
            grown = (unsigned char *)realloc(buf, next);
            if (!grown)
                goto done;
            buf = grown;
            cap = next;
        }
        chunk = (DWORD)((cap - len) > (1u << 20) ? (1u << 20) : (cap - len));
        if (!ReadFile(rd, buf + len, chunk, &got, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_HANDLE_EOF)
                break;
            goto done;
        }
        if (got == 0)
            break;
        len += got;
        if (len > MAX_PCM)
            goto done;
    }

    WaitForSingleObject(pi.hProcess, 300000);
    GetExitCodeProcess(pi.hProcess, &code);
    if (code != 0) {
        log_msg("ffmpeg exit %lu for %ls", code, input);
        goto done;
    }
    len &= ~(size_t)3;
    if (len < 4)
        goto done;
    *out = buf;
    *out_len = len;
    buf = NULL;
    ok = 1;

done:
    if (pi.hProcess) {
        if (WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT)
            TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
    }
    if (wr)
        CloseHandle(wr);
    if (rd)
        CloseHandle(rd);
    if (nul_in != INVALID_HANDLE_VALUE)
        CloseHandle(nul_in);
    if (nul_err != INVALID_HANDLE_VALUE)
        CloseHandle(nul_err);
    free(buf);
    return ok;
}

#ifndef BGM_SMOKE

static void init_paths(void)
{
    wchar_t path[PATH_N];
    DWORD n = GetModuleFileNameW(g_self, path, PATH_N);
    g_dir[0] = 0;
    if (n == 0 || n >= PATH_N)
        return;
    {
        wchar_t *slash = wcsrchr(path, L'\\');
        if (!slash)
            return;
        *slash = 0;
        wcsncpy_s(g_dir, path, _TRUNCATE);
    }
}

static void ini_path(wchar_t *ini, size_t n)
{
    _snwprintf_s(ini, n, _TRUNCATE, L"%s\\" INI_NAME, g_dir);
}

static void open_log(void)
{
    wchar_t log_path[PATH_N];
    if (!g_log_enabled || !g_dir[0])
        return;
    _snwprintf_s(log_path, _TRUNCATE, L"%s\\" LOG_NAME, g_dir);
    _wfopen_s(&g_log, log_path, L"a");
}

static void resolve_beside(wchar_t *dst, size_t n, const wchar_t *rel)
{
    if (rel[0] && ((rel[0] == L'\\' && rel[1] == L'\\') ||
                   (rel[0] && rel[1] == L':') || rel[0] == L'\\'))
        wcsncpy_s(dst, n, rel, _TRUNCATE);
    else
        _snwprintf_s(dst, n, _TRUNCATE, L"%s\\%s", g_dir, rel);
}

/* cache= is a folder, like tracks=. Each bank is <leaf> inside it. */
static void cache_folder(wchar_t *dir, size_t n)
{
    wchar_t ini[PATH_N];
    wchar_t rel[PATH_N];
    ini_path(ini, PATH_N);
    GetPrivateProfileStringW(L"bgm", L"cache", L"cache", rel, PATH_N, ini);
    if (!rel[0])
        wcsncpy_s(rel, L"cache", _TRUNCATE);
    resolve_beside(dir, n, rel);
}

/* Section name is file.xwb:WAVE. There is no default bank. */
static int split_section(const wchar_t *sec, wchar_t *leaf, size_t leaf_n, wchar_t *wave, size_t wave_n)
{
    const wchar_t *colon = wcschr(sec, L':');
    size_t chars;
    if (!colon || colon == sec || !colon[1])
        return 0;
    chars = (size_t)(colon - sec);
    if (chars >= leaf_n)
        chars = leaf_n - 1;
    memcpy(leaf, sec, chars * sizeof(wchar_t));
    leaf[chars] = 0;
    wcsncpy_s(wave, wave_n, colon + 1, _TRUNCATE);
    return leaf[0] && wave[0];
}

static int add_bank(const wchar_t *leaf)
{
    int id;
    wchar_t dir[PATH_N];
    for (id = 0; id < g_bank_count; id++) {
        if (_wcsicmp(g_banks[id].leaf, leaf) == 0)
            return id;
    }
    if (g_bank_count >= MAX_BANKS) {
        log_msg("bank list full, skip %ls", leaf);
        return -1;
    }
    id = g_bank_count++;
    memset(&g_banks[id], 0, sizeof(g_banks[id]));
    g_banks[id].self_read = INVALID_HANDLE_VALUE;
    wcsncpy_s(g_banks[id].leaf, leaf, _TRUNCATE);
    cache_folder(dir, PATH_N);
    _snwprintf_s(g_banks[id].cache_path, _TRUNCATE, L"%s\\%s", dir, leaf);
    {
        const wchar_t *dot = wcsrchr(leaf, L'.');
        if (dot && _wcsicmp(dot, L".xwb") == 0 && (size_t)(dot - leaf) + 5 < LEAF_N) {
            wchar_t arc_leaf[LEAF_N];
            size_t stem = (size_t)(dot - leaf);
            memcpy(arc_leaf, leaf, stem * sizeof(wchar_t));
            wcscpy_s(arc_leaf + stem, LEAF_N - stem, L".arc");
            _snwprintf_s(g_banks[id].arc_cache, _TRUNCATE, L"%s\\%s", dir, arc_leaf);
        }
    }
    log_msg("bank %ls -> %ls", leaf, g_banks[id].cache_path);
    return id;
}

struct IniCue {
    wchar_t leaf[LEAF_N];
    wchar_t wave[NAME_SLOT];
    wchar_t start[64];
    wchar_t *files;
};

static struct IniCue g_ini_cues[MAX_CUES];
static int g_ini_cue_count;

/* Profile lookup treats ':' as a separator, so [file.xwb:WAVE] comes back empty. */
static void load_banks(void)
{
    wchar_t ini[PATH_N];
    wchar_t *line;
    FILE *f = NULL;
    struct IniCue *cur = NULL;
    int i;
    if (!g_dir[0])
        return;
    ini_path(ini, PATH_N);
    if (_wfopen_s(&f, ini, L"rt") != 0 || !f) {
        log_msg("ini open failed");
        return;
    }
    line = (wchar_t *)malloc(8192 * sizeof(wchar_t));
    if (!line) {
        fclose(f);
        log_msg("ini open failed");
        return;
    }
    while (fgetws(line, 8192, f)) {
        wchar_t *p = line;
        wchar_t *end;
        wchar_t *eq;
        if (!wcschr(p, L'\n') && !feof(f)) {
            wchar_t junk[256];
            log_msg("ini line longer than 8191");
            while (fgetws(junk, 256, f)) {
                if (wcschr(junk, L'\n') || feof(f))
                    break;
            }
            continue;
        }
        while (*p == L' ' || *p == L'\t')
            p++;
        end = p + wcslen(p);
        while (end > p && (end[-1] == L'\n' || end[-1] == L'\r' || end[-1] == L' ' || end[-1] == L'\t'))
            *--end = 0;
        if (!*p || *p == L';')
            continue;
        if (*p == L'[') {
            wchar_t *rb = wcschr(p, L']');
            wchar_t leaf[LEAF_N];
            wchar_t wave[NAME_SLOT];
            cur = NULL;
            if (!rb || rb == p + 1)
                continue;
            *rb = 0;
            if (_wcsicmp(p + 1, L"bgm") == 0)
                continue;
            if (!split_section(p + 1, leaf, LEAF_N, wave, NAME_SLOT)) {
                log_msg("skip [%ls], section must be file.xwb:WAVE", p + 1);
                continue;
            }
            if (g_ini_cue_count >= MAX_CUES) {
                log_msg("cue list full, skip [%ls]", p + 1);
                continue;
            }
            cur = &g_ini_cues[g_ini_cue_count++];
            memset(cur, 0, sizeof(*cur));
            wcsncpy_s(cur->leaf, leaf, _TRUNCATE);
            wcsncpy_s(cur->wave, wave, _TRUNCATE);
            wcsncpy_s(cur->start, L"0", _TRUNCATE);
            continue;
        }
        if (!cur)
            continue;
        eq = wcschr(p, L'=');
        if (!eq || eq == p)
            continue;
        *eq = 0;
        end = eq;
        while (end > p && (end[-1] == L' ' || end[-1] == L'\t'))
            *--end = 0;
        if (_wcsicmp(p, L"files") == 0) {
            free(cur->files);
            cur->files = _wcsdup(eq + 1);
        } else if (_wcsicmp(p, L"start") == 0) {
            wcsncpy_s(cur->start, eq + 1, _TRUNCATE);
        }
    }
    free(line);
    fclose(f);
    for (i = 0; i < g_ini_cue_count; i++) {
        if (g_ini_cues[i].files && g_ini_cues[i].files[0])
            add_bank(g_ini_cues[i].leaf);
    }
    if (g_bank_count == 0)
        log_msg("no file.xwb:WAVE sections");
}

/* A trailing @time overrides the section start. Anything else stays in the name. */
static void take_start_suffix(wchar_t *token, double *start)
{
    wchar_t *at;
    double v;
    if (!token)
        return;
    at = wcsrchr(token, L'@');
    if (!at || at == token)
        return;
    if (!parse_number(at + 1, &v) || v < 0.0 || v > 1.0e7)
        return;
    *at = 0;
    *start = v;
}

static int file_name_ok(const wchar_t *s)
{
    const wchar_t *p;
    if (!s || !s[0])
        return 0;
    if (wcscmp(s, L".") == 0 || wcscmp(s, L"..") == 0)
        return 0;
    for (p = s; *p; p++) {
        if (*p == L'\\' || *p == L'/' || *p == L':' || *p == L'"')
            return 0;
    }
    return 1;
}

static int split_files(wchar_t *buf, wchar_t **out, int max_out)
{
    int n = 0;
    wchar_t *p = buf;
    while (*p && n < max_out) {
        wchar_t *start;
        wchar_t *cut;
        while (*p == L' ' || *p == L'\t' || *p == L'|')
            p++;
        if (!*p)
            break;
        start = p;
        while (*p && *p != L'|')
            p++;
        cut = p;
        if (*p == L'|')
            p++;
        while (cut > start && (cut[-1] == L' ' || cut[-1] == L'\t'))
            cut--;
        *cut = 0;
        if (*start)
            out[n++] = start;
    }
    return n;
}

/* rand()%n uses the low bits of a weak LCG. Draw from the system RNG instead. */
static unsigned rnd_u32(void)
{
    unsigned v = 0;
    int ok = 0;
    LARGE_INTEGER qpc;
    /* Wine raises 0x20474343 for an unimplemented bcrypt. Fall back instead of crashing. */
    __try {
        if (BCryptGenRandom(NULL, (unsigned char *)&v, sizeof(v), BCRYPT_USE_SYSTEM_PREFERRED_RNG) >= 0 && v != 0)
            ok = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = 0;
    }
    if (ok)
        return v;
    QueryPerformanceCounter(&qpc);
    v = (unsigned)qpc.LowPart ^ (unsigned)qpc.HighPart ^ GetTickCount();
    v ^= v << 13;
    v ^= v >> 17;
    v ^= v << 5;
    return v ? v : 0xA5A5A5A5u;
}

static int pick_uniform(int count)
{
    unsigned lim;
    unsigned v;
    if (count <= 1)
        return 0;
    lim = (0xFFFFFFFFu / (unsigned)count) * (unsigned)count;
    do {
        v = rnd_u32();
    } while (v >= lim);
    return (int)(v % (unsigned)count);
}

static int pick_index(int count)
{
    if (count <= 1 || !g_random)
        return 0;
    return pick_uniform(count);
}

/* Random unplayed file other than current. restart means this pass was empty. */
static int pick_fresh(int count, int current, uint32_t played, int *restart)
{
    int avail[MAX_FILES];
    int n = 0;
    int i;
    *restart = 0;
    if (count <= 1)
        return 0;
    for (i = 0; i < count; i++) {
        if (i != current && (played & (1u << i)) == 0)
            avail[n++] = i;
    }
    if (n == 0) {
        *restart = 1;
        for (i = 0; i < count; i++) {
            if (i != current)
                avail[n++] = i;
        }
    }
    return avail[pick_uniform(n)];
}

static void release_cues_from(int first);
static void start_idle_thread(void);
static void write_disk_entry(const struct Cue *c, const struct XwbEntry *ent);
static int save_pcm(int bank);
static int load_pcm(int bank);

static int build_from_ini(int bank, const wchar_t *src_xwb)
{
    wchar_t ini[PATH_N];
    wchar_t tracks_rel[PATH_N];
    wchar_t ffmpeg_rel[PATH_N];
    wchar_t tracks[PATH_N];
    wchar_t ffmpeg[PATH_N];
    struct PcmRep reps[MAX_REPS];
    int rep_cue[MAX_REPS];
    int nrep = 0;
    int patched = 0;
    int cue_base;
    int ci;

    if (bank < 0 || bank >= g_bank_count || !g_dir[0] || !src_xwb || !src_xwb[0])
        return 0;
    ini_path(ini, PATH_N);
    g_random = (int)GetPrivateProfileIntW(L"bgm", L"random", 1, ini);
    g_shuffle = (int)GetPrivateProfileIntW(L"bgm", L"shuffle", 0, ini);
    g_loop = (int)GetPrivateProfileIntW(L"bgm", L"loop", 1, ini);
    GetPrivateProfileStringW(L"bgm", L"tracks", L"tracks", tracks_rel, PATH_N, ini);
    GetPrivateProfileStringW(L"bgm", L"ffmpeg", L"ffmpeg.exe", ffmpeg_rel, PATH_N, ini);
    resolve_beside(tracks, PATH_N, tracks_rel);
    resolve_beside(ffmpeg, PATH_N, ffmpeg_rel);
    log_msg("bank %ls", src_xwb);
    log_msg("tracks %ls", tracks);
    log_msg("cache %ls", g_banks[bank].cache_path);

    memset(reps, 0, sizeof(reps));
    cue_base = g_cue_count;
    for (ci = 0; ci < g_ini_cue_count && nrep < MAX_REPS && g_cue_count < MAX_CUES; ci++) {
        struct IniCue *ic = &g_ini_cues[ci];
        wchar_t files[8192];
        wchar_t sec[LEAF_N + NAME_SLOT];
        wchar_t *list[MAX_FILES];
        wchar_t *ok[MAX_FILES];
        double ok_start[MAX_FILES];
        double section_start = 0;
        struct Cue *cue;
        uint32_t max_bytes = 0;
        int nf;
        int valid = 0;
        int pick;
        int k;
        wchar_t stxt[32];

        if (_wcsicmp(ic->leaf, g_banks[bank].leaf) != 0)
            continue;
        if (!ic->files || !ic->files[0])
            continue;
        wcsncpy_s(files, ic->files, _TRUNCATE);
        if (WideCharToMultiByte(CP_ACP, 0, ic->wave, -1, reps[nrep].name, NAME_SLOT, NULL, NULL) <= 0) {
            log_msg("bad section name");
            continue;
        }
        _snwprintf_s(sec, _TRUNCATE, L"%s:%s", ic->leaf, ic->wave);
        {
            double v = 0;
            int ok_num = parse_number(ic->start, &v);
            section_start = (ok_num && v >= 0.0 && v <= 1.0e7) ? v : 0.0;
        }
        nf = split_files(files, list, MAX_FILES);
        for (k = 0; k < nf; k++) {
            double st = section_start;
            take_start_suffix(list[k], &st);
            if (!file_name_ok(list[k])) {
                log_msg("skip name in [%ls]", sec);
                continue;
            }
            ok[valid] = list[k];
            ok_start[valid] = st;
            valid++;
        }
        if (valid == 0)
            continue;

        cue = &g_cues[g_cue_count];
        memset(cue, 0, sizeof(*cue));
        strcpy_s(cue->name, reps[nrep].name);
        cue->bank = bank;
        cue->loop = g_loop ? 1 : 0;
        for (k = 0; k < valid && cue->count < MAX_FILES; k++) {
            wchar_t full[PATH_N];
            unsigned char *pcm = NULL;
            size_t nbytes = 0;
            DWORD attr;
            struct Track *tr;
            if (_snwprintf_s(full, _TRUNCATE, L"%s\\%s", tracks, ok[k]) < 0)
                continue;
            attr = GetFileAttributesW(full);
            if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
                log_msg("missing %ls for %ls", full, sec);
                continue;
            }
            if (!decode_pcm(ffmpeg, full, &pcm, &nbytes, ok_start[k])) {
                log_msg("decode failed %ls", full);
                continue;
            }
            if (nbytes < 4 || nbytes > 0xFFFFFFFFu) {
                free(pcm);
                continue;
            }
            tr = &cue->tracks[cue->count];
            tr->pcm = pcm;
            tr->bytes = (uint32_t)(nbytes & ~(size_t)3);
            tr->frames = tr->bytes / 4;
            if (tr->frames == 0 || tr->frames > 0x0FFFFFFFu) {
                free(pcm);
                tr->pcm = NULL;
                continue;
            }
            wcsncpy_s(tr->leaf, ok[k], _TRUNCATE);
            if (tr->bytes > max_bytes)
                max_bytes = tr->bytes;
            format_dot(stxt, 32, ok_start[k]);
            log_msg("cue %s file %d %ls start=%ls (%u bytes)",
                    cue->name, cue->count + 1, tr->leaf, stxt, tr->bytes);
            cue->count++;
        }
        if (cue->count == 0)
            continue;
        pick = pick_index(cue->count);
        cue->index = pick;
        cue->played = (uint32_t)1 << pick;
        cue->reserve = max_bytes;
        reps[nrep].pcm = cue->tracks[pick].pcm;
        reps[nrep].pcm_bytes = cue->tracks[pick].bytes;
        reps[nrep].reserve_bytes = max_bytes;
        reps[nrep].loop = cue->loop;
        rep_cue[nrep] = g_cue_count;
        log_msg("cue %s start %d of %d file %ls",
                cue->name, pick + 1, cue->count, cue->tracks[pick].leaf);
        g_cue_count++;
        nrep++;
    }

    if (nrep > 0) {
        wchar_t cache_dir[PATH_N];
        wchar_t *slash;
        int i;
        wcsncpy_s(cache_dir, g_banks[bank].cache_path, _TRUNCATE);
        slash = wcsrchr(cache_dir, L'\\');
        if (slash) {
            *slash = 0;
            CreateDirectoryW(cache_dir, NULL);
        }
        patched = patch_xwb(src_xwb, g_banks[bank].cache_path, reps, nrep, &g_banks[bank].in_memory);
        if (patched > 0) {
            for (i = 0; i < nrep; i++) {
                struct Cue *cue;
                struct Track *tr;
                if (!reps[i].out_ok) {
                    g_cues[rep_cue[i]].reserve = 0;
                    continue;
                }
                cue = &g_cues[rep_cue[i]];
                tr = &cue->tracks[cue->index];
                cue->play_off = reps[i].out_play_off;
                cue->wave_off = reps[i].out_wave_off;
                cue->entry_off = reps[i].out_entry_off;
                cue->reserve = (uint32_t)reps[i].reserve_bytes;
                fill_entry(&cue->current, tr->frames, tr->bytes, cue->play_off, cue->loop);
            }
            g_banks[bank].self_read = CreateFileW(g_banks[bank].cache_path, GENERIC_READ,
                                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
            if (g_banks[bank].self_read == INVALID_HANDLE_VALUE)
                log_msg("private bank read failed (%lu)", GetLastError());
            save_pcm(bank);
            start_idle_thread();
        }
    } else {
        log_msg("no decoded replacements; using stock bank");
    }
    if (patched <= 0)
        release_cues_from(cue_base);
    return patched > 0;
}

static void release_cues_from(int first)
{
    int i, k;
    if (first < 0)
        first = 0;
    for (i = first; i < g_cue_count; i++) {
        for (k = 0; k < g_cues[i].count; k++) {
            free(g_cues[i].tracks[k].pcm);
            g_cues[i].tracks[k].pcm = NULL;
        }
        g_cues[i].count = 0;
    }
    g_cue_count = first;
}

static void remember_handle(HANDLE h, int bank)
{
    int i;
    int full = 0;
    if (!h || h == INVALID_HANDLE_VALUE || bank < 0)
        return;
    EnterCriticalSection(&g_cue_cs);
    for (i = 0; i < g_handle_count; i++) {
        if (g_held[i].h == h) {
            g_held[i].bank = bank;
            LeaveCriticalSection(&g_cue_cs);
            return;
        }
    }
    if (g_handle_count < MAX_HANDLES) {
        g_held[g_handle_count].h = h;
        g_held[g_handle_count].bank = bank;
        g_handle_count++;
    } else {
        full = 1;
    }
    LeaveCriticalSection(&g_cue_cs);
    if (full)
        log_msg("bank handle list full");
}

static int handle_bank(HANDLE h)
{
    int i;
    int bank = -1;
    EnterCriticalSection(&g_cue_cs);
    for (i = 0; i < g_handle_count; i++) {
        if (g_held[i].h == h) {
            bank = g_held[i].bank;
            break;
        }
    }
    LeaveCriticalSection(&g_cue_cs);
    return bank;
}

static void forget_handle(HANDLE h)
{
    int i;
    EnterCriticalSection(&g_cue_cs);
    for (i = 0; i < g_handle_count; i++) {
        if (g_held[i].h == h) {
            g_held[i] = g_held[g_handle_count - 1];
            g_handle_count--;
            break;
        }
    }
    LeaveCriticalSection(&g_cue_cs);
}

static struct Cue *cue_at(int bank, unsigned long long off)
{
    int i;
    for (i = 0; i < g_cue_count; i++) {
        struct Cue *c = &g_cues[i];
        unsigned long long base;
        unsigned long long end;
        if (c->bank != bank || !c->reserve)
            continue;
        base = (unsigned long long)c->wave_off + c->play_off;
        end = base + c->reserve;
        if (off >= base && off < end)
            return c;
    }
    return NULL;
}

static void copy_from_cue(struct Cue *c, unsigned long long rel, unsigned char *dst, DWORD n)
{
    unsigned char *pcm;
    uint32_t bytes;
    DWORD i = 0;
    EnterCriticalSection(&g_cue_cs);
    pcm = c->tracks[c->index].pcm;
    bytes = c->tracks[c->index].bytes;
    c->last_read_ms = GetTickCount();
    c->playing = 1;
    LeaveCriticalSection(&g_cue_cs);
    while (i < n) {
        if (rel >= bytes || !pcm) {
            dst[i++] = 0;
            rel++;
            continue;
        }
        {
            DWORD chunk = n - i;
            if ((unsigned long long)chunk > (unsigned long long)bytes - rel)
                chunk = (DWORD)(bytes - rel);
            memcpy(dst + i, pcm + rel, chunk);
            i += chunk;
            rel += chunk;
        }
    }
}

static int read_self(int bank, unsigned long long off, void *buf, DWORD n)
{
    LARGE_INTEGER li;
    DWORD got = 0;
    int ok = 0;
    HANDLE h;
    if (bank < 0 || bank >= g_bank_count || !g_orig_read)
        return 0;
    h = g_banks[bank].self_read;
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    EnterCriticalSection(&g_self_cs);
    li.QuadPart = (LONGLONG)off;
    if (SetFilePointerEx(h, li, NULL, FILE_BEGIN) &&
        g_orig_read(h, buf, n, &got, NULL) && got == n)
        ok = 1;
    LeaveCriticalSection(&g_self_cs);
    return ok;
}

static int fill_read(int bank, unsigned long long off, unsigned char *dst, DWORD n)
{
    DWORD done = 0;
    while (done < n) {
        struct Cue *c = cue_at(bank, off + done);
        DWORD chunk = n - done;
        int i;
        if (!c) {
            for (i = 0; i < g_cue_count; i++) {
                unsigned long long base;
                if (g_cues[i].bank != bank || !g_cues[i].reserve)
                    continue;
                base = (unsigned long long)g_cues[i].wave_off + g_cues[i].play_off;
                if (base > off + done && base - (off + done) < chunk)
                    chunk = (DWORD)(base - (off + done));
            }
            if (!chunk || !read_self(bank, off + done, dst + done, chunk))
                return 0;
            done += chunk;
            continue;
        }
        {
            unsigned long long base = (unsigned long long)c->wave_off + c->play_off;
            unsigned long long end = base + c->reserve;
            if (off + done + chunk > end)
                chunk = (DWORD)(end - (off + done));
            copy_from_cue(c, (off + done) - base, dst + done, chunk);
            done += chunk;
        }
    }
    return 1;
}

static int read_hits_cue(int bank, unsigned long long off, DWORD n)
{
    DWORD done = 0;
    while (done < n) {
        if (cue_at(bank, off + done))
            return 1;
        done++;
        if (done > 64 && !cue_at(bank, off) && !cue_at(bank, off + n - 1)) {
            int i;
            for (i = 0; i < g_cue_count; i++) {
                unsigned long long base;
                unsigned long long end;
                if (g_cues[i].bank != bank || !g_cues[i].reserve)
                    continue;
                base = (unsigned long long)g_cues[i].wave_off + g_cues[i].play_off;
                end = base + g_cues[i].reserve;
                if (off < end && off + n > base)
                    return 1;
            }
            return 0;
        }
    }
    return 0;
}

static int owned_entry(const unsigned char *p)
{
    const unsigned char *b = (const unsigned char *)g_cues;
    const unsigned char *e = b + sizeof(g_cues);
    return p >= b && p < e;
}

/* The patterns live in writable memory too. Patching them would change the bytes still being compared. */
static int skip_entry(const unsigned char *p, const struct XwbEntry *old_e, const struct XwbEntry *new_e)
{
    const unsigned char *a = (const unsigned char *)old_e;
    const unsigned char *b = (const unsigned char *)new_e;
    if (owned_entry(p))
        return 1;
    if (p + sizeof(*old_e) > a && p < a + sizeof(*old_e))
        return 1;
    if (p + sizeof(*old_e) > b && p < b + sizeof(*new_e))
        return 1;
    return 0;
}

static int region_scan(unsigned char *base, size_t n, const struct XwbEntry *old_e,
                       const struct XwbEntry *new_e, int *hits)
{
    size_t i;
    __try {
        for (i = 0; i + sizeof(*old_e) <= n; i += 4) {
            if (skip_entry(base + i, old_e, new_e))
                continue;
            if (memcmp(base + i, old_e, sizeof(*old_e)) != 0)
                continue;
            memcpy(base + i, new_e, sizeof(*new_e));
            (*hits)++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
    return 1;
}

static int patch_memory_entries(const struct XwbEntry *old_e, const struct XwbEntry *new_e)
{
    MEMORY_BASIC_INFORMATION mbi;
    unsigned char *p = NULL;
    int hits = 0;
    while (VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi)) {
        DWORD prot = mbi.Protect & 0xFF;
        int writable = prot == PAGE_READWRITE || prot == PAGE_WRITECOPY ||
                       prot == PAGE_EXECUTE_READWRITE || prot == PAGE_EXECUTE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && writable && !(mbi.Protect & PAGE_GUARD) && mbi.RegionSize >= sizeof(*old_e))
            region_scan((unsigned char *)mbi.BaseAddress, mbi.RegionSize, old_e, new_e, &hits);
        if ((unsigned char *)mbi.BaseAddress + mbi.RegionSize <= (unsigned char *)mbi.BaseAddress)
            break;
        p = (unsigned char *)mbi.BaseAddress + mbi.RegionSize;
    }
    return hits;
}

static void write_disk_entry(const struct Cue *c, const struct XwbEntry *ent)
{
    HANDLE h;
    if (c->bank < 0 || c->bank >= g_bank_count)
        return;
    h = CreateFileW(g_banks[c->bank].cache_path, GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        log_msg("cue %s disk entry not rewritten (%lu)", c->name, GetLastError());
        return;
    }
    if (!write_at(h, c->entry_off, ent, sizeof(*ent)))
        log_msg("cue %s disk entry write failed", c->name);
    CloseHandle(h);
}

static void advance_cue(struct Cue *c)
{
    struct XwbEntry old_ent;
    struct XwbEntry new_ent;
    struct Track *tr;
    int next;
    int held;
    int hits;
    int restart = 0;
    if (c->bank < 0 || c->bank >= g_bank_count || g_banks[c->bank].in_memory)
        return;
    EnterCriticalSection(&g_cue_cs);
    if (!c->playing || c->count < 2 || c->reserve == 0 ||
        (GetTickCount() - c->last_read_ms) < IDLE_MS) {
        LeaveCriticalSection(&g_cue_cs);
        return;
    }
    held = c->index;
    next = g_shuffle ? pick_fresh(c->count, held, c->played, &restart) : (held + 1) % c->count;
    old_ent = c->current;
    LeaveCriticalSection(&g_cue_cs);

    tr = &c->tracks[next];
    fill_entry(&new_ent, tr->frames, tr->bytes, c->play_off, c->loop);
    hits = patch_memory_entries(&old_ent, &new_ent);
    write_disk_entry(c, &new_ent);

    EnterCriticalSection(&g_cue_cs);
    if (!c->playing || c->index != held || (GetTickCount() - c->last_read_ms) < IDLE_MS) {
        LeaveCriticalSection(&g_cue_cs);
        patch_memory_entries(&new_ent, &old_ent);
        write_disk_entry(c, &old_ent);
        return;
    }
    c->index = next;
    c->played = restart ? ((uint32_t)1 << held) | ((uint32_t)1 << next) : (c->played | ((uint32_t)1 << next));
    c->current = new_ent;
    c->playing = 0;
    LeaveCriticalSection(&g_cue_cs);
    log_msg("cue %s now %d of %d file %ls mem=%d",
            c->name, next + 1, c->count, tr->leaf, hits);
}

static DWORD WINAPI idle_thread(LPVOID unused)
{
    (void)unused;
    for (;;) {
        int i;
        Sleep(200);
        if (g_cue_count <= 0)
            continue;
        for (i = 0; i < g_cue_count; i++)
            advance_cue(&g_cues[i]);
    }
}

static void start_idle_thread(void)
{
    if (g_idle_thread)
        return;
    g_idle_thread = CreateThread(NULL, 0, idle_thread, NULL, 0, NULL);
}

static BOOL read_orig(ReadFileFn orig, HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
    BOOL ok;
    if (!orig)
        return FALSE;
    ok = orig(h, buf, n, got, ov);
    if (!ok && GetLastError() == ERROR_INVALID_HANDLE)
        forget_handle(h);
    return ok;
}

static BOOL detour_read_body(ReadFileFn orig, HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
    unsigned long long off = 0;
    int have = 0;
    int bank = handle_bank(h);
    if (!orig || !g_ready || TlsGetValue(g_tls) || !buf || !n || bank < 0)
        return read_orig(orig, h, buf, n, got, ov);
    if (ov) {
        off = ((unsigned long long)ov->OffsetHigh << 32) | ov->Offset;
        have = 1;
    } else {
        LARGE_INTEGER zero;
        LARGE_INTEGER pos;
        zero.QuadPart = 0;
        if (SetFilePointerEx(h, zero, &pos, FILE_CURRENT)) {
            off = (unsigned long long)pos.QuadPart;
            have = 1;
        }
    }
    if (!have || !read_hits_cue(bank, off, n))
        return read_orig(orig, h, buf, n, got, ov);
    if (!fill_read(bank, off, (unsigned char *)buf, n))
        return read_orig(orig, h, buf, n, got, ov);
    if (!ov) {
        LARGE_INTEGER dist;
        dist.QuadPart = n;
        SetFilePointerEx(h, dist, NULL, FILE_CURRENT);
    } else {
        ov->Internal = 0;
        ov->InternalHigh = n;
        if (ov->hEvent)
            SetEvent(ov->hEvent);
    }
    if (got)
        *got = n;
    return TRUE;
}

static const wchar_t *strip_nt_prefix(const wchar_t *path)
{
    if (path[0] == L'\\' && path[1] == L'?' && path[2] == L'?' && path[3] == L'\\' &&
        _wcsnicmp(path, L"\\??\\UNC\\", 8) != 0)
        return path + 4;
    if (path[0] == L'\\' && path[1] == L'\\' && path[2] == L'?' && path[3] == L'\\')
        return path + 4;
    return path;
}

static const wchar_t *path_leaf(const wchar_t *path)
{
    const wchar_t *base = path;
    const wchar_t *p;
    if (!path)
        return L"";
    for (p = path; *p; p++) {
        if (*p == L'\\' || *p == L'/')
            base = p + 1;
    }
    return base;
}

/* se_normal.arc belongs to the se_normal.xwb bank. se_normal_n.arc does not. */
static int leaf_is_arc_for(const wchar_t *leaf, const wchar_t *xwb)
{
    const wchar_t *dot;
    size_t stem;
    size_t n;
    if (!leaf || !xwb)
        return 0;
    dot = wcsrchr(xwb, L'.');
    if (!dot || _wcsicmp(dot, L".xwb") != 0)
        return 0;
    stem = (size_t)(dot - xwb);
    n = wcslen(leaf);
    if (n != stem + 4 || _wcsnicmp(leaf, xwb, stem) != 0)
        return 0;
    return _wcsicmp(leaf + stem, L".arc") == 0;
}

static int bank_for_path(const wchar_t *path)
{
    const wchar_t *base;
    const wchar_t *cmp;
    int i;
    if (!path || !path[0])
        return -1;
    cmp = strip_nt_prefix(path);
    for (i = 0; i < g_bank_count; i++) {
        if (g_banks[i].cache_path[0] && _wcsicmp(cmp, g_banks[i].cache_path) == 0)
            return -1;
        if (g_banks[i].arc_cache[0] && _wcsicmp(cmp, g_banks[i].arc_cache) == 0)
            return -1;
    }
    base = path_leaf(path);
    for (i = 0; i < g_bank_count; i++) {
        if (_wcsicmp(base, g_banks[i].leaf) == 0)
            return i;
        if (leaf_is_arc_for(base, g_banks[i].leaf))
            return i;
    }
    return -1;
}

static int is_target_path(const wchar_t *path)
{
    return bank_for_path(path) >= 0;
}

#define PCM_MAGIC 0x504D4742u
#define PCM_VERSION 1

static void pcm_sidecar_path(const struct Bank *b, wchar_t *dst, size_t n, int legacy)
{
    wchar_t *slash;
    wchar_t *dot;
    wcsncpy_s(dst, n, b->cache_path, _TRUNCATE);
    if (legacy) {
        slash = wcsrchr(dst, L'\\');
        if (slash)
            slash[1] = 0;
        else
            dst[0] = 0;
        wcscat_s(dst, n, L"bgm_pcm.bin");
        return;
    }
    slash = wcsrchr(dst, L'\\');
    dot = wcsrchr(dst, L'.');
    if (dot && (!slash || dot > slash))
        wcscpy_s(dot, (size_t)((dst + n) - dot), L".bin");
    else
        wcscat_s(dst, n, L".bin");
}

static int write_u32(FILE *f, uint32_t v)
{
    return fwrite(&v, 4, 1, f) == 1;
}

static int read_u32(FILE *f, uint32_t *v)
{
    return fread(v, 4, 1, f) == 1;
}

static int save_pcm(int bank)
{
    wchar_t path[PATH_N];
    FILE *f = NULL;
    uint32_t n = 0;
    int i, k;

    if (bank < 0 || bank >= g_bank_count)
        return 0;
    for (i = 0; i < g_cue_count; i++) {
        if (g_cues[i].bank == bank && g_cues[i].reserve && g_cues[i].count > 0)
            n++;
    }
    if (!n)
        return 0;
    pcm_sidecar_path(&g_banks[bank], path, PATH_N, 0);
    if (_wfopen_s(&f, path, L"wb") != 0 || !f) {
        log_msg("pcm save failed %ls", path);
        return 0;
    }
    if (!write_u32(f, PCM_MAGIC) || !write_u32(f, PCM_VERSION) || !write_u32(f, n))
        goto fail;
    for (i = 0; i < g_cue_count; i++) {
        struct Cue *c = &g_cues[i];
        if (c->bank != bank || !c->reserve || c->count <= 0)
            continue;
        if (fwrite(c->name, 1, NAME_SLOT, f) != NAME_SLOT)
            goto fail;
        if (!write_u32(f, (uint32_t)c->count) || !write_u32(f, c->reserve) ||
            !write_u32(f, c->play_off) || !write_u32(f, c->wave_off) ||
            !write_u32(f, c->entry_off))
            goto fail;
        for (k = 0; k < c->count; k++) {
            struct Track *tr = &c->tracks[k];
            if (!tr->pcm || tr->bytes < 4 || tr->bytes > MAX_PCM)
                goto fail;
            if (!write_u32(f, tr->bytes) || !write_u32(f, tr->frames))
                goto fail;
            if (fwrite(tr->leaf, 1, sizeof(tr->leaf), f) != sizeof(tr->leaf))
                goto fail;
            if (fwrite(tr->pcm, 1, tr->bytes, f) != tr->bytes)
                goto fail;
        }
    }
    fclose(f);
    log_msg("saved %u cue(s) %ls", n, path);
    return 1;
fail:
    if (f)
        fclose(f);
    DeleteFileW(path);
    log_msg("pcm save failed %ls", path);
    return 0;
}

static int load_pcm(int bank)
{
    wchar_t path[PATH_N];
    wchar_t ini[PATH_N];
    FILE *f = NULL;
    struct Bank *b;
    DWORD attr;
    HANDLE xwb = INVALID_HANDLE_VALUE;
    uint32_t magic = 0, ver = 0, n = 0, i;
    int base;
    int legacy = 0;

    if (bank < 0 || bank >= g_bank_count)
        return 0;
    b = &g_banks[bank];
    base = g_cue_count;
    attr = GetFileAttributesW(b->cache_path);
    if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        log_msg("regenerate=0 cache missing %ls", b->cache_path);
        return 0;
    }
    pcm_sidecar_path(b, path, PATH_N, 0);
    if (_wfopen_s(&f, path, L"rb") != 0 || !f) {
        f = NULL;
        if (_wcsicmp(b->leaf, L"bgm_menu.xwb") == 0) {
            pcm_sidecar_path(b, path, PATH_N, 1);
            legacy = 1;
            if (_wfopen_s(&f, path, L"rb") != 0)
                f = NULL;
        }
    }
    if (!f) {
        log_msg("regenerate=0 pcm missing %ls", path);
        return 0;
    }
    if (legacy)
        log_msg("using legacy pcm %ls", path);
    ini_path(ini, PATH_N);
    g_random = (int)GetPrivateProfileIntW(L"bgm", L"random", 1, ini);
    g_shuffle = (int)GetPrivateProfileIntW(L"bgm", L"shuffle", 0, ini);
    g_loop = (int)GetPrivateProfileIntW(L"bgm", L"loop", 1, ini);
    if (!read_u32(f, &magic) || magic != PCM_MAGIC || !read_u32(f, &ver) || ver != PCM_VERSION ||
        !read_u32(f, &n) || n == 0 || base + (int)n > MAX_CUES) {
        log_msg("pcm header rejected");
        goto fail;
    }
    xwb = CreateFileW(b->cache_path, GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    for (i = 0; i < n; i++) {
        struct Cue *c = &g_cues[g_cue_count];
        uint32_t count = 0;
        uint32_t k;
        memset(c, 0, sizeof(*c));
        c->bank = bank;
        if (fread(c->name, 1, NAME_SLOT, f) != NAME_SLOT)
            goto fail;
        c->name[NAME_SLOT - 1] = 0;
        if (!read_u32(f, &count) || count == 0 || count > MAX_FILES)
            goto fail;
        if (!read_u32(f, &c->reserve) || !read_u32(f, &c->play_off) ||
            !read_u32(f, &c->wave_off) || !read_u32(f, &c->entry_off))
            goto fail;
        c->count = (int)count;
        c->loop = g_loop ? 1 : 0;
        g_cue_count++;
        {
            struct XwbEntry ent;
            int adpcm_cue = xwb != INVALID_HANDLE_VALUE &&
                read_at(xwb, c->entry_off, &ent, sizeof(ent)) && (ent.format & 3) == 2;
            for (k = 0; k < count; k++) {
                struct Track *tr = &c->tracks[k];
                if (!read_u32(f, &tr->bytes) || !read_u32(f, &tr->frames))
                    goto fail;
                /* ADPCM reserve is the encoded slot, smaller than the saved PCM. */
                if (tr->bytes < 4 || tr->bytes > MAX_PCM || (tr->bytes & 3) || tr->frames != tr->bytes / 4 ||
                    (!adpcm_cue && tr->bytes > c->reserve))
                    goto fail;
                if (fread(tr->leaf, 1, sizeof(tr->leaf), f) != sizeof(tr->leaf))
                    goto fail;
                tr->leaf[LEAF_N - 1] = 0;
                tr->pcm = (unsigned char *)malloc(tr->bytes);
                if (!tr->pcm || fread(tr->pcm, 1, tr->bytes, f) != tr->bytes)
                    goto fail;
            }
        }
        c->index = pick_index(c->count);
        c->played = (uint32_t)1 << c->index;
        fill_entry(&c->current, c->tracks[c->index].frames, c->tracks[c->index].bytes,
                   c->play_off, c->loop);
        log_msg("cue %s saved start %d of %d file %ls",
                c->name, c->index + 1, c->count, c->tracks[c->index].leaf);
    }
    if (xwb != INVALID_HANDLE_VALUE)
        CloseHandle(xwb);
    xwb = INVALID_HANDLE_VALUE;
    fclose(f);
    f = NULL;
    b->in_memory = 0;
    {
        HANDLE xwb = CreateFileW(b->cache_path, GENERIC_READ,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                 NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (xwb != INVALID_HANDLE_VALUE) {
            for (i = 0; i < (uint32_t)g_cue_count; i++) {
                struct XwbEntry ent;
                if (g_cues[i].bank != bank)
                    continue;
                if (read_at(xwb, g_cues[i].entry_off, &ent, sizeof(ent)) && (ent.format & 3) == 2)
                    b->in_memory = 1;
            }
            CloseHandle(xwb);
        }
    }
    if (!b->in_memory) {
        for (i = 0; i < (uint32_t)g_cue_count; i++) {
            if (g_cues[i].bank == bank)
                write_disk_entry(&g_cues[i], &g_cues[i].current);
        }
    }
    b->self_read = CreateFileW(b->cache_path, GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (b->self_read == INVALID_HANDLE_VALUE)
        log_msg("private bank read failed (%lu)", GetLastError());
    start_idle_thread();
    log_msg("loaded %u cue(s) from %ls", n, path);
    return 1;
fail:
    if (xwb != INVALID_HANDLE_VALUE)
        CloseHandle(xwb);
    if (f)
        fclose(f);
    release_cues_from(base);
    return 0;
}

#define ARC_MAGIC 0x19751120u
#define ARC_PREFIX 64u

static int temp_xwb_path(const struct Bank *b, wchar_t *dst, size_t n)
{
    wchar_t *dot;
    if (!b->cache_path[0])
        return 0;
    wcsncpy_s(dst, n, b->cache_path, _TRUNCATE);
    dot = wcsrchr(dst, L'.');
    if (!dot || (size_t)((dst + n) - dot) < 9)
        return 0;
    wcscpy_s(dot, (size_t)((dst + n) - dot), L".src.xwb");
    return dst[0] != 0;
}

static int copy_span(HANDLE in, unsigned long long in_off, HANDLE out, unsigned long long out_off, uint32_t n)
{
    unsigned char buf[65536];
    while (n) {
        uint32_t chunk = n > sizeof(buf) ? (uint32_t)sizeof(buf) : n;
        if (!read_at(in, in_off, buf, chunk) || !write_at(out, out_off, buf, chunk))
            return 0;
        in_off += chunk;
        out_off += chunk;
        n -= chunk;
    }
    return 1;
}

/* One raw file, payload at 0x40, both sizes equal, file padded to 64. */
static int arc_prefix_ok(const unsigned char *p, unsigned long long file_len, const wchar_t *leaf)
{
    uint32_t magic, count, off, sz, sz2, padded;
    char ascii[LEAF_N];
    int n;
    int i;
    magic = *(const uint32_t *)p;
    count = *(const uint32_t *)(p + 8);
    off = *(const uint32_t *)(p + 0x14);
    sz = *(const uint32_t *)(p + 0x18);
    sz2 = *(const uint32_t *)(p + 0x1C);
    if (magic != ARC_MAGIC || count != 1 || off != ARC_PREFIX || sz == 0 || sz != sz2)
        return 0;
    if ((unsigned long long)ARC_PREFIX + sz > file_len || file_len > 0xFFFFFFFFu)
        return 0;
    padded = (ARC_PREFIX + sz + 63u) & ~63u;
    if (padded != (uint32_t)file_len)
        return 0;
    n = WideCharToMultiByte(CP_ACP, 0, leaf, -1, ascii, LEAF_N, NULL, NULL);
    if (n <= 1)
        return 0;
    n -= 1;
    for (i = 0; i + n <= (int)ARC_PREFIX; i++) {
        if (memcmp(p + i, ascii, (size_t)n) == 0)
            return 1;
    }
    return 0;
}

static int extract_arc_xwb(const wchar_t *arc_path, int bank, wchar_t *dst, size_t dst_n)
{
    HANDLE in = INVALID_HANDLE_VALUE;
    HANDLE out = INVALID_HANDLE_VALUE;
    unsigned char prefix[ARC_PREFIX];
    LARGE_INTEGER file_sz;
    uint32_t sz;
    int ok = 0;
    if (!temp_xwb_path(&g_banks[bank], dst, dst_n))
        return 0;
    in = CreateFileW(arc_path, GENERIC_READ,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (in == INVALID_HANDLE_VALUE || !GetFileSizeEx(in, &file_sz) ||
        !read_at(in, 0, prefix, ARC_PREFIX) ||
        !arc_prefix_ok(prefix, (unsigned long long)file_sz.QuadPart, g_banks[bank].leaf)) {
        log_msg("unsupported arc %ls", arc_path);
        goto done;
    }
    sz = *(uint32_t *)(prefix + 0x18);
    DeleteFileW(dst);
    out = CreateFileW(dst, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE || !copy_span(in, ARC_PREFIX, out, 0, sz)) {
        log_msg("unsupported arc %ls", arc_path);
        goto done;
    }
    ok = 1;
done:
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (in != INVALID_HANDLE_VALUE)
        CloseHandle(in);
    if (!ok)
        DeleteFileW(dst);
    return ok;
}

static int wrap_arc(const wchar_t *arc_path, int bank)
{
    HANDLE in = INVALID_HANDLE_VALUE;
    HANDLE xwb = INVALID_HANDLE_VALUE;
    HANDLE out = INVALID_HANDLE_VALUE;
    unsigned char prefix[ARC_PREFIX];
    unsigned char zeros[64];
    LARGE_INTEGER arc_sz, xwb_sz;
    uint32_t nbytes, total, padded, pad;
    struct Bank *b = &g_banks[bank];
    int ok = 0;
    if (!b->arc_cache[0])
        return 0;
    in = CreateFileW(arc_path, GENERIC_READ,
                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                     NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    xwb = CreateFileW(b->cache_path, GENERIC_READ,
                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                      NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (in == INVALID_HANDLE_VALUE || xwb == INVALID_HANDLE_VALUE ||
        !GetFileSizeEx(in, &arc_sz) || !GetFileSizeEx(xwb, &xwb_sz) ||
        xwb_sz.QuadPart <= 0 ||
        (unsigned long long)xwb_sz.QuadPart > 0xFFFFFFFFull - ARC_PREFIX ||
        !read_at(in, 0, prefix, ARC_PREFIX) ||
        !arc_prefix_ok(prefix, (unsigned long long)arc_sz.QuadPart, b->leaf)) {
        log_msg("unsupported arc %ls", arc_path);
        goto done;
    }
    nbytes = (uint32_t)xwb_sz.QuadPart;
    *(uint32_t *)(prefix + 0x18) = nbytes;
    *(uint32_t *)(prefix + 0x1C) = nbytes;
    DeleteFileW(b->arc_cache);
    out = CreateFileW(b->arc_cache, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (out == INVALID_HANDLE_VALUE || !write_at(out, 0, prefix, ARC_PREFIX) ||
        !copy_span(xwb, 0, out, ARC_PREFIX, nbytes)) {
        log_msg("arc wrap failed %ls", arc_path);
        goto done;
    }
    total = ARC_PREFIX + nbytes;
    padded = (total + 63u) & ~63u;
    pad = padded - total;
    if (pad) {
        memset(zeros, 0, sizeof(zeros));
        if (!write_at(out, total, zeros, pad)) {
            log_msg("arc wrap failed %ls", arc_path);
            goto done;
        }
    }
    ok = 1;
done:
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (xwb != INVALID_HANDLE_VALUE)
        CloseHandle(xwb);
    if (in != INVALID_HANDLE_VALUE)
        CloseHandle(in);
    if (!ok)
        DeleteFileW(b->arc_cache);
    return ok;
}

static int build_arc_xwb(int bank, const wchar_t *arc_path)
{
    wchar_t src[PATH_N];
    int ok;
    if (!g_regenerate)
        return load_pcm(bank);
    if (!extract_arc_xwb(arc_path, bank, src, PATH_N))
        return 0;
    ok = build_from_ini(bank, src);
    DeleteFileW(src);
    return ok;
}

/* serve_arc is set only when this open must return the wrapped arc. */
static int decide_bank(int bank, const wchar_t *opened, int *serve_arc)
{
    struct Bank *b = &g_banks[bank];
    int arc = leaf_is_arc_for(path_leaf(opened), b->leaf);
    int first = !b->decided;
    int use;
    *serve_arc = 0;
    if (first) {
        if (arc)
            b->use_cache = build_arc_xwb(bank, opened);
        else
            b->use_cache = g_regenerate ? build_from_ini(bank, opened) : load_pcm(bank);
        b->decided = 1;
    }
    use = b->use_cache;
    /* A later open must reuse the cache arc. Rebuilding it deletes the file the game is reading. */
    if (use && arc && !b->arc_ready) {
        if (!wrap_arc(opened, bank))
            use = 0;
        else
            b->arc_ready = 1;
    }
    if (first)
        log_msg("%s %ls", use ? "serving rewritten bank" : "serving stock bank", b->leaf);
    if (use && arc)
        *serve_arc = 1;
    return use;
}

static HANDLE open_swapped(const wchar_t *original, DWORD access, DWORD share,
                           LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    int bank;
    int use;
    int serve_arc = 0;
    HANDLE h;
    DWORD open_share;
    const wchar_t *serve;
    struct Bank *b;
    bank = bank_for_path(original);
    if (bank < 0)
        return g_orig_w(original, access, share, sa, disp, flags, tmpl);
    b = &g_banks[bank];
    TlsSetValue(g_tls, (LPVOID)1);
    EnterCriticalSection(&g_build_cs);
    use = decide_bank(bank, original, &serve_arc);
    LeaveCriticalSection(&g_build_cs);
    serve = (use && serve_arc) ? b->arc_cache : b->cache_path;
    /* Share write so a later track can update the cached entry while this handle is open. */
    open_share = share;
    if (use)
        open_share |= FILE_SHARE_WRITE | FILE_SHARE_DELETE;
    h = g_orig_w(use ? serve : original, access, open_share, sa, disp, flags, tmpl);
    if (use && h == INVALID_HANDLE_VALUE) {
        log_msg("cache open failed (%lu); falling back", GetLastError());
        h = g_orig_w(original, access, share, sa, disp, flags, tmpl);
        use = 0;
    }
    TlsSetValue(g_tls, NULL);
    /* The arc is copied once. Splicing xwb-relative offsets would hit the wrong bytes. */
    if (use && !serve_arc && !b->in_memory)
        remember_handle(h, bank);
    return h;
}

static HANDLE detour_w_body(CreateFileWFn orig, LPCWSTR name, DWORD access, DWORD share,
                            LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    if (!orig || !g_ready || TlsGetValue(g_tls) || !is_target_path(name))
        return orig ? orig(name, access, share, sa, disp, flags, tmpl) : INVALID_HANDLE_VALUE;
    return open_swapped(name, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI detour_w0(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE tmpl)
{
    return detour_w_body(g_tramp_w[0], name, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI detour_w1(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE tmpl)
{
    return detour_w_body(g_tramp_w[1], name, access, share, sa, disp, flags, tmpl);
}

static HANDLE detour_a_body(CreateFileAFn orig, LPCSTR name, DWORD access, DWORD share,
                            LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl)
{
    wchar_t wide[PATH_N];
    int n;
    if (!orig || !g_ready || TlsGetValue(g_tls))
        return orig ? orig(name, access, share, sa, disp, flags, tmpl) : INVALID_HANDLE_VALUE;
    if (!name)
        return orig(name, access, share, sa, disp, flags, tmpl);
    n = MultiByteToWideChar(CP_ACP, 0, name, -1, wide, PATH_N);
    if (n <= 0 || !is_target_path(wide))
        return orig(name, access, share, sa, disp, flags, tmpl);
    return open_swapped(wide, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI detour_a0(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE tmpl)
{
    return detour_a_body(g_tramp_a[0], name, access, share, sa, disp, flags, tmpl);
}

static HANDLE WINAPI detour_a1(LPCSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa,
                               DWORD disp, DWORD flags, HANDLE tmpl)
{
    return detour_a_body(g_tramp_a[1], name, access, share, sa, disp, flags, tmpl);
}

static BOOL WINAPI detour_read0(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
    return detour_read_body(g_tramp_read[0], h, buf, n, got, ov);
}

static BOOL WINAPI detour_read1(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED ov)
{
    return detour_read_body(g_tramp_read[1], h, buf, n, got, ov);
}

static int copy_obj_name(BgmObjAttr *oa, wchar_t *dst, size_t n)
{
    USHORT chars;
    if (!oa || !oa->ObjectName || !oa->ObjectName->Buffer || oa->ObjectName->Length < 2 || n < 2)
        return 0;
    chars = (USHORT)(oa->ObjectName->Length / sizeof(wchar_t));
    if (chars >= n)
        chars = (USHORT)(n - 1);
    memcpy(dst, oa->ObjectName->Buffer, chars * sizeof(wchar_t));
    dst[chars] = 0;
    return 1;
}

static int make_nt_path(const wchar_t *win, wchar_t *dst, size_t n)
{
    wchar_t full[PATH_N];
    DWORD got = GetFullPathNameW(win, PATH_N, full, NULL);
    if (!got || got >= PATH_N)
        wcsncpy_s(full, PATH_N, win, _TRUNCATE);
    if (full[0] == L'\\' && full[1] == L'\\' && full[2] != L'?')
        return _snwprintf_s(dst, n, _TRUNCATE, L"\\??\\UNC\\%s", full + 2) > 0;
    return _snwprintf_s(dst, n, _TRUNCATE, L"\\??\\%s", full) > 0;
}

static LONG NTAPI detour_ntcreate(HANDLE *out, ULONG access, BgmObjAttr *oa, BgmIoStatus *io,
                                  LARGE_INTEGER *alloc, ULONG attr, ULONG share, ULONG disp,
                                  ULONG opts, void *ea, ULONG ea_len)
{
    wchar_t name[PATH_N];
    wchar_t win[PATH_N];
    wchar_t nt[PATH_N];
    BgmUnicode us;
    BgmObjAttr swapped;
    int use;
    int serve_arc = 0;
    int named = 0;
    int bank;
    LONG st;
    const wchar_t *serve;
    struct Bank *b;

    if (!g_tramp_ntcreate)
        return -1;
    if (!g_ready || TlsGetValue(g_tls))
        return g_tramp_ntcreate(out, access, oa, io, alloc, attr, share, disp, opts, ea, ea_len);
    /* ObjectName is caller memory. A short buffer must not kill the process. */
    __try {
        named = copy_obj_name(oa, name, PATH_N);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        named = 0;
    }
    bank = named ? bank_for_path(name) : -1;
    if (bank < 0)
        return g_tramp_ntcreate(out, access, oa, io, alloc, attr, share, disp, opts, ea, ea_len);
    b = &g_banks[bank];

    wcsncpy_s(win, PATH_N, strip_nt_prefix(name), _TRUNCATE);
    TlsSetValue(g_tls, (LPVOID)1);
    EnterCriticalSection(&g_build_cs);
    use = decide_bank(bank, win, &serve_arc);
    LeaveCriticalSection(&g_build_cs);
    serve = (use && serve_arc) ? b->arc_cache : b->cache_path;
    if (use && make_nt_path(serve, nt, PATH_N)) {
        us.Buffer = nt;
        us.Length = (USHORT)(wcslen(nt) * sizeof(wchar_t));
        us.MaximumLength = (USHORT)(us.Length + sizeof(wchar_t));
        swapped = *oa;
        swapped.Length = sizeof(swapped);
        swapped.RootDirectory = NULL;
        swapped.ObjectName = &us;
        share |= FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        st = g_tramp_ntcreate(out, access, &swapped, io, alloc, attr, share, disp, opts, ea, ea_len);
        if (st < 0) {
            log_msg("cache open failed (nt %ld); falling back", st);
            st = g_tramp_ntcreate(out, access, oa, io, alloc, attr, share, disp, opts, ea, ea_len);
            use = 0;
        }
    } else {
        st = g_tramp_ntcreate(out, access, oa, io, alloc, attr, share, disp, opts, ea, ea_len);
        use = 0;
    }
    TlsSetValue(g_tls, NULL);
    if (use && !serve_arc && !b->in_memory && st >= 0 && out && *out)
        remember_handle(*out, bank);
    return st;
}

static LONG ntread_orig(HANDLE h, HANDLE event, void *apc, void *ctx, BgmIoStatus *io,
                          void *buf, ULONG n, LARGE_INTEGER *offset, ULONG *key)
{
    LONG st = g_tramp_ntread(h, event, apc, ctx, io, buf, n, offset, key);
    if (st == (LONG)0xC0000008)
        forget_handle(h);
    return st;
}

static LONG NTAPI detour_ntclose(HANDLE h)
{
    LONG st;
    if (!g_tramp_ntclose)
        return -1;
    st = g_tramp_ntclose(h);
    if (st >= 0)
        forget_handle(h);
    return st;
}

static LONG NTAPI detour_ntread(HANDLE h, HANDLE event, void *apc, void *ctx, BgmIoStatus *io,
                                void *buf, ULONG n, LARGE_INTEGER *offset, ULONG *key)
{
    unsigned long long off;
    int bank;
    if (!g_tramp_ntread)
        return -1;
    bank = handle_bank(h);
    /* An APC must be queued by the real call. Completing here leaves the caller waiting. */
    if (!g_ready || TlsGetValue(g_tls) || apc || !buf || !n || !offset || bank < 0)
        return ntread_orig(h, event, apc, ctx, io, buf, n, offset, key);
    off = (unsigned long long)offset->QuadPart;
    if (!read_hits_cue(bank, off, n) || !fill_read(bank, off, (unsigned char *)buf, n))
        return ntread_orig(h, event, apc, ctx, io, buf, n, offset, key);
    if (io) {
        io->Status = 0;
        io->Information = n;
    }
    if (event)
        SetEvent(event);
    return 0;
}

static void *g_hooked[16];
static int g_hooked_n;

static int hook_seen(void *target)
{
    int i;
    for (i = 0; i < g_hooked_n; i++) {
        if (g_hooked[i] == target)
            return 1;
    }
    return 0;
}

/* Wine unimplemented exports are lea rcx; lea rdx; jmp __wine_spec_unimplemented_stub.
   Calling that trampoline raises 0x20474343. Leave those exports alone. */
static int export_is_stub(void *target)
{
    const unsigned char *p = (const unsigned char *)target;
    int stub = 0;
    __try {
        if (p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x0D &&
            p[7] == 0x48 && p[8] == 0x8D && p[9] == 0x15 &&
            (p[14] == 0xE9 || (p[14] == 0xFF && p[15] == 0x25)))
            stub = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        stub = 1;
    }
    return stub;
}

static int hook_export(HMODULE mod, const wchar_t *modname, const char *name,
                       void *detour, void **tramp, void **primary)
{
    void *target;
    MH_STATUS st;
    if (!mod)
        return 1;
    target = (void *)GetProcAddress(mod, name);
    if (!target) {
        log_msg("hook %ls %s missing", modname, name);
        return 1;
    }
    if (export_is_stub(target)) {
        log_msg("hook %ls %s skipped stub", modname, name);
        return 1;
    }
    if (hook_seen(target)) {
        log_msg("hook %ls %s same address", modname, name);
        return 1;
    }
    st = MH_CreateHook(target, detour, tramp);
    if (st == MH_ERROR_ALREADY_CREATED) {
        log_msg("hook %ls %s same address", modname, name);
        if (g_hooked_n < 16)
            g_hooked[g_hooked_n++] = target;
        return 1;
    }
    if (st != MH_OK) {
        log_msg("hook %ls %s: %s", modname, name, MH_StatusToString(st));
        return 0;
    }
    if (g_hooked_n < 16)
        g_hooked[g_hooked_n++] = target;
    if (primary && tramp && *tramp && !*primary)
        *primary = *tramp;
    log_msg("hook %ls %s", modname, name);
    return 1;
}

static DWORD WINAPI init_thread(LPVOID)
{
    wchar_t ini[PATH_N];
    HMODULE k32;
    HMODULE kb;
    HMODULE nt;
    MH_STATUS st;
    int mh = 0;
    const wchar_t *k32_name;

    InitializeCriticalSection(&g_log_cs);
    InitializeCriticalSection(&g_build_cs);
    InitializeCriticalSection(&g_cue_cs);
    InitializeCriticalSection(&g_self_cs);
    init_paths();
    if (g_dir[0]) {
        ini_path(ini, PATH_N);
        g_log_enabled = (int)GetPrivateProfileIntW(L"bgm", L"log", 0, ini);
        g_regenerate = (int)GetPrivateProfileIntW(L"bgm", L"regenerate", 1, ini);
        g_enabled = (int)GetPrivateProfileIntW(L"bgm", L"enabled", 1, ini);
    }
    open_log();
    log_msg("bgm starting enabled=%d regenerate=%d", g_enabled, g_regenerate);
    if (!g_enabled || !g_dir[0]) {
        log_msg("idle");
        return 0;
    }
    load_banks();

    g_tls = TlsAlloc();
    if (g_tls == TLS_OUT_OF_INDEXES) {
        log_msg("TlsAlloc failed");
        return 1;
    }

    /* The game calls kernelbase, not the kernel32 forwarder. Hook both.
       Also hook ntdll so an open that skips both Win32 exports still hits
       NtCreateFile. Wine stub exports are skipped. CloseHandle stays
       unhooked; its trampoline crashed overlay cleanup. */
    k32 = GetModuleHandleW(L"kernel32.dll");
    kb = GetModuleHandleW(L"kernelbase.dll");
    nt = GetModuleHandleW(L"ntdll.dll");
    if (!k32)
        k32 = kb;
    if (!k32 && !nt) {
        log_msg("kernel32 not loaded");
        return 1;
    }

    st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        log_msg("MH_Initialize: %s", MH_StatusToString(st));
        return 1;
    }
    mh = 1;
    k32_name = (k32 && k32 == kb) ? L"kernelbase" : L"kernel32";
    if (k32) {
        hook_export(k32, k32_name, "CreateFileA",
                    (void *)detour_a0, (void **)&g_tramp_a[0], NULL);
        hook_export(k32, k32_name, "CreateFileW",
                    (void *)detour_w0, (void **)&g_tramp_w[0], (void **)&g_orig_w);
        hook_export(k32, k32_name, "ReadFile",
                    (void *)detour_read0, (void **)&g_tramp_read[0], (void **)&g_orig_read);
    }
    if (kb && kb != k32) {
        hook_export(kb, L"kernelbase", "CreateFileA",
                    (void *)detour_a1, (void **)&g_tramp_a[1], NULL);
        hook_export(kb, L"kernelbase", "CreateFileW",
                    (void *)detour_w1, (void **)&g_tramp_w[1], (void **)&g_orig_w);
        hook_export(kb, L"kernelbase", "ReadFile",
                    (void *)detour_read1, (void **)&g_tramp_read[1], (void **)&g_orig_read);
    }
    hook_export(nt, L"ntdll", "NtCreateFile",
                (void *)detour_ntcreate, (void **)&g_tramp_ntcreate, NULL);
    hook_export(nt, L"ntdll", "NtReadFile",
                (void *)detour_ntread, (void **)&g_tramp_ntread, NULL);
    hook_export(nt, L"ntdll", "NtClose",
                (void *)detour_ntclose, (void **)&g_tramp_ntclose, NULL);
    if (!g_orig_w && !g_tramp_ntcreate) {
        log_msg("CreateFile and NtCreateFile not hooked");
        goto fail;
    }
    if (!g_orig_read && !g_tramp_ntread) {
        log_msg("ReadFile and NtReadFile not hooked");
        goto fail;
    }
    InterlockedExchange(&g_ready, 1);
    st = MH_EnableHook(MH_ALL_HOOKS);
    if (st != MH_OK) {
        InterlockedExchange(&g_ready, 0);
        log_msg("MH_EnableHook: %s", MH_StatusToString(st));
        goto fail;
    }
    log_msg("hook enabled");
    return 0;

fail:
    InterlockedExchange(&g_ready, 0);
    if (mh)
        MH_Uninitialize();
    return 1;
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        HANDLE t;
        g_self = mod;
        DisableThreadLibraryCalls(mod);
        t = CreateThread(NULL, 0, init_thread, NULL, 0, NULL);
        if (t)
            CloseHandle(t);
    }
    return TRUE;
}

#else

int wmain(int argc, wchar_t **argv)
{
    unsigned char *pcm = NULL;
    size_t nbytes = 0;
    struct PcmRep reps[2];
    wchar_t side[PATH_N];
    FILE *f = NULL;
    int patched;

    if (argc == 6 && _wcsicmp(argv[1], L"decode") == 0) {
        double start = 0;
        int ok_s;
        int peak = 0;
        size_t i;
        const short *samples;
        ok_s = parse_number(argv[4], &start);
        if (!ok_s || start < 0.0) {
            fprintf(stderr, "usage: bgm_smoke decode ffmpeg.exe input start out.pcm\n");
            return 2;
        }
        if (!decode_pcm(argv[2], argv[3], &pcm, &nbytes, start)) {
            fprintf(stderr, "decode failed\n");
            return 1;
        }
        if (_wfopen_s(&f, argv[5], L"wb") != 0 || !f) {
            free(pcm);
            return 1;
        }
        if (fwrite(pcm, 1, nbytes, f) != nbytes) {
            fclose(f);
            free(pcm);
            return 1;
        }
        fclose(f);
        samples = (const short *)pcm;
        for (i = 0; i + 1 < nbytes; i += 2) {
            int a = samples[i / 2];
            if (a < 0)
                a = -a;
            if (a > peak)
                peak = a;
        }
        printf("bytes=%zu peak=%d\n", nbytes, peak);
        free(pcm);
        return 0;
    }

    if (argc != 5) {
        fprintf(stderr, "usage: bgm_smoke src.xwb dst.xwb ffmpeg.exe tone.wav\n");
        fprintf(stderr, "       bgm_smoke decode ffmpeg.exe input start out.pcm\n");
        return 2;
    }
    if (!decode_pcm(argv[3], argv[4], &pcm, &nbytes, 0.0)) {
        fprintf(stderr, "decode failed\n");
        return 1;
    }
    if (_snwprintf_s(side, _TRUNCATE, L"%s.pcm", argv[2]) < 0) {
        free(pcm);
        return 1;
    }
    if (_wfopen_s(&f, side, L"wb") != 0 || !f) {
        free(pcm);
        return 1;
    }
    if (fwrite(pcm, 1, nbytes, f) != nbytes) {
        fclose(f);
        free(pcm);
        return 1;
    }
    fclose(f);

    memset(reps, 0, sizeof(reps));
    strcpy_s(reps[0].name, "BGM_ENTRY");
    reps[0].pcm = pcm;
    reps[0].pcm_bytes = nbytes;
    reps[0].loop = 1;
    strcpy_s(reps[1].name, "BGM_RESULT");
    reps[1].pcm = pcm;
    reps[1].pcm_bytes = nbytes;
    reps[1].loop = 1;
    patched = patch_xwb(argv[1], argv[2], reps, 2, NULL);
    free(pcm);
    printf("patched=%d pcm_bytes=%zu\n", patched, nbytes);
    return patched == 2 ? 0 : 1;
}

#endif
