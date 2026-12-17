/*
 * ac_dsound.c - DirectSound 8 for the recompiled game (dsound.dll #11 DirectSoundCreate8,
 * #2 DirectSoundEnumerateA, eax.dll #6 EAXDirectSoundCreate8).
 *
 * A software device: every buffer is software ("LOCSOFTWARE"), mixed by one host mixer at
 * 48 kHz stereo float. Buffer memory is guest memory, so Lock hands the game pointers into it
 * and the mixer reads it directly (Unlock has nothing to copy). Supported: PCM 8/16-bit
 * mono/stereo secondary buffers, looping, volume/pan/frequency, 3D buffers and the listener
 * (distance attenuation with min/max distance and rolloff, stereo pan from the listener's
 * orientation, head-relative mode, no Doppler, no cones), position notifications, duplicate
 * buffers. EAX is not offered: IKsPropertySet is not exposed, so the game uses plain DS3D.
 *
 * Output: Android AAudio (data callback drives the mixer); elsewhere a 10 ms timer thread
 * drives it so play cursors advance, and AC_AUDIO_WAV=<path> records the mix for checks.
 */
#define _GNU_SOURCE
#include "tmrt.h"
#include "tmcom.h"
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <aaudio/AAudio.h>
#endif

#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_BADFORMAT 0x88780064u
#define DSERR_INVALIDCALL 0x88780032u
#define DSERR_NODRIVER 0x88780078u
#define DSERR_OUTOFMEMORY 0x8007000Eu
#define DSERR_CONTROLUNAVAIL 0x8878001Eu
#define E_POINTER_ 0x80004003u

#define DSBCAPS_PRIMARYBUFFER 0x1u
#define DSBCAPS_CTRL3D 0x10u
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x100u
#define DSBCAPS_GETCURRENTPOSITION2 0x10000u
#define DSBCAPS_LOCSOFTWARE 0x8u
#define DSBCAPS_MUTE3DATMAXDISTANCE 0x20000u
#define DSBPLAY_LOOPING 0x1u
#define DSBLOCK_FROMWRITECURSOR 0x1u
#define DSBLOCK_ENTIREBUFFER 0x2u
#define DSBPN_OFFSETSTOP 0xFFFFFFFFu
#define DS3DMODE_NORMAL 0u
#define DS3DMODE_HEADRELATIVE 1u
#define DS3DMODE_DISABLE 2u

#define MIX_RATE 48000
#define MAX_VOICES 512

/* PCM is mixed against the device's negotiated output rate, not the requested
 * 48 kHz rate. Exclusive Android routes may negotiate 44.1 kHz (or another
 * native rate); treating those output frames as 48 kHz changes pitch and
 * playback speed. Non-Android timer output remains fixed at MIX_RATE. */
static _Atomic int g_output_rate = MIX_RATE;
#define MAX_NOTIFY 64

typedef struct { float x, y, z; } vec3;

/* Unlock publishes immutable, page-shared PCM snapshots. A streaming game may
 * unlock dozens of small chunks per frame; cloning the complete 115 KB buffer
 * on every unlock caused hundreds of MB/s of needless copying and allocator
 * churn. Copy-on-write 4 KB pages keep callback snapshots immutable while only
 * the pages touched by the guest producer are copied. */
#define DS_PCM_PAGE_SHIFT 12u
#define DS_PCM_PAGE_SIZE (1u << DS_PCM_PAGE_SHIFT)
#define DS_PCM_PAGE_MASK (DS_PCM_PAGE_SIZE - 1u)
typedef struct ds_pcm_page { int refs; uint8_t samples[DS_PCM_PAGE_SIZE]; } ds_pcm_page;
typedef struct ds_pcm { int refs; uint32_t page_count; ds_pcm_page *pages[]; } ds_pcm;
typedef struct { uint32_t va, bytes; int refs; ds_pcm *pcm; pthread_mutex_t pcm_mu; } ds_data;

typedef struct ds_buffer {
    int refs;
    /* live interface objects (buffer, 3D, notify) */
    int primary;
    uint32_t flags;
    ds_data *data;
    uint16_t channels, bits, block, format_tag;
    uint32_t rate, frequency, avg_bytes;
    int32_t volume, pan;            /* hundredths of dB, -10000..0 / -10000..10000 */
    double pos;                     /* play position in frames */
    int playing, looping;
    /* 3D */
    uint32_t mode;
    vec3 position;
    float min_dist, max_dist;
    /* notifications */
    uint32_t n_notify, notify_off[MAX_NOTIFY], notify_ev[MAX_NOTIFY];
    uint32_t last_byte;             /* play cursor (bytes) at the previous mix, for crossings */
    /* Streaming is detected from repeated writes while playing, not merely from two Locks.
     * Static looping buffers must never be mistaken for a streaming ring buffer. */
    uint64_t stream_window_ns;
    uint32_t stream_writes_window;
    int streaming;
    uint64_t last_unlock_ns, max_unlock_gap_ns;
    uint32_t unlock_count_window;
    uint64_t diag_max_unlock_gap_ns;
    uint32_t diag_unlocks_window, diag_underruns_window;
    double frames_since_unlock;
    float env;                      /* smooth 4 ms fade-out / fade-in gain in [0, 1] */
    int underrun_active;
} ds_buffer;

static struct {
    pthread_mutex_t mu;
    ds_buffer *voices[MAX_VOICES];
    /* listener */
    vec3 pos, front, top;
    float rolloff, distance_factor;
    int started;
    FILE *wav; uint32_t wav_bytes;
} g_ds = { .mu = PTHREAD_MUTEX_INITIALIZER, .front = { 0, 0, 1 }, .top = { 0, 1, 0 }, .rolloff = 1.0f, .distance_factor = 1.0f };

static tm_com_class c_ds, c_buf, c_3d, c_lst, c_ntf;

static float f32(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t bits32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static vec3 rdvec(uint32_t va) { vec3 v = { f32(rd32(va)), f32(rd32(va + 4)), f32(rd32(va + 8)) }; return v; }
static void wrvec(uint32_t va, vec3 v) { wr32(va, bits32(v.x)); wr32(va + 4, bits32(v.y)); wr32(va + 8, bits32(v.z)); }

/* ------------------------------------------------------------ mixer */
static uint64_t ds_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static ds_pcm *pcm_create(uint32_t bytes, int silence8) {
    uint32_t pages = (bytes + DS_PCM_PAGE_MASK) >> DS_PCM_PAGE_SHIFT;
    ds_pcm *pcm = calloc(1, sizeof(*pcm) + (size_t)pages * sizeof(pcm->pages[0]));
    if (!pcm) return NULL;
    pcm->refs = 1;
    pcm->page_count = pages;
    for (uint32_t i = 0; i < pages; i++) {
        pcm->pages[i] = malloc(sizeof(ds_pcm_page));
        if (!pcm->pages[i]) {
            for (uint32_t j = 0; j < i; j++) free(pcm->pages[j]);
            free(pcm);
            return NULL;
        }
        pcm->pages[i]->refs = 1;
        memset(pcm->pages[i]->samples, silence8 ? 0x80 : 0, DS_PCM_PAGE_SIZE);
    }
    return pcm;
}

static void pcm_unref(ds_pcm *pcm) {
    if (!pcm || __atomic_sub_fetch(&pcm->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    for (uint32_t i = 0; i < pcm->page_count; i++) {
        ds_pcm_page *page = pcm->pages[i];
        if (__atomic_sub_fetch(&page->refs, 1, __ATOMIC_ACQ_REL) == 0) free(page);
    }
    free(pcm);
}

static ds_pcm *pcm_clone_patch(ds_pcm *old, uint32_t bytes,
                               uint32_t o1, uint32_t p1, uint32_t n1,
                               uint32_t o2, uint32_t p2, uint32_t n2) {
    if (!old) return NULL;
    ds_pcm *next = malloc(sizeof(*next) + (size_t)old->page_count * sizeof(next->pages[0]));
    if (!next) return NULL;
    next->refs = 1;
    next->page_count = old->page_count;
    for (uint32_t i = 0; i < old->page_count; i++) {
        next->pages[i] = old->pages[i];
        __atomic_add_fetch(&next->pages[i]->refs, 1, __ATOMIC_RELAXED);
    }

    /* Clone each touched page once, then apply the one or two Lock regions. */
    const uint32_t offs[2] = { o1, o2 }, ptrs[2] = { p1, p2 }, lens[2] = { n1, n2 };
    for (int r = 0; r < 2; r++) {
        if (!lens[r]) continue;
        uint32_t first = offs[r] >> DS_PCM_PAGE_SHIFT;
        uint32_t last = (offs[r] + lens[r] - 1u) >> DS_PCM_PAGE_SHIFT;
        for (uint32_t i = first; i <= last; i++) {
            /* Pointer inequality means this page was already cloned for the
             * other Lock segment; no fixed upper limit on buffer page count. */
            if (next->pages[i] == old->pages[i]) {
                ds_pcm_page *copy = malloc(sizeof(*copy));
                if (!copy) { pcm_unref(next); return NULL; }
                copy->refs = 1;
                memcpy(copy->samples, next->pages[i]->samples, DS_PCM_PAGE_SIZE);
                ds_pcm_page *shared = next->pages[i];
                next->pages[i] = copy;
                if (__atomic_sub_fetch(&shared->refs, 1, __ATOMIC_ACQ_REL) == 0) free(shared);
            }
        }
        uint32_t done = 0;
        while (done < lens[r]) {
            uint32_t off = offs[r] + done;
            uint32_t page = off >> DS_PCM_PAGE_SHIFT;
            uint32_t in_page = off & DS_PCM_PAGE_MASK;
            uint32_t chunk = DS_PCM_PAGE_SIZE - in_page;
            if (chunk > lens[r] - done) chunk = lens[r] - done;
            memcpy(next->pages[page]->samples + in_page, G2H(ptrs[r] + done), chunk);
            done += chunk;
        }
    }
    (void)bytes;
    return next;
}

static uint8_t pcm_read8(const ds_pcm *pcm, uint32_t off) {
    return pcm->pages[off >> DS_PCM_PAGE_SHIFT]->samples[off & DS_PCM_PAGE_MASK];
}

static int16_t pcm_read16(const ds_pcm *pcm, uint32_t off) {
    int16_t value;
    memcpy(&value, pcm->pages[off >> DS_PCM_PAGE_SHIFT]->samples + (off & DS_PCM_PAGE_MASK), sizeof(value));
    return value;
}


static void signal_event(uint32_t h) {
    tm_object *o = tm_handle_get(h, TMO_EVENT);
    if (!o) return;
    tm_sync_lock(); o->signaled = 1; tm_sync_wake(o); tm_sync_unlock();
}

static float sample_at(const ds_pcm *pcm, const uint8_t *d, uint32_t frame, int ch, const ds_buffer *b) {
    uint32_t off = frame * b->block + (uint32_t)(ch < b->channels ? ch : 0) * (b->bits / 8u);
    if (pcm) {
        if (b->bits == 8) return ((int)pcm_read8(pcm, off) - 128) / 128.0f;
        return pcm_read16(pcm, off) / 32768.0f;
    }
    if (b->bits == 8) return ((int)d[off] - 128) / 128.0f;
    int16_t value; memcpy(&value, d + off, 2); return value / 32768.0f;
}

static void gains(const ds_buffer *b, float *gl, float *gr) {
    float g = b->volume <= -10000 ? 0.0f : powf(10.0f, (float)b->volume / 2000.0f);
    float pan = 0.0f;                                   /* -1 left .. +1 right */
    if ((b->flags & DSBCAPS_CTRL3D) && b->mode != DS3DMODE_DISABLE) {
        vec3 r = b->position;
        if (b->mode == DS3DMODE_NORMAL) { r.x -= g_ds.pos.x; r.y -= g_ds.pos.y; r.z -= g_ds.pos.z; }
        float d = sqrtf(r.x * r.x + r.y * r.y + r.z * r.z) * g_ds.distance_factor;
        float mn = b->min_dist > 0 ? b->min_dist : 1.0f, mx = b->max_dist > mn ? b->max_dist : 1e9f;
        if (d > mx) { if (b->flags & DSBCAPS_MUTE3DATMAXDISTANCE) g = 0; d = mx; }
        if (d > mn) g *= mn / (mn + g_ds.rolloff * (d - mn));
        if (d > 1e-4f) {
            vec3 f = b->mode == DS3DMODE_NORMAL ? g_ds.front : (vec3){ 0, 0, 1 };
            vec3 t = b->mode == DS3DMODE_NORMAL ? g_ds.top : (vec3){ 0, 1, 0 };
            vec3 right = { t.y * f.z - t.z * f.y, t.z * f.x - t.x * f.z, t.x * f.y - t.y * f.x };   /* top x front (left-handed) */
            float rl = sqrtf(right.x * right.x + right.y * right.y + right.z * right.z);
            if (rl > 1e-6f) pan = (r.x * right.x + r.y * right.y + r.z * right.z) / (rl * sqrtf(r.x * r.x + r.y * r.y + r.z * r.z));
        }
    } else if (b->pan) {
        pan = b->pan > 0 ? 1.0f - powf(10.0f, -(float)b->pan / 2000.0f) : -(1.0f - powf(10.0f, (float)b->pan / 2000.0f));
    }
    if (pan > 1) pan = 1;
    if (pan < -1) pan = -1;
    float a = (pan + 1.0f) * 0.78539816f;              /* equal power, unity at centre */
    *gl = g * cosf(a) * 1.41421356f; *gr = g * sinf(a) * 1.41421356f;
    if (*gl > g) *gl = g;
    if (*gr > g) *gr = g;
}

typedef struct {
    ds_buffer *owner;              /* reference held until this snapshot is mixed */
    uint32_t va, bytes, count, block;
    ds_pcm *pcm;
    uint16_t channels, bits;
    double pos, step, frames_since_unlock;
    float gl, gr, env;
    int streaming, looping;
    uint32_t render_frames;
} ds_mix_voice;

static void buf_unref(void *h);

static void mix(float *out, uint32_t frames) {
    memset(out, 0, sizeof(float) * 2 * frames);
    uint32_t events[64]; int nev = 0;
    ds_mix_voice voices[MAX_VOICES];
    uint32_t nvoices = 0;
    int active = 0, streaming_active = 0;
    uint64_t producer_gap_max_ns = 0;
    uint32_t producer_unlocks = 0;

    /*
     * Keep the shared-state critical section short. The previous mixer held
     * g_ds.mu while decoding/interpolating every sample. That made game-side
     * DirectSound calls wait behind the entire audio callback and could create
     * exactly the long producer gaps reported in diagnostics. Snapshot voice
     * state and advance cursors under the lock, then do PCM mixing lock-free.
     */
    pthread_mutex_lock(&g_ds.mu);
    for (int i = 0; i < MAX_VOICES; i++) {
        ds_buffer *b = g_ds.voices[i];
        if (!b || !b->playing || !b->data || !b->block) continue;
        uint32_t count = b->data->bytes / b->block;
        if (!count) continue;

        ds_mix_voice *v = &voices[nvoices++];
        __atomic_add_fetch(&b->refs, 1, __ATOMIC_RELAXED);
        v->owner = b;
        v->va = b->data->va;
        v->bytes = b->data->bytes;
        v->pcm = b->data->pcm;
        if (v->pcm) __atomic_add_fetch(&v->pcm->refs, 1, __ATOMIC_RELAXED);
        v->count = count;
        v->block = b->block;
        v->channels = b->channels;
        v->bits = b->bits;
        v->pos = b->pos;
        int output_rate = atomic_load_explicit(&g_output_rate, memory_order_relaxed);
        if (output_rate < 8000 || output_rate > 192000) output_rate = MIX_RATE;
        v->step = (double)b->frequency / (double)output_rate;
        v->streaming = b->looping && b->streaming;
        v->looping = b->looping;
        v->frames_since_unlock = b->frames_since_unlock;
        v->env = b->env;
        gains(b, &v->gl, &v->gr);

        /* Determine how many frames remain before a non-looping voice stops. */
        v->render_frames = frames;
        if (!b->looping && v->step > 0.0 && v->pos < (double)count) {
            double remain = ((double)count - v->pos) / v->step;
            if (remain < (double)v->render_frames)
                v->render_frames = remain > 0.0 ? (uint32_t)ceil(remain) : 0;
        }

        /* Advance stream guard state in O(frames), but without sample decoding. */
        if (v->streaming) {
            double limit = count > 192u ? (double)(count - 192u) : 0.0;
            double fs = b->frames_since_unlock;
            float env = b->env;
            int underrun = b->underrun_active;
            for (uint32_t k = 0; k < frames; k++) {
                if (fs >= limit) {
                    env -= (1.0f / 192.0f);
                    if (env < 0.0f) env = 0.0f;
                    if (!underrun && fs >= (double)count) {
                        extern volatile uint32_t g_ds_stat_underruns;
                        __atomic_add_fetch(&g_ds_stat_underruns, 1, __ATOMIC_RELAXED);
                        b->diag_underruns_window++;
                        underrun = 1;
                    }
                } else {
                    underrun = 0;
                    if (env < 1.0f) {
                        env += (1.0f / 192.0f);
                        if (env > 1.0f) env = 1.0f;
                    }
                }
                fs += v->step;
            }
            b->frames_since_unlock = fs;
            b->env = env;
            b->underrun_active = underrun;
        }

        /* Cursor and notifications are state, so commit them before releasing the lock. */
        double next_pos = b->pos + v->step * frames;
        if (next_pos >= (double)count) {
            if (b->looping) next_pos = fmod(next_pos, (double)count);
            else { b->playing = 0; next_pos = 0.0; }
        }
        b->pos = next_pos;
        if (b->n_notify) {
            uint32_t now = b->playing ? (uint32_t)b->pos * b->block : 0;
            uint32_t before = b->last_byte;
            for (uint32_t k = 0; k < b->n_notify; k++) {
                uint32_t o = b->notify_off[k];
                int hit;
                if (o == DSBPN_OFFSETSTOP) hit = !b->playing;
                else if (now >= before) hit = o >= before && o < now;
                else hit = o >= before || o < now;
                if (hit && nev < 64) events[nev++] = b->notify_ev[k];
            }
            b->last_byte = now;
        }
        active++;
        if (b->streaming) streaming_active++;
        if (b->max_unlock_gap_ns > producer_gap_max_ns)
            producer_gap_max_ns = b->max_unlock_gap_ns;
        producer_unlocks += b->unlock_count_window;
        b->max_unlock_gap_ns = 0;
        b->unlock_count_window = 0;
    }
    pthread_mutex_unlock(&g_ds.mu);

    /* Decode and mix PCM outside g_ds.mu. No game thread waits on this work. */
    for (uint32_t vi = 0; vi < nvoices; vi++) {
        ds_mix_voice *v = &voices[vi];
        ds_buffer meta = {0};
        meta.channels = v->channels; meta.bits = v->bits; meta.block = (uint16_t)v->block;
        /* PCM snapshots are page-backed; d is only used by sample_at when no snapshot exists. */
        const uint8_t *d = v->pcm ? NULL : G2H(v->va);
        double pos = v->pos;
        double fs_start = v->frames_since_unlock;
        float env = v->env;
        double limit = v->count > 192u ? (double)(v->count - 192u) : 0.0;
        for (uint32_t k = 0; k < v->render_frames; k++) {
            if (v->streaming) {
                int starving = fs_start + v->step * k >= limit;
                if (starving) { env -= (1.0f / 192.0f); if (env < 0.0f) env = 0.0f; }
                else if (env < 1.0f) { env += (1.0f / 192.0f); if (env > 1.0f) env = 1.0f; }
            }
            if (pos >= (double)v->count) {
                if (v->looping) pos = fmod(pos, (double)v->count);
                else break;
            }
            uint32_t a = (uint32_t)pos;
            uint32_t next = a + 1 < v->count ? a + 1 : (v->looping ? 0 : a);
            float frac = (float)(pos - a);
            float l0 = sample_at(v->pcm, d, a, 0, &meta), l1 = sample_at(v->pcm, d, next, 0, &meta);
            float r0 = sample_at(v->pcm, d, a, 1, &meta), r1 = sample_at(v->pcm, d, next, 1, &meta);
            float gain = v->streaming ? env : 1.0f;
            out[2 * k] += (l0 + (l1 - l0) * frac) * v->gl * gain;
            out[2 * k + 1] += (r0 + (r1 - r0) * frac) * v->gr * gain;
            pos += v->step;
        }
        pcm_unref(v->pcm);
        buf_unref(v->owner);
    }

    static uint64_t frames_total, next_report = MIX_RATE * 10ull;
    static float peak; static int stats = -1;
    static uint64_t producer_gap_window_ns;
    static uint32_t producer_unlocks_window;
    static int streaming_peak_window;
    if (producer_gap_max_ns > producer_gap_window_ns) producer_gap_window_ns = producer_gap_max_ns;
    producer_unlocks_window += producer_unlocks;
    if (streaming_active > streaming_peak_window) streaming_peak_window = streaming_active;
    if (stats < 0) { const char *e = getenv("AC_AUDIO_STATS"); stats = !(e && *e == '0'); }
    for (uint32_t i = 0; i < 2 * frames; i++) { float a = fabsf(out[i]); if (a > peak) peak = a; }
    frames_total += frames;
    if (stats && frames_total >= next_report) {
        extern volatile uint32_t g_ds_stat_locks, g_ds_stat_nz, g_ds_stat_underruns;
        uint32_t locks = __atomic_load_n(&g_ds_stat_locks, __ATOMIC_RELAXED);
        uint32_t nz = __atomic_load_n(&g_ds_stat_nz, __ATOMIC_RELAXED);
        uint32_t ur = __atomic_load_n(&g_ds_stat_underruns, __ATOMIC_RELAXED);
        uint32_t unlocks = producer_unlocks_window;
        uint64_t write_gap = producer_gap_window_ns;
        int stream_peak = streaming_peak_window;
        __atomic_store_n(&g_ds_stat_locks, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ds_stat_nz, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ds_stat_underruns, 0, __ATOMIC_RELAXED);
        producer_unlocks_window = 0; producer_gap_window_ns = 0; streaming_peak_window = 0;
        next_report += MIX_RATE * 10ull;
        TM_INFO("DirectSound: %d buffers playing (%d streaming peak), mix peak %.3f (last 10 s, locks=%u, nz=%u, underruns=%u, producer_unlocks=%u max_write_gap=%.1f ms)",
                active, stream_peak, peak, locks, nz, ur, unlocks, write_gap / 1e6);
        /* Global counters hid which ring actually starved (the app has both
         * 85 ms and 603 ms DirectSound buffers). Report each live voice. */
        pthread_mutex_lock(&g_ds.mu);
        uint64_t report_now = ds_now_ns();
        for (int i = 0; i < MAX_VOICES; i++) {
            ds_buffer *b = g_ds.voices[i];
            if (!b || !b->playing || !b->data || !b->block) continue;
            double duration_ms = (double)(b->data->bytes / b->block) * 1000.0 / (double)b->rate;
            double since_ms = b->frequency ? b->frames_since_unlock * 1000.0 / (double)b->frequency : 0.0;
            double age_ms = b->last_unlock_ns && report_now >= b->last_unlock_ns
                    ? (double)(report_now - b->last_unlock_ns) / 1e6 : -1.0;
            TM_INFO("DirectSound: buffer id=%08X bytes=%u duration=%.1fms rate=%u freq=%u streaming=%d pos=%u sinceUnlock=%.1fms lastUnlockAge=%.1fms unlocks=%u maxGap=%.1fms underruns=%u env=%.2f",
                    b->data->va, b->data->bytes, duration_ms, b->rate, b->frequency, b->streaming,
                    (uint32_t)b->pos * b->block, since_ms, age_ms, b->diag_unlocks_window,
                    b->diag_max_unlock_gap_ns / 1e6, b->diag_underruns_window, b->env);
            b->diag_unlocks_window = 0;
            b->diag_max_unlock_gap_ns = 0;
            b->diag_underruns_window = 0;
        }
        pthread_mutex_unlock(&g_ds.mu);
        peak = 0;
    }
    for (uint32_t i = 0; i < 2 * frames; i++) { float value = out[i]; out[i] = value > 1.0f ? 1.0f : value < -1.0f ? -1.0f : value; }
    for (int i = 0; i < nev; i++) signal_event(events[i]);
    if (g_ds.wav) {
        int16_t s[960];
        for (uint32_t i = 0; i < 2 * frames && i < 960; i++) s[i] = (int16_t)(out[i] * 32767.0f);
        fwrite(s, 2, 2 * frames, g_ds.wav); g_ds.wav_bytes += 4 * frames;
    }
}
static volatile int g_paused;
void tm_audio_pause(int paused) { g_paused = paused; }

#ifdef __ANDROID__
/* The game's timing must never hang on the audio device: DARE waits for streamed speech to
 * finish (cut-scenes advance on it) and that only happens while play cursors move. AAudio stops
 * calling back for good when the route changes under a stream (another app starting a
 * voice-communication capture, headphones, Bluetooth): the stream is then DISCONNECTED. So
 *   - an error callback asks the supervisor thread to reopen the stream;
 *   - the supervisor drives the mixer itself (into silence) whenever no callback has come for
 *     100 ms, so cursors and notifications keep going until output is back. */
static AAudioStream *g_aa;
static _Atomic int g_aa_restart;
static _Atomic int g_aa_use_none;
static _Atomic uint64_t g_aa_last_cb;
static _Atomic uint64_t g_aa_max_gap_ns;
static _Atomic uint64_t g_aa_max_work_ns;
static _Atomic uint32_t g_aa_cb_count;
/* AAudio callback and the watchdog's silent clock-advance fallback can overlap
 * when a stalled callback resumes. They must never advance DirectSound cursors
 * or mix the same voices concurrently. The real-time callback never waits. */
static _Atomic int g_aa_mix_busy;
static _Atomic uint32_t g_aa_mix_contention;
static _Atomic uint32_t g_aa_fallback_mixes;
static void aa_atomic_max(_Atomic uint64_t *dst, uint64_t value) {
    uint64_t old = atomic_load_explicit(dst, memory_order_relaxed);
    while (value > old && !atomic_compare_exchange_weak_explicit(
            dst, &old, value, memory_order_relaxed, memory_order_relaxed)) {}
}
static aaudio_data_callback_result_t aa_cb(AAudioStream *s, void *u, void *data, int32_t frames) {
    (void)s; (void)u;
    uint64_t start = ds_now_ns();
    uint64_t previous = atomic_exchange_explicit(&g_aa_last_cb, start, memory_order_relaxed);
    if (previous && start > previous) aa_atomic_max(&g_aa_max_gap_ns, start - previous);
    /* Never block the AAudio real-time thread. If the supervisor is advancing
     * the game clock after a callback stall, output silence for this one callback
     * rather than mixing/advancing every DirectSound voice twice concurrently. */
    if (atomic_exchange_explicit(&g_aa_mix_busy, 1, memory_order_acquire)) {
        memset(data, 0, sizeof(float) * 2 * (size_t)frames);
        atomic_fetch_add_explicit(&g_aa_mix_contention, 1, memory_order_relaxed);
    } else {
        if (g_paused) memset(data, 0, sizeof(float) * 2 * (size_t)frames);
        else mix((float *)data, (uint32_t)frames);
        atomic_store_explicit(&g_aa_mix_busy, 0, memory_order_release);
    }
    aa_atomic_max(&g_aa_max_work_ns, ds_now_ns() - start);
    atomic_fetch_add_explicit(&g_aa_cb_count, 1, memory_order_relaxed);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}
static void aa_err(AAudioStream *s, void *u, aaudio_result_t err) {
    (void)s; (void)u;
    TM_WARN("DirectSound: AAudio stream error %d (%s): reopening", err, AAudio_convertResultToText(err));
    if (err == AAUDIO_ERROR_TIMEOUT) g_aa_use_none = 1;
    g_aa_restart = 1;                                    /* closing here is not allowed: the supervisor does it */
}
static int open_output_mode(int use_none, int exclusive) {
    AAudioStreamBuilder *bld = NULL; AAudioStream *st = NULL;
    if (AAudio_createStreamBuilder(&bld) != AAUDIO_OK) return 0;
    AAudioStreamBuilder_setDirection(bld, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(bld, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(bld, 2);
    AAudioStreamBuilder_setSampleRate(bld, MIX_RATE);
    AAudioStreamBuilder_setPerformanceMode(bld, use_none ? AAUDIO_PERFORMANCE_MODE_NONE : AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setSharingMode(bld, exclusive ? AAUDIO_SHARING_MODE_EXCLUSIVE : AAUDIO_SHARING_MODE_SHARED);
    if (use_none) AAudioStreamBuilder_setFramesPerDataCallback(bld, 480); /* 10 ms callbacks for compatibility fallback */
    AAudioStreamBuilder_setUsage(bld, AAUDIO_USAGE_GAME);
    AAudioStreamBuilder_setContentType(bld, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setDataCallback(bld, aa_cb, NULL);
    AAudioStreamBuilder_setErrorCallback(bld, aa_err, NULL);
    int ok = AAudioStreamBuilder_openStream(bld, &st) == AAUDIO_OK;
    AAudioStreamBuilder_delete(bld);
    if (!ok) return 0;
    int32_t actual_rate = AAudioStream_getSampleRate(st);
    if (actual_rate < 8000 || actual_rate > 192000) actual_rate = MIX_RATE;
    /* Publish the negotiated rate before starting callbacks. */
    atomic_store_explicit(&g_output_rate, actual_rate, memory_order_relaxed);
    int32_t burst = AAudioStream_getFramesPerBurst(st);
    int32_t cap = AAudioStream_getBufferCapacityInFrames(st);
    /* Keep hardware latency low. Prefer a short 4-burst queue; exclusive
     * MMAP/direct paths generally need less buffering than shared mixer paths. */
    int32_t want = burst > 0 ? burst * (exclusive ? 4 : 5) : 384;
    int32_t min_want = burst > 0 ? burst * 3 : 288;
    if (want < min_want) want = min_want;
    if (cap > 0 && want > cap) want = cap;
    int32_t actual = AAudioStream_setBufferSizeInFrames(st, want);
    if (AAudioStream_requestStart(st) != AAUDIO_OK) { AAudioStream_close(st); return 0; }
    g_aa = st;
    g_aa_last_cb = ds_now_ns();
    int32_t actual_perf = AAudioStream_getPerformanceMode(st);
    int32_t actual_sharing = AAudioStream_getSharingMode(st);
    TM_INFO("DirectSound: AAudio output %d Hz stereo float (mix_rate=%d requested=%s/%s actual=%s/%s burst=%d buf=%d cap=%d callback=%d)",
            actual_rate, atomic_load_explicit(&g_output_rate, memory_order_relaxed),
            use_none ? "NONE" : "LOW_LATENCY", exclusive ? "EXCLUSIVE" : "SHARED",
            actual_perf == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "LOW_LATENCY" :
                actual_perf == AAUDIO_PERFORMANCE_MODE_POWER_SAVING ? "POWER_SAVING" : "NONE",
            actual_sharing == AAUDIO_SHARING_MODE_EXCLUSIVE ? "EXCLUSIVE" : "SHARED",
            burst, actual, cap, AAudioStream_getFramesPerDataCallback(st));
    return 1;
}
static int open_output(void) {
    /* Prefer exclusive LOW_LATENCY (MMAP/direct when supported), then shared
     * LOW_LATENCY. Fall back to shared NONE only when Android rejects both. */
    if (!g_aa_use_none && open_output_mode(0, 1)) return 1;
    if (!g_aa_use_none && open_output_mode(0, 0)) return 1;
    g_aa_use_none = 1;
    return open_output_mode(1, 0);
}
static void *supervisor_main(void *arg) {
    (void)arg;
    static float scratch[2 * 480];
    uint64_t next_try = 0, next_health_report = 0;
    for (;;) {
        usleep(10000);
        uint64_t now = ds_now_ns();
        if (g_aa_restart && now >= next_try) {
            g_aa_restart = 0;
            if (g_aa) { AAudioStream_requestStop(g_aa); AAudioStream_close(g_aa); g_aa = NULL; }
            if (!open_output()) { g_aa_restart = 1; next_try = now + 500000000ull; }
        }
        if (g_aa && !g_aa_restart) {
            aaudio_stream_state_t st = AAudioStream_getState(g_aa);
            if (st == AAUDIO_STREAM_STATE_DISCONNECTED || st == AAUDIO_STREAM_STATE_CLOSED) g_aa_restart = 1;
            if (now >= next_health_report) {
                int32_t xruns = AAudioStream_getXRunCount(g_aa);
                int32_t queued = AAudioStream_getBufferSizeInFrames(g_aa);
                int32_t rate = AAudioStream_getSampleRate(g_aa);
                int64_t ts_frame = 0, ts_ns = 0;
                aaudio_result_t ts_result = AAudioStream_getTimestamp(g_aa, CLOCK_MONOTONIC, &ts_frame, &ts_ns);
                int64_t frames_written = AAudioStream_getFramesWritten(g_aa);
                double timestamp_age_ms = (ts_result == AAUDIO_OK && now >= (uint64_t)ts_ns)
                        ? (double)(now - (uint64_t)ts_ns) / 1e6 : -1.0;
                int64_t pending_frames = -1;
                if (ts_result == AAUDIO_OK && frames_written >= ts_frame && rate > 0 && timestamp_age_ms >= 0.0) {
                    int64_t elapsed_frames = (int64_t)(timestamp_age_ms * (double)rate / 1000.0);
                    pending_frames = frames_written - ts_frame - elapsed_frames;
                    if (pending_frames < 0) pending_frames = 0;
                }
                double pending_ms = (pending_frames >= 0 && rate > 0)
                        ? (double)pending_frames * 1000.0 / (double)rate : -1.0;
                int32_t burst = AAudioStream_getFramesPerBurst(g_aa);
                int32_t callback_frames = AAudioStream_getFramesPerDataCallback(g_aa);
                int32_t capacity = AAudioStream_getBufferCapacityInFrames(g_aa);
                int32_t perf = AAudioStream_getPerformanceMode(g_aa);
                int32_t sharing = AAudioStream_getSharingMode(g_aa);
                uint64_t max_gap = atomic_exchange_explicit(&g_aa_max_gap_ns, 0, memory_order_relaxed);
                uint64_t max_work = atomic_exchange_explicit(&g_aa_max_work_ns, 0, memory_order_relaxed);
                uint32_t callbacks = atomic_exchange_explicit(&g_aa_cb_count, 0, memory_order_relaxed);
                uint32_t contention = atomic_exchange_explicit(&g_aa_mix_contention, 0, memory_order_relaxed);
                uint32_t fallback_mixes = atomic_exchange_explicit(&g_aa_fallback_mixes, 0, memory_order_relaxed);
                TM_INFO("DirectSound: AAudio health xruns=%d queued=%d frames (%.1f ms) capacity=%d burst=%d callback=%d rate=%d perf=%s sharing=%s timestamp=%s pending=%.2f ms ts_age=%.2f ms callbacks=%u max_gap=%.2f ms max_mix=%.2f ms mix_contention=%u fallback_mixes=%u",
                        xruns, queued, rate > 0 ? queued * 1000.0 / rate : 0.0, capacity, burst, callback_frames, rate,
                        perf == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY ? "LOW_LATENCY" :
                            perf == AAUDIO_PERFORMANCE_MODE_POWER_SAVING ? "POWER_SAVING" : "NONE",
                        sharing == AAUDIO_SHARING_MODE_EXCLUSIVE ? "EXCLUSIVE" : "SHARED",
                        ts_result == AAUDIO_OK ? "OK" : AAudio_convertResultToText(ts_result),
                        pending_ms, timestamp_age_ms, callbacks, max_gap / 1e6, max_work / 1e6, contention, fallback_mixes);
                next_health_report = now + 10000000000ull;
            }
        }
        /* no callback for 100 ms: keep the game's sound clock running ourselves; if LOW_LATENCY
         * MMAP stalls for > 300 ms on Android 15/16/17 Qualcomm, automatically fall back to NONE. */
        uint64_t last = g_aa_last_cb, age = last < now ? now - last : 0;
        if (!g_paused && g_aa && !g_aa_use_none && age > 300000000ull) {
            TM_WARN("DirectSound: LOW_LATENCY AAudio stalled %llu ms; falling back to PERFORMANCE_MODE_NONE",
                    (unsigned long long)(age / 1000000ull));
            g_aa_use_none = 1;
            g_aa_restart = 1;
        }
        if (!g_paused && age > 100000000ull) {
            static uint64_t warned;
            if (now - warned > 10000000000ull) { warned = now; TM_WARN("DirectSound: no audio callback for %llu ms, mixing without output", (unsigned long long)(age / 1000000ull)); }
            /* This path only advances DirectSound cursors into silence while
             * AAudio is stalled. Serialize it with aa_cb(): callbacks may resume
             * at any instant, and a double mix would advance play cursors twice,
             * race voice state, and produce skips/crackles plus A/V drift. */
            if (!atomic_exchange_explicit(&g_aa_mix_busy, 1, memory_order_acquire)) {
                mix(scratch, 480);
                atomic_store_explicit(&g_aa_mix_busy, 0, memory_order_release);
                atomic_fetch_add_explicit(&g_aa_fallback_mixes, 1, memory_order_relaxed);
            }
        }
    }
    return NULL;
}
static int start_output(void) {
    g_aa_last_cb = ds_now_ns();
    int ok = open_output();
    if (!ok) { TM_WARN("DirectSound: no AAudio output yet; mixing without output until one opens"); g_aa_restart = 1; }
    pthread_t t; pthread_create(&t, NULL, supervisor_main, NULL); pthread_detach(t);
    return 1;                                            /* the game always gets a working device */
}
#else
static void *timer_main(void *arg) {
    (void)arg;
    float buf[960];
    struct timespec next; clock_gettime(CLOCK_MONOTONIC, &next);
    for (;;) {
        next.tv_nsec += 10000000; if (next.tv_nsec >= 1000000000) { next.tv_nsec -= 1000000000; next.tv_sec++; }
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL);
        if (!g_paused) mix(buf, 480);
        if (g_ds.wav && (g_ds.wav_bytes & 0xFFFFF) < 1920) {       /* keep the WAV header current (~every 5 s) */
            long p = ftell(g_ds.wav); uint32_t riff = 36 + g_ds.wav_bytes;
            fseek(g_ds.wav, 4, SEEK_SET); fwrite(&riff, 4, 1, g_ds.wav);
            fseek(g_ds.wav, 40, SEEK_SET); fwrite(&g_ds.wav_bytes, 4, 1, g_ds.wav);
            fseek(g_ds.wav, p, SEEK_SET); fflush(g_ds.wav);
        }
    }
    return NULL;
}
static int start_output(void) {
    const char *w = getenv("AC_AUDIO_WAV");
    if (w && *w && (g_ds.wav = fopen(w, "wb"))) {
        static const uint8_t hdr[44] = { 'R','I','F','F',0,0,0,0,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,2,0,
            0x80,0xBB,0,0, 0x00,0xEE,0x02,0, 4,0,16,0,'d','a','t','a',0,0,0,0 };
        fwrite(hdr, 1, 44, g_ds.wav);
    }
    pthread_t t; pthread_create(&t, NULL, timer_main, NULL); pthread_detach(t);
    TM_INFO("DirectSound: host mixer timer (%s)", g_ds.wav ? "recording to AC_AUDIO_WAV" : "no output");
    return 1;
}
#endif

/* ------------------------------------------------------------ objects */
static ds_buffer *buf_of(uint32_t obj) { return (ds_buffer *)tm_com_host(obj); }
static void buf_unref(void *h) {
    ds_buffer *b = h;
    /* Serialize final release with mixer snapshot acquisition. Otherwise a
     * final COM Release could reach zero just before the callback takes a
     * reference from the voice table. */
    pthread_mutex_lock(&g_ds.mu);
    int remaining = __atomic_sub_fetch(&b->refs, 1, __ATOMIC_ACQ_REL);
    if (remaining > 0) { pthread_mutex_unlock(&g_ds.mu); return; }
    for (int i = 0; i < MAX_VOICES; i++) if (g_ds.voices[i] == b) g_ds.voices[i] = NULL;
    pthread_mutex_unlock(&g_ds.mu);
    if (b->data && --b->data->refs == 0) { tm_gfree(b->data->va); pcm_unref(b->data->pcm); pthread_mutex_destroy(&b->data->pcm_mu); free(b->data); }
    free(b);
}
static uint32_t new_iface(tm_com_class *c, ds_buffer *b) { __atomic_add_fetch(&b->refs, 1, __ATOMIC_RELAXED); return tm_com_new(c, b); }

static const tm_guid IID_DS = { 0x279AFA83, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DS8 = { 0xC50A7E93, 0xF395, 0x4834, { 0x9E, 0xF6, 0x7F, 0xA9, 0x9D, 0xE5, 0x09, 0x66 } };
static const tm_guid IID_DSB = { 0x279AFA85, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DSB8 = { 0x6825A449, 0x7524, 0x4D82, { 0x92, 0x0F, 0x50, 0xE3, 0x6A, 0xB3, 0xAB, 0x1E } };
static const tm_guid IID_DS3DB = { 0x279AFA86, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DS3DL = { 0x279AFA84, 0x4981, 0x11CE, { 0xA5, 0x21, 0x00, 0x20, 0xAF, 0x0B, 0xE5, 0x60 } };
static const tm_guid IID_DSN = { 0xB0210783, 0x89CD, 0x11D0, { 0xAF, 0x08, 0x00, 0xA0, 0xC9, 0x25, 0xCD, 0x16 } };

static int ds_log(void) { static int v = -1; if (v < 0) { const char *e = getenv("AC_DS_LOG"); v = e && *e == '1'; } return v; }
static void log_qi(const char *who, uint32_t iid) {
    char g[64]; tm_guid_str(iid, g, sizeof g);
    TM_INFO("DirectSound %s::QueryInterface %s -> E_NOINTERFACE", who, g);
}

/* --- IDirectSound8 --- */
typedef struct { int dummy; } ds_device;
static void ds_destroy(void *h) { free(h); }
static void ds_QueryInterface(void) {
    uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DS) || tm_guid_eq(iid, &IID_DS8) || tm_guid_eq(iid, &TM_IID_IUnknown)) { tm_com_addref(ARG(0)); wr32(out, ARG(0)); RET(S_OK, 3); }
    log_qi("IDirectSound8", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
static void ds_AddRef(void) { RET(tm_com_addref(ARG(0)), 1); }
static void ds_Release(void) { RET(tm_com_release(ARG(0), ds_destroy), 1); }
static int parse_format(uint32_t wfx, ds_buffer *b) {
    static const uint8_t pcm_subformat[16] = {
        0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
        0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
    };
    if (!wfx || !tm_mem_readable(wfx, 16)) return 0;

    uint16_t tag = rd16(wfx);
    uint16_t ch = rd16(wfx + 2);
    uint16_t bits = rd16(wfx + 14);
    uint32_t rate = rd32(wfx + 4);
    uint16_t block = rd16(wfx + 12);
    uint32_t avg = rd32(wfx + 8);

    if (tag == 0xFFFE) {
        /* WAVEFORMATEXTENSIBLE is a 18-byte WAVEFORMATEX plus a 22-byte
         * extension. Never interpret an arbitrary subformat as integer PCM. */
        if (!tm_mem_readable(wfx, 40) || rd16(wfx + 16) < 22) return 0;
        uint16_t valid_bits = rd16(wfx + 18);
        if (valid_bits != bits || memcmp(G2H(wfx + 24), pcm_subformat, sizeof pcm_subformat) != 0)
            return 0;
    } else if (tag != 1) {
        return 0;
    }

    if ((ch != 1 && ch != 2) || (bits != 8 && bits != 16) ||
        rate < 8000 || rate > 192000) return 0;

    uint16_t expected_block = (uint16_t)(ch * bits / 8);
    if (block != expected_block) return 0;
    uint32_t expected_avg = rate * (uint32_t)expected_block;
    if (avg && avg != expected_avg)
        TM_WARN("DirectSound: WAVE avgBytesPerSec mismatch tag=%04X reported=%u expected=%u (using sample rate/block align)",
                tag, avg, expected_avg);

    b->format_tag = tag;
    b->channels = ch; b->bits = bits; b->block = expected_block;
    b->rate = b->frequency = rate;
    b->avg_bytes = expected_avg;
    return 1;
}
static void ds_CreateSoundBuffer(void) {
    uint32_t desc = ARG(1), out = ARG(2);
    if (!out || !desc) RET(DSERR_INVALIDPARAM, 4);
    wr32(out, 0);
    uint32_t size = rd32(desc), flags = rd32(desc + 4), bytes = rd32(desc + 8), wfx = rd32(desc + 16);
    if (size != 20 && size != 36) RET(DSERR_INVALIDPARAM, 4);
    ds_buffer *b = calloc(1, sizeof *b);
    b->flags = flags | DSBCAPS_LOCSOFTWARE; b->min_dist = 1.0f; b->max_dist = 1e9f;
    if (flags & DSBCAPS_PRIMARYBUFFER) {
        b->primary = 1; b->channels = 2; b->bits = 16; b->block = 4; b->rate = b->frequency = 44100; b->format_tag = 1; b->avg_bytes = 44100u * 4u;
        wr32(out, new_iface(&c_buf, b));
        RET(DS_OK, 4);
    }
    if (!parse_format(wfx, b) || !bytes || bytes > (64u << 20)) {
        TM_WARN("DirectSound: CreateSoundBuffer bad format/size (%u bytes)", bytes);
        free(b); RET(DSERR_BADFORMAT, 4);
    }
    uint32_t requested_bytes = bytes;
    /* Small GETCURRENTPOSITION2 buffers are commonly used as streaming rings.
     * AC2's 16 KiB / 48 kHz stereo ring holds only 85 ms, while the guest audio
     * producer can be descheduled for 130-150 ms by the renderer. Keep the
     * guest-visible DirectSound ring larger so the producer has real slack.
     * GetCaps/Lock/play-cursor all use this actual size, so the game naturally
     * fills and advances through the expanded ring. Do not inflate static or
     * already-large buffers. */
    if ((flags & DSBCAPS_GETCURRENTPOSITION2) && bytes >= 8192u && bytes <= 32768u) {
        if (bytes <= (64u << 20) / 4u) bytes *= 4u;
    }
    bytes -= bytes % b->block;
    b->data = calloc(1, sizeof *b->data);
    pthread_mutex_init(&b->data->pcm_mu, NULL);
    b->data->bytes = bytes; b->data->refs = 1; b->data->va = tm_galloc(bytes);
    b->data->pcm = pcm_create(bytes, b->bits == 8);
    if (!b->data->va || !b->data->pcm) { if (b->data->va) tm_gfree(b->data->va); pcm_unref(b->data->pcm); pthread_mutex_destroy(&b->data->pcm_mu); free(b->data); free(b); RET(DSERR_OUTOFMEMORY, 4); }
    memset(G2H(b->data->va), b->bits == 8 ? 0x80 : 0, bytes);
    pthread_mutex_lock(&g_ds.mu);
    int slot = -1;
    for (int i = 0; i < MAX_VOICES; i++) if (!g_ds.voices[i]) { slot = i; break; }
    if (slot >= 0) g_ds.voices[slot] = b;
    pthread_mutex_unlock(&g_ds.mu);
    if (slot < 0) { tm_gfree(b->data->va); pcm_unref(b->data->pcm); pthread_mutex_destroy(&b->data->pcm_mu); free(b->data); free(b); TM_WARN("DirectSound: out of voices"); RET(DSERR_OUTOFMEMORY, 4); }
    wr32(out, new_iface(&c_buf, b));
    TM_INFO("DirectSound: CreateSoundBuffer flags=%08X requested=%u actual=%u tag=%04X rate=%uHz freq=%uHz ch=%u bits=%u block=%u avg=%u duration=%.1fms handle=%08X", flags, requested_bytes, bytes, b->format_tag, b->rate, b->frequency, b->channels, b->bits, b->block, b->avg_bytes, (double)(bytes / b->block) * 1000.0 / (double)b->rate, rd32(out));
    RET(DS_OK, 4);
}
static void ds_GetCaps(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 96) RET(DSERR_INVALIDPARAM, 2);
    memset(G2H(p + 4), 0, 92);
    wr32(p + 4, 0xF1F);           /* primary/secondary mono/stereo/8/16, continuous rate */
    wr32(p + 8, 100); wr32(p + 12, 200000); wr32(p + 16, 1);
    RET(DS_OK, 2);
}
static void ds_DuplicateSoundBuffer(void) {
    ds_buffer *o = buf_of(ARG(1));
    uint32_t out = ARG(2);
    if (!o || !out || o->primary) RET(DSERR_INVALIDPARAM, 3);
    ds_buffer *b = calloc(1, sizeof *b);
    *b = *o; b->refs = 0; b->playing = 0; b->pos = 0; b->n_notify = 0; b->data->refs++;
    pthread_mutex_lock(&g_ds.mu);
    int slot = -1;
    for (int i = 0; i < MAX_VOICES; i++) if (!g_ds.voices[i]) { slot = i; break; }
    if (slot >= 0) g_ds.voices[slot] = b;
    pthread_mutex_unlock(&g_ds.mu);
    if (slot < 0) { b->data->refs--; free(b); RET(DSERR_OUTOFMEMORY, 3); }
    wr32(out, new_iface(&c_buf, b));
    RET(DS_OK, 3);
}
static void ds_SetCooperativeLevel(void) { RET(DS_OK, 3); }
static void ds_Compact(void) { RET(DS_OK, 1); }
static void ds_GetSpeakerConfig(void) { if (ARG(1)) wr32(ARG(1), 4); RET(DS_OK, 2); }   /* DSSPEAKER_STEREO */
static void ds_SetSpeakerConfig(void) { RET(DS_OK, 2); }
static void ds_Initialize(void) { RET(DS_OK, 2); }
static void ds_VerifyCertification(void) { if (ARG(1)) wr32(ARG(1), 0); RET(DS_OK, 2); }   /* DS_UNCERTIFIED */
static tm_shim_fn ds_m[] = { ds_QueryInterface, ds_AddRef, ds_Release, ds_CreateSoundBuffer, ds_GetCaps,
    ds_DuplicateSoundBuffer, ds_SetCooperativeLevel, ds_Compact, ds_GetSpeakerConfig, ds_SetSpeakerConfig,
    ds_Initialize, ds_VerifyCertification };
static const char *ds_n[] = { "QueryInterface", "AddRef", "Release", "CreateSoundBuffer", "GetCaps",
    "DuplicateSoundBuffer", "SetCooperativeLevel", "Compact", "GetSpeakerConfig", "SetSpeakerConfig",
    "Initialize", "VerifyCertification" };

/* --- IDirectSoundBuffer8 --- */
static void b_QueryInterface(void) {
    ds_buffer *b = buf_of(ARG(0));
    uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DSB) || tm_guid_eq(iid, &IID_DSB8) || tm_guid_eq(iid, &TM_IID_IUnknown)) { tm_com_addref(ARG(0)); wr32(out, ARG(0)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DB) && !b->primary && (b->flags & DSBCAPS_CTRL3D)) { wr32(out, new_iface(&c_3d, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DL) && b->primary) { wr32(out, new_iface(&c_lst, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DSN) && !b->primary) { wr32(out, new_iface(&c_ntf, b)); RET(S_OK, 3); }
    log_qi("IDirectSoundBuffer8", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
static void any_AddRef(void) { RET(tm_com_addref(ARG(0)), 1); }
static void any_Release(void) { RET(tm_com_release(ARG(0), buf_unref), 1); }
static void b_GetCaps(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 20) RET(DSERR_INVALIDPARAM, 2);
    wr32(p + 4, b->flags); wr32(p + 8, b->data ? b->data->bytes : 0); wr32(p + 12, 0); wr32(p + 16, 0);
    RET(DS_OK, 2);
}
extern void tm_boost_self_priority(int prio);
volatile uint32_t g_ds_stat_locks, g_ds_stat_nz, g_ds_stat_underruns;
static void b_GetCurrentPosition(void) {
    tm_boost_self_priority(15); /* THREAD_PRIORITY_TIME_CRITICAL so DARE audio never starves */
    ds_buffer *b = buf_of(ARG(0));
    if (b->primary || !b->data) { if (ARG(1)) wr32(ARG(1), 0); if (ARG(2)) wr32(ARG(2), 0); RET(DS_OK, 3); }
    pthread_mutex_lock(&g_ds.mu);
    uint32_t play = (uint32_t)b->pos * b->block, bytes = b->data->bytes;
    uint32_t ahead = ((b->frequency * 15u) / 1000u) * b->block;           /* write cursor ~15 ms ahead */
    int playing = b->playing;
    if (ahead >= bytes / 2u) ahead = (bytes / 4u) - ((bytes / 4u) % b->block);
    pthread_mutex_unlock(&g_ds.mu);
    if (play >= bytes) play = 0;
    if (ARG(1)) wr32(ARG(1), play);
    if (ARG(2)) wr32(ARG(2), playing ? (play + ahead) % bytes : play);
    RET(DS_OK, 3);
}
static void b_GetFormat(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1), cap = ARG(2);
    if (ARG(3)) wr32(ARG(3), 18);
    if (!p) RET(DS_OK, 4);
    if (cap < 16) RET(DSERR_INVALIDPARAM, 4);
    wr16(p, 1); wr16(p + 2, b->channels); wr32(p + 4, b->rate); wr32(p + 8, b->rate * b->block);
    wr16(p + 12, b->block); wr16(p + 14, b->bits); if (cap >= 18) wr16(p + 16, 0);
    RET(DS_OK, 4);
}
static void b_GetVolume(void) { ds_buffer *b = buf_of(ARG(0)); if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2); wr32(ARG(1), (uint32_t)b->volume); RET(DS_OK, 2); }
static void b_GetPan(void) { ds_buffer *b = buf_of(ARG(0)); if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2); wr32(ARG(1), (uint32_t)b->pan); RET(DS_OK, 2); }
static void b_GetFrequency(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu); uint32_t f = b->frequency; pthread_mutex_unlock(&g_ds.mu);
    wr32(ARG(1), f); RET(DS_OK, 2);
}
static void b_GetStatus(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (!ARG(1)) RET(DSERR_INVALIDPARAM, 2);
    uint32_t s = 0;
    if (b->primary || b->playing) s |= 1;
    if (b->playing && b->looping) s |= 4;
    wr32(ARG(1), s); RET(DS_OK, 2);
}
static void b_Initialize(void) { RET(DSERR_INVALIDCALL, 3); }   /* "already initialised" */
static void b_Lock(void) {
    tm_boost_self_priority(15); /* THREAD_PRIORITY_TIME_CRITICAL so DARE audio never starves */
    ds_buffer *b = buf_of(ARG(0));
    uint32_t off = ARG(1), len = ARG(2), p1 = ARG(3), n1 = ARG(4), p2 = ARG(5), n2 = ARG(6), flags = ARG(7);
    if (b->primary || !b->data || !p1 || !n1) RET(DSERR_INVALIDPARAM, 8);
    uint32_t bytes = b->data->bytes;
    if (flags & DSBLOCK_FROMWRITECURSOR) {
        pthread_mutex_lock(&g_ds.mu);
        uint32_t ahead = ((b->frequency * 15u) / 1000u) * b->block;
        if (ahead >= bytes / 2u) ahead = (bytes / 4u) - ((bytes / 4u) % b->block);
        off = ((uint32_t)b->pos * b->block + ahead) % bytes;
        pthread_mutex_unlock(&g_ds.mu);
    }
    if (flags & DSBLOCK_ENTIREBUFFER) { off = 0; len = bytes; }
    if (off >= bytes || len > bytes || !len) RET(DSERR_INVALIDPARAM, 8);
    uint32_t first = len < bytes - off ? len : bytes - off, second = len - first;
    g_ds_stat_locks++;
    static uint32_t lock_log_count;
    uint32_t play_byte = (uint32_t)b->pos * b->block;
    if (ds_log() || lock_log_count < 32) {
        if (lock_log_count < 32) lock_log_count++;
        TM_INFO("DirectSound: Lock h=%08X off=%u len=%u p1=%08X n1=%u p2=%08X n2=%u flags=%X play=%u write=%u",
                ARG(0), off, len, b->data->va + off, first, second ? b->data->va : 0, second,
                flags, play_byte, (play_byte + ((b->frequency * 15u / 1000u) * b->block)) % bytes);
    }
    wr32(p1, b->data->va + off); wr32(n1, first);
    if (p2) wr32(p2, second ? b->data->va : 0);
    if (n2) wr32(n2, second);
    RET(DS_OK, 8);
}
static void b_Play(void) {
    ds_buffer *b = buf_of(ARG(0));
    int requested_looping = (ARG(3) & DSBPLAY_LOOPING) != 0;
    pthread_mutex_lock(&g_ds.mu);
    int was_playing = b->playing;
    int looping_changed = b->looping != requested_looping;
    b->looping = requested_looping;
    b->playing = 1;
    /* DirectSound Play is commonly called repeatedly by Bink while a movie is
     * running. Repeated Play on an already-playing buffer must not restart the
     * streaming watchdog, clear producer timing, or reset the fade envelope. */
    if (!was_playing || looping_changed) {
        b->last_byte = (uint32_t)b->pos * b->block;
        b->stream_window_ns = 0;
        b->stream_writes_window = 0;
        b->streaming = 0;
        b->underrun_active = 0;
        b->last_unlock_ns = 0;
        b->max_unlock_gap_ns = 0;
        b->unlock_count_window = 0;
        b->diag_max_unlock_gap_ns = 0;
        b->diag_unlocks_window = 0;
        b->diag_underruns_window = 0;
        b->frames_since_unlock = 0.0;
        b->env = 1.0f;
    }
    uint32_t bytes = b->data ? b->data->bytes : 0;
    uint32_t rate = b->rate, frequency = b->frequency, block = b->block;
    double duration = (b->data && block && rate)
            ? (double)(bytes / block) * 1000.0 / (double)rate : 0.0;
    pthread_mutex_unlock(&g_ds.mu);
    TM_INFO("DirectSound: Play %08X flags=%X bytes=%u duration=%.1fms rate=%uHz freq=%uHz block=%u state=%s",
            ARG(0), ARG(3), bytes, duration, rate, frequency, block,
            was_playing && !looping_changed ? "already-playing" : "started");
    RET(DS_OK, 4);
}
static void b_SetCurrentPosition(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (b->primary || !b->data) RET(DSERR_INVALIDCALL, 2);
    uint32_t p = ARG(1);
    if (p >= b->data->bytes) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu); b->pos = (double)(p / b->block); b->last_byte = p - p % b->block; pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 2);
}
static void b_SetFormat(void) {
    ds_buffer *b = buf_of(ARG(0));
    if (!b->primary) RET(DSERR_INVALIDCALL, 2);
    ds_buffer t = *b;
    if (parse_format(ARG(1), &t)) TM_INFO("DirectSound: primary format %u Hz, %u ch, %u bit", t.rate, t.channels, t.bits);
    RET(DS_OK, 2);
}
static void b_SetVolume(void) {
    ds_buffer *b = buf_of(ARG(0)); int32_t v = (int32_t)ARG(1);
    if (v < -10000 || v > 0) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu); b->volume = v; pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 2);
}
static void b_SetPan(void) {
    ds_buffer *b = buf_of(ARG(0)); int32_t v = (int32_t)ARG(1);
    if (v < -10000 || v > 10000) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu); b->pan = v; pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 2);
}
static void b_SetFrequency(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t f = ARG(1);
    if (!f) f = b->rate;
    if (f < 100 || f > 200000) RET(DSERR_INVALIDPARAM, 2);
    pthread_mutex_lock(&g_ds.mu);
    uint32_t old = b->frequency; b->frequency = f;
    pthread_mutex_unlock(&g_ds.mu);
    if (old != f) {
        static uint32_t frequency_log_count;
        if (frequency_log_count < 32) {
            frequency_log_count++;
            TM_INFO("DirectSound: SetFrequency h=%08X old=%u new=%u sourceRate=%u bytes=%u",
                    ARG(0), old, f, b->rate, b->data ? b->data->bytes : 0);
        }
    }
    RET(DS_OK, 2);
}
static void b_Stop(void) { ds_buffer *b = buf_of(ARG(0)); pthread_mutex_lock(&g_ds.mu); b->playing = 0; pthread_mutex_unlock(&g_ds.mu); RET(DS_OK, 1); }
static void b_Unlock(void) {
    ds_buffer *b = buf_of(ARG(0));
    uint32_t p1 = ARG(1), n1 = ARG(2), p2 = ARG(3), n2 = ARG(4);
    int published = 0;
    uint32_t o1 = UINT32_MAX, o2 = UINT32_MAX;
    if (b && !b->primary && b->data) {
        uint32_t bytes = b->data->bytes, base = b->data->va;
        int valid1 = !n1 || (p1 && p1 >= base && (p1 - base) <= bytes && n1 <= bytes - (p1 - base));
        int valid2 = !n2 || (p2 && p2 >= base && (p2 - base) <= bytes && n2 <= bytes - (p2 - base));
        if (n1 <= bytes && n2 <= bytes - n1 && valid1 && valid2 && (n1 || n2)) {
            o1 = n1 ? p1 - base : UINT32_MAX;
            o2 = n2 ? p2 - base : UINT32_MAX;
            /* Multiple game/Bink worker threads may Unlock one ring buffer
             * concurrently. Keep their clone+publish transactions ordered so
             * a later publisher cannot replace a newer snapshot with a clone
             * based on stale PCM and silently lose the earlier write. */
            pthread_mutex_lock(&b->data->pcm_mu);
            uint64_t now = ds_now_ns();
            /* Pin the previous immutable snapshot under the short state lock,
             * then allocate/copy/patch outside it. The AAudio callback only needs
             * this mutex to acquire a reference; it must not wait behind a full
             * 115 KB ring-buffer copy performed by the guest producer. */
            pthread_mutex_lock(&g_ds.mu);
            ds_pcm *old = b->data->pcm;
            if (old) __atomic_add_fetch(&old->refs, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_ds.mu);

            ds_pcm *next = old ? pcm_clone_patch(old, bytes, o1, p1, n1, o2, p2, n2) : NULL;
            if (old && !next)
                TM_WARN("DirectSound: PCM page snapshot allocation failed (%u bytes)", bytes);

            pthread_mutex_lock(&g_ds.mu);
            if (next && b->data->pcm == old) {
                b->data->pcm = next;
                next = NULL;
                published = 1;
                /* Drop the old snapshot's buffer-ownership reference. */
                pcm_unref(old);
            }
            if (published) {
                if (b->playing && b->looping) {
                    if (b->last_unlock_ns && now > b->last_unlock_ns) {
                        uint64_t gap = now - b->last_unlock_ns;
                        if (gap > b->max_unlock_gap_ns) b->max_unlock_gap_ns = gap;
                        if (gap > b->diag_max_unlock_gap_ns) b->diag_max_unlock_gap_ns = gap;
                    }
                    b->last_unlock_ns = now;
                    if (b->unlock_count_window < UINT32_MAX) b->unlock_count_window++;
                    if (b->diag_unlocks_window < UINT32_MAX) b->diag_unlocks_window++;
                    if (!b->stream_window_ns || now - b->stream_window_ns > 1000000000ull) {
                        b->stream_window_ns = now;
                        b->stream_writes_window = 0;
                    }
                    if (b->stream_writes_window < UINT32_MAX) b->stream_writes_window++;
                    if (b->stream_writes_window >= 4) b->streaming = 1;
                }
                b->frames_since_unlock = 0.0;
            }
            pthread_mutex_unlock(&g_ds.mu);
            pcm_unref(next);
            pcm_unref(old);
            pthread_mutex_unlock(&b->data->pcm_mu);
        } else {
            TM_WARN("DirectSound: invalid Unlock range h=%08X base=%08X bytes=%u p1=%08X n1=%u p2=%08X n2=%u",
                    ARG(0), base, bytes, p1, n1, p2, n2);
        }
    }
    if (published && p1 && n1) {
        uint32_t step = n1 > 2048 ? (n1 / 64u) : 1u, nz = 0;
        for (uint32_t i = 0; i < n1; i += step) if (rd8(p1 + i) != 0) { nz = 1; break; }
        if (nz) g_ds_stat_nz++;
    }
    static uint32_t unlock_log_count;
    if (ds_log() || unlock_log_count < 32) {
        if (unlock_log_count < 32) unlock_log_count++;
        TM_INFO("DirectSound: Unlock h=%08X p1=%08X off1=%u n1=%u p2=%08X off2=%u n2=%u published=%d",
                ARG(0), p1, o1, n1, p2, o2, n2, published);
    }
    RET(DS_OK, 5);
}
static void b_Restore(void) { RET(DS_OK, 1); }
static void b_SetFX(void) { RET(DSERR_CONTROLUNAVAIL, 4); }
static void b_AcquireResources(void) { RET(DS_OK, 4); }
static void b_GetObjectInPath(void) { if (ARG(4)) wr32(ARG(4), 0); RET(E_NOINTERFACE, 5); }
static tm_shim_fn buf_m[] = { b_QueryInterface, any_AddRef, any_Release, b_GetCaps, b_GetCurrentPosition, b_GetFormat,
    b_GetVolume, b_GetPan, b_GetFrequency, b_GetStatus, b_Initialize, b_Lock, b_Play, b_SetCurrentPosition, b_SetFormat,
    b_SetVolume, b_SetPan, b_SetFrequency, b_Stop, b_Unlock, b_Restore, b_SetFX, b_AcquireResources, b_GetObjectInPath };
static const char *buf_n[] = { "QueryInterface", "AddRef", "Release", "GetCaps", "GetCurrentPosition", "GetFormat",
    "GetVolume", "GetPan", "GetFrequency", "GetStatus", "Initialize", "Lock", "Play", "SetCurrentPosition", "SetFormat",
    "SetVolume", "SetPan", "SetFrequency", "Stop", "Unlock", "Restore", "SetFX", "AcquireResources", "GetObjectInPath" };

/* --- IDirectSound3DBuffer8 --- */
static void q_QueryInterface(void) {
    /* every interface of a buffer answers for the others (COM identity is not checked by games) */
    ds_buffer *b = buf_of(ARG(0)); uint32_t iid = ARG(1), out = ARG(2);
    if (!out) RET(E_POINTER_, 3);
    if (tm_guid_eq(iid, &IID_DSB) || tm_guid_eq(iid, &IID_DSB8)) { wr32(out, new_iface(&c_buf, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DB) && !b->primary) { wr32(out, new_iface(&c_3d, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DS3DL) && b->primary) { wr32(out, new_iface(&c_lst, b)); RET(S_OK, 3); }
    if (tm_guid_eq(iid, &IID_DSN) && !b->primary) { wr32(out, new_iface(&c_ntf, b)); RET(S_OK, 3); }
    log_qi("DS3D", iid); wr32(out, 0); RET(E_NOINTERFACE, 3);
}
/* DS3DBUFFER: dwSize, vPosition, vVelocity, dwInsideConeAngle, dwOutsideConeAngle, vConeOrientation,
 * lConeOutsideVolume, flMinDistance, flMaxDistance, dwMode = 64 bytes */
static void d_GetAllParameters(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 2);
    wrvec(p + 4, b->position); wrvec(p + 16, (vec3){ 0, 0, 0 }); wr32(p + 28, 360); wr32(p + 32, 360);
    wrvec(p + 36, (vec3){ 0, 0, 1 }); wr32(p + 48, 0); wr32(p + 52, bits32(b->min_dist)); wr32(p + 56, bits32(b->max_dist)); wr32(p + 60, b->mode);
    RET(DS_OK, 2);
}
static void d_GetConeAngles(void) { if (ARG(1)) wr32(ARG(1), 360); if (ARG(2)) wr32(ARG(2), 360); RET(DS_OK, 3); }
static void d_GetConeOrientation(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 1 }); RET(DS_OK, 2); }
static void d_GetConeOutsideVolume(void) { if (ARG(1)) wr32(ARG(1), 0); RET(DS_OK, 2); }
static void d_GetMaxDistance(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), bits32(b->max_dist)); RET(DS_OK, 2); }
static void d_GetMinDistance(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), bits32(b->min_dist)); RET(DS_OK, 2); }
static void d_GetMode(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wr32(ARG(1), b->mode); RET(DS_OK, 2); }
static void d_GetPosition(void) { ds_buffer *b = buf_of(ARG(0)); if (ARG(1)) wrvec(ARG(1), b->position); RET(DS_OK, 2); }
static void d_GetVelocity(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 0 }); RET(DS_OK, 2); }
static void d_SetAllParameters(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 3);
    b->position = rdvec(p + 4); b->min_dist = f32(rd32(p + 52)); b->max_dist = f32(rd32(p + 56)); b->mode = rd32(p + 60);
    RET(DS_OK, 3);
}
static void d_SetConeAngles(void) { RET(DS_OK, 4); }
static void d_SetConeOrientation(void) { RET(DS_OK, 5); }
static void d_SetConeOutsideVolume(void) { RET(DS_OK, 3); }
static void d_SetMaxDistance(void) { ds_buffer *b = buf_of(ARG(0)); b->max_dist = ARGF(1); RET(DS_OK, 3); }
static void d_SetMinDistance(void) { ds_buffer *b = buf_of(ARG(0)); b->min_dist = ARGF(1); RET(DS_OK, 3); }
static void d_SetMode(void) { ds_buffer *b = buf_of(ARG(0)); b->mode = ARG(1); RET(DS_OK, 3); }
static void d_SetPosition(void) { ds_buffer *b = buf_of(ARG(0)); b->position = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; RET(DS_OK, 5); }
static void d_SetVelocity(void) { RET(DS_OK, 5); }
static tm_shim_fn d3_m[] = { q_QueryInterface, any_AddRef, any_Release, d_GetAllParameters, d_GetConeAngles,
    d_GetConeOrientation, d_GetConeOutsideVolume, d_GetMaxDistance, d_GetMinDistance, d_GetMode, d_GetPosition,
    d_GetVelocity, d_SetAllParameters, d_SetConeAngles, d_SetConeOrientation, d_SetConeOutsideVolume,
    d_SetMaxDistance, d_SetMinDistance, d_SetMode, d_SetPosition, d_SetVelocity };
static const char *d3_n[] = { "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetConeAngles",
    "GetConeOrientation", "GetConeOutsideVolume", "GetMaxDistance", "GetMinDistance", "GetMode", "GetPosition",
    "GetVelocity", "SetAllParameters", "SetConeAngles", "SetConeOrientation", "SetConeOutsideVolume",
    "SetMaxDistance", "SetMinDistance", "SetMode", "SetPosition", "SetVelocity" };

/* --- IDirectSound3DListener8 ---
 * DS3DLISTENER: dwSize, vPosition, vVelocity, vOrientFront, vOrientTop, flDistanceFactor,
 * flRolloffFactor, flDopplerFactor = 64 bytes */
static void l_GetAllParameters(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 2);
    wrvec(p + 4, g_ds.pos); wrvec(p + 16, (vec3){ 0, 0, 0 }); wrvec(p + 28, g_ds.front); wrvec(p + 40, g_ds.top);
    wr32(p + 52, bits32(g_ds.distance_factor)); wr32(p + 56, bits32(g_ds.rolloff)); wr32(p + 60, bits32(1.0f));
    RET(DS_OK, 2);
}
static void l_GetDistanceFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(g_ds.distance_factor)); RET(DS_OK, 2); }
static void l_GetDopplerFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(1.0f)); RET(DS_OK, 2); }
static void l_GetOrientation(void) { if (ARG(1)) wrvec(ARG(1), g_ds.front); if (ARG(2)) wrvec(ARG(2), g_ds.top); RET(DS_OK, 3); }
static void l_GetPosition(void) { if (ARG(1)) wrvec(ARG(1), g_ds.pos); RET(DS_OK, 2); }
static void l_GetRolloffFactor(void) { if (ARG(1)) wr32(ARG(1), bits32(g_ds.rolloff)); RET(DS_OK, 2); }
static void l_GetVelocity(void) { if (ARG(1)) wrvec(ARG(1), (vec3){ 0, 0, 0 }); RET(DS_OK, 2); }
static void l_SetAllParameters(void) {
    uint32_t p = ARG(1);
    if (!p || rd32(p) < 64) RET(DSERR_INVALIDPARAM, 3);
    g_ds.pos = rdvec(p + 4); g_ds.front = rdvec(p + 28); g_ds.top = rdvec(p + 40);
    g_ds.distance_factor = f32(rd32(p + 52)); g_ds.rolloff = f32(rd32(p + 56));
    RET(DS_OK, 3);
}
static void l_SetDistanceFactor(void) { g_ds.distance_factor = ARGF(1); RET(DS_OK, 3); }
static void l_SetDopplerFactor(void) { RET(DS_OK, 3); }
static void l_SetOrientation(void) { g_ds.front = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; g_ds.top = (vec3){ ARGF(4), ARGF(5), ARGF(6) }; RET(DS_OK, 8); }
static void l_SetPosition(void) { g_ds.pos = (vec3){ ARGF(1), ARGF(2), ARGF(3) }; RET(DS_OK, 5); }
static void l_SetRolloffFactor(void) { g_ds.rolloff = ARGF(1); RET(DS_OK, 3); }
static void l_SetVelocity(void) { RET(DS_OK, 5); }
static void l_CommitDeferredSettings(void) { RET(DS_OK, 1); }
static tm_shim_fn lst_m[] = { q_QueryInterface, any_AddRef, any_Release, l_GetAllParameters, l_GetDistanceFactor,
    l_GetDopplerFactor, l_GetOrientation, l_GetPosition, l_GetRolloffFactor, l_GetVelocity, l_SetAllParameters,
    l_SetDistanceFactor, l_SetDopplerFactor, l_SetOrientation, l_SetPosition, l_SetRolloffFactor, l_SetVelocity,
    l_CommitDeferredSettings };
static const char *lst_n[] = { "QueryInterface", "AddRef", "Release", "GetAllParameters", "GetDistanceFactor",
    "GetDopplerFactor", "GetOrientation", "GetPosition", "GetRolloffFactor", "GetVelocity", "SetAllParameters",
    "SetDistanceFactor", "SetDopplerFactor", "SetOrientation", "SetPosition", "SetRolloffFactor", "SetVelocity",
    "CommitDeferredSettings" };

/* --- IDirectSoundNotify --- SetNotificationPositions(count, DSBPOSITIONNOTIFY {offset, hEvent}*) */
static void n_SetNotificationPositions(void) {
    ds_buffer *b = buf_of(ARG(0)); uint32_t n = ARG(1), p = ARG(2);
    if (n > MAX_NOTIFY || (n && !p)) RET(DSERR_INVALIDPARAM, 3);
    pthread_mutex_lock(&g_ds.mu);
    b->n_notify = n;
    for (uint32_t i = 0; i < n; i++) { b->notify_off[i] = rd32(p + 8 * i); b->notify_ev[i] = rd32(p + 8 * i + 4); }
    pthread_mutex_unlock(&g_ds.mu);
    RET(DS_OK, 3);
}
static tm_shim_fn ntf_m[] = { q_QueryInterface, any_AddRef, any_Release, n_SetNotificationPositions };
static const char *ntf_n[] = { "QueryInterface", "AddRef", "Release", "SetNotificationPositions" };

/* ------------------------------------------------------------ exports */
uint32_t ac_dsound_create_instance(uint32_t out) {
    if (!out) return DSERR_INVALIDPARAM;
    wr32(out, 0);
    if (!g_ds.started) {
        g_ds.started = start_output();
        if (!g_ds.started) { TM_WARN("DirectSound: no audio output device"); return DSERR_NODRIVER; }
    }
    wr32(out, tm_com_new(&c_ds, calloc(1, sizeof(ds_device))));
    TM_INFO("DirectSoundCreate8/CoCreateInstance -> %08X", rd32(out));
    return DS_OK;
}
/* DirectSoundCreate8(guid, IDirectSound8 **out, outer) */
static void shim_DirectSoundCreate8(void) {
    RET(ac_dsound_create_instance(ARG(1)), 3);
}
/* DirectSoundEnumerateA(LPDSENUMCALLBACKA cb, ctx): the default device only */
static void shim_DirectSoundEnumerateA(void) {
    uint32_t cb = ARG(0), ctx = ARG(1);
    static uint32_t desc, mod;
    if (!desc) { desc = tm_gstrdup("Primary Sound Driver"); mod = tm_gstrdup(""); }
    if (cb) tm_call_guest(cb, 4, 0, desc, mod, ctx);
    RET(DS_OK, 2);
}

static const tm_shim_def ds_shims[] = {
    { "dsound.dll", "#11", shim_DirectSoundCreate8 }, { "dsound.dll", "#2", shim_DirectSoundEnumerateA },
    { "dsound.dll", "DirectSoundCreate8", shim_DirectSoundCreate8 }, { "dsound.dll", "DirectSoundEnumerateA", shim_DirectSoundEnumerateA },
    { "eax.dll", "#6", shim_DirectSoundCreate8 }, { "eax.dll", "EAXDirectSoundCreate8", shim_DirectSoundCreate8 },
};
void ac_dsound_register(void) {
#define CLS(c, name, m, n, id) c = (tm_com_class){ name, (int)(sizeof m / sizeof m[0]), m, n, id, 0, 0 }
    CLS(c_ds, "IDirectSound8", ds_m, ds_n, 0x44530000);
    CLS(c_buf, "IDirectSoundBuffer8", buf_m, buf_n, 0x44530001);
    CLS(c_3d, "IDirectSound3DBuffer8", d3_m, d3_n, 0x44530002);
    CLS(c_lst, "IDirectSound3DListener8", lst_m, lst_n, 0x44530003);
    CLS(c_ntf, "IDirectSoundNotify8", ntf_m, ntf_n, 0x44530004);
#undef CLS
    tm_register_shims(ds_shims, sizeof ds_shims / sizeof ds_shims[0]);
}
