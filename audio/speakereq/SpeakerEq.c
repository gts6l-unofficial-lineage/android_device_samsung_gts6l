/*
 * SPDX-FileCopyrightText: 2026 lunar-seal
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Speaker tuning for the Galaxy Tab S6 LTE.
 *
 * "Speaker EQ" is attached to the built-in speaker as a device effect (audio_effects.xml,
 * <deviceEffects>). It follows the music mode of the stock firmware's Sound Booster, with the
 * values from /vendor/etc/SoundBoosterParam.txt (T865XXU6DXE1):
 *
 *   acoustic filter    eight peaking filters (lines AAA to AAH)
 *   high-pass          75 Hz, 4th order, before and after the band compressors (line AH)
 *   booster            raises quiet passages by a few dB
 *   band compressors   twelve bands, each with a gain and an output limit that depend on the
 *                      volume (lines AMA to AMP, one per volume step)
 *   output compressor  make-up gain and a soft limit below full scale
 *   limiter            look-ahead peak limiter; the output never exceeds -0.5 dBFS
 *
 * The stock effect runs before the volume is applied and so works on a full-scale signal. A
 * device effect runs after it. "Speaker EQ volume" is a helper without audio processing that is
 * attached to the output streams; it receives their volume and passes the loudest one on. The
 * speaker effect uses it to select the volume step and to refer all levels to full scale.
 * Without that information it assumes full volume, which is the most protective setting.
 */

#define LOG_TAG "SpeakerEq"

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <hardware/audio_effect.h>
#include <sys/system_properties.h>
#include <log/log.h>
#include <system/audio.h>

#define MAX_CHANNELS 8
#define NUM_PEAKS 8

/* Block length of the dynamics, as in the stock effect. */
#define HOP 256
#define FFT_N (2 * HOP)
#define FFT_BINS (HOP + 1)

/* Bands of the compressors: three below 800 Hz from a filter tree, nine above from an FFT. */
#define NUM_BANDS 12
#define NUM_LOW 4   /* the three low bands and the rest */
#define NUM_HIGH 11 /* two bands that the tree already covers and the nine high bands */
#define NUM_SPLITS (NUM_LOW - 1)
#define MAX_SECTIONS 2

#define LIMITER_DELAY 64
#define LIMITER_WINDOW (LIMITER_DELAY + 1)
#define LIMITER_AVERAGE (LIMITER_DELAY - 2)
#define LIMITER_RING 128

#define HIGH_PASS_HZ 75.0
/* -0.5 dBFS */
#define CEILING 0.944f
#define MIN_LEVEL_DB (-96.0f)
#define VOLUME_UNKNOWN UINT32_MAX
#define VOLUME_UNITY (1u << 24)

/* Centre frequency (Hz), bandwidth (Hz), gain (dB). */
static const double kPeaks[NUM_PEAKS][3] = {
        {157, 166, 5},   {340, 234, 3},    {718, 415, -6},  {2527, 1137, 2},
        {3710, 851, -9}, {4184, 1103, -4}, {7049, 4761, 5}, {704, 120, -3},
};

/* Crossover frequencies of the filter tree and the orders of its filters. */
static const double kLowSplitHz[NUM_SPLITS] = {175, 375, 800};
static const int kLowSplitOrder[NUM_SPLITS] = {7, 5, 5};

/* Lower edges of the FFT bands. */
static const double kHighEdgeHz[NUM_HIGH] = {0,    375,  660,  900,  1260, 1750,
                                             3000, 5000, 7000, 9000, 11000};

/* Attack and release times (ms, 10 to 90 percent). */
static const float kBandAttackMs[NUM_BANDS] = {25, 10, 10, 10, 25, 25, 25, 25, 25, 25, 25, 25};
#define BAND_RELEASE_MS 250.0f
#define OUT_ATTACK_MS 10.0f
#define BOOST_ATTACK_MS 100.0f
#define BOOST_RELEASE_MS 500.0f
#define LIMITER_RELEASE_MS 60.0f

/* Volume (dB) at each of the sixteen steps of the stock media volume. */
static const float kStepDb[16] = {-100, -43, -39, -34, -30, -26, -22, -19,
                                  -17,  -15, -12, -10, -8,  -6,  -3,  0};

struct profile {
    int8_t gain[NUM_BANDS];  /* dB */
    int8_t limit[NUM_BANDS]; /* band output for a full-scale input, dBFS */
    int8_t boost;            /* dB */
    int8_t out_gain;         /* dB */
    int8_t out_limit;        /* dBFS */
    uint8_t out_release_ms;
};

/* Lines AMB to AMP. Step 0 (line AMA) is silence; it uses the values of step 1. */
static const struct profile kProfiles[16] = {
        [1] = {{0}, {0}, 0, 0, 0, 50},
        [2] = {{0}, {0}, 0, 1, -1, 50},
        [3] = {{0}, {0, 0, -1, -1}, 0, 1, -1, 100},
        [4] = {{0, 1, 1, 0, -1, 0, 0, 0, 0, 0, 1, 1}, {0, 0, -3, -2}, 1, 1, -1, 100},
        [5] = {{0, 1, 1, 0, -1, 0, 0, 0, 0, 0, 1, 1},
               {-1, -1, -5, -4, -1, -1, -1, -1, -1, -1, -1, -1},
               1, 1, -2, 100},
        [6] = {{0, 1, 1, 0, -1, 0, 0, 0, 0, 0, 1, 1},
               {-3, -3, -6, -5, -3, -3, -3, -3, -3, -2, -2, -2},
               1, 1, -2, 100},
        [7] = {{0, 1, 1, 0, -1, 0, 0, 0, 0, 0, 1, 1},
               {-5, -5, -8, -7, -5, -5, -5, -5, -5, -3, -3, -3},
               1, 1, -2, 100},
        [8] = {{0, 2, 1, 0, -2, 0, 0, 0, 0, 0, 1, 2},
               {-8, -8, -10, -9, -8, -8, -8, -8, -8, -4, -4, -4},
               2, 1, -2, 100},
        [9] = {{1, 2, 1, -1, -2, -1, 0, -1, 0, 1, 1, 2},
               {-10, -10, -12, -11, -10, -10, -10, -10, -10, -5, -5, -5},
               2, 1, -3, 100},
        [10] = {{1, 2, 2, -1, -2, -1, 0, -1, 0, 1, 2, 2},
                {-11, -11, -14, -13, -12, -12, -12, -12, -12, -6, -6, -6},
                2, 1, -3, 100},
        [11] = {{1, 2, 2, -1, -2, -1, 0, -1, 0, 1, 2, 2},
                {-12, -12, -16, -13, -13, -13, -13, -13, -13, -7, -7, -7},
                2, 2, -3, 100},
        [12] = {{1, 3, 2, -1, -3, -1, 0, -1, 0, 1, 2, 3},
                {-12, -12, -16, -14, -13, -13, -13, -13, -13, -7, -7, -7},
                3, 2, -3, 100},
        [13] = {{1, 3, 2, -1, -3, -1, 0, -1, 0, 1, 2, 3},
                {-12, -12, -16, -14, -13, -13, -13, -13, -13, -7, -7, -7},
                3, 2, -4, 100},
        [14] = {{1, 3, 2, -1, -3, -1, 0, -1, 0, 1, 2, 3},
                {-12, -12, -16, -14, -13, -13, -13, -13, -13, -7, -7, -7},
                3, 2, -4, 100},
        [15] = {{1, 3, 2, -1, -3, -1, 0, -1, 0, 1, 2, 3},
                {-12, -12, -16, -14, -13, -13, -13, -13, -13, -7, -7, -7},
                3, 2, -4, 100},
};

/* type e544d0fb-42b1-4199-8c9c-7a126a2d6697, uuid e7e2d6be-dbab-4447-92a3-95fa3210435a */
static const effect_descriptor_t kDescriptor = {
        .type = {0xe544d0fb, 0x42b1, 0x4199, 0x8c9c, {0x7a, 0x12, 0x6a, 0x2d, 0x66, 0x97}},
        .uuid = {0xe7e2d6be, 0xdbab, 0x4447, 0x92a3, {0x95, 0xfa, 0x32, 0x10, 0x43, 0x5a}},
        .apiVersion = EFFECT_CONTROL_API_VERSION,
        .flags = EFFECT_FLAG_TYPE_POST_PROC | EFFECT_FLAG_INSERT_LAST,
        .cpuLoad = 0,
        .memoryUsage = 0,
        .name = "Speaker EQ",
        .implementor = "lunar-seal",
};

/* type f8cd1ba9-5bbf-4e5d-bb10-80d340870baa, uuid 4eeba8e6-b606-4bf4-87c6-c193705c0bbd */
static const effect_descriptor_t kVolumeDescriptor = {
        .type = {0xf8cd1ba9, 0x5bbf, 0x4e5d, 0xbb10, {0x80, 0xd3, 0x40, 0x87, 0x0b, 0xaa}},
        .uuid = {0x4eeba8e6, 0xb606, 0x4bf4, 0x87c6, {0xc1, 0x93, 0x70, 0x5c, 0x0b, 0xbd}},
        .apiVersion = EFFECT_CONTROL_API_VERSION,
        .flags = EFFECT_FLAG_TYPE_INSERT | EFFECT_FLAG_VOLUME_IND | EFFECT_FLAG_DEVICE_IND |
                 EFFECT_FLAG_NO_PROCESS,
        .cpuLoad = 0,
        .memoryUsage = 0,
        .name = "Speaker EQ volume",
        .implementor = "lunar-seal",
};

/*
 * Volume of the streams that play on the speaker.
 */

struct volume_listener {
    const struct effect_interface_s* itfe;
    effect_config_t config;
    struct volume_listener* next;
    bool enabled;
    uint32_t device;
    uint32_t volume; /* U8.24 */
};

static pthread_mutex_t gVolumeLock = PTHREAD_MUTEX_INITIALIZER;
static struct volume_listener* gListeners;
/* Loudest stream on the speaker as U8.24, or VOLUME_UNKNOWN. */
static _Atomic uint32_t gSpeakerVolume = VOLUME_UNKNOWN;

static int step_for_volume(float volume) {
    float db = 20.0f * log10f(volume + 1e-5f);
    int step = 15;

    /*
     * The steps change halfway between their volumes. Step 0 is stock's mute; this effect runs
     * after the stream volume, so a muted stream is silent already, and the zero volume a track
     * reports for an instant while its fade-in starts would only mute the start. Stop at step 1.
     */
    while (step > 1 && db < 0.5f * (kStepDb[step] + kStepDb[step - 1])) step--;
    return step;
}

static bool on_speaker(uint32_t device) {
    /* Not told yet: assume so. */
    if (device == AUDIO_DEVICE_NONE) return true;
    /* One device or, from the HIDL effect HAL, a bit mask of output devices. */
    if (device >= AUDIO_DEVICE_OUT_BLE_HEADSET) return false;
    return (device & (AUDIO_DEVICE_OUT_SPEAKER | AUDIO_DEVICE_OUT_SPEAKER_SAFE)) != 0;
}

/* Called with gVolumeLock held. */
static void update_speaker_volume(void) {
    uint32_t volume = VOLUME_UNKNOWN;

    for (struct volume_listener* l = gListeners; l != NULL; l = l->next) {
        if (!l->enabled || !on_speaker(l->device)) continue;
        if (volume == VOLUME_UNKNOWN || l->volume > volume) volume = l->volume;
    }

    uint32_t old = atomic_exchange(&gSpeakerVolume, volume);
    float gain = volume == VOLUME_UNKNOWN ? 1.0f : (float)volume / VOLUME_UNITY;
    float old_gain = old == VOLUME_UNKNOWN ? 1.0f : (float)old / VOLUME_UNITY;
    if (step_for_volume(gain) != step_for_volume(old_gain)) {
        ALOGD("speaker volume %.1f dB, step %d", 20.0f * log10f(gain + 1e-5f),
              step_for_volume(gain));
    }
}

/*
 * Filters.
 */

struct biquad {
    float b0, b1, b2, a1, a2;
};

static void set_biquad(struct biquad* bq, double b0, double b1, double b2, double a0, double a1,
                       double a2) {
    bq->b0 = b0 / a0;
    bq->b1 = b1 / a0;
    bq->b2 = b2 / a0;
    bq->a1 = a1 / a0;
    bq->a2 = a2 / a0;
}

static inline float run_biquad(const struct biquad* bq, float* z, float x) {
    float y = bq->b0 * x + z[0];
    z[0] = bq->b1 * x - bq->a1 * y + z[1];
    z[1] = bq->b2 * x - bq->a2 * y;
    return y;
}

/* Keep decaying filter states out of the denormal range, and recover from NaN or Inf. */
static inline void flush_state(float* z) {
    if (!isfinite(z[0]) || fabsf(z[0]) < 1e-20f) z[0] = 0;
    if (!isfinite(z[1]) || fabsf(z[1]) < 1e-20f) z[1] = 0;
}

/*
 * Diagnostics: "setprop vendor.audio.speakereq.bypass 1" passes the input through unprocessed
 * (delayed by one block instead of the full processing latency). The property is looked up again
 * only when its serial changes.
 */
#define BYPASS_PROP "vendor.audio.speakereq.bypass"
static const prop_info* gBypassInfo;
static uint32_t gBypassSerial = UINT32_MAX;
static bool gBypass;
static uint32_t gBypassPolls;

static void read_bypass(void* cookie, const char* name, const char* value, uint32_t serial) {
    (void)cookie;
    (void)name;
    gBypass = value[0] == '1';
    gBypassSerial = serial;
}

static bool bypass(void) {
    if (gBypassInfo == NULL) {
        /* Not set yet: look again about once a second (every 48 calls of 1024 frames or so). */
        if (gBypassPolls++ % 48) return false;
        gBypassInfo = __system_property_find(BYPASS_PROP);
        if (gBypassInfo == NULL) return false;
    }
    if (__system_property_serial(gBypassInfo) != gBypassSerial) {
        __system_property_read_callback(gBypassInfo, read_bypass, NULL);
        ALOGI("bypass %s", gBypass ? "on" : "off");
    }
    return gBypass;
}

/*
 * Peaking filter as the stock effect computes it: the bandwidth is that of the denominator for
 * a boost and that of the numerator for a cut.
 */
static void design_peak(struct biquad* bq, double fc, double bandwidth, double gain_db,
                        uint32_t rate) {
    if (fc >= rate / 2.0) {
        set_biquad(bq, 1, 0, 0, 1, 0, 0);
        return;
    }
    double k = tan(M_PI * fc / rate);
    double kq = k * bandwidth / fc;
    double v = pow(10.0, fabs(gain_db) / 20.0);
    double num = gain_db >= 0 ? v * kq : kq;
    double den = gain_db >= 0 ? kq : v * kq;

    set_biquad(bq, 1 + num + k * k, 2 * (k * k - 1), 1 - num + k * k, 1 + den + k * k,
               2 * (k * k - 1), 1 - den + k * k);
}

/* 4th-order Butterworth high-pass as two biquads. */
static void design_high_pass(struct biquad bq[2], double fc, uint32_t rate) {
    static const double q[2] = {0.54119610, 1.30656296};
    double w0 = 2.0 * M_PI * fc / rate;
    double c = cos(w0);

    for (int i = 0; i < 2; i++) {
        double alpha = sin(w0) / (2.0 * q[i]);
        set_biquad(&bq[i], (1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + alpha, -2 * c, 1 - alpha);
    }
}

/*
 * A crossover from two all-pass filters P and Q: an odd-order Butterworth low-pass is
 * (P + Q) / 2, the matching high-pass is (Q - P) / 2, and the two add up to Q.
 */
struct split {
    struct biquad p[MAX_SECTIONS];
    struct biquad q[MAX_SECTIONS];
    int num_p, num_q;
};

static void design_split(struct split* sp, double fc, int order, uint32_t rate) {
    double wc = tan(M_PI * fmin(fc, 0.45 * rate) / rate);
    double pole = (1 - wc) / (1 + wc);

    /* P takes the real pole, then the pole pairs go to Q and P in turn. */
    sp->num_p = sp->num_q = 0;
    set_biquad(&sp->p[sp->num_p++], -pole, 1, 0, 1, -pole, 0);
    for (int k = (order - 3) / 2, to_q = 1; k >= 0; k--, to_q = !to_q) {
        double theta = M_PI / 2 + M_PI * (2 * k + 1) / (2.0 * order);
        double sr = wc * cos(theta), si = wc * sin(theta);
        /* z = (1 + s) / (1 - s) */
        double d = (1 - sr) * (1 - sr) + si * si;
        double zr = ((1 + sr) * (1 - sr) - si * si) / d;
        double zi = 2 * si / d;
        double a1 = -2 * zr, a2 = zr * zr + zi * zi;
        struct biquad* bq = to_q ? &sp->q[sp->num_q++] : &sp->p[sp->num_p++];

        set_biquad(bq, a2, a1, 1, 1, a1, a2);
    }
}

/*
 * Compressor curves.
 */

#define CURVE_POINTS 5

/* Output level over input level, both in dBFS, as straight lines between the points. */
struct curve {
    float x[CURVE_POINTS], y[CURVE_POINTS];
    int points;
};

static float curve_output(const struct curve* cv, float level) {
    int i = 0;

    while (i < cv->points && cv->x[i] < level) i++;
    if (i == 0) return level - cv->x[0] + cv->y[0];
    if (i == cv->points) return cv->y[cv->points - 1];
    return cv->y[i - 1] +
           (level - cv->x[i - 1]) * (cv->y[i] - cv->y[i - 1]) / (cv->x[i] - cv->x[i - 1]);
}

/*
 * Band compressor: the gain up to about -50 dBFS, then a gradual bend so that a full-scale
 * input comes out at the limit.
 */
static void band_curve(struct curve* cv, float gain, float limit) {
    float low = fminf(limit - 10, gain - 50);
    float slope = (limit - low) / 4;

    cv->points = 5;
    cv->x[0] = -96, cv->y[0] = fminf(gain, 5) - 96;
    cv->x[1] = -50, cv->y[1] = low;
    cv->x[2] = -35, cv->y[2] = fminf(low + 2 * slope, gain - 35);
    cv->x[3] = -20, cv->y[3] = fminf(low + 3 * slope, gain - 20);
    cv->x[4] = 0, cv->y[4] = limit;
}

/* Smoothing factor per block for a time in ms. */
static float smoothing(float ms, uint32_t rate) {
    if (ms <= 0) return 0;
    return expf(-2.2f * HOP / (rate * ms * 0.001f));
}

static inline float to_db(float power) {
    return power > 2.5e-10f ? 10.0f * log10f(power) : MIN_LEVEL_DB;
}

static inline float from_db(float db) {
    return powf(10.0f, db * 0.05f);
}

/* One compressor. */
struct band {
    struct curve curve;
    float limit; /* dBFS */
    float attack, release;
    float gain;     /* smoothed */
    float previous; /* gain of the block before */
    float applied;  /* gain at the end of the last block */
};

static void reset_band(struct band* b) {
    b->gain = b->previous = b->applied = 1.0f;
}

/*
 * Gain for a band from its power in this block and that of its neighbours. `offset` (dB) refers
 * the level to full scale. A band that is weak next to its neighbour gets a lower limit, so
 * that the two together stay within bounds; `spread` sets by how much.
 */
static float band_target(const struct band* b, float power, float below, float above,
                         float offset, float spread) {
    float level = fmaxf(to_db(power) + offset, MIN_LEVEL_DB);
    float share = 1.0f;

    if (power > 1e-12f) {
        share = power / (power + fmaxf(below, above));
        if (share < 0.1f) share = 0.1f;
    }
    float out = fminf(curve_output(&b->curve, level), b->limit + spread * log10f(share));
    return from_db(out - level);
}

static inline void smooth_band(struct band* b, float target) {
    float k = b->gain < target ? b->release : b->attack;
    b->gain = target + k * (b->gain - target);
}

/*
 * FFT, radix 2.
 */

struct fft {
    float cos[FFT_N / 2], sin[FFT_N / 2];
    uint16_t swap[FFT_N];
};

static void init_fft(struct fft* f) {
    for (int i = 0; i < FFT_N / 2; i++) {
        f->cos[i] = cos(2.0 * M_PI * i / FFT_N);
        f->sin[i] = sin(2.0 * M_PI * i / FFT_N);
    }
    for (int i = 0, j = 0; i < FFT_N; i++) {
        f->swap[i] = j;
        int bit = FFT_N >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
    }
}

static void run_fft(const struct fft* f, float* re, float* im) {
    for (int i = 0; i < FFT_N; i++) {
        int j = f->swap[i];
        if (j > i) {
            float t = re[i];
            re[i] = re[j], re[j] = t;
            t = im[i];
            im[i] = im[j], im[j] = t;
        }
    }
    for (int len = 2, step = FFT_N / 2; len <= FFT_N; len <<= 1, step >>= 1) {
        int half = len >> 1;
        for (int i = 0; i < FFT_N; i += len) {
            for (int j = 0, k = 0; j < half; j++, k += step) {
                float wr = f->cos[k], wi = -f->sin[k];
                float xr = re[i + j + half] * wr - im[i + j + half] * wi;
                float xi = re[i + j + half] * wi + im[i + j + half] * wr;
                re[i + j + half] = re[i + j] - xr;
                im[i + j + half] = im[i + j] - xi;
                re[i + j] += xr;
                im[i + j] += xi;
            }
        }
    }
}

/*
 * The effect.
 */

struct channel {
    float peak_state[NUM_PEAKS][2];
    float high_pass_state[2][2][2];
    float split_p[NUM_SPLITS][MAX_SECTIONS][2];
    float split_q[NUM_SPLITS][MAX_SECTIONS][2];
    /* Q of the later crossovers, to keep the earlier bands in phase with the rest. */
    float align[NUM_SPLITS][NUM_SPLITS][MAX_SECTIONS][2];
    float low[2][NUM_LOW][HOP]; /* this block and the one before */
    float frame[FFT_N];
    float overlap[HOP];
    float re[FFT_N], im[FFT_N];
    float delay[LIMITER_RING];
    float history[3];
    float in[HOP], out[HOP];
    float work[HOP];
};

struct speaker_eq {
    const struct effect_interface_s* itfe;
    effect_config_t config;
    bool enabled;
    uint32_t channels;
    uint32_t rate;

    struct biquad peaks[NUM_PEAKS];
    struct biquad high_pass[2];
    struct split splits[NUM_SPLITS];
    struct fft fft;
    float window[FFT_N];
    float weight[NUM_HIGH][FFT_BINS];
    float spectrum_gain[FFT_BINS];

    /* Volume */
    int step;
    float volume;     /* gain of the stream volume, smoothed */
    float input_peak; /* slowly decaying peak of the input */
    float peak_decay;

    /* Dynamics */
    struct band low[NUM_LOW];
    struct band high[NUM_HIGH];
    struct band boost;
    struct band out;
    float boost_peak, out_peak; /* smoothed block peaks */
    int low_block;

    /* Limiter */
    float limiter_release;
    float limiter_env;
    float min_value[LIMITER_RING];
    uint32_t min_index[LIMITER_RING];
    uint32_t min_head, min_tail;
    float average[LIMITER_AVERAGE];
    double average_sum;
    uint32_t average_pos;
    uint32_t limiter_pos;

    uint32_t fill;
    struct channel ch[];
};

static void design(struct speaker_eq* eq, uint32_t rate) {
    for (int i = 0; i < NUM_PEAKS; i++) {
        design_peak(&eq->peaks[i], kPeaks[i][0], kPeaks[i][1], kPeaks[i][2], rate);
    }
    design_high_pass(eq->high_pass, HIGH_PASS_HZ, rate);
    for (int i = 0; i < NUM_SPLITS; i++) {
        design_split(&eq->splits[i], kLowSplitHz[i], kLowSplitOrder[i], rate);
    }

    for (int n = 0; n < FFT_N; n++) eq->window[n] = sin(M_PI * (n + 0.5) / FFT_N);

    /* Bands that cross-fade around their edges and add up to one at every frequency. */
    double bin = (double)rate / FFT_N;
    for (int k = 0; k < FFT_BINS; k++) {
        double f = k * bin;
        double above[NUM_HIGH + 1];

        above[0] = 1, above[NUM_HIGH] = 0;
        for (int b = 1; b < NUM_HIGH; b++) {
            double width = fmax(0.12 * kHighEdgeHz[b], bin);
            double t = (f - (kHighEdgeHz[b] - width)) / (2 * width);
            t = fmin(fmax(t, 0), 1);
            above[b] = fmin(0.5 - 0.5 * cos(M_PI * t), above[b - 1]);
        }
        for (int b = 0; b < NUM_HIGH; b++) eq->weight[b][k] = above[b] - above[b + 1];
    }

    eq->limiter_release = 1.0f - expf(-1.0f / (LIMITER_RELEASE_MS * 0.001f * rate));
    /* The input peak falls by half in about 1.4 s. */
    eq->peak_decay = expf(-(float)HOP / (2.0f * rate));
}

/* Load the values of a volume step. */
static void set_step(struct speaker_eq* eq, int step) {
    const struct profile* p = &kProfiles[step < 1 ? 1 : step];
    uint32_t rate = eq->rate;

    eq->step = step;
    for (int b = 0; b < NUM_LOW; b++) {
        /* The rest above the tree is left alone here; the FFT bands take care of it. */
        bool used = b < NUM_SPLITS;
        struct band* band = &eq->low[b];

        band->limit = used ? p->limit[b] : 0;
        band_curve(&band->curve, used ? p->gain[b] : 0, band->limit);
        band->attack = used ? smoothing(kBandAttackMs[b], rate) : 0;
        band->release = used ? smoothing(BAND_RELEASE_MS, rate) : 0;
    }
    for (int b = 0; b < NUM_HIGH; b++) {
        /* The first two FFT bands lie below the upper edge of the tree. */
        bool used = b >= 2;
        int i = b + 1;
        struct band* band = &eq->high[b];

        band->limit = used ? p->limit[i] : 0;
        band_curve(&band->curve, used ? p->gain[i] : 0, band->limit);
        band->attack = used ? smoothing(kBandAttackMs[i], rate) : 0;
        band->release = used ? smoothing(BAND_RELEASE_MS, rate) : 0;
    }

    /* Booster: the full boost between -20 and -15 dBFS, less towards silence and full scale. */
    struct curve* cv = &eq->boost.curve;
    cv->points = 5;
    cv->x[0] = -96, cv->y[0] = -96;
    cv->x[1] = -20, cv->y[1] = p->boost - 20;
    cv->x[2] = -15, cv->y[2] = p->boost - 15;
    cv->x[3] = 12, cv->y[3] = 12;
    cv->x[4] = 15, cv->y[4] = 15;
    eq->boost.attack = smoothing(BOOST_ATTACK_MS, rate);
    eq->boost.release = smoothing(BOOST_RELEASE_MS, rate);

    /* Output: make-up gain, then a bend over 3 dB up to the limit. */
    cv = &eq->out.curve;
    cv->points = 4;
    cv->x[0] = -96, cv->y[0] = -96;
    cv->x[1] = -70, cv->y[1] = p->out_gain - 70;
    cv->x[2] = p->out_limit - 3 - p->out_gain, cv->y[2] = p->out_limit - 3;
    cv->x[3] = 0, cv->y[3] = p->out_limit;
    eq->out.attack = smoothing(OUT_ATTACK_MS, rate);
    eq->out.release = smoothing(p->out_release_ms, rate);
}

static void reset(struct speaker_eq* eq) {
    memset(eq->ch, 0, eq->channels * sizeof(struct channel));
    for (int b = 0; b < NUM_LOW; b++) reset_band(&eq->low[b]);
    for (int b = 0; b < NUM_HIGH; b++) reset_band(&eq->high[b]);
    reset_band(&eq->boost);
    reset_band(&eq->out);
    eq->boost_peak = eq->out_peak = 0;
    eq->low_block = 0;
    eq->input_peak = 0;
    eq->volume = 0;

    eq->limiter_env = 1.0f;
    eq->min_head = eq->min_tail = 0;
    for (int i = 0; i < LIMITER_AVERAGE; i++) eq->average[i] = 1.0f;
    eq->average_sum = LIMITER_AVERAGE;
    eq->average_pos = 0;
    eq->limiter_pos = 0;
    eq->fill = 0;
}

static int configure(struct speaker_eq* eq, const effect_config_t* config) {
    const buffer_config_t* in = &config->inputCfg;
    const buffer_config_t* out = &config->outputCfg;
    uint32_t channels = audio_channel_count_from_out_mask(in->channels);

    if (in->samplingRate != out->samplingRate || in->channels != out->channels ||
        in->format != AUDIO_FORMAT_PCM_FLOAT || out->format != AUDIO_FORMAT_PCM_FLOAT ||
        channels == 0 || channels > MAX_CHANNELS || in->samplingRate < 8000 ||
        (out->accessMode != EFFECT_BUFFER_ACCESS_WRITE &&
         out->accessMode != EFFECT_BUFFER_ACCESS_ACCUMULATE)) {
        return -EINVAL;
    }

    eq->config = *config;
    eq->channels = channels;
    eq->rate = in->samplingRate;
    design(eq, eq->rate);
    set_step(eq, 15);
    reset(eq);
    return 0;
}

/* Compressor on the whole signal as it passes, driven by a smoothed block peak. */
static void run_wideband(struct speaker_eq* eq, struct band* b, float* smoothed, float offset) {
    float peak = 0;

    for (uint32_t c = 0; c < eq->channels; c++) {
        const float* x = eq->ch[c].work;
        for (int n = 0; n < HOP; n++) peak = fmaxf(peak, fabsf(x[n]));
    }
    *smoothed = 0.9f * *smoothed + 0.1f * peak;
    if (*smoothed < 1e-10f) *smoothed = 0;

    float level = fmaxf(to_db(*smoothed * *smoothed) + offset, MIN_LEVEL_DB);
    smooth_band(b, from_db(curve_output(&b->curve, level) - level));

    float end = fminf(b->gain, b->previous);
    float step = (end - b->applied) / HOP;
    for (uint32_t c = 0; c < eq->channels; c++) {
        float* x = eq->ch[c].work;
        float g = b->applied;
        for (int n = 0; n < HOP; n++) {
            g += step;
            x[n] *= g;
        }
    }
    b->applied = end;
    b->previous = b->gain;
}

/* The three low bands. Delays the signal by one block, so that the gain is there in time. */
static void run_low_bands(struct speaker_eq* eq, float offset) {
    const int cur = eq->low_block, prev = !cur;
    float power[NUM_LOW] = {0};

    for (uint32_t c = 0; c < eq->channels; c++) {
        struct channel* ch = &eq->ch[c];
        float sum[NUM_LOW] = {0};

        for (int n = 0; n < HOP; n++) {
            float rest = ch->work[n];

            for (int s = 0; s < NUM_SPLITS; s++) {
                const struct split* sp = &eq->splits[s];
                float p = rest, q = rest;

                for (int i = 0; i < sp->num_p; i++) {
                    p = run_biquad(&sp->p[i], ch->split_p[s][i], p);
                }
                for (int i = 0; i < sp->num_q; i++) {
                    q = run_biquad(&sp->q[i], ch->split_q[s][i], q);
                }
                float band = 0.5f * (p + q);
                rest = 0.5f * (q - p);
                for (int t = s + 1; t < NUM_SPLITS; t++) {
                    const struct split* later = &eq->splits[t];
                    for (int i = 0; i < later->num_q; i++) {
                        band = run_biquad(&later->q[i], ch->align[s][t][i], band);
                    }
                }
                ch->low[cur][s][n] = band;
            }
            ch->low[cur][NUM_SPLITS][n] = rest;
            for (int b = 0; b < NUM_LOW; b++) {
                float v = ch->low[cur][b][n];
                sum[b] += v * v;
            }
        }
        for (int b = 0; b < NUM_LOW; b++) power[b] = fmaxf(power[b], sum[b] / HOP);

        for (int s = 0; s < NUM_SPLITS; s++) {
            for (int i = 0; i < MAX_SECTIONS; i++) {
                flush_state(ch->split_p[s][i]);
                flush_state(ch->split_q[s][i]);
                for (int t = 0; t < NUM_SPLITS; t++) flush_state(ch->align[s][t][i]);
            }
        }
    }

    float start[NUM_LOW], step[NUM_LOW];
    for (int b = 0; b < NUM_LOW; b++) {
        struct band* band = &eq->low[b];
        float below = b > 0 ? power[b - 1] : 0;
        float above = b < NUM_LOW - 1 ? power[b + 1] : 0;

        smooth_band(band, band_target(band, power[b], below, above, offset, 10.0f));

        /* The block before goes out now: its gain ends at the lower of the two. */
        float end = fminf(band->gain, band->previous);
        start[b] = band->applied;
        step[b] = (end - band->applied) / HOP;
        band->applied = end;
        band->previous = band->gain;
    }

    for (uint32_t c = 0; c < eq->channels; c++) {
        struct channel* ch = &eq->ch[c];
        float* x = ch->work;

        for (int n = 0; n < HOP; n++) x[n] = 0;
        for (int b = 0; b < NUM_LOW; b++) {
            const float* in = ch->low[prev][b];
            float g = start[b];
            for (int n = 0; n < HOP; n++) {
                g += step[b];
                x[n] += g * in[n];
            }
        }
    }
    eq->low_block = prev;
}

/* The nine high bands, as gains on overlapping FFT frames. Delays the signal by one block. */
static void run_high_bands(struct speaker_eq* eq, float offset) {
    float power[NUM_HIGH] = {0};
    const float norm = 4.0f / ((float)FFT_N * FFT_N);

    for (uint32_t c = 0; c < eq->channels; c++) {
        struct channel* ch = &eq->ch[c];
        float sum[NUM_HIGH] = {0};

        memmove(ch->frame, ch->frame + HOP, HOP * sizeof(float));
        memcpy(ch->frame + HOP, ch->work, HOP * sizeof(float));
        for (int n = 0; n < FFT_N; n++) {
            ch->re[n] = ch->frame[n] * eq->window[n];
            ch->im[n] = 0;
        }
        run_fft(&eq->fft, ch->re, ch->im);

        for (int k = 0; k < FFT_BINS; k++) {
            float e = ch->re[k] * ch->re[k] + ch->im[k] * ch->im[k];
            if (k == 0 || k == FFT_BINS - 1) e *= 0.5f;
            for (int b = 0; b < NUM_HIGH; b++) sum[b] += eq->weight[b][k] * e;
        }
        for (int b = 0; b < NUM_HIGH; b++) power[b] = fmaxf(power[b], sum[b] * norm);
    }

    bool flat = true;
    for (int b = 0; b < NUM_HIGH; b++) {
        struct band* band = &eq->high[b];
        float below = b > 0 ? power[b - 1] : 0;
        float above = b < NUM_HIGH - 1 ? power[b + 1] : 0;

        smooth_band(band, band_target(band, power[b], below, above, offset, 14.0f));
        /* The band must not come out above its limit. */
        float limit = from_db(band->limit - offset);
        if (band->gain * band->gain * power[b] > limit * limit) {
            band->gain = limit / sqrtf(power[b]);
        }
        if (band->gain != 1.0f) flat = false;
    }

    if (!flat) {
        for (int k = 0; k < FFT_BINS; k++) {
            float g = 0;
            for (int b = 0; b < NUM_HIGH; b++) g += eq->high[b].gain * eq->weight[b][k];
            eq->spectrum_gain[k] = g;
        }
    }

    for (uint32_t c = 0; c < eq->channels; c++) {
        struct channel* ch = &eq->ch[c];
        float* x = ch->work;

        if (flat) {
            /* Nothing to change: the windows of two frames add up to the signal itself. */
            for (int n = 0; n < FFT_N; n++) ch->re[n] = ch->frame[n] * eq->window[n];
        } else {
            ch->re[0] *= eq->spectrum_gain[0];
            ch->im[0] *= eq->spectrum_gain[0];
            for (int k = 1; k < FFT_BINS; k++) {
                float g = eq->spectrum_gain[k];
                ch->re[k] *= g;
                ch->im[k] *= g;
                if (k < FFT_BINS - 1) {
                    ch->re[FFT_N - k] *= g;
                    ch->im[FFT_N - k] *= g;
                }
            }
            /* The inverse transform is the transform with the two parts swapped. */
            run_fft(&eq->fft, ch->im, ch->re);
            for (int n = 0; n < FFT_N; n++) ch->re[n] *= 1.0f / FFT_N;
        }
        for (int n = 0; n < HOP; n++) {
            x[n] = ch->overlap[n] + ch->re[n] * eq->window[n];
            ch->overlap[n] = ch->re[n + HOP] * eq->window[n + HOP];
        }
    }
}

/*
 * Look-ahead limiter. The gain for a sample is the mean of the smallest gains needed over a
 * window that reaches from before the sample to after it, so it is never larger than what the
 * sample needs. Peaks between the samples are estimated from the four samples around them.
 */
static void run_limiter(struct speaker_eq* eq, float ceiling) {
    const uint32_t channels = eq->channels;

    for (int n = 0; n < HOP; n++) {
        float peak = 0;

        for (uint32_t c = 0; c < channels; c++) {
            float x = eq->ch[c].work[n];
            float* h = eq->ch[c].history;
            float mid = (9.0f * (h[1] + h[0]) - h[2] - x) * 0.0625f;

            peak = fmaxf(peak, fmaxf(fabsf(x), fabsf(mid)));
            h[2] = h[1], h[1] = h[0], h[0] = x;
        }

        float needed = peak > ceiling ? ceiling / peak : 1.0f;
        float env = eq->limiter_env + (1.0f - eq->limiter_env) * eq->limiter_release;
        eq->limiter_env = env = fminf(env, needed);

        /* Smallest value of the last LIMITER_WINDOW samples. */
        uint32_t pos = eq->limiter_pos;
        while (eq->min_head != eq->min_tail &&
               eq->min_value[(eq->min_tail - 1) % LIMITER_RING] >= env) {
            eq->min_tail--;
        }
        eq->min_value[eq->min_tail % LIMITER_RING] = env;
        eq->min_index[eq->min_tail % LIMITER_RING] = pos;
        eq->min_tail++;
        if (pos - eq->min_index[eq->min_head % LIMITER_RING] >= LIMITER_WINDOW) eq->min_head++;
        float lowest = eq->min_value[eq->min_head % LIMITER_RING];

        eq->average_sum += (double)lowest - eq->average[eq->average_pos];
        eq->average[eq->average_pos] = lowest;
        if (++eq->average_pos == LIMITER_AVERAGE) {
            /* Start over from an exact sum now and then. */
            double sum = 0;
            for (int i = 0; i < LIMITER_AVERAGE; i++) sum += eq->average[i];
            eq->average_sum = sum;
            eq->average_pos = 0;
        }
        float gain = (float)(eq->average_sum * (1.0 / LIMITER_AVERAGE));

        for (uint32_t c = 0; c < channels; c++) {
            float* delay = eq->ch[c].delay;
            float y = delay[(pos - LIMITER_DELAY) % LIMITER_RING] * gain;

            delay[pos % LIMITER_RING] = eq->ch[c].work[n];
            eq->ch[c].out[n] = fminf(fmaxf(y, -CEILING), CEILING);
        }
        eq->limiter_pos = pos + 1;
    }
}

/* Process one block from in to out of each channel. */
static void run_block(struct speaker_eq* eq) {
    const uint32_t channels = eq->channels;
    float peak = 0;

    for (uint32_t c = 0; c < channels; c++) {
        struct channel* ch = &eq->ch[c];

        for (int n = 0; n < HOP; n++) {
            float v = ch->in[n];
            /* Also catches NaN. */
            if (!(fabsf(v) <= 8.0f)) v = 0;
            peak = fmaxf(peak, fabsf(v));

            for (int i = 0; i < NUM_PEAKS; i++) v = run_biquad(&eq->peaks[i], ch->peak_state[i], v);
            v = run_biquad(&eq->high_pass[0], ch->high_pass_state[0][0], v);
            ch->work[n] = run_biquad(&eq->high_pass[1], ch->high_pass_state[0][1], v);
        }
        for (int i = 0; i < NUM_PEAKS; i++) flush_state(ch->peak_state[i]);
        flush_state(ch->high_pass_state[0][0]);
        flush_state(ch->high_pass_state[0][1]);
    }

    /*
     * The stream volume is where full scale is for this signal. The input cannot be louder; if
     * it is, the volume is not what we were told (a stream we do not hear about), so go by the
     * signal.
     */
    uint32_t reported = atomic_load_explicit(&gSpeakerVolume, memory_order_relaxed);
    float target;
    if (reported == VOLUME_UNKNOWN) {
        /*
         * No report yet: AudioFlinger only sends the volume when it changes, which can be long
         * after playback starts. Assuming full volume would apply the top step's boost to a quiet
         * stream, so estimate the volume from the signal, whose peaks sit near its full scale.
         */
        target = fminf(fmaxf(fmaxf(peak, eq->input_peak * eq->peak_decay), 1e-3f), 1.0f);
    } else {
        target = fminf((float)reported / VOLUME_UNITY, 1.0f);
    }
    int step = step_for_volume(target);
    if (step != eq->step) set_step(eq, step);

    eq->input_peak = fmaxf(peak, eq->input_peak * eq->peak_decay);
    eq->volume = target + 0.7f * (eq->volume - target);
    float full_scale = fmaxf(fmaxf(eq->volume, target), eq->input_peak);
    full_scale = fminf(fmaxf(full_scale, 1e-4f), 1.0f);
    float offset = -20.0f * log10f(full_scale);

    run_wideband(eq, &eq->boost, &eq->boost_peak, offset);
    run_low_bands(eq, offset);
    run_high_bands(eq, offset);

    for (uint32_t c = 0; c < channels; c++) {
        struct channel* ch = &eq->ch[c];

        for (int n = 0; n < HOP; n++) {
            float v = run_biquad(&eq->high_pass[0], ch->high_pass_state[1][0], ch->work[n]);
            ch->work[n] = run_biquad(&eq->high_pass[1], ch->high_pass_state[1][1], v);
        }
        flush_state(ch->high_pass_state[1][0]);
        flush_state(ch->high_pass_state[1][1]);
    }

    run_wideband(eq, &eq->out, &eq->out_peak, offset);
    /*
     * The stock effect clips at full scale, which here is the volume, and holds the peaks of
     * the booster and of the low bands there block by block. Doing that with the limiter and
     * with per-block gains made them work all the time on a signal that reaches its full scale
     * (or whose volume is not known, so that its own peak is taken for it): several dB of gain
     * change every few milliseconds, audible as crackle. Only the real ceiling is enforced.
     */
    run_limiter(eq, CEILING);
}

static int eq_process(effect_handle_t self, audio_buffer_t* in, audio_buffer_t* out) {
    struct speaker_eq* eq = (struct speaker_eq*)self;

    if (eq == NULL || in == NULL || out == NULL || in->f32 == NULL || out->f32 == NULL ||
        in->frameCount != out->frameCount) {
        return -EINVAL;
    }
    if (!eq->enabled) return -ENODATA;

    const bool accumulate = eq->config.outputCfg.accessMode == EFFECT_BUFFER_ACCESS_ACCUMULATE;
    const uint32_t channels = eq->channels;
    const float* src = in->f32;
    float* dst = out->f32;
    size_t frames = in->frameCount;

    /* Collect a block and hand out the one before. The two buffers may be the same. */
    while (frames > 0) {
        uint32_t count = HOP - eq->fill;
        if (count > frames) count = frames;

        for (uint32_t c = 0; c < channels; c++) {
            float* block_in = eq->ch[c].in + eq->fill;
            const float* block_out = eq->ch[c].out + eq->fill;

            for (uint32_t n = 0; n < count; n++) {
                float x = src[n * channels + c];
                if (!isfinite(x)) x = 0;
                if (accumulate) {
                    dst[n * channels + c] += block_out[n];
                } else {
                    dst[n * channels + c] = block_out[n];
                }
                block_in[n] = x;
            }
        }
        src += count * channels;
        dst += count * channels;
        frames -= count;
        eq->fill += count;
        if (eq->fill == HOP) {
            if (bypass()) {
                for (uint32_t c = 0; c < channels; c++) {
                    memcpy(eq->ch[c].out, eq->ch[c].in, HOP * sizeof(float));
                }
            } else {
                run_block(eq);
            }
            eq->fill = 0;
        }
    }
    return 0;
}

static int reply_status(uint32_t* reply_size, void* reply, int status) {
    if (reply == NULL || reply_size == NULL || *reply_size != sizeof(int)) return -EINVAL;
    *(int*)reply = status;
    return 0;
}

static int reply_no_param(uint32_t cmd_size, void* cmd_data, uint32_t* reply_size, void* reply) {
    if (cmd_data == NULL || cmd_size < sizeof(effect_param_t) || reply == NULL ||
        reply_size == NULL || *reply_size < sizeof(effect_param_t))
        return -EINVAL;
    memcpy(reply, cmd_data, sizeof(effect_param_t));
    ((effect_param_t*)reply)->status = -EINVAL;
    ((effect_param_t*)reply)->vsize = 0;
    *reply_size = sizeof(effect_param_t);
    return 0;
}

static int eq_command(effect_handle_t self, uint32_t cmd, uint32_t cmd_size, void* cmd_data,
                      uint32_t* reply_size, void* reply) {
    struct speaker_eq* eq = (struct speaker_eq*)self;

    if (eq == NULL) return -EINVAL;

    switch (cmd) {
        case EFFECT_CMD_INIT:
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_SET_CONFIG:
            if (cmd_data == NULL || cmd_size != sizeof(effect_config_t)) return -EINVAL;
            return reply_status(reply_size, reply, configure(eq, (effect_config_t*)cmd_data));
        case EFFECT_CMD_GET_CONFIG:
            if (reply == NULL || reply_size == NULL || *reply_size != sizeof(effect_config_t))
                return -EINVAL;
            *(effect_config_t*)reply = eq->config;
            return 0;
        case EFFECT_CMD_RESET:
            reset(eq);
            return 0;
        case EFFECT_CMD_ENABLE:
            if (!eq->enabled) reset(eq);
            eq->enabled = true;
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_DISABLE:
            eq->enabled = false;
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_SET_PARAM:
            /* The tuning is fixed. */
            return reply_status(reply_size, reply, -EINVAL);
        case EFFECT_CMD_GET_PARAM:
            return reply_no_param(cmd_size, cmd_data, reply_size, reply);
        case EFFECT_CMD_SET_DEVICE:
        case EFFECT_CMD_SET_VOLUME:
        case EFFECT_CMD_SET_AUDIO_MODE:
            return 0;
        default:
            return -EINVAL;
    }
}

static int eq_get_descriptor(effect_handle_t self, effect_descriptor_t* descriptor) {
    if (self == NULL || descriptor == NULL) return -EINVAL;
    *descriptor = kDescriptor;
    return 0;
}

static const struct effect_interface_s kInterface = {
        .process = eq_process,
        .command = eq_command,
        .get_descriptor = eq_get_descriptor,
        .process_reverse = NULL,
};

/*
 * The volume helper.
 */

static int volume_process(effect_handle_t self, audio_buffer_t* in, audio_buffer_t* out) {
    /* Not called: the effect has EFFECT_FLAG_NO_PROCESS. */
    if (self == NULL || in == NULL || out == NULL) return -EINVAL;
    return 0;
}

static int volume_command(effect_handle_t self, uint32_t cmd, uint32_t cmd_size, void* cmd_data,
                          uint32_t* reply_size, void* reply) {
    struct volume_listener* l = (struct volume_listener*)self;

    if (l == NULL) return -EINVAL;

    switch (cmd) {
        case EFFECT_CMD_INIT:
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_SET_CONFIG:
            if (cmd_data == NULL || cmd_size != sizeof(effect_config_t)) return -EINVAL;
            l->config = *(effect_config_t*)cmd_data;
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_GET_CONFIG:
            if (reply == NULL || reply_size == NULL || *reply_size != sizeof(effect_config_t))
                return -EINVAL;
            *(effect_config_t*)reply = l->config;
            return 0;
        case EFFECT_CMD_RESET:
            return 0;
        case EFFECT_CMD_ENABLE:
        case EFFECT_CMD_DISABLE:
            pthread_mutex_lock(&gVolumeLock);
            l->enabled = cmd == EFFECT_CMD_ENABLE;
            update_speaker_volume();
            pthread_mutex_unlock(&gVolumeLock);
            return reply_status(reply_size, reply, 0);
        case EFFECT_CMD_SET_PARAM:
            return reply_status(reply_size, reply, -EINVAL);
        case EFFECT_CMD_GET_PARAM:
            return reply_no_param(cmd_size, cmd_data, reply_size, reply);
        case EFFECT_CMD_SET_DEVICE:
            if (cmd_data == NULL || cmd_size < sizeof(uint32_t)) return -EINVAL;
            pthread_mutex_lock(&gVolumeLock);
            l->device = *(uint32_t*)cmd_data;
            update_speaker_volume();
            pthread_mutex_unlock(&gVolumeLock);
            return 0;
        case EFFECT_CMD_SET_VOLUME: {
            if (cmd_data == NULL || cmd_size < 2 * sizeof(uint32_t)) return -EINVAL;
            const uint32_t* volume = (const uint32_t*)cmd_data;
            pthread_mutex_lock(&gVolumeLock);
            l->volume = volume[0] > volume[1] ? volume[0] : volume[1];
            update_speaker_volume();
            pthread_mutex_unlock(&gVolumeLock);
            return 0;
        }
        case EFFECT_CMD_SET_AUDIO_MODE:
            return 0;
        default:
            return -EINVAL;
    }
}

static int volume_get_descriptor(effect_handle_t self, effect_descriptor_t* descriptor) {
    if (self == NULL || descriptor == NULL) return -EINVAL;
    *descriptor = kVolumeDescriptor;
    return 0;
}

static const struct effect_interface_s kVolumeInterface = {
        .process = volume_process,
        .command = volume_command,
        .get_descriptor = volume_get_descriptor,
        .process_reverse = NULL,
};

/*
 * The library.
 */

static void default_config(effect_config_t* config) {
    config->inputCfg.samplingRate = 48000;
    config->inputCfg.channels = AUDIO_CHANNEL_OUT_STEREO;
    config->inputCfg.format = AUDIO_FORMAT_PCM_FLOAT;
    config->inputCfg.accessMode = EFFECT_BUFFER_ACCESS_READ;
    config->inputCfg.mask = EFFECT_CONFIG_ALL;
    config->outputCfg = config->inputCfg;
    config->outputCfg.accessMode = EFFECT_BUFFER_ACCESS_WRITE;
}

static int lib_create(const effect_uuid_t* uuid, int32_t session_id __unused,
                      int32_t io_id __unused, effect_handle_t* handle) {
    if (uuid == NULL || handle == NULL) return -EINVAL;

    if (memcmp(uuid, &kVolumeDescriptor.uuid, sizeof(*uuid)) == 0) {
        struct volume_listener* l = calloc(1, sizeof(*l));
        if (l == NULL) return -ENOMEM;

        l->itfe = &kVolumeInterface;
        default_config(&l->config);
        l->device = AUDIO_DEVICE_NONE;
        pthread_mutex_lock(&gVolumeLock);
        l->next = gListeners;
        gListeners = l;
        pthread_mutex_unlock(&gVolumeLock);

        *handle = (effect_handle_t)l;
        return 0;
    }
    if (memcmp(uuid, &kDescriptor.uuid, sizeof(*uuid)) != 0) return -ENOENT;

    /* Room for all channels, so that nothing has to be allocated later. */
    struct speaker_eq* eq = calloc(1, sizeof(*eq) + MAX_CHANNELS * sizeof(struct channel));
    if (eq == NULL) return -ENOMEM;

    eq->itfe = &kInterface;
    init_fft(&eq->fft);
    default_config(&eq->config);
    configure(eq, &eq->config);

    *handle = (effect_handle_t)eq;
    return 0;
}

static int lib_create_3_1(const effect_uuid_t* uuid, int32_t session_id, int32_t io_id,
                          int32_t device_id __unused, effect_handle_t* handle) {
    return lib_create(uuid, session_id, io_id, handle);
}

static int lib_release(effect_handle_t handle) {
    if (handle == NULL) return -EINVAL;

    if (*handle == &kVolumeInterface) {
        pthread_mutex_lock(&gVolumeLock);
        for (struct volume_listener** p = &gListeners; *p != NULL; p = &(*p)->next) {
            if (*p == (struct volume_listener*)handle) {
                *p = (*p)->next;
                break;
            }
        }
        update_speaker_volume();
        pthread_mutex_unlock(&gVolumeLock);
    }
    free(handle);
    return 0;
}

static int lib_get_descriptor(const effect_uuid_t* uuid, effect_descriptor_t* descriptor) {
    if (uuid == NULL || descriptor == NULL) return -EINVAL;
    if (memcmp(uuid, &kDescriptor.uuid, sizeof(*uuid)) == 0) {
        *descriptor = kDescriptor;
    } else if (memcmp(uuid, &kVolumeDescriptor.uuid, sizeof(*uuid)) == 0) {
        *descriptor = kVolumeDescriptor;
    } else {
        return -ENOENT;
    }
    return 0;
}

__attribute__((visibility("default"))) audio_effect_library_t AUDIO_EFFECT_LIBRARY_INFO_SYM = {
        .tag = AUDIO_EFFECT_LIBRARY_TAG,
        /* Device effects need the 3.1 library API. */
        .version = EFFECT_LIBRARY_API_VERSION_3_1,
        .name = "Galaxy Tab S6 LTE speaker EQ",
        .implementor = "lunar-seal",
        .create_effect = lib_create,
        .release_effect = lib_release,
        .get_descriptor = lib_get_descriptor,
        .create_effect_3_1 = lib_create_3_1,
};
