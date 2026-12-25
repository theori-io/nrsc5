/*
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <math.h>
#include <string.h>

#include "acquire.h"
#include "defines.h"
#include "input.h"
#include "private.h"

#define FILTER_DELAY 15
#define SB_FILTER_HALF 31
#define FM_BUFFER_LEN (FFTCP_FM * (ACQUIRE_SYMBOLS + 1))
#define BLANK_BLOCK (FFTCP_FM / 4)
#define BLANK_BLOCKS (FM_BUFFER_LEN / BLANK_BLOCK)
#define BLANK_THRESHOLD 14.0f
#define PM_BINS (PM_PARTITIONS * PARTITION_WIDTH_FM + 1)

// First-adjacent canceller (FAC)
//
// An analog FM station 200 kHz away overlaps the outer part of the nearer
// digital sideband. FM has a constant envelope, so it can be rebuilt and
// subtracted: each adjacent channel is shifted to baseband, low-pass filtered
// and tracked with a PLL, and the tracked signal is shifted back up and
// subtracted from the input. The estimate is only blended in while it really
// looks like FM: much stronger than what remains after removing it (ISR),
// with a nearly constant envelope (CV^2), and close to +/-200 kHz.
//
// Each canceller only runs while the FFT shows strong power next to its
// sideband, with FAC_HOLD_BLOCKS of hysteresis. The input is delayed by
// FAC_HALF samples whether a canceller runs or not, so the timing does not
// jump when one starts or stops.
#define FAC_ADJ_OFFSET 2
#define FAC_ADJ_BINS 99
#define FAC_HOLD_BLOCKS 20
#define FAC_ENV_ALPHA 0.01258491f   // 1-pole LPF at 1500 Hz (fs = 744187.5 Hz)
#define FAC_STAT_ALPHA 0.00084395f  // 1-pole LPF at 100 Hz (fs = 744187.5 Hz)
#define FAC_PLL_WN (2.0f * (float)M_PI * 30000.0f / (float)NRSC5_SAMPLE_RATE_NATIVE_FM) // 30 kHz loop
#define FAC_PLL_ALPHA (2.0f * 0.70710678f * FAC_PLL_WN) // damping 0.707
#define FAC_PLL_BETA (FAC_PLL_WN * FAC_PLL_WN)
#define FAC_OMEGA_MAX (2.0f * (float)M_PI * 95000.0f / (float)NRSC5_SAMPLE_RATE_NATIVE_FM)
#define FAC_OMEGA_TO_KHZ (((float)NRSC5_SAMPLE_RATE_NATIVE_FM / 1000.0f) / (2.0f * (float)M_PI))

// Host canceller
//
// An over-modulated analog host spreads past +/-100 kHz into the inner part
// of both digital sidebands. It is rebuilt the same way as a first-adjacent
// channel (low-pass filtered, with a constant-envelope estimate), but since it
// overlaps the wanted signal it is only subtracted after a probe on a few
// Hann-windowed FFTs shows that this lowers the power in the sidebands,
// without making the bins beyond 148 kHz any worse, and with the gain that
// removes the most power. It runs while the FFT shows the host spreading into
// the sidebands, with the same hysteresis as the first-adjacent cancellers.
#define HOST_HALF 31
#define HOST_TAPS (2 * HOST_HALF + 1)
#define HOST_PROBE_WINDOWS 8
#define HOST_PROBE_START 2048 // leaves room for the preroll before the first window
#define HOST_PROBE_STRIDE 8192
#define HOST_PREROLL 256      // samples for the envelope tracker to settle
#define HOST_CORE_HALF 248
#define HOST_CORE_STEP 4
#define HOST_CORE_BINS ((2 * HOST_CORE_HALF) / HOST_CORE_STEP + 1)
#define HOST_PX1_OFFSET 192
#define HOST_PX1_BINS 66
#define HOST_PMO_BINS 96
#define HOST_STOP_BINS 140
#define DECIMATION_FACTOR_FM 2
#define DECIMATION_FACTOR_AM 32

// 63-tap Kaiser-windowed (beta=7.0) complex bandpass half-taps centered at
// +/- 163.95 kHz (fs = 744187.5 Hz, passband +/- 34.5 kHz) to isolate the lower
// and upper FM primary sidebands from the analog host (>73 dB) and each other.
static const float sb_cos_taps[SB_FILTER_HALF + 1] = {
    +0.000011233f, -0.000059944f, -0.000133381f, +0.000154348f,
    +0.000464812f, -0.000092511f, -0.000808928f, -0.000195768f,
    +0.000628339f, +0.000156759f, +0.000324553f, +0.001290764f,
    -0.001165690f, -0.004518752f, +0.000190465f, +0.007797133f,
    +0.003009062f, -0.007890311f, -0.005334831f, +0.003442389f,
    +0.001053037f, +0.001485193f, +0.013228546f, +0.001813044f,
    -0.033146536f, -0.020163392f, +0.046690718f, +0.050873310f,
    -0.041916184f, -0.080469537f, +0.016903878f, +0.092747754f,
};

static const float sb_sin_taps[SB_FILTER_HALF + 1] = {
    +0.000020576f, +0.000049098f, -0.000111884f, -0.000275027f,
    +0.000156537f, +0.000664742f, +0.000039088f, -0.000818214f,
    -0.000281664f, +0.000225258f, -0.000330542f, +0.000863662f,
    +0.002733251f, -0.000994187f, -0.006347114f, -0.001230833f,
    +0.008422571f, +0.004619820f, -0.006128688f, -0.004363186f,
    +0.000550111f, -0.004890365f, +0.001438033f, +0.023112928f,
    +0.008989939f, -0.041591455f, -0.034616562f, +0.047038940f,
    +0.066903029f, -0.031501138f, -0.089552548f, +0.000000000f,
};

// 47-tap Kaiser-windowed (beta=5.5) LPF half-taps (fc = 82 kHz @ 744187.5 Hz)
// for isolating +/- 200 kHz first-adjacent analog FM channels (>60 dB host rejection).
static const float fac_lpf_taps[FAC_HALF + 1] = {
    -0.000069297f, +0.000272706f, +0.000886220f, +0.001388632f,
    +0.001151031f, -0.000298824f, -0.002749918f, -0.005029232f,
    -0.005327010f, -0.002184313f, +0.004264560f, +0.011559089f,
    +0.015412212f, +0.011624377f, -0.001244163f, -0.019780507f,
    -0.035603016f, -0.037870978f, -0.017776953f, +0.026821493f,
    +0.088893737f, +0.153406432f, +0.202125535f, +0.220256377f,
};

// 63-tap Kaiser-windowed (beta=6.0) LPF half-taps (fc = 128 kHz @ 744187.5 Hz)
// for isolating the 0 Hz analog FM host below PM (>42 dB rejection by 148 kHz).
static const float host_lpf_taps[HOST_HALF + 1] = {
    +0.000132888f, +0.000220922f, -0.000030543f, -0.000539298f,
    -0.000645171f, +0.000193702f, +0.001383346f, +0.001349412f,
    -0.000647694f, -0.002894483f, -0.002363193f, +0.001640846f,
    +0.005354654f, +0.003667272f, -0.003540783f, -0.009126879f,
    -0.005185151f, +0.006910209f, +0.014762115f, +0.006786327f,
    -0.012735452f, -0.023351701f, -0.008302236f, +0.023231802f,
    +0.037843659f, +0.009552613f, -0.045658235f, -0.070317331f,
    -0.010377077f, +0.130683293f, +0.280017827f, +0.343968683f,
};

static float filter_taps_am[] = {
    -0.00038464731187559664,
    -0.00021618751634377986,
    0.0026779419276863337,
    -0.00029802651260979474,
    -0.0012626448879018426,
    -0.0013182522961869836,
    -0.012252614833414555,
    0.015980124473571777,
    0.037112727761268616,
    -0.05451361835002899,
    -0.05804193392395973,
    0.11320608854293823,
    0.055298302322626114,
    -0.16878043115139008,
    -0.022917453199625015,
    0.19178225100040436,
    -0.022917453199625015,
    -0.16878043115139008,
    0.055298302322626114,
    0.11320608854293823,
    -0.05804193392395973,
    -0.05451361835002899,
    0.037112727761268616,
    0.015980124473571777,
    -0.012252614833414555,
    -0.0013182522961869836,
    -0.0012626448879018426,
    -0.00029802651260979474,
    0.0026779419276863337,
    -0.00021618751634377986,
    -0.00038464731187559664,
    0
};

// Symmetric FIR filter output at center; taps holds the half from the outer
// tap to the center tap.
static inline float complex apply_sym_fir(const float complex *center, const float *taps, int half)
{
    float ar = taps[half] * crealf(center[0]);
    float ai = taps[half] * cimagf(center[0]);
    for (int d = 1; d <= half; d++)
    {
        float t = taps[half - d];
        float complex pm = center[-d];
        float complex pp = center[d];
        ar += t * (crealf(pm) + crealf(pp));
        ai += t * (cimagf(pm) + cimagf(pp));
    }
    return CMPLXF(ar, ai);
}

// Keep a canceller running for FAC_HOLD_BLOCKS after the adjacent region was
// last clearly stronger than the sideband, or as long as it is still blending
// in an estimate; clear its state when it stops.
static void update_fac_hold(fac_channel_t *ch, int *hold, float adj_avg, float hd_avg)
{
    if (adj_avg > 1.25f * hd_avg || (*hold > 0 && ch->blend > 0.01f))
    {
        *hold = FAC_HOLD_BLOCKS;
    }
    else if (*hold > 0)
    {
        (*hold)--;
        if (*hold == 0)
            memset(ch, 0, sizeof(*ch));
    }
}

// Split count samples starting at start into the lower and upper primary
// sidebands with the complex bandpass pair (zero near the buffer edges).
static void filter_sidebands_fm(const float complex *in, int start, int count,
                                float complex *lb, float complex *ub)
{
    for (int t = 0; t < count; t++)
    {
        int i = start + t;
        if (i < SB_FILTER_HALF || i >= FM_BUFFER_LEN - SB_FILTER_HALF)
        {
            lb[t] = 0.0f;
            ub[t] = 0.0f;
            continue;
        }

        const float complex *c = &in[i];
        float cr = sb_cos_taps[SB_FILTER_HALF] * crealf(c[0]);
        float ci = sb_cos_taps[SB_FILTER_HALF] * cimagf(c[0]);
        float sr = 0.0f;
        float si = 0.0f;
        for (int d = 1; d <= SB_FILTER_HALF; d++)
        {
            float tc = sb_cos_taps[SB_FILTER_HALF - d];
            float ts = sb_sin_taps[SB_FILTER_HALF - d];
            float complex xm = c[-d];
            float complex xp = c[d];
            cr += tc * (crealf(xm) + crealf(xp));
            ci += tc * (cimagf(xm) + cimagf(xp));
            sr += ts * (crealf(xm) - crealf(xp));
            si += ts * (cimagf(xm) - cimagf(xp));
        }
        lb[t] = CMPLXF(cr - si, ci + sr);
        ub[t] = CMPLXF(cr + si, ci - sr);
    }
}

static float median3(float a, float b, float c)
{
    return fmaxf(fminf(a, b), fminf(fmaxf(a, b), c));
}

// Copy the FM input (conjugated, as in the original acquisition path) and blank
// short RF impulses before the FFT spreads them across every subcarrier: in each
// quarter-symbol block, zero the samples whose power exceeds BLANK_THRESHOLD
// times the median power of that block and its two neighbors.
static void prepare_fm_buffer(const float complex *in, float complex *out)
{
    float blk_pwr[BLANK_BLOCKS];
    float blk_max[BLANK_BLOCKS];

    for (int k = 0; k < BLANK_BLOCKS; k++)
    {
        float sum = 0.0f, peak = 0.0f;
        for (int i = k * BLANK_BLOCK; i < (k + 1) * BLANK_BLOCK; i++)
        {
            out[i] = conjf(in[i]);
            float p = normf(out[i]);
            sum += p;
            peak = fmaxf(peak, p);
        }
        blk_pwr[k] = sum / BLANK_BLOCK;
        blk_max[k] = peak;
    }

    for (int k = 0; k < BLANK_BLOCKS; k++)
    {
        float local = median3(blk_pwr[(k > 0) ? k - 1 : k], blk_pwr[k],
                              blk_pwr[(k + 1 < BLANK_BLOCKS) ? k + 1 : k]);
        float thresh = BLANK_THRESHOLD * local;
        if (local <= 0.0f || blk_max[k] <= thresh)
            continue;

        for (int i = k * BLANK_BLOCK; i < (k + 1) * BLANK_BLOCK; i++)
        {
            if (normf(out[i]) > thresh)
                out[i] = 0.0f;
        }
    }
}

// Normalized cyclic-prefix correlation of each sideband at offset i
// (magnitude 1 when the prefix matches the end of the symbol perfectly).
static void cp_corr_fm(const acquire_t *st, int i, float complex *lb, float complex *ub)
{
    float complex v_lb = 0, v_ub = 0;
    float e_lb = 0, e_ub = 0;

    for (int j = 0; j < st->cp; ++j)
    {
        float w = st->shape[j] * st->shape[j + st->fft];
        int idx = (i + j) % st->fftcp;
        v_lb += st->sums[idx] * w;
        e_lb += st->eng[idx] * w;
        v_ub += st->sums_ub[idx] * w;
        e_ub += st->eng_ub[idx] * w;
    }

    *lb = (e_lb > 0) ? v_lb / e_lb : 0;
    *ub = (e_ub > 0) ? v_ub / e_ub : 0;
}

// Find the cyclic-prefix correlation peak over one symbol period. Each sideband
// is filtered out and normalized on its own before combining, so a strong host
// or a one-sided adjacent channel cannot swamp the timing estimate.
// Returns the coherence of the peak (0..1).
static float find_cp_peak_fm(acquire_t *st, int *best_i, float complex *best_v)
{
    int i, j;

    memset(st->sums, 0, sizeof(float complex) * st->fftcp);
    memset(st->sums_ub, 0, sizeof(float complex) * st->fftcp);
    memset(st->eng, 0, sizeof(float) * st->fftcp);
    memset(st->eng_ub, 0, sizeof(float) * st->fftcp);

    filter_sidebands_fm(st->buffer, 0, st->fft, st->sb_lb, st->sb_ub);
    for (j = 0; j < ACQUIRE_SYMBOLS; ++j)
    {
        float pwr_lb = 0.0f, pwr_ub = 0.0f;

        filter_sidebands_fm(st->buffer, j * st->fftcp + st->fft, st->fftcp,
                            &st->sb_lb[st->fft], &st->sb_ub[st->fft]);

        for (i = 0; i < st->fftcp; ++i)
        {
            pwr_lb += normf(st->sb_lb[i]);
            pwr_ub += normf(st->sb_ub[i]);
        }
        float inv_lb = (pwr_lb > 0) ? st->fftcp / pwr_lb : 0;
        float inv_ub = (pwr_ub > 0) ? st->fftcp / pwr_ub : 0;

        for (i = 0; i < st->fftcp; ++i)
        {
            float complex al = st->sb_lb[i];
            float complex bl = st->sb_lb[i + st->fft];
            st->sums[i] += al * conjf(bl) * inv_lb;
            st->eng[i] += 0.5f * (normf(al) + normf(bl)) * inv_lb;

            float complex au = st->sb_ub[i];
            float complex bu = st->sb_ub[i + st->fft];
            st->sums_ub[i] += au * conjf(bu) * inv_ub;
            st->eng_ub[i] += 0.5f * (normf(au) + normf(bu)) * inv_ub;
        }

        if (j + 1 < ACQUIRE_SYMBOLS)
        {
            memmove(st->sb_lb, &st->sb_lb[st->fftcp], sizeof(float complex) * st->fft);
            memmove(st->sb_ub, &st->sb_ub[st->fftcp], sizeof(float complex) * st->fft);
        }
    }

    float max_mag = -1.0f;
    for (i = 0; i < st->fftcp; ++i)
    {
        float complex lb, ub;
        cp_corr_fm(st, i, &lb, &ub);

        float mag = normf(lb + ub);
        if (mag > max_mag)
        {
            max_mag = mag;
            *best_v = lb + ub;
            *best_i = i;
        }
    }

    return 0.5f * sqrtf(max_mag);
}

// FFT power of one block in the regions that switch the cancellers on and
// off, per sideband of the (conjugated) spectrum: index 0 is the lower one.
typedef struct
{
    float adj[2];      // first-adjacent region just outside the sideband
    float pm[2];       // primary main partitions
    float pm_outer[2]; // their outer HOST_PMO_BINS
    float px1[2];      // inner extended partitions (HOST_PX1_*)
    float host;        // core of the analog host, sampled
} band_power_t;

static void measure_bands_fm(const float complex *fft, band_power_t *bp)
{
    for (int j = 0; j < FAC_ADJ_BINS; ++j)
    {
        bp->adj[0] += normf(fft[LB_START - FAC_ADJ_OFFSET - j]);
        bp->adj[1] += normf(fft[UB_END + FAC_ADJ_OFFSET + j]);
    }
    for (int j = 0; j < PM_BINS; ++j)
    {
        float pl = normf(fft[LB_START + j]);
        float pu = normf(fft[UB_END - j]);
        bp->pm[0] += pl;
        bp->pm[1] += pu;
        if (j < HOST_PMO_BINS)
        {
            bp->pm_outer[0] += pl;
            bp->pm_outer[1] += pu;
        }
    }
    for (int j = 0; j < HOST_PX1_BINS; ++j)
    {
        bp->px1[0] += normf(fft[LB_START + HOST_PX1_OFFSET + j]);
        bp->px1[1] += normf(fft[UB_END - HOST_PX1_OFFSET - j]);
    }
    for (int j = -HOST_CORE_HALF; j <= HOST_CORE_HALF; j += HOST_CORE_STEP)
        bp->host += normf(fft[FFT_FM / 2 + j]);
}

// Envelope tracker of the host: its slowly varying amplitude relative to the
// unit-magnitude filtered FM, starting from the first sample.
typedef struct
{
    float complex amp;
    float mag; // magnitude of the last filtered sample
    int started;
} host_env_t;

// One sample: x is the input and fm the low-passed host. Returns the estimate.
static float complex track_host_env(host_env_t *env, float complex x, float complex fm)
{
    env->mag = sqrtf(normf(fm));
    float complex u = (env->mag > 1e-9f) ? fm * (1.0f / env->mag) : 0.0f;
    float complex z = x * conjf(u);

    if (!env->started)
    {
        env->amp = z;
        env->started = 1;
    }
    else
    {
        env->amp += FAC_ENV_ALPHA * (z - env->amp);
    }
    return env->amp * u;
}

// Power of the input (x), of the host estimate (r), and their correlation
// over a set of FFT bins
typedef struct
{
    float px, pr, re;
} host_corr_t;

static void accum_corr(host_corr_t *c, float complex x, float complex r)
{
    c->px += normf(x);
    c->pr += normf(r);
    c->re += crealf(x) * crealf(r) + cimagf(x) * cimagf(r);
}

// Change in the power of those bins when alpha * r is subtracted
static float corr_delta(const host_corr_t *c, float alpha)
{
    return alpha * (alpha * c->pr - 2.0f * c->re);
}

// Probe on HOST_PROBE_WINDOWS FFTs of the block whether subtracting the host
// estimate helps. Returns the gain to subtract it with, or 0.
static float probe_host_fm(acquire_t *st)
{
    int cfo = clampi(st->cfo, -CFO_SEARCH_HALF, CFO_SEARCH_HALF);
    float mag_sum = 0, pwr_sum = 0;
    host_corr_t pm = { 0, 0, 0 }, px1 = { 0, 0, 0 };
    host_corr_t stop[2] = { { 0, 0, 0 }, { 0, 0, 0 } };

    for (int win = 0; win < HOST_PROBE_WINDOWS; win++)
    {
        int start = HOST_PROBE_START + win * HOST_PROBE_STRIDE;
        host_env_t env = { 0, 0, 0 };

        // spectrum of the input
        for (int t = 0; t < FFT_FM; t++)
            st->fftin[t] = st->hann_fm[t] * st->buffer[start + t];
        fftwf_execute(st->fft_plan_fm);
        fftshift(st->fftout, FFT_FM);
        memcpy(st->host_fft, st->fftout, sizeof(float complex) * FFT_FM);

        // spectrum of the host estimate (after a preroll to settle the tracker)
        for (int idx = start - HOST_PREROLL; idx < start + FFT_FM; idx++)
        {
            float complex fm = apply_sym_fir(&st->buffer[idx], host_lpf_taps, HOST_HALF);
            float complex est = track_host_env(&env, st->buffer[idx], fm);
            int t = idx - start;

            if (t >= 0)
            {
                mag_sum += env.mag;
                pwr_sum += env.mag * env.mag;
                st->fftin[t] = st->hann_fm[t] * est;
            }
        }
        fftwf_execute(st->fft_plan_fm);
        fftshift(st->fftout, FFT_FM);

        for (int j = 0; j < PM_BINS; j++)
        {
            int kl = LB_START + j + cfo;
            int ku = UB_END - j + cfo;
            accum_corr(&pm, st->host_fft[kl], st->fftout[kl]);
            accum_corr(&pm, st->host_fft[ku], st->fftout[ku]);
            if (j < HOST_STOP_BINS)
            {
                accum_corr(&stop[0], st->host_fft[kl], st->fftout[kl]);
                accum_corr(&stop[1], st->host_fft[ku], st->fftout[ku]);
            }
        }
        for (int j = 0; j < HOST_PX1_BINS; j++)
        {
            int kl = LB_START + HOST_PX1_OFFSET + j + cfo;
            int ku = UB_END - HOST_PX1_OFFSET - j + cfo;
            accum_corr(&px1, st->host_fft[kl], st->fftout[kl]);
            accum_corr(&px1, st->host_fft[ku], st->fftout[ku]);
        }
    }

    if (mag_sum <= 0 || pm.pr <= 0)
        return 0;

    float n_samp = (float)(HOST_PROBE_WINDOWS * FFT_FM);
    float mag_avg = mag_sum / n_samp;
    float cv2 = (pwr_sum / n_samp) / (mag_avg * mag_avg) - 1.0f;
    float alpha = clampf(pm.re / pm.pr, 0.0f, 1.0f); // the gain that removes the most power
    float gain_pm = -corr_delta(&pm, alpha);
    float gain_px1 = -corr_delta(&px1, alpha);

    // Subtract only a nearly constant envelope with a useful gain, if the
    // outer bins get at most 3% worse on both sides, and the sidebands (or at
    // least the inner extended bins, without hurting the rest) get better.
    if (cv2 > 0.18f
        || alpha < 0.15f
        || corr_delta(&stop[0], alpha) > 0.03f * stop[0].px
        || corr_delta(&stop[1], alpha) > 0.03f * stop[1].px
        || !(gain_pm > 0.02f * pm.px || (gain_px1 > 0.20f * px1.px && gain_pm >= 0.0f)))
    {
        return 0;
    }
    return alpha;
}

// Subtract alpha times the host estimate from the whole block. The filter
// reads the original samples from its own delay line, since the block is
// overwritten in place.
static void subtract_host_fm(acquire_t *st, float alpha)
{
    float complex delay[2 * HOST_TAPS];
    host_env_t env = { 0, 0, 0 };
    int ptr = 0;

    for (int i = 0; i < FM_BUFFER_LEN; i++)
    {
        delay[ptr] = st->buffer[i];
        delay[ptr + HOST_TAPS] = st->buffer[i];
        if (i >= HOST_TAPS - 1)
        {
            const float complex *center = &delay[ptr + HOST_HALF + 1];
            float complex fm = apply_sym_fir(center, host_lpf_taps, HOST_HALF);
            st->buffer[i - HOST_HALF] = *center - alpha * track_host_env(&env, *center, fm);
        }
        if (++ptr == HOST_TAPS)
            ptr = 0;
    }
}

// Keep the host canceller running for FAC_HOLD_BLOCKS after the FFT last
// showed the host spreading into the sidebands (a strong host, and the inner
// extended bins well above the outer primary bins on both sides), or as long
// as it keeps cancelling with a useful gain.
static void update_host_hold(acquire_t *st, const band_power_t *bp, float alpha)
{
    float pmo_lb = bp->pm_outer[0] / (float)HOST_PMO_BINS;
    float pmo_ub = bp->pm_outer[1] / (float)HOST_PMO_BINS;
    float px1_lb = bp->px1[0] / (float)HOST_PX1_BINS;
    float px1_ub = bp->px1[1] / (float)HOST_PX1_BINS;
    float host = bp->host / (float)HOST_CORE_BINS;

    if ((host > 3.0f * (pmo_lb + pmo_ub) && px1_lb > 1.5f * pmo_lb && px1_ub > 1.5f * pmo_ub)
        || (st->host_hold > 0 && alpha > 0.15f))
    {
        st->host_hold = FAC_HOLD_BLOCKS;
    }
    else if (st->host_hold > 0)
    {
        st->host_hold--;
    }
}

// Sync asks for this check when the MER collapses. If the cyclic-prefix peak
// has clearly moved away from the tracked position (e.g. after dropped IQ
// samples), restart acquisition at the new symbol timing.
static void check_timing_slip_fm(acquire_t *st, int *samperr, float *angle)
{
    int best_i;
    float complex best_v, lb, ub;
    float best_coh = find_cp_peak_fm(st, &best_i, &best_v);

    cp_corr_fm(st, *samperr, &lb, &ub);
    float cur_coh = fmaxf(cabsf(lb), cabsf(ub));

    int dist = best_i - *samperr;
    if (dist < 0)
        dist = -dist;
    if (dist > st->fftcp / 2)
        dist = st->fftcp - dist;

    if (dist > st->cp && best_coh > 0.35f && best_coh > 3.5f * cur_coh)
    {
        input_set_sync_state(st->input, SYNC_STATE_COARSE);
        *samperr = best_i;
        *angle = cargf(best_v);
        st->prev_angle = *angle;
    }
}

void acquire_process(acquire_t *st)
{
    float complex max_v = 0, phase_increment;
    float angle, angle_diff, angle_factor, max_mag = -1.0f;
    float host_alpha = 0;
    int samperr = 0;
    int i, j, keep;
    const int total_len = st->fftcp * (ACQUIRE_SYMBOLS + 1);

    if (st->idx != (unsigned int)total_len)
        return;

    output_advance(st->input->output);

    if (st->mode == NRSC5_MODE_FM)
    {
        prepare_fm_buffer(st->in_buffer, st->buffer);
        if (st->host_hold > 0)
        {
            host_alpha = probe_host_fm(st);
            if (host_alpha > 0)
                subtract_host_fm(st, host_alpha);
        }
    }

    if (st->input->sync_state == SYNC_STATE_FINE)
    {
        int adj = st->input->sync.samperr;
        if (st->mode == NRSC5_MODE_FM)
            adj = clampi(adj, -st->cp / 2, st->cp / 2);
        samperr = st->fftcp / 2 + adj;
        st->input->sync.samperr = 0;

        angle_diff = -st->input->sync.angle;
        st->input->sync.angle = 0;
        angle = st->prev_angle + angle_diff;
        st->prev_angle = angle;

        if (st->mode == NRSC5_MODE_FM && st->input->sync.timing_check)
        {
            st->input->sync.timing_check = 0;
            check_timing_slip_fm(st, &samperr, &angle);
        }
    }
    else if (st->mode == NRSC5_MODE_FM)
    {
        find_cp_peak_fm(st, &samperr, &max_v);

        angle_diff = cargf(max_v * cexpf(I * -st->prev_angle));
        angle_factor = (st->input->sync_state == SYNC_STATE_COARSE && st->prev_angle != 0.0f) ? 0.5f : 1.0f;
        angle = st->prev_angle + (angle_diff * angle_factor);
        st->prev_angle = angle;
        input_set_sync_state(st->input, SYNC_STATE_COARSE);
    }
    else
    {
        float complex y;
        for (i = 0; i < total_len; i++)
        {
            fir_cf32_execute(st->filter_am, &st->in_buffer[i], &y);
            st->buffer[i] = y;
        }

        memset(st->sums, 0, sizeof(float complex) * st->fftcp);
        for (i = 0; i < st->fftcp; ++i)
        {
            for (j = 0; j < ACQUIRE_SYMBOLS; ++j)
                st->sums[i] += st->buffer[i + j * st->fftcp] * conjf(st->buffer[i + j * st->fftcp + st->fft]);
        }

        for (i = 0; i < st->fftcp; ++i)
        {
            float mag;
            float complex v = 0;

            for (j = 0; j < st->cp; ++j)
                v += st->sums[(i + j) % st->fftcp] * st->shape[j] * st->shape[j + st->fft];

            mag = normf(v);
            if (mag > max_mag)
            {
                max_mag = mag;
                max_v = v;
                samperr = (i + st->fftcp - FILTER_DELAY) % st->fftcp;
            }
        }

        angle_diff = cargf(max_v * cexpf(I * -st->prev_angle));
        angle_factor = (st->prev_angle) ? 0.25 : 1.0;
        angle = st->prev_angle + (angle_diff * angle_factor);
        st->prev_angle = angle;
        input_set_sync_state(st->input, SYNC_STATE_COARSE);
    }

    if (st->mode == NRSC5_MODE_AM)
        memcpy(st->buffer, st->in_buffer, sizeof(float complex) * total_len);

    sync_adjust(&st->input->sync, st->fftcp / 2 - samperr);
    angle -= 2 * (float)M_PI * st->cfo;

    st->phase *= cexpf(-(st->fftcp / 2 - samperr) * angle / st->fft * I);

    phase_increment = cexpf(angle / st->fft * I);

    if (st->mode == NRSC5_MODE_AM)
    {
        float y, sum_y = 0, sum_xy = 0, sum_x2 = 0;
        float complex last_carrier;
        float complex temp_phase = st->phase;
        float mag_sums[FFT_AM] = {0};

        for (i = 0; i < ACQUIRE_SYMBOLS; ++i)
        {
            int offset = (st->mode == NRSC5_MODE_FM) ? 0 : (FFT_AM - CP_AM) / 2;
            for (j = 0; j < st->fftcp; ++j)
            {
                float complex sample = temp_phase * st->buffer[i * st->fftcp + j + samperr];
                if (j < st->cp)
                    st->fftin[(j + offset) % st->fft] = st->shape[j] * sample;
                else if (j < st->fft)
                    st->fftin[(j + offset) % st->fft] = sample;
                else
                    st->fftin[(j + offset) % st->fft] += st->shape[j] * sample;

                temp_phase *= phase_increment;
            }
            temp_phase /= cabsf(temp_phase);

            fftwf_execute((st->mode == NRSC5_MODE_FM) ? st->fft_plan_fm : st->fft_plan_am);
            fftshift(st->fftout, st->fft);

            float x = st->fftcp * (i - (float) (ACQUIRE_SYMBOLS - 1) / 2);
            if (i == 0)
                y = cargf(st->fftout[CENTER_AM]);
            else
                y += cargf(st->fftout[CENTER_AM] / last_carrier);
            last_carrier = st->fftout[CENTER_AM];

            sum_y += y;
            sum_xy += x * y;
            sum_x2 += x * x;

            if (st->input->sync_state != SYNC_STATE_FINE)
            {
                for (j = CENTER_AM - PIDS_OUTER_INDEX_AM; j <= CENTER_AM + PIDS_OUTER_INDEX_AM; j++)
                {
                    mag_sums[j] += cabsf(st->fftout[j]);
                }
            }
        }

        if (st->input->sync_state != SYNC_STATE_FINE)
        {
            float max_mag = -1.0f;
            int max_index = -1;
            for (j = CENTER_AM - PIDS_OUTER_INDEX_AM; j <= CENTER_AM + PIDS_OUTER_INDEX_AM; j++)
            {
                if (mag_sums[j] > max_mag)
                {
                    max_mag = mag_sums[j];
                    max_index = j;
                }
            }
            acquire_cfo_adjust(st, max_index - CENTER_AM);
        }

        phase_increment *= cexpf(-sum_xy / sum_x2 * I);
        // TODO: Investigate why 0.06 is needed below
        st->phase *= cexpf((-sum_y / ACQUIRE_SYMBOLS + (sum_xy / sum_x2)*(ACQUIRE_SYMBOLS)*st->fftcp/2 - 0.06f) * I);
    }

    band_power_t bands;
    memset(&bands, 0, sizeof(bands));

    for (i = 0; i < ACQUIRE_SYMBOLS; ++i)
    {
        int offset = (st->mode == NRSC5_MODE_FM) ? 0 : (FFT_AM - CP_AM) / 2;
        for (j = 0; j < st->fftcp; ++j)
        {
            float complex sample = st->phase * st->buffer[i * st->fftcp + j + samperr];
            if (j < st->cp)
                st->fftin[(j + offset) % st->fft] = st->shape[j] * sample;
            else if (j < st->fft)
                st->fftin[(j + offset) % st->fft] = sample;
            else
                st->fftin[(j + offset) % st->fft] += st->shape[j] * sample;

            st->phase *= phase_increment;
        }
        st->phase /= cabsf(st->phase);

        fftwf_execute((st->mode == NRSC5_MODE_FM) ? st->fft_plan_fm : st->fft_plan_am);
        fftshift(st->fftout, st->fft);

        if (st->mode == NRSC5_MODE_FM)
            measure_bands_fm(st->fftout, &bands);

        sync_push(&st->input->sync, st->fftout);
    }

    if (st->mode == NRSC5_MODE_FM)
    {
        // index 0 is the lower sideband, where the +200 kHz station lands
        update_fac_hold(&st->fac_pos, &st->fac_hold_pos, bands.adj[0] / (float)FAC_ADJ_BINS, bands.pm[0] / (float)PM_BINS);
        update_fac_hold(&st->fac_neg, &st->fac_hold_neg, bands.adj[1] / (float)FAC_ADJ_BINS, bands.pm[1] / (float)PM_BINS);
        update_host_hold(st, &bands, host_alpha);
    }

    keep = st->fftcp + (st->fftcp / 2 - samperr) + st->keep_extra;
    st->keep_extra = 0;
    memmove(&st->in_buffer[0], &st->in_buffer[st->idx - keep], sizeof(float complex) * keep);
    st->idx = keep;
}

void acquire_keep_extra(acquire_t *st, int extra)
{
    st->keep_extra = extra;
}

void acquire_cfo_adjust(acquire_t *st, int cfo)
{
    st->cfo += cfo;
}

// sinf/cosf for the PLL: odd/even polynomials on [-pi/2, pi/2] (max error
// 1.5e-4 for sin, 1.3e-5 for cos) after folding x into that range.
static inline void fast_sincosf(float x, float *s, float *c)
{
    float c_sgn = 1.0f;
    if (x > (float)M_PI_2)
    {
        x = (float)M_PI - x;
        c_sgn = -1.0f;
    }
    else if (x < -(float)M_PI_2)
    {
        x = -(float)M_PI - x;
        c_sgn = -1.0f;
    }
    float x2 = x * x;
    *s = x * (1.0f + x2 * (-0.166666567f + x2 * (0.008333025f - x2 * 0.000198074f)));
    *c = c_sgn * (1.0f + x2 * (-0.5f + x2 * (0.041666646f
                 + x2 * (-0.001388732f + x2 * 0.000024433f))));
}

// atan2f for the PLL phase detector, using atan(z) ~ z / (1 + 0.28125 z^2)
// (Lyons, Understanding DSP, 3rd ed., 13.21); max error 0.28 degrees.
static inline float fast_atan2f(float y, float x)
{
    float ax = fabsf(x);
    float ay = fabsf(y);
    if (ax == 0.0f && ay == 0.0f)
        return 0.0f;
    if (ax >= ay)
    {
        float a = (x * y) / (x * x + 0.28125f * y * y);
        if (x < 0.0f)
            a += (y >= 0.0f) ? (float)M_PI : -(float)M_PI;
        return a;
    }
    return ((y >= 0.0f) ? (float)M_PI_2 : -(float)M_PI_2)
         - (x * y) / (y * y + 0.28125f * x * x);
}

// One sample of a first-adjacent canceller: x_bb is the input shifted so that
// the adjacent channel sits at 0 Hz, ptr the shared delay-line position.
// Returns the estimate of the adjacent channel (at baseband) to subtract.
static float complex step_fac_channel(fac_channel_t *ch, float complex x_bb, int ptr)
{
    ch->bb_delay[ptr] = x_bb;
    ch->bb_delay[ptr + FAC_TAPS] = x_bb;
    float complex fm_bb = apply_sym_fir(&ch->bb_delay[ptr + FAC_HALF + 1], fac_lpf_taps, FAC_HALF);

    float s, c;
    fast_sincosf(ch->theta, &s, &c);
    float complex rot = CMPLXF(c, -s);
    float complex rot_inv = CMPLXF(c, s);

    // After the PLL the FM is (nearly) a constant: track it with a slow
    // average, and whatever is left over is the HD signal and noise.
    float complex z = fm_bb * rot;
    ch->carrier += FAC_ENV_ALPHA * (z - ch->carrier);
    float complex rem = z - ch->carrier;

    float pwr = normf(fm_bb);
    float mag = sqrtf(pwr);
    ch->mag_avg += FAC_STAT_ALPHA * (mag - ch->mag_avg);
    ch->pwr_avg += FAC_STAT_ALPHA * (pwr - ch->pwr_avg);
    ch->fm_pwr += FAC_STAT_ALPHA * (normf(ch->carrier) - ch->fm_pwr);
    ch->rem_pwr += FAC_STAT_ALPHA * (normf(rem) - ch->rem_pwr);
    ch->omega_avg += FAC_STAT_ALPHA * (ch->omega - ch->omega_avg);

    // (the averages start from zero when a canceller starts)
    float isr = ch->fm_pwr / (ch->rem_pwr + 1e-12f);
    float cv2 = (ch->pwr_avg / (ch->mag_avg * ch->mag_avg + 1e-12f)) - 1.0f;
    float offset_khz = fabsf(ch->omega_avg) * FAC_OMEGA_TO_KHZ;

    // Ramp the subtraction in for ISR 5..7.5, CV^2 0.10..0.07 and offset 25..17 kHz.
    ch->blend = clampf((isr - 5.0f) / 2.5f, 0.0f, 1.0f)
              * clampf((0.10f - cv2) / 0.03f, 0.0f, 1.0f)
              * clampf((25.0f - offset_khz) / 8.0f, 0.0f, 1.0f);

    float complex est_bb = (ch->blend > 0.0f) ? (ch->blend * (ch->carrier * rot_inv)) : 0.0f;

    float err = fast_atan2f(cimagf(z), crealf(z));
    ch->omega = clampf(ch->omega + FAC_PLL_BETA * err, -FAC_OMEGA_MAX, FAC_OMEGA_MAX);
    ch->theta += ch->omega + FAC_PLL_ALPHA * err;
    if (ch->theta > (float)M_PI)
        ch->theta -= 2.0f * (float)M_PI;
    if (ch->theta < -(float)M_PI)
        ch->theta += 2.0f * (float)M_PI;

    return est_bb;
}

// Cancellers idle: only delay the input by FAC_HALF samples. The delay line
// holds the last FAC_TAPS input samples, the oldest one at fac_ptr.
static void delay_fm_samples(acquire_t *st, const float complex *buf, unsigned int count)
{
    float complex *out = &st->in_buffer[st->idx];
    int mid = (int)st->fac_ptr - FAC_HALF;
    if (mid < 0)
        mid += FAC_TAPS;

    for (int i = 0; i < FAC_HALF; i++)
    {
        out[i] = st->fac_raw_delay[mid];
        if (++mid == FAC_TAPS)
            mid = 0;
    }
    memcpy(&out[FAC_HALF], buf, sizeof(float complex) * (count - FAC_HALF));
    memcpy(st->fac_raw_delay, &buf[count - FAC_TAPS], sizeof(float complex) * FAC_TAPS);
    st->fac_ptr = 0;
}

// Delay the input by FAC_HALF samples and subtract the adjacent channels of
// the cancellers that are running. The input is conjugated later, so the
// station at +200 kHz (fac_pos) is the one next to the lower sideband.
static void cancel_fm_samples(acquire_t *st, const float complex *buf, unsigned int count)
{
    int run_pos = (st->fac_hold_pos > 0);
    int run_neg = (st->fac_hold_neg > 0);
    float complex *out = &st->in_buffer[st->idx];

    for (unsigned int i = 0; i < count; i++)
    {
        int ptr = (int)st->fac_ptr;
        int mid = ptr - FAC_HALF;
        if (mid < 0)
            mid += FAC_TAPS;

        float complex x = buf[i];
        st->fac_raw_delay[ptr] = x;
        out[i] = st->fac_raw_delay[mid];

        if (run_pos || run_neg)
        {
            // the oscillator as it was for the delayed sample
            float complex osc = st->fac_osc;
            float complex osc_mid = osc * st->fac_osc_back;

            if (run_pos)
                out[i] -= step_fac_channel(&st->fac_pos, x * conjf(osc), ptr) * osc_mid;
            if (run_neg)
                out[i] -= step_fac_channel(&st->fac_neg, x * osc, ptr) * conjf(osc_mid);

            st->fac_osc = osc * st->fac_osc_step;
            if (++st->fac_renorm == 1024)
            {
                st->fac_renorm = 0;
                st->fac_osc *= 1.0f / sqrtf(normf(st->fac_osc));
            }
        }

        if (++st->fac_ptr == FAC_TAPS)
            st->fac_ptr = 0;
    }
}

unsigned int acquire_push(acquire_t *st, const float complex *buf, const unsigned int length)
{
    const unsigned int size = st->fftcp * (ACQUIRE_SYMBOLS + 1);
    const unsigned int needed = size - st->idx;

    unsigned int pushed = length;
    if (pushed > needed)
        pushed = needed;

    if (st->mode == NRSC5_MODE_FM)
    {
        // The fast path needs a full delay line of new samples.
        if (st->fac_hold_pos == 0 && st->fac_hold_neg == 0 && pushed >= FAC_TAPS)
            delay_fm_samples(st, buf, pushed);
        else
            cancel_fm_samples(st, buf, pushed);
    }
    else
    {
        memcpy(&st->in_buffer[st->idx], buf, sizeof(float complex) * pushed);
    }
    st->idx += pushed;

    return pushed;
}

void acquire_reset(acquire_t *st)
{
    firdecim_cf32_reset(st->filter_am);
    memset(st->fac_raw_delay, 0, sizeof(st->fac_raw_delay));
    memset(&st->fac_pos, 0, sizeof(st->fac_pos));
    memset(&st->fac_neg, 0, sizeof(st->fac_neg));
    st->fac_osc = 1.0f;
    st->fac_ptr = 0;
    st->fac_renorm = 0;
    // Start with both cancellers running for a few blocks, so a strong
    // adjacent channel is already being removed while acquisition starts.
    st->fac_hold_pos = 4;
    st->fac_hold_neg = 4;
    st->host_hold = 0;
    st->idx = 0;
    st->prev_angle = 0;
    st->phase = 1;
    st->keep_extra = 0;
    st->cfo = 0;
}

void acquire_init(acquire_t *st, input_t *input)
{
    int i;

    st->mode = NRSC5_MODE_FM;
    st->fft = FFT_FM;
    st->fftcp = FFTCP_FM;
    st->cp = CP_FM;

    st->input = input;

    st->filter_am = firdecim_cf32_create(filter_taps_am, sizeof(filter_taps_am) / sizeof(filter_taps_am[0]));

    pthread_mutex_lock(&fftw_mutex);
    st->fftin = fftwf_alloc_complex(FFT_FM);
    st->fftout = fftwf_alloc_complex(FFT_FM);
    st->fft_plan_fm = fftwf_plan_dft_1d(FFT_FM, st->fftin, st->fftout, FFTW_FORWARD, FFTW_ESTIMATE);
    st->fft_plan_am = fftwf_plan_dft_1d(FFT_AM, st->fftin, st->fftout, FFTW_FORWARD, FFTW_ESTIMATE);
    pthread_mutex_unlock(&fftw_mutex);

    for (i = 0; i < FFTCP_FM; ++i)
    {
        // Pulse shaping window function for FM
        if (i < CP_FM)
            st->shape_fm[i] = sinf((float)M_PI_2 * i / CP_FM);
        else if (i < FFT_FM)
            st->shape_fm[i] = 1;
        else
            st->shape_fm[i] = cosf((float)M_PI_2 * (i - FFT_FM) / CP_FM);
    }

    for (i = 0; i < FFTCP_AM; ++i)
    {
        // Pulse shaping window function for AM
        if (i < CP_AM)
            st->shape_am[i] = sinf((float)M_PI_2 * i / CP_AM);
        else if (i < FFT_AM)
            st->shape_am[i] = 1;
        else
            st->shape_am[i] = cosf((float)M_PI_2 * (i - FFT_AM) / CP_AM);
    }

    st->shape = st->shape_fm;

    for (i = 0; i < FFT_FM; ++i)
    {
        // Hann window for the host canceller's probe FFTs
        st->hann_fm[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * i / FFT_FM));
    }

    // 200 kHz oscillator of the first-adjacent cancellers: one-sample step, and
    // the rotation back to the sample that leaves the FAC_HALF-sample delay
    float dph = 2.0f * (float)M_PI * 200000.0f / (float)NRSC5_SAMPLE_RATE_NATIVE_FM;
    st->fac_osc_step = cexpf(I * dph);
    st->fac_osc_back = cexpf(-I * dph * (float)FAC_HALF);

    acquire_reset(st);
}

void acquire_set_mode(acquire_t *st, int mode)
{
    st->mode = mode;

    if (st->mode == NRSC5_MODE_FM)
    {
        st->fft = FFT_FM;
        st->fftcp = FFTCP_FM;
        st->cp = CP_FM;
        st->shape = st->shape_fm;
    }
    else
    {
        st->fft = FFT_AM;
        st->fftcp = FFTCP_AM;
        st->cp = CP_AM;
        st->shape = st->shape_am;
    }
}

void acquire_free(acquire_t *st)
{
    firdecim_cf32_free(st->filter_am);

    pthread_mutex_lock(&fftw_mutex);
    fftwf_destroy_plan(st->fft_plan_fm);
    fftwf_destroy_plan(st->fft_plan_am);
    fftwf_free(st->fftin);
    fftwf_free(st->fftout);
    pthread_mutex_unlock(&fftw_mutex);
}
