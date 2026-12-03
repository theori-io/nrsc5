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
    int samperr = 0;
    int i, j, keep;
    const int total_len = st->fftcp * (ACQUIRE_SYMBOLS + 1);

    if (st->idx != (unsigned int)total_len)
        return;

    output_advance(st->input->output);

    if (st->mode == NRSC5_MODE_FM)
        prepare_fm_buffer(st->in_buffer, st->buffer);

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
        sync_push(&st->input->sync, st->fftout);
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


unsigned int acquire_push(acquire_t *st, const float complex *buf, const unsigned int length)
{
    const unsigned int size = st->fftcp * (ACQUIRE_SYMBOLS + 1);
    const unsigned int needed = size - st->idx;

    unsigned int pushed = length;
    if (pushed > needed)
        pushed = needed;

    memcpy(&st->in_buffer[st->idx], buf, sizeof(float complex) * pushed);
    st->idx += pushed;

    return pushed;
}

void acquire_reset(acquire_t *st)
{
    firdecim_cf32_reset(st->filter_am);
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
