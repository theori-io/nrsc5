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

#include "config.h"

#include <math.h>
#include <string.h>

#include "defines.h"
#include "input.h"
#include "private.h"
#include "sync.h"

#define FLOAT_PI ((float)M_PI)

#define MIDDLE_REF_SC 30 // midpoint of Table 11-3 in 1011s.pdf
#define COARSE_LB_LO (LB_START - CFO_SEARCH_HALF)
#define COARSE_LB_HI (LB_START + PM_PARTITIONS * PARTITION_WIDTH_FM + CFO_SEARCH_HALF)
#define COARSE_UB_LO (UB_END - PM_PARTITIONS * PARTITION_WIDTH_FM - CFO_SEARCH_HALF)
#define COARSE_UB_HI (UB_END + CFO_SEARCH_HALF)
#define NUM_SYNC_DIFF 11

// Coherence of the FM reference subcarriers (0..1, from decode_control_fm)
#define COH_LOST 0.14f     // fine sync: count the block as bad
#define COH_LOCKED 0.22f   // locked well enough to hold sync through a data fade
#define COH_GOOD 0.25f     // fine sync: good block (if the block count matches)
#define COH_DETECT 0.30f   // acquisition: reference pattern found
#define COH_WRONG_BC 0.35f // fine sync: clear pattern but the wrong block count
#define COH_STRONG 0.50f   // strong lock: hold sync longer through data fades
#define COH_CTRL 0.60f     // fine sync: trust the decoded PSMI and control bits
#define RSID_MIN_COH 0.15f // minimum agreement with the expected RSID bits
#define ONE_SIDEBAND 0.90f // weight of one clean sideband vs. both combined

#define MAX_BAD_SYNC_BLOCKS 8 // drop fine sync after this many bad blocks
#define P1_RESTART_FRAMES 3   // bad P1 frames before restarting the frame decoder
#define P1_HOLD_FRAMES 12     // bad P1 frames before re-acquiring (strong lock)

// Table 6-4 in 1011s.pdf
static const int compatibility_mode[64] = {
    0, 1, 2, 3, 1, 5, 6, 5, 6, 1, 2, 11, 1, 5, 6, 5,
    6, 1, 2, 3, 1, 5, 6, 5, 6, 1, 2, 11, 1, 5, 6, 5,
    6, 1, 2, 3, 1, 5, 6, 5, 6, 1, 2, 11, 1, 5, 6, 5,
    6, 1, 2, 3, 1, 5, 6, 5, 6, 1, 2, 11, 1, 5, 6, 5
};

// Fixed differential transitions in Table 11-1 in 1011s.pdf
// (+1 for bit 0, -1 for bit 1; index 0 spans across the block boundary).
static const int sync_diff_pos[NUM_SYNC_DIFF] = {
    0, 1, 2, 3, 4, 5, 6, 9, 14, 21, 22
};
static const float sync_diff_sgn[NUM_SYNC_DIFF] = {
    +1.0f, -1.0f, -1.0f, +1.0f, +1.0f, -1.0f, +1.0f, -1.0f, +1.0f, -1.0f, -1.0f
};

// A decoded reference control word, with how well the fixed sync pattern and
// the RSID bits matched (0..1)
typedef struct
{
    float sync_coh;
    float rsid_coh;
    unsigned int bc;
    int psmi;
    unsigned int ctrl[5];
} ctrl_decode_t;

// FFT bin of reference subcarrier i (counted from the outer edge) of a sideband
static inline int ref_bin_fm(int side, int i)
{
    return (side == 0) ? (LB_START + i * PARTITION_WIDTH_FM)
                       : (UB_END - i * PARTITION_WIDTH_FM);
}

// Index of reference subcarrier i of a sideband in the per-reference arrays
static inline int ref_idx(int side, int i)
{
    return side * MAX_REFS_PER_BAND + i;
}

// Reference subcarrier identification bits of reference i (Table 11-3 in 1011s.pdf)
static inline unsigned int ref_rsid(int i)
{
    return (MIDDLE_REF_SC - i) & 0x3;
}

// Phase rotation of a bin when the FFT window moves by sample_shift samples
static inline float complex bin_shift_phasor(int sample_shift, int bin)
{
    float phi = 2.0f * FLOAT_PI * (float)sample_shift * (float)(bin - FFT_FM / 2) / (float)FFT_FM;
    return cexpf(I * phi);
}

// Partitions per sideband (main and extended) in the service mode of psmi
static int partitions_for_psmi(int psmi)
{
    switch (compatibility_mode[psmi])
    {
        case 2:
            return 11;
        case 3:
            return 12;
        case 5:
        case 6:
        case 11:
            return 14;
        default:
            return 10;
    }
}

static uint8_t gray4(float f)
{
    if (f < -1)
        return 0;
    else if (f < 0)
        return 2;
    else if (f < 1)
        return 3;
    else
        return 1;
}

static uint8_t gray8(float f)
{
    if (f < -3)
        return 0;
    else if (f < -2)
        return 4;
    else if (f < -1)
        return 6;
    else if (f < 0)
        return 2;
    else if (f < 1)
        return 3;
    else if (f < 2)
        return 7;
    else if (f < 3)
        return 5;
    else
        return 1;
}

static inline int8_t demod(float x, float mult)
{
    float clamped = fmaxf(fminf(x, 1), -1);
    return lroundf(clamped * mult);
}

static uint8_t qpsk(complex float cf)
{
    return (crealf(cf) < 0 ? 0 : 1) | (cimagf(cf) < 0 ? 0 : 2);
}

static uint8_t qam16(complex float cf)
{
    return gray4(crealf(cf)) | (gray4(cimagf(cf)) << 2);
}

static uint8_t qam64(complex float cf)
{
    return gray8(crealf(cf)) | (gray8(cimagf(cf)) << 3);
}

static void adjust_ref(sync_t *st, unsigned int ref, int cfo)
{
    unsigned int n;
    float cfo_freq = 2 * FLOAT_PI * cfo * CP_FM / FFT_FM;

    // differentially-encoded sync & parity bits
    static const signed char sync[] = {
        -1, 1, -1, -1, -1, 1, 1, 0, 1, -1, 0, 0, 0, -1, -1, 0,
        0, 0, 0, 0, -1, 1, -1, 0, 0, 0, 0, 0, 0, 0, 0, -1
    };

    for (n = 0; n < BLKSZ; n++)
    {
        float error = cargf(st->buffer[ref][n] * st->buffer[ref][n] * cexpf(-I * 2 * st->costas_phase[ref])) * 0.5f;

        st->phases[ref][n] = st->costas_phase[ref];
        st->buffer[ref][n] *= cexpf(-I * st->costas_phase[ref]);

        st->costas_freq[ref] += st->beta * error;
        if (st->costas_freq[ref] > 0.5f) st->costas_freq[ref] = 0.5f;
        if (st->costas_freq[ref] < -0.5f) st->costas_freq[ref] = -0.5f;
        st->costas_phase[ref] += st->costas_freq[ref] + cfo_freq + (st->alpha * error);
        if (st->costas_phase[ref] > FLOAT_PI) st->costas_phase[ref] -= 2 * FLOAT_PI;
        if (st->costas_phase[ref] < -FLOAT_PI) st->costas_phase[ref] += 2 * FLOAT_PI;
    }

    // compare to sync & parity bits
    float x = 0;
    for (n = 0; n < BLKSZ; n++)
        x += crealf(st->buffer[ref][n]) * sync[n];
    if (x < 0)
    {
        // adjust phase by pi to compensate
        for (n = 0; n < BLKSZ; n++)
        {
            st->phases[ref][n] += FLOAT_PI;
            st->buffer[ref][n] *= -1;
        }
        st->costas_phase[ref] += FLOAT_PI;
    }
}

static int fuzzy_match(const signed char *needle, unsigned int needle_size, const unsigned char *data, int size)
{
    for (int n = 0; n < size; n++)
    {
        unsigned int i;
        for (i = 0; i < needle_size; i++)
        {
            // ignore don't care bits
            if (needle[i] < 0) continue;
            // test if bit is correct
            if (needle[i] != data[(n + i) % size])
                break;
        }
        if (i == needle_size)
            return n;
    }
    return -1;
}

static int find_block_am(sync_t *st, unsigned int ref)
{
    signed char needle[] = {
        0, 1, 1, 0, 0, 1, 0, -1, -1, 1, -1, -1, -1, -1, 0, -1, -1, -1, -1, -1, -1, 1, 1, -1, -1, -1, -1, -1, -1, -1, -1, -1
    };
    unsigned char data[BLKSZ];
    int bc;

    for (int n = 0; n < BLKSZ; n++)
    {
        data[n] = cimagf(st->buffer[ref][n]) <= 0 ? 0 : 1;
        if ((needle[n] >= 0) && (data[n] != needle[n])) return -1;
    }

    // parity checks
    if (data[7] ^ data[8]) return -1;
    if (data[10] ^ data[11] ^ data[12] ^ data[13]) return -1;
    if (data[15] ^ data[16] ^ data[17] ^ data[18] ^ data[19] ^ data[20]) return -1;
    if (data[23] ^ data[24] ^ data[25] ^ data[26] ^ data[27] ^ data[28] ^ data[29] ^ data[30] ^ data[31]) return -1;

    bc = (data[17] << 2) | (data[18] << 1) | data[19];
    if (bc == 0)
    {
        st->psmi = (data[26] << 4) | (data[27] << 3) | (data[28] << 2) | (data[29] << 1) | data[30];
        st->pli = data[7];
        st->hppi = data[11];
        st->aabi = data[12];
        st->rdbi = data[15];
    }
    return bc;
}

static int find_ref_am(sync_t *st, unsigned int ref)
{
    signed char needle[] = {
        0, 1, 1, 0, 0, 1, 0, -1, -1, 1, -1, -1, -1, -1, 0, -1, -1, -1, -1, -1, -1, 1, 1
    };
    unsigned char data[BLKSZ];

    for (int n = 0; n < BLKSZ; n++)
        data[n] = cimagf(st->buffer[ref][n]) <= 0 ? 0 : 1;

    return fuzzy_match(needle, sizeof(needle), data, BLKSZ);
}

static float calc_smag(sync_t *st, unsigned int ref)
{
    float sum = 0;
    // phase was already corrected, so imaginary component is zero
    for (int n = 0; n < BLKSZ; n++)
        sum += fabsf(crealf(st->buffer[ref][n]));
    return sum / BLKSZ;
}

static void adjust_data(sync_t *st, unsigned int lower, unsigned int upper)
{
    float smag0, smag19;
    smag0 = calc_smag(st, lower);
    smag19 = calc_smag(st, upper);

    for (int n = 0; n < BLKSZ; n++)
    {
        float complex upper_phase = cexpf(st->phases[upper][n] * I);
        float complex lower_phase = cexpf(st->phases[lower][n] * I);

        for (int k = 1; k < PARTITION_WIDTH_FM; k++)
        {
            // average phase difference
            float complex C = CMPLXF(PARTITION_WIDTH_FM, PARTITION_WIDTH_FM) / (k * smag19 * upper_phase + (PARTITION_WIDTH_FM - k) * smag0 * lower_phase);
            // adjust sample
            st->buffer[lower + k][n] *= C;
        }
    }
}

static float phase_diff(float a, float b)
{
    float diff = a - b;
    while (diff > (float)M_PI_2) diff -= FLOAT_PI;
    while (diff < (float)-M_PI_2) diff += FLOAT_PI;
    return diff;
}

// Median power of the symbols within 3 of n (not counting n), used to spot
// impulse-noise symbols.
static float neighbor_median(const float *pwr, int lo, int hi, int n)
{
    float v[6];
    int cnt = 0;

    for (int u = n - 3; u <= n + 3; u++)
    {
        if (u == n || u < lo || u > hi)
            continue;

        int j = cnt++;
        while (j > 0 && v[j - 1] > pwr[u])
        {
            v[j] = v[j - 1];
            j--;
        }
        v[j] = pwr[u];
    }
    return (cnt > 0) ? v[cnt / 2] : 0;
}

// Soft-decision decoding of an even-parity group (llr > 0 favors 0): take the
// hard decisions and, if the parity fails, flip the least reliable bit.
static void decode_even_parity(const float *llr, unsigned char *bits, int len)
{
    unsigned char parity = 0;
    int weakest = 0;

    for (int i = 0; i < len; i++)
    {
        bits[i] = (llr[i] < 0);
        parity ^= bits[i];
        if (fabsf(llr[i]) < fabsf(llr[weakest]))
            weakest = i;
    }
    if (parity)
        bits[weakest] ^= 1;
}

// Decode the differentially encoded control word of the FM reference
// subcarriers (Table 11-1 in 1011s.pdf), soft-combining all references on both
// sidebands. Each sideband is weighted by how well it matches the fixed sync
// pattern, so one jammed sideband cannot corrupt the result.
static void decode_control_fm(const sync_t *st, ctrl_decode_t *out)
{
    int fine = (st->input->sync_state == SYNC_STATE_FINE);
    int num_per_band = (fine ? partitions_for_psmi(st->psmi) : PM_PARTITIONS) + 1;
    int use_prev = !fine && st->coarse_has_prev;
    float complex z_sync[2] = { 0, 0 }, z_rsid[2] = { 0, 0 };
    float e_sync[2] = { 0, 0 }, e_rsid[2] = { 0, 0 };
    float ref_w[MAX_REFS];
    float pwr[BLKSZ];
    uint8_t sym_ok[BLKSZ];

    // Ignore impulse-noise symbols (over 8x the median power of their neighbors).
    for (int n = 0; n < BLKSZ; n++)
    {
        pwr[n] = 0;
        for (int side = 0; side < 2; side++)
            for (int i = 0; i < num_per_band; i++)
                pwr[n] += normf(st->buffer[ref_bin_fm(side, i)][n]);
    }
    for (int n = 0; n < BLKSZ; n++)
    {
        float med = neighbor_median(pwr, 0, BLKSZ - 1, n);
        sym_ok[n] = !(med > 0 && pwr[n] > 8.0f * med);
    }

    // Match the fixed sync transitions and the RSID bits of every reference.
    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < num_per_band; i++)
        {
            int bin = ref_bin_fm(side, i);
            float ref_pwr = 0;
            for (int n = 0; n < BLKSZ; n++)
                ref_pwr += normf(st->buffer[bin][n]);
            float w = (ref_pwr > 0) ? BLKSZ / ref_pwr : 0;
            ref_w[ref_idx(side, i)] = w;

            // The transition at position 0 spans the boundary with the previous block.
            for (int m = use_prev ? 0 : 1; m < NUM_SYNC_DIFF; m++)
            {
                int n = sync_diff_pos[m];
                if (!sym_ok[n] || (n > 0 && !sym_ok[n - 1]))
                    continue;
                float complex prev = (n > 0) ? st->buffer[bin][n - 1]
                    : st->prev_buffer[bin][BLKSZ - 1] * bin_shift_phasor(-st->sample_adj, bin);
                float complex dp = st->buffer[bin][n] * conjf(prev) * w;
                z_sync[side] += dp * sync_diff_sgn[m];
                e_sync[side] += cabsf(dp);
            }

            // RSID bits (positions 10 and 11) count toward both scores.
            for (int n = 10; n <= 11; n++)
            {
                if (!sym_ok[n] || !sym_ok[n - 1])
                    continue;
                float complex dp = st->buffer[bin][n] * conjf(st->buffer[bin][n - 1]) * w;
                if ((ref_rsid(i) >> (11 - n)) & 1)
                    dp = -dp;
                z_rsid[side] += dp;
                e_rsid[side] += cabsf(dp);
                z_sync[side] += dp;
                e_sync[side] += cabsf(dp);
            }
        }
    }

    float coh[2], wt[2], rsid[2];
    float complex unit[2], rot[2];
    for (int side = 0; side < 2; side++)
    {
        unit[side] = (e_sync[side] > 0) ? z_sync[side] / e_sync[side] : 0;
        coh[side] = cabsf(unit[side]);
        rot[side] = (coh[side] > 0) ? conjf(unit[side]) / coh[side] : 1;
        wt[side] = (e_sync[side] > 0) ? coh[side] * coh[side] / e_sync[side] : 0;
        rsid[side] = (e_rsid[side] > 0) ? crealf(z_rsid[side] * rot[side]) / e_rsid[side] : 0;
    }

    float coh2_sum = coh[0] * coh[0] + coh[1] * coh[1];
    out->sync_coh = fmaxf(0.5f * cabsf(unit[0] + unit[1]), ONE_SIDEBAND * fmaxf(coh[0], coh[1]));
    out->rsid_coh = (coh2_sum > 0) ? (coh[0] * coh[0] * rsid[0] + coh[1] * coh[1] * rsid[1]) / coh2_sum : 0;

    // The control bits are the transitions that are neither sync nor RSID bits.
    uint32_t skip = (1u << 10) | (1u << 11);
    for (int m = 0; m < NUM_SYNC_DIFF; m++)
        skip |= 1u << sync_diff_pos[m];

    float llr[BLKSZ] = { 0 };
    float llr12 = 0;
    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < num_per_band; i++)
        {
            int bin = ref_bin_fm(side, i);
            unsigned int rsid_parity = ((ref_rsid(i) >> 1) ^ ref_rsid(i)) & 1;
            float w = wt[side] * ref_w[ref_idx(side, i)];

            for (int n = 7; n < BLKSZ; n++)
            {
                if (((skip >> n) & 1) || !sym_ok[n] || !sym_ok[n - 1])
                    continue;
                float v = crealf(st->buffer[bin][n] * conjf(st->buffer[bin][n - 1]) * rot[side]) * w;
                if (n == 12)
                    llr12 += v;
                else if (n == 13) // parity over 10..12: remove the known RSID part
                    llr12 += rsid_parity ? -v : v;
                else
                    llr[n] += v;
            }
        }
    }

    // Parity groups of Table 11-1: {7,8}, {10..13}, {15..20}, {23..31}
    unsigned char b[9] = { 0 };
    out->ctrl[0] = (llr[7] + llr[8] < 0);
    out->ctrl[1] = (llr12 < 0);

    decode_even_parity(&llr[15], b, 6);
    out->ctrl[2] = b[0];
    out->bc = (b[1] << 3) | (b[2] << 2) | (b[3] << 1) | b[4];

    decode_even_parity(&llr[23], b, 9);
    out->ctrl[3] = b[0];
    out->ctrl[4] = b[1];
    out->psmi = (b[2] << 5) | (b[3] << 4) | (b[4] << 3) | (b[5] << 2) | (b[6] << 1) | b[7];
}

// Differential products over the previous and current blocks (64 symbols) for
// every bin in one sideband's search range. Each bin is normalized so that a
// loud host skirt or adjacent carrier cannot outweigh the reference tones.
static void compute_diff_products_fm(sync_t *st, int bin_lo)
{
    for (int k = 0; k < COARSE_SB_BINS; k++)
    {
        int bin = bin_lo + k;
        float complex x[2 * BLKSZ];
        float mag_sum = 0;

        for (int n = 0; n < BLKSZ; n++)
        {
            x[n] = st->prev_buffer[bin][n];
            x[BLKSZ + n] = st->buffer[bin][n];
        }
        for (int n = 1; n < 2 * BLKSZ; n++)
        {
            // undo the timing adjustment made between the two blocks
            float complex prev = (n == BLKSZ) ? x[n - 1] * bin_shift_phasor(-st->sample_adj, bin) : x[n - 1];
            st->cfo_search.diff[k][n] = x[n] * conjf(prev);
            st->cfo_search.mag[k][n] = cabsf(st->cfo_search.diff[k][n]);
            mag_sum += st->cfo_search.mag[k][n];
        }

        float scale = (mag_sum > 0) ? (2 * BLKSZ - 1) / mag_sum : 0;
        for (int n = 1; n < 2 * BLKSZ; n++)
        {
            st->cfo_search.diff[k][n] *= scale;
            st->cfo_search.mag[k][n] *= scale;
        }
    }
}

// Score every (integer CFO, block offset) candidate on one sideband by how well
// the differential products of its reference subcarriers match the fixed sync
// transitions and the RSID bits.
static void score_cfo_sideband_fm(sync_t *st, int side, int bin_lo)
{
    for (int cfo = -CFO_SEARCH_HALF; cfo <= CFO_SEARCH_HALF; cfo++)
    {
        int ci = cfo + CFO_SEARCH_HALF;
        float complex sum[2 * BLKSZ] = { 0 };
        float complex r10[2 * BLKSZ] = { 0 };
        float complex r11[2 * BLKSZ] = { 0 };
        float eng[2 * BLKSZ] = { 0 };

        for (int i = 0; i <= PM_PARTITIONS; i++)
        {
            int b = cfo + ref_bin_fm(side, i) - bin_lo;
            float s10 = (ref_rsid(i) & 2) ? -1.0f : 1.0f;
            float s11 = (ref_rsid(i) & 1) ? -1.0f : 1.0f;

            for (int n = 1; n < 2 * BLKSZ; n++)
            {
                float complex d = st->cfo_search.diff[b][n];
                sum[n] += d;
                r10[n] += d * s10;
                r11[n] += d * s11;
                eng[n] += st->cfo_search.mag[b][n];
            }
        }

        float cfo_freq = 2.0f * FLOAT_PI * (float)cfo * (float)CP_FM / (float)FFT_FM;
        float complex rot = cexpf(-I * cfo_freq);

        for (int off = 1; off <= BLKSZ; off++)
        {
            float complex z_fix = 0;
            float e_fix = 0;
            for (int m = 0; m < NUM_SYNC_DIFF; m++)
            {
                int idx = off + sync_diff_pos[m];
                z_fix += sum[idx] * sync_diff_sgn[m];
                e_fix += eng[idx];
            }
            float complex z_rs = r10[off + 10] + r11[off + 11];
            float e_rs = eng[off + 10] + eng[off + 11];

            st->cfo_search.score[side][ci][off - 1] = (e_fix + e_rs > 0) ? crealf((z_fix + z_rs) * rot) / (e_fix + e_rs) : 0;
            st->cfo_search.rsid[side][ci][off - 1] = (e_rs > 0) ? crealf(z_rs * rot) / e_rs : 0;
        }
    }
}

// Joint search for the integer CFO and the block boundary over the last 64
// symbols. A good match retunes acquisition; otherwise go back to 0 Hz.
static void detect_cfo_fm(sync_t *st)
{
    if (!st->coarse_has_prev)
        return;

    compute_diff_products_fm(st, COARSE_LB_LO);
    score_cfo_sideband_fm(st, 0, COARSE_LB_LO);
    compute_diff_products_fm(st, COARSE_UB_LO);
    score_cfo_sideband_fm(st, 1, COARSE_UB_LO);

    float best_score = 0, best_rsid = 0;
    int best_cfo = 0, best_off = -1;

    for (int cfo = -CFO_SEARCH_HALF; cfo <= CFO_SEARCH_HALF; cfo++)
    {
        int ci = cfo + CFO_SEARCH_HALF;
        for (int off = 1; off <= BLKSZ; off++)
        {
            float sc[2], rs[2];
            for (int side = 0; side < 2; side++)
            {
                sc[side] = st->cfo_search.score[side][ci][off - 1];
                rs[side] = st->cfo_search.rsid[side][ci][off - 1];
            }

            float score = 0.5f * (sc[0] + sc[1]);
            float rsid = 0.5f * (rs[0] + rs[1]);
            // One clean sideband is enough when the other one is jammed.
            for (int side = 0; side < 2; side++)
            {
                if (ONE_SIDEBAND * sc[side] > score && rs[side] > RSID_MIN_COH)
                {
                    score = ONE_SIDEBAND * sc[side];
                    rsid = rs[side];
                }
            }

            if (score > best_score && rsid > RSID_MIN_COH)
            {
                best_score = score;
                best_rsid = rsid;
                best_cfo = cfo;
                best_off = off % BLKSZ;
            }
        }
    }

    if (best_off >= 0 && best_score > COH_DETECT && best_rsid > RSID_MIN_COH)
    {
        int next_cfo = st->input->acq.cfo + best_cfo;

        if (best_cfo == 0 && best_off == 0)
            return;

        if (next_cfo > CFO_SEARCH_HALF || next_cfo < -CFO_SEARCH_HALF)
        {
            // Don't walk into the RSID alias four partitions (76 bins) away.
            acquire_cfo_adjust(&st->input->acq, -st->input->acq.cfo);
        }
        else
        {
            acquire_keep_extra(&st->input->acq, ((BLKSZ - best_off) % BLKSZ) * FFTCP_FM);
            acquire_cfo_adjust(&st->input->acq, best_cfo);
        }
    }
    else if (st->input->acq.cfo != 0)
    {
        acquire_cfo_adjust(&st->input->acq, -st->input->acq.cfo);
    }
    else
    {
        return;
    }

    // Wait for the buffers to refill at the new frequency.
    st->cfo_wait = 2;
    st->coarse_has_prev = 0;
}

// Clear the fine-sync tracking state (on entering fine sync and on reset).
static void reset_fine_sync(sync_t *st)
{
    st->last_sync_coh = 0;
    st->bad_sync_blocks = 0;
    st->bad_p1_frames = 0;
    st->bad_mer_blocks = 0;
    st->timing_check = 0;
    st->psmi_confirm_cnt = 0;
    st->psmi_candidate = -1;
}

// A collapsed MER (below about 5 dB) can mean that the symbol timing jumped,
// e.g. after dropped IQ samples: ask acquisition to check the timing on the
// first bad block and on every 8th one after it.
static void check_block_mer(sync_t *st, float signal, float error)
{
    if (error > 0.30f * signal)
    {
        if ((++st->bad_mer_blocks & 7) == 1)
            st->timing_check = 1;
    }
    else
    {
        st->bad_mer_blocks = 0;
    }
}

static void sync_process_fm(sync_t *st)
{
    int i, partitions_per_band = partitions_for_psmi(st->psmi);
    ctrl_decode_t ctrl;

    if (st->input->sync_state == SYNC_STATE_COARSE)
    {
        decode_control_fm(st, &ctrl);

        if (ctrl.sync_coh > COH_DETECT && ctrl.rsid_coh > RSID_MIN_COH)
        {
            // Enter fine sync after two consecutive blocks with consistent block counts.
            if (st->coarse_prev_bc >= 0 &&
                ctrl.bc == (unsigned int)((st->coarse_prev_bc + 1) % 16) &&
                ctrl.psmi == st->coarse_prev_psmi)
            {
                st->bc = ctrl.bc;
                st->psmi = ctrl.psmi;
                partitions_per_band = partitions_for_psmi(st->psmi);
                reset_fine_sync(st);
                st->last_sync_coh = ctrl.sync_coh;

                input_set_sync_state(st->input, SYNC_STATE_FINE);
                decode_reset(&st->input->decode);
                frame_reset(&st->input->frame);
            }
            else
            {
                st->coarse_prev_bc = (int)ctrl.bc;
                st->coarse_prev_psmi = ctrl.psmi;
            }
        }
        else
        {
            st->coarse_prev_bc = -1;
            st->coarse_prev_psmi = -1;
            if (st->cfo_wait == 0)
                detect_cfo_fm(st);
            else
                st->cfo_wait--;
        }

        if (st->input->sync_state == SYNC_STATE_COARSE)
        {
            if (st->cfo_wait == 0 || st->coarse_prev_bc >= 0)
            {
                for (int bin = COARSE_LB_LO; bin <= COARSE_LB_HI; bin++)
                    memcpy(st->prev_buffer[bin], st->buffer[bin], sizeof(float complex) * BLKSZ);
                for (int bin = COARSE_UB_LO; bin <= COARSE_UB_HI; bin++)
                    memcpy(st->prev_buffer[bin], st->buffer[bin], sizeof(float complex) * BLKSZ);
                st->coarse_has_prev = 1;
            }
            return;
        }
    }
    else if (st->input->sync_state == SYNC_STATE_FINE)
    {
        decode_control_fm(st, &ctrl);
        st->last_sync_coh = ctrl.sync_coh;
        int wrong_bc = (ctrl.sync_coh > COH_WRONG_BC && ctrl.bc != st->bc);

        if (ctrl.sync_coh > COH_GOOD && ctrl.bc == st->bc)
        {
            st->bad_sync_blocks = 0;

            // Accept a new PSMI only after 3 consistent blocks.
            if (ctrl.sync_coh > COH_CTRL)
            {
                if (ctrl.psmi == st->psmi)
                {
                    st->psmi_confirm_cnt = 0;
                }
                else if (ctrl.psmi != st->psmi_candidate)
                {
                    st->psmi_candidate = ctrl.psmi;
                    st->psmi_confirm_cnt = 1;
                }
                else if (++st->psmi_confirm_cnt >= 3)
                {
                    st->psmi = ctrl.psmi;
                    partitions_per_band = partitions_for_psmi(st->psmi);
                    st->psmi_confirm_cnt = 0;
                }
            }
        }
        else if (ctrl.sync_coh < COH_LOST || wrong_bc)
        {
            // A clear pattern with the wrong block count is worse than a weak one.
            st->bad_sync_blocks += wrong_bc ? 4 : 1;
            if (st->bad_sync_blocks >= MAX_BAD_SYNC_BLOCKS)
            {
                input_set_sync_state(st->input, SYNC_STATE_NONE);
                return;
            }
        }
    }

    // if we are still synchronized
    if (st->input->sync_state == SYNC_STATE_FINE)
    {
        for (i = 0; i < partitions_per_band * PARTITION_WIDTH_FM + 1; i += PARTITION_WIDTH_FM)
        {
            adjust_ref(st, LB_START + i, 0);
            adjust_ref(st, UB_END - i, 0);
        }

        float samperr = 0, angle = 0;
        float sum_xy = 0, sum_x2 = 0;
        for (i = 0; i < partitions_per_band * PARTITION_WIDTH_FM; i += PARTITION_WIDTH_FM)
        {
            adjust_data(st, LB_START + i, LB_START + i + PARTITION_WIDTH_FM);
            adjust_data(st, UB_END - i - PARTITION_WIDTH_FM, UB_END - i);

            samperr += phase_diff(st->phases[LB_START + i][0], st->phases[LB_START + i + PARTITION_WIDTH_FM][0]);
            samperr += phase_diff(st->phases[UB_END - i - PARTITION_WIDTH_FM][0], st->phases[UB_END - i][0]);
        }
        samperr = samperr / (partitions_per_band * 2) * FFT_FM / PARTITION_WIDTH_FM / (2 * FLOAT_PI);

        for (i = 0; i < partitions_per_band * PARTITION_WIDTH_FM + 1; i += PARTITION_WIDTH_FM)
        {
            float x, y;

            x = LB_START + i - (FFT_FM / 2);
            y = st->costas_freq[LB_START + i];
            angle += y;
            sum_xy += x * y;
            sum_x2 += x * x;

            x = UB_END - i - (FFT_FM / 2);
            y = st->costas_freq[UB_END - i];
            angle += y;
            sum_xy += x * y;
            sum_x2 += x * x;
        }
        samperr -= (sum_xy / sum_x2) * FFT_FM / (2 * FLOAT_PI) * ACQUIRE_SYMBOLS;
        st->samperr = roundf(samperr);

        angle /= (partitions_per_band + 1) * 2;
        st->angle = angle;
        for (i = 0; i < partitions_per_band * PARTITION_WIDTH_FM + 1; i += PARTITION_WIDTH_FM)
        {
            st->costas_freq[LB_START + i] -= angle;
            st->costas_freq[UB_END - i] -= angle;
        }

        // Calculate modulation error
        float error_lb = 0, error_ub = 0;
        for (int n = 0; n < BLKSZ; n++)
        {
            float complex c, ideal;
            for (i = 0; i < partitions_per_band * PARTITION_WIDTH_FM; i += PARTITION_WIDTH_FM)
            {
                unsigned int j;
                for (j = 1; j < PARTITION_WIDTH_FM; j++)
                {
                    c = st->buffer[LB_START + i + j][n];
                    ideal = CMPLXF(crealf(c) >= 0 ? 1 : -1, cimagf(c) >= 0 ? 1 : -1);
                    error_lb += normf(ideal - c);

                    c = st->buffer[UB_END - i - PARTITION_WIDTH_FM + j][n];
                    ideal = CMPLXF(crealf(c) >= 0 ? 1 : -1, cimagf(c) >= 0 ? 1 : -1);
                    error_ub += normf(ideal - c);
                }
            }
        }

        check_block_mer(st, 4.0f * BLKSZ * partitions_per_band * PARTITION_DATA_CARRIERS, error_lb + error_ub);

        st->error_lb += error_lb;
        st->error_ub += error_ub;

        // Display average MER for each sideband
        if (++st->mer_cnt == 16)
        {
            float signal = 2 * BLKSZ * (partitions_per_band * PARTITION_DATA_CARRIERS) * st->mer_cnt;
            float mer_db_lb = 10 * log10f(signal / st->error_lb);
            float mer_db_ub = 10 * log10f(signal / st->error_ub);

            nrsc5_report_mer(st->input->radio, mer_db_lb, mer_db_ub);

            st->mer_cnt = 0;
            st->error_lb = 0;
            st->error_ub = 0;
        }

        // Soft demod based on MER for each sideband
        const float mer_lb = 2.0f * BLKSZ * (float)(partitions_per_band * PARTITION_DATA_CARRIERS) / error_lb;
        const float mer_ub = 2.0f * BLKSZ * (float)(partitions_per_band * PARTITION_DATA_CARRIERS) / error_ub;
        const float mult_lb = fmaxf(fminf(mer_lb * 10, 127), 1);
        const float mult_ub = fmaxf(fminf(mer_ub * 10, 127), 1);

        int8_t buffer_pm[PM_BLOCK_SIZE];
        int8_t buffer_px1[P3_FRAME_LEN_MP3_MP11];
        int8_t buffer_px2[P3_FRAME_LEN_MP3_MP11];
        int out_pm = 0, out_px1 = 0, out_px2 = 0;

        for (int n = 0; n < BLKSZ; n++)
        {
            float complex c;
            for (i = LB_START; i < LB_START + (PM_PARTITIONS * PARTITION_WIDTH_FM); i += PARTITION_WIDTH_FM)
            {
                unsigned int j;
                for (j = 1; j < PARTITION_WIDTH_FM; j++)
                {
                    c = st->buffer[i + j][n];
                    buffer_pm[out_pm++] = demod(crealf(c), mult_lb);
                    buffer_pm[out_pm++] = demod(cimagf(c), mult_lb);
                }
            }
            for (i = UB_END - (PM_PARTITIONS * PARTITION_WIDTH_FM); i < UB_END; i += PARTITION_WIDTH_FM)
            {
                unsigned int j;
                for (j = 1; j < PARTITION_WIDTH_FM; j++)
                {
                    c = st->buffer[i + j][n];
                    buffer_pm[out_pm++] = demod(crealf(c), mult_ub);
                    buffer_pm[out_pm++] = demod(cimagf(c), mult_ub);
                }
            }
            if (compatibility_mode[st->psmi] == 2) {
                unsigned int j;
                for (j = 1; j < PARTITION_WIDTH_FM; j++)
                {
                    c = st->buffer[LB_START + (PM_PARTITIONS * PARTITION_WIDTH_FM) + j][n];
                    buffer_px1[out_px1++] = demod(crealf(c), mult_lb);
                    buffer_px1[out_px1++] = demod(cimagf(c), mult_lb);
                }
                for (j = 1; j < PARTITION_WIDTH_FM; j++)
                {
                    c = st->buffer[UB_END - (PM_PARTITIONS + 1) * PARTITION_WIDTH_FM + j][n];
                    buffer_px1[out_px1++] = demod(crealf(c), mult_ub);
                    buffer_px1[out_px1++] = demod(cimagf(c), mult_ub);
                }
            }
            if ((compatibility_mode[st->psmi] == 3) || (compatibility_mode[st->psmi] == 11)) {
                for (i = LB_START + (PM_PARTITIONS * PARTITION_WIDTH_FM); i < LB_START + (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM; i += PARTITION_WIDTH_FM)
                {
                    unsigned int j;
                    for (j = 1; j < PARTITION_WIDTH_FM; j++)
                    {
                        c = st->buffer[i + j][n];
                        buffer_px1[out_px1++] = demod(crealf(c), mult_lb);
                        buffer_px1[out_px1++] = demod(cimagf(c), mult_lb);
                    }
                }
                for (i = UB_END - (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM; i < UB_END - (PM_PARTITIONS * PARTITION_WIDTH_FM); i += PARTITION_WIDTH_FM)
                {
                    unsigned int j;
                    for (j = 1; j < PARTITION_WIDTH_FM; j++)
                    {
                        c = st->buffer[i + j][n];
                        buffer_px1[out_px1++] = demod(crealf(c), mult_ub);
                        buffer_px1[out_px1++] = demod(cimagf(c), mult_ub);
                    }
                }
            }
            if (compatibility_mode[st->psmi] == 11) {
                for (i = LB_START + (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM; i < LB_START + (PM_PARTITIONS + 4) * PARTITION_WIDTH_FM; i += PARTITION_WIDTH_FM)
                {
                    unsigned int j;
                    for (j = 1; j < PARTITION_WIDTH_FM; j++)
                    {
                        c = st->buffer[i + j][n];
                        buffer_px2[out_px2++] = demod(crealf(c), mult_lb);
                        buffer_px2[out_px2++] = demod(cimagf(c), mult_lb);
                    }
                }
                for (i = UB_END - (PM_PARTITIONS + 4) * PARTITION_WIDTH_FM; i < UB_END - (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM; i += PARTITION_WIDTH_FM)
                {
                    unsigned int j;
                    for (j = 1; j < PARTITION_WIDTH_FM; j++)
                    {
                        c = st->buffer[i + j][n];
                        buffer_px2[out_px2++] = demod(crealf(c), mult_lb);
                        buffer_px2[out_px2++] = demod(cimagf(c), mult_lb);
                    }
                }
            }
        }

        decode_push_pm(&st->input->decode, buffer_pm, st->bc);
        if (out_px1 > 0)
        {
            decode_push_px1(&st->input->decode, buffer_px1, out_px1, st->bc);
        }
        if (out_px2 > 0)
        {
            decode_push_px2(&st->input->decode, buffer_px2, out_px2, st->bc);
        }

        st->bc = (st->bc + 1) % 16;
    }
}

void sync_process_am(sync_t *st)
{
    int offset;

    for (int i = REF_INDEX_AM; i <= MAX_INDEX_AM; i++)
    {
        for (int n = 0; n < BLKSZ; n++)
        {
            st->buffer[CENTER_AM - i][n] = -conjf(st->buffer[CENTER_AM - i][n]);
        }
    }

    if (st->psmi != SERVICE_MODE_MA3)
    {
        for (int i = REF_INDEX_AM; i <= PIDS_OUTER_INDEX_AM; i++)
        {
            for (int n = 0; n < BLKSZ; n++)
            {
                st->buffer[CENTER_AM + i][n] += st->buffer[CENTER_AM - i][n];
            }
        }
    }

    if (st->input->sync_state == SYNC_STATE_COARSE && st->cfo_wait == 0)
    {
        offset = find_ref_am(st, CENTER_AM + REF_INDEX_AM);
        if (offset > 0)
        {
            acquire_keep_extra(&st->input->acq, ((BLKSZ - offset) % BLKSZ) * FFTCP_AM);
            st->cfo_wait = 8;
        }
    }
    else
    {
        st->cfo_wait--;
    }

    if (st->input->sync_state == SYNC_STATE_COARSE)
    {
        int bc = find_block_am(st, CENTER_AM + REF_INDEX_AM);

        if (bc == -1)
            st->offset_history = 0;
        else
            st->offset_history = (st->offset_history << 4) | bc;

        if ((st->offset_history & 0xffff) == 0x5670)
        {
            st->bc = 0;
            input_set_sync_state(st->input, SYNC_STATE_FINE);
            decode_reset(&st->input->decode);
            frame_reset(&st->input->frame);
            st->offset_history = 0;
        }
    }

    if (st->input->sync_state == SYNC_STATE_FINE)
    {
        const int pids1_index = (st->psmi != SERVICE_MODE_MA3) ? PIDS_INNER_INDEX_AM : -PIDS_INNER_INDEX_AM;
        const int pids2_index = (st->psmi != SERVICE_MODE_MA3) ? PIDS_OUTER_INDEX_AM : PIDS_INNER_INDEX_AM;

        const float complex pids1_mult = 2 * CMPLXF(1.5, -0.5) / (st->buffer[CENTER_AM + pids1_index][8] + st->buffer[CENTER_AM + pids1_index][24]);
        const float complex pids2_mult = 2 * CMPLXF(1.5, -0.5) / (st->buffer[CENTER_AM + pids2_index][8] + st->buffer[CENTER_AM + pids2_index][24]);
        uint8_t pids[2 * BLKSZ];
        int pids_out = 0;

        for (int n = 0; n < BLKSZ; n++)
        {
            st->buffer[CENTER_AM + pids1_index][n] *= pids1_mult;
            pids[pids_out++] = qam16(st->buffer[CENTER_AM + pids1_index][n]);

            st->buffer[CENTER_AM + pids2_index][n] *= pids2_mult;
            pids[pids_out++] = qam16(st->buffer[CENTER_AM + pids2_index][n]);
        }

        decode_process_pids_am(&st->input->decode, pids);

        float complex pl_mult[PARTITION_WIDTH_AM];
        float complex pu_mult[PARTITION_WIDTH_AM];
        float complex s_mult[PARTITION_WIDTH_AM];
        float complex t_mult[PARTITION_WIDTH_AM];

        const int primary_index = (st->psmi != SERVICE_MODE_MA3) ? OUTER_PARTITION_START_AM : INNER_PARTITION_START_AM;
        const int secondary_index = MIDDLE_PARTITION_START_AM;
        const int tertiary_index = (st->psmi != SERVICE_MODE_MA3) ? INNER_PARTITION_START_AM : MIDDLE_PARTITION_START_AM;

        float samperr = 0;
        for (int col = 0; col < PARTITION_WIDTH_AM; col++)
        {
            int train1 = (5 + 11*col) % 32;
            int train2 = (21 + 11*col) % 32;

            pl_mult[col] = 2 * CMPLXF(2.5, -2.5) / (st->buffer[CENTER_AM - primary_index - col][train1] + st->buffer[CENTER_AM - primary_index - col][train2]);
            pu_mult[col] = 2 * CMPLXF(2.5, -2.5) / (st->buffer[CENTER_AM + primary_index + col][train1] + st->buffer[CENTER_AM + primary_index + col][train2]);
            if (st->psmi != SERVICE_MODE_MA3)
            {
                s_mult[col] = 2 * CMPLXF(1.5, -0.5) / (st->buffer[CENTER_AM + secondary_index + col][train1] + st->buffer[CENTER_AM + secondary_index + col][train2]);
                t_mult[col] = 2 * CMPLXF(-0.5, 0.5) / (st->buffer[CENTER_AM + tertiary_index + col][train1] + st->buffer[CENTER_AM + tertiary_index + col][train2]);
            }
            else
            {
                s_mult[col] = 2 * CMPLXF(2.5, -2.5) / (st->buffer[CENTER_AM + secondary_index + col][train1] + st->buffer[CENTER_AM + secondary_index + col][train2]);
                t_mult[col] = 2 * CMPLXF(2.5, -2.5) / (st->buffer[CENTER_AM - tertiary_index - col][train1] + st->buffer[CENTER_AM - tertiary_index - col][train2]);
            }

            if (col > 0)
            {
                samperr += phase_diff(cargf(pl_mult[col]), cargf(pl_mult[col-1]));
                samperr += phase_diff(cargf(pu_mult[col]), cargf(pu_mult[col-1]));
            }
        }
        samperr = samperr / (2 * (PARTITION_WIDTH_AM-1)) * FFT_AM / (2 * FLOAT_PI);
        st->samperr = roundf(samperr);

        uint8_t pl[BLKSZ * PARTITION_WIDTH_AM];
        uint8_t pu[BLKSZ * PARTITION_WIDTH_AM];
        uint8_t s[BLKSZ * PARTITION_WIDTH_AM];
        uint8_t t[BLKSZ * PARTITION_WIDTH_AM];

        for (int n = 0; n < BLKSZ; n++)
        {
            for (int col = 0; col < PARTITION_WIDTH_AM; col++)
            {
                st->buffer[CENTER_AM - primary_index - col][n] *= pl_mult[col];
                st->buffer[CENTER_AM + primary_index + col][n] *= pu_mult[col];
                st->buffer[CENTER_AM + secondary_index + col][n] *= s_mult[col];
                if (st->psmi != SERVICE_MODE_MA3)
                    st->buffer[CENTER_AM + tertiary_index + col][n] *= t_mult[col];
                else
                    st->buffer[CENTER_AM - tertiary_index - col][n] *= t_mult[col];

                if (st->psmi != SERVICE_MODE_MA3)
                {
                    pl[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM - primary_index - col][n]);
                    pu[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM + primary_index + col][n]);
                    s[n * PARTITION_WIDTH_AM + col] = qam16(st->buffer[CENTER_AM + secondary_index + col][n]);
                    t[n * PARTITION_WIDTH_AM + col] = qpsk(st->buffer[CENTER_AM + tertiary_index + col][n]);
                }
                else
                {
                    pl[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM - primary_index - col][n]);
                    pu[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM + primary_index + col][n]);
                    s[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM + secondary_index + col][n]);
                    t[n * PARTITION_WIDTH_AM + col] = qam64(st->buffer[CENTER_AM - tertiary_index - col][n]);
                }
            }
        }

        decode_push_pl_pu_s_t(
            &st->input->decode,
            pl, pu, s, t, st->bc
        );

        st->bc = (st->bc + 1) % 8;
    }
}

void sync_adjust(sync_t *st, int sample_adj)
{
    int i;

    st->sample_adj = sample_adj;
    for (i = 0; i < MAX_PARTITIONS * PARTITION_WIDTH_FM + 1; i++)
    {
        st->costas_phase[LB_START + i] -= sample_adj * (LB_START + i - (FFT_FM / 2)) * (2 * FLOAT_PI / FFT_FM);
        st->costas_phase[UB_END - i] -= sample_adj * (UB_END - i - (FFT_FM / 2)) * (2 * FLOAT_PI / FFT_FM);
    }
}

void sync_push(sync_t *st, float complex *fftout)
{
    unsigned int i;

    if (st->input->radio->mode == NRSC5_MODE_FM)
    {
        if (st->input->sync_state == SYNC_STATE_FINE)
        {
            for (i = 0; i < MAX_PARTITIONS * PARTITION_WIDTH_FM + 1; i++)
            {
                st->buffer[LB_START + i][st->idx] = fftout[LB_START + i];
                st->buffer[UB_END - i][st->idx] = fftout[UB_END - i];
            }
        }
        else
        {
            // Cover both the +/- CFO_SEARCH_HALF margin and full extended partitions.
            for (i = COARSE_LB_LO; i <= LB_START + MAX_PARTITIONS * PARTITION_WIDTH_FM; i++)
                st->buffer[i][st->idx] = fftout[i];
            for (i = UB_END - MAX_PARTITIONS * PARTITION_WIDTH_FM; i <= COARSE_UB_HI; i++)
                st->buffer[i][st->idx] = fftout[i];
        }
    }
    else
    {
        for (i = CENTER_AM - MAX_INDEX_AM; i <= CENTER_AM + MAX_INDEX_AM; i++)
        {
            st->buffer[i][st->idx] = fftout[i];
        }
    }

    if (++st->idx == BLKSZ)
    {
        st->idx = 0;

        if (st->input->radio->mode == NRSC5_MODE_FM)
            sync_process_fm(st);
        else
            sync_process_am(st);
    }
}

void sync_reset(sync_t *st)
{
    unsigned int i;
    for (i = 0; i < FFT_FM; i++)
    {
        st->costas_freq[i] = 0;
        st->costas_phase[i] = 0;
    }

    st->idx = 0;
    st->psmi = 1;
    st->pli = -1;
    st->hppi = -1;
    st->aabi = -1;
    st->rdbi = -1;
    st->cfo_wait = 0;
    st->bc = 0;
    st->offset_history = 0;
    st->samperr = 0;
    st->angle = 0;
    st->sample_adj = 0;
    st->coarse_has_prev = 0;
    st->coarse_prev_bc = -1;
    st->coarse_prev_psmi = -1;
    reset_fine_sync(st);
    st->mer_cnt = 0;
    st->error_lb = 0;
    st->error_ub = 0;
}

void sync_init(sync_t *st, input_t *input)
{
    float loop_bw = 0.05, damping = 0.70710678;
    float denom = 1 + (2 * damping * loop_bw) + (loop_bw * loop_bw);
    st->alpha = (4 * damping * loop_bw) / denom;
    st->beta = (4 * loop_bw * loop_bw) / denom;

    st->input = input;
    sync_reset(st);
}

// Frame-layer feedback on FM P1 frames. Sync is held through short data fades
// while the reference tones stay coherent: after P1_RESTART_FRAMES bad frames
// only the frame and decoder state restart, and sync is dropped after
// P1_HOLD_FRAMES (or right away if the reference lock is weak).
void sync_p1_frame_ok(sync_t *st)
{
    st->bad_p1_frames = 0;
}

void sync_p1_frame_bad(sync_t *st)
{
    int locked = (st->bad_sync_blocks < MAX_BAD_SYNC_BLOCKS && st->last_sync_coh > COH_LOCKED);
    int strong = (st->bad_sync_blocks == 0 && st->last_sync_coh > COH_STRONG);

    st->bad_p1_frames++;
    if (!locked || st->bad_p1_frames >= (strong ? P1_HOLD_FRAMES : P1_RESTART_FRAMES))
    {
        input_set_sync_state(st->input, SYNC_STATE_NONE);
    }
    else if (st->bad_p1_frames == P1_RESTART_FRAMES)
    {
        decode_reset(&st->input->decode);
        frame_reset(&st->input->frame);
    }
}
