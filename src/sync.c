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
#define SIDEBAND_OUTER_BIN (FFT_FM / 2 - LB_START)
#define REF_WIN_LEN (BLKSZ + 2 * REF_FIR_HALF)
#define NUM_SYNC_DIFF 11

// Coherence of the FM reference subcarriers (0..1, from decode_control_fm)
#define COH_LOST 0.14f     // fine sync: count the block as bad
#define COH_TRACK 0.20f    // fine sync: update frequency and timing tracking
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
    int use_prev = fine ? st->has_prev_block : st->coarse_has_prev;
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
            float noise = st->ref_noise_var[ref_idx(side, i)];
            float w;

            // Weight by the inverse noise variance once it is known, or else
            // normalize the power of each reference.
            if (fine)
            {
                w = (noise > 0) ? 1.0f / noise : 1.0f;
            }
            else
            {
                float ref_pwr = 0;
                for (int n = 0; n < BLKSZ; n++)
                    ref_pwr += normf(st->buffer[bin][n]);
                w = (ref_pwr > 0) ? BLKSZ / ref_pwr : 0;
            }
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
    memset(st->ref_noise_var, 0, sizeof(st->ref_noise_var));
    memset(st->freq_loo, 0, sizeof(st->freq_loo));
    st->has_prev_block = 0;
    st->has_prev_tail = 0;
    st->tau_acc = 0;
    st->tau_rate = 0;
    st->llr_snr_iir = 0;
    st->llr_frame_sum = 0;
    st->llr_frame_cnt = 0;
    st->llr_frame_have = 0;
    st->last_sync_coh = 0;
    st->bad_sync_blocks = 0;
    st->bad_p1_frames = 0;
    st->bad_mer_blocks = 0;
    st->timing_check = 0;
    st->psmi_confirm_cnt = 0;
    st->psmi_candidate = -1;
    st->ctrl_confirm_cnt = 0;
    st->wrong_bc_offset = -1;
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

// Symmetric 11-tap Gaussian kernels for smoothing the reference tones over
// time: wide, medium and narrow, picked by the measured Doppler spread.
static const float ref_fir_taps[3][2 * REF_FIR_HALF + 1] = {
    { 0.040170f, 0.062338f, 0.087740f, 0.112002f, 0.129671f, 0.136159f,
      0.129671f, 0.112002f, 0.087740f, 0.062338f, 0.040170f },
    { 0.006605f, 0.022973f, 0.060572f, 0.121069f, 0.183437f, 0.210688f,
      0.183437f, 0.121069f, 0.060572f, 0.022973f, 0.006605f },
    { 0.000310f, 0.003666f, 0.025018f, 0.098627f, 0.224617f, 0.295522f,
      0.224617f, 0.098627f, 0.025018f, 0.003666f, 0.000310f },
};

// Residual noise variance factor of each kernel: 1 - 2 * w[center] + sum(w^2)
static const float ref_fir_res_factor[3] = { 0.83133f, 0.72811f, 0.61793f };

// Modulation-stripped reference tones over a window of symbols, with the
// symbols hit by impulse noise marked.
typedef struct
{
    float complex h[MAX_REFS][REF_WIN_LEN];
    uint8_t ok[REF_WIN_LEN];
    int lo, hi;       // valid symbols
    int num_per_band; // reference tones per sideband
} ref_window_t;

// Smoothed channel estimates at the reference tones of the buffered block.
typedef struct
{
    float complex h[MAX_REFS][BLKSZ];
    uint8_t ok[BLKSZ]; // symbols not hit by impulse noise
    int num_per_band;
} ref_est_t;

// Signal, error and SNR totals of one equalized block.
typedef struct
{
    float sig[2], err[2]; // per sideband, for the MER report
    float snr_sum;        // for scaling the LLRs
    int snr_cnt;
} eq_stats_t;

// Reference tone p of a sideband with ppb partitions, counted upward in
// frequency, and the lowest bin of that sideband.
static inline int sb_ref(int side, int ppb, int p)
{
    return (side == 0) ? ref_idx(0, p) : ref_idx(1, ppb - p);
}

static inline int sb_first_bin(int side, int ppb)
{
    return (side == 0) ? LB_START : UB_END - ppb * PARTITION_WIDTH_FM;
}

static inline int8_t soft_bit(float x)
{
    return (int8_t)lroundf(clampf(x, -127.0f, 127.0f));
}

// Weight of a product of references r0 and r1: their inverse noise variance
// (uniform while the variances are still unknown).
static inline float pair_weight(const sync_t *st, int r0, int r1)
{
    float s2 = st->ref_noise_var[r0] + st->ref_noise_var[r1];
    return (s2 > 0) ? 1.0f / s2 : 1.0f;
}

// Expected BPSK symbols (+1/-1) of reference i over a block: the bits of
// Table 11-1 in 1011s.pdf, differentially encoded.
static void build_ref_bpsk(const sync_t *st, int i, signed char seq[BLKSZ])
{
    unsigned char d[BLKSZ] = { 0 };
    unsigned int rsid = ref_rsid(i);
    unsigned char prev = 0;

    for (int m = 0; m < NUM_SYNC_DIFF; m++)
        d[sync_diff_pos[m]] = (sync_diff_sgn[m] < 0);
    d[7] = st->ref_ctrl[0] & 1;
    d[10] = (rsid >> 1) & 1;
    d[11] = rsid & 1;
    d[12] = st->ref_ctrl[1] & 1;
    d[15] = st->ref_ctrl[2] & 1;
    for (int k = 0; k < 4; k++)
        d[16 + k] = (st->bc >> (3 - k)) & 1;
    d[23] = st->ref_ctrl[3] & 1;
    d[24] = st->ref_ctrl[4] & 1;
    for (int k = 0; k < 6; k++)
        d[25 + k] = (st->psmi >> (5 - k)) & 1;

    // even parity: the last bit of each group {7,8}, {10..13}, {15..20}, {23..31}
    d[8] = d[7];
    d[13] = d[10] ^ d[11] ^ d[12];
    d[20] = d[15] ^ d[16] ^ d[17] ^ d[18] ^ d[19];
    d[31] = d[23] ^ d[24] ^ d[25] ^ d[26] ^ d[27] ^ d[28] ^ d[29] ^ d[30];

    for (int n = 0; n < BLKSZ; n++)
    {
        prev ^= d[n];
        seq[n] = prev ? 1 : -1;
    }
}

// Remove the known BPSK modulation from the reference tones of the current
// block, leaving the channel response at each reference subcarrier.
static void strip_refs_fm(const sync_t *st, float complex h[MAX_REFS][BLKSZ])
{
    int num_per_band = partitions_for_psmi(st->psmi) + 1;

    memset(h, 0, sizeof(float complex) * MAX_REFS * BLKSZ);
    for (int i = 0; i < num_per_band; i++)
    {
        signed char seq[BLKSZ];
        build_ref_bpsk(st, i, seq);
        for (int side = 0; side < 2; side++)
            for (int n = 0; n < BLKSZ; n++)
                h[ref_idx(side, i)][n] = st->buffer[ref_bin_fm(side, i)][n] * seq[n];
    }
}

// Coherence between symbols t0 and t1, summed over each sideband's references
static float pair_coherence(const ref_window_t *w, int t0, int t1, float p0, float p1)
{
    float complex z[2] = { 0, 0 };

    for (int side = 0; side < 2; side++)
        for (int i = 0; i < w->num_per_band; i++)
            z[side] += w->h[ref_idx(side, i)][t0] * conjf(w->h[ref_idx(side, i)][t1]);
    return (p0 * p1 > 0) ? (cabsf(z[0]) + cabsf(z[1])) / sqrtf(p0 * p1) : 0;
}

// Mark impulse-noise symbols: power spikes (over 3x the median of their
// neighbors) that are also incoherent with both adjacent symbols. Fading peaks
// stay coherent with their neighbors and are kept.
static void mark_clean_symbols_fm(ref_window_t *w)
{
    float pwr[REF_WIN_LEN];

    for (int t = w->lo; t <= w->hi; t++)
    {
        pwr[t] = 0;
        for (int side = 0; side < 2; side++)
            for (int i = 0; i < w->num_per_band; i++)
                pwr[t] += normf(w->h[ref_idx(side, i)][t]);
    }

    for (int t = w->lo; t <= w->hi; t++)
    {
        float med = neighbor_median(pwr, w->lo, w->hi, t);

        w->ok[t] = 1;
        if (med > 0 && pwr[t] > 3.0f * med)
        {
            float c_prev = (t > w->lo) ? pair_coherence(w, t, t - 1, pwr[t], pwr[t - 1]) : 0;
            float c_next = (t < w->hi) ? pair_coherence(w, t, t + 1, pwr[t], pwr[t + 1]) : 0;
            w->ok[t] = (fmaxf(c_prev, c_next) >= 0.45f);
        }
    }
}

// Fit the per-symbol phase drift across the band as w0 + w1 * (bin - FFT_FM/2)
// from the lag-1 correlation of each sideband's references: a common drift is
// a carrier frequency error, a slope across the band a sample clock error.
// Returns 0 (with w1 = 0) unless both sidebands are coherent enough.
static int estimate_drift_fm(const sync_t *st, const ref_window_t *w, float *w0, float *w1)
{
    float complex z[2] = { 0, 0 };
    float e[2] = { 0, 0 };

    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < w->num_per_band; i++)
        {
            int r = ref_idx(side, i);
            float wt = (st->ref_noise_var[r] > 0) ? 1.0f / st->ref_noise_var[r] : 1.0f;

            for (int n = w->lo + 1; n <= w->hi; n++)
            {
                if (!w->ok[n] || !w->ok[n - 1])
                    continue;
                float complex dp = w->h[r][n] * conjf(w->h[r][n - 1]) * wt;
                z[side] += dp;
                e[side] += cabsf(dp);
            }
        }
    }

    float coh_lb = (e[0] > 0) ? cabsf(z[0]) / e[0] : 0;
    float coh_ub = (e[1] > 0) ? cabsf(z[1]) / e[1] : 0;
    if (coh_lb > 0.25f && coh_ub > 0.25f)
    {
        // distance in bins from the band center to the middle of each sideband
        float k_mid = (float)SIDEBAND_OUTER_BIN - 0.5f * (float)((w->num_per_band - 1) * PARTITION_WIDTH_FM);
        float w_lb = cargf(z[0]);
        float dw = cargf(z[1]) - w_lb;

        if (dw > FLOAT_PI)
            dw -= 2.0f * FLOAT_PI;
        else if (dw < -FLOAT_PI)
            dw += 2.0f * FLOAT_PI;
        *w0 = w_lb + 0.5f * dw;
        *w1 = dw / (2.0f * k_mid);
        return 1;
    }

    *w0 = cargf(z[0] + z[1]);
    *w1 = 0;
    return 0;
}

// Smooth the stripped reference tones of the buffered block over time with a
// Gaussian kernel matched to the Doppler spread, using the end of the block
// before it and the start of the current block, and update the noise variance
// of each reference.
static void smooth_refs_fm(sync_t *st, const float complex h_curr[MAX_REFS][BLKSZ], ref_est_t *out)
{
    ref_window_t w;
    float complex z_lag1 = 0, z_lag4 = 0;
    int cnt1 = 0, cnt4 = 0;
    float w0, w1;

    w.num_per_band = partitions_for_psmi(st->prev_psmi) + 1;
    w.lo = st->has_prev_tail ? 0 : REF_FIR_HALF;
    w.hi = REF_WIN_LEN - 1;
    memset(w.ok, 0, sizeof(w.ok));

    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < w.num_per_band; i++)
        {
            int r = ref_idx(side, i);
            // undo the timing adjustment applied after the buffered block
            float complex back = bin_shift_phasor(st->sample_adj, ref_bin_fm(side, i));

            for (int k = 0; k < REF_FIR_HALF; k++)
                w.h[r][k] = st->has_prev_tail ? st->h_raw_tail[r][k] : 0;
            for (int n = 0; n < BLKSZ; n++)
                w.h[r][REF_FIR_HALF + n] = st->h_raw_mid[r][n];
            for (int k = 0; k < REF_FIR_HALF; k++)
                w.h[r][REF_FIR_HALF + BLKSZ + k] = h_curr[r][k] * back;
        }
    }

    mark_clean_symbols_fm(&w);
    memcpy(out->ok, &w.ok[REF_FIR_HALF], BLKSZ);
    out->num_per_band = w.num_per_band;
    estimate_drift_fm(st, &w, &w0, &w1);

    // Remove the drift, then measure the Doppler spread: a strong correlation
    // at lag 4 relative to lag 1 means slow fading and allows wider smoothing.
    for (int n = w.lo + 1; n <= w.hi; n++)
        cnt1 += (w.ok[n] && w.ok[n - 1]);
    for (int n = w.lo + 4; n <= w.hi; n++)
        cnt4 += (w.ok[n] && w.ok[n - 4]);

    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < w.num_per_band; i++)
        {
            int r = ref_idx(side, i);
            float w_r = w0 + w1 * (float)(ref_bin_fm(side, i) - FFT_FM / 2);
            float wt = (st->ref_noise_var[r] > 0) ? 1.0f / st->ref_noise_var[r] : 1.0f;

            for (int n = w.lo; n <= w.hi; n++)
                w.h[r][n] *= cexpf(-I * w_r * (float)(n - REF_FIR_HALF));
            for (int n = w.lo + 1; n <= w.hi; n++)
                if (w.ok[n] && w.ok[n - 1])
                    z_lag1 += w.h[r][n] * conjf(w.h[r][n - 1]) * wt;
            for (int n = w.lo + 4; n <= w.hi; n++)
                if (w.ok[n] && w.ok[n - 4])
                    z_lag4 += w.h[r][n] * conjf(w.h[r][n - 4]) * wt;
        }
    }

    float r_dop = 1;
    if (cnt4 > 0 && cnt1 > 0 && cabsf(z_lag1) > 0)
        r_dop = (cabsf(z_lag4) / (float)cnt4) / (cabsf(z_lag1) / (float)cnt1);
    int mode = (r_dop > 0.94f) ? 0 : (r_dop >= 0.82f) ? 1 : 2;
    const float *taps = ref_fir_taps[mode];

    for (int side = 0; side < 2; side++)
    {
        for (int i = 0; i < w.num_per_band; i++)
        {
            int r = ref_idx(side, i);
            float w_r = w0 + w1 * (float)(ref_bin_fm(side, i) - FFT_FM / 2);
            float res_sum = 0, sig_sum = 0;
            int res_cnt = 0;

            for (int n = 0; n < BLKSZ; n++)
            {
                int center = REF_FIR_HALF + n;
                float complex acc = 0;
                float wsum = 0;

                for (int m = -REF_FIR_HALF; m <= REF_FIR_HALF; m++)
                {
                    int t = center + m;
                    if (t >= w.lo && t <= w.hi && w.ok[t])
                    {
                        acc += w.h[r][t] * taps[m + REF_FIR_HALF];
                        wsum += taps[m + REF_FIR_HALF];
                    }
                }
                acc = (wsum > 0) ? acc / wsum : w.h[r][center];

                out->h[r][n] = acc * cexpf(I * w_r * (float)n);
                if (w.ok[center])
                {
                    res_sum += normf(st->h_raw_mid[r][n] - out->h[r][n]);
                    res_cnt++;
                }
                sig_sum += normf(out->h[r][n]);
            }

            // Keep the variance above -40 dB of the tone power, and never zero.
            float var = (res_cnt > 0) ? res_sum / (ref_fir_res_factor[mode] * (float)res_cnt) : st->ref_noise_var[r];
            var = fmaxf(var, 1e-4f * (sig_sum / (float)BLKSZ) + 1e-12f);
            st->ref_noise_var[r] = (st->ref_noise_var[r] > 0) ? 0.65f * var + 0.35f * st->ref_noise_var[r] : var;
        }
    }
}

// Rotate a data sample by 45 degrees (with gain sqrt(2)) so that its two QPSK
// bits are the signs of the real and imaginary parts.
static inline float complex qpsk_rot(float complex y)
{
    return CMPLXF(crealf(y) - cimagf(y), crealf(y) + cimagf(y));
}

// Squared distance from a rotated data sample to the nearest constellation
// point under channel estimate h.
static inline float qpsk_decision_err2(float complex y_rot, float complex h)
{
    float complex z = y_rot * conjf(h);
    float complex ideal = CMPLXF(crealf(z) >= 0.0f ? 1.0f : -1.0f,
                                 cimagf(z) >= 0.0f ? 1.0f : -1.0f);
    return normf(y_rot - h * ideal);
}

// Effective 1/sigma^2 of a data bin: its own noise variance, raised when the
// whole partition is much noisier than usual in this symbol (a burst).
static inline float eff_inv_sigma2(float base_s2, float sym_err, float ref_s2)
{
    float rho = (sym_err / (float)PARTITION_DATA_CARRIERS) / (2.0f * ref_s2);
    return 1.0f / (base_s2 * fmaxf(1.0f, 0.70f * rho));
}

// Decision-directed noise of partition p under the channel estimate in eq.h:
// per data bin (over the symbols not hit by impulse noise) and per symbol
// (summed over the partition's data bins).
typedef struct
{
    float ref_s2;                     // mean noise variance of the bounding references
    float bin_s2[PARTITION_WIDTH_FM]; // per data bin, index 1..PARTITION_WIDTH_FM-1
    float sym_err[BLKSZ];             // per symbol
} partition_noise_t;

static void partition_noise_fm(const sync_t *st, const ref_est_t *refs, int side, int p, partition_noise_t *pn)
{
    int ppb = refs->num_per_band - 1;
    int bin0 = sb_first_bin(side, ppb);

    pn->ref_s2 = 0.5f * (st->ref_noise_var[sb_ref(side, ppb, p)] + st->ref_noise_var[sb_ref(side, ppb, p + 1)]);
    memset(pn->sym_err, 0, sizeof(pn->sym_err));

    for (int k = 1; k < PARTITION_WIDTH_FM; k++)
    {
        int idx = p * PARTITION_WIDTH_FM + k;
        float err = 0;
        int cnt = 0;

        for (int n = 0; n < BLKSZ; n++)
        {
            float e2 = qpsk_decision_err2(qpsk_rot(st->prev_buffer[bin0 + idx][n]), st->eq.h[idx][n]);
            if (refs->ok[n])
            {
                err += e2;
                cnt++;
            }
            pn->sym_err[n] += e2;
        }
        pn->bin_s2[k] = (cnt > 0) ? err / (2.0f * (float)cnt) : pn->ref_s2;
    }
}

// Widths (in reference tone spacings) of the Gaussian kernels for smoothing
// the reference tones across frequency. Width 0 is linear interpolation
// between the two neighbouring tones.
static const float ref_freq_sigma[REF_FREQ_KERNELS] = { 0.0f, 1.0f, 2.0f, 4.0f };

// Weights w[0..num-1] that estimate the channel at position x (in tone
// spacings) from reference tones 0..num-1: a local linear fit under a Gaussian
// kernel of width sigma, with each tone also weighted by its inverse noise
// variance. Tone skip is left out (-1 for none).
static void freq_kernel_weights(float x, int num, float sigma, const float *inv_s2, int skip, float *w)
{
    memset(w, 0, sizeof(float) * (size_t)num);

    if (sigma == 0)
    {
        int lo = (int)floorf(x);
        if (lo == skip)
            lo--;
        int hi = (lo + 1 == skip) ? lo + 2 : lo + 1;
        float u = (x - (float)lo) / (float)(hi - lo);

        w[lo] = 1.0f - u;
        w[hi] = u;
        return;
    }

    float s0 = 0, s1 = 0, s2 = 0;
    for (int q = 0; q < num; q++)
    {
        float d = (float)q - x;
        if (q == skip || fabsf(d) > 3.0f * sigma)
            continue;
        w[q] = expf(-0.5f * d * d / (sigma * sigma)) * inv_s2[q];
        s0 += w[q];
        s1 += w[q] * d;
        s2 += w[q] * d * d;
    }

    float det = s0 * s2 - s1 * s1;
    for (int q = 0; q < num; q++)
        w[q] *= (s2 - ((float)q - x) * s1) / det;
}

// Pick the frequency kernel for one sideband. Wide smoothing is only right
// while the channel is flat across several tones, so each kernel is scored by
// how well it predicts every inner tone from the others (leave-one-out), with
// the scores averaged over blocks so that the choice follows the delay spread
// rather than the noise of one block.
static int choose_freq_kernel_fm(sync_t *st, int side, const float complex g[][BLKSZ], int num,
                                 const float *inv_s2, const uint8_t *ok)
{
    int best = 0;

    for (int c = 0; c < REF_FREQ_KERNELS; c++)
    {
        float err = 0;
        int cnt = 0;

        for (int p = 1; p < num - 1; p++)
        {
            float w[MAX_REFS_PER_BAND];
            freq_kernel_weights((float)p, num, ref_freq_sigma[c], inv_s2, p, w);

            for (int n = 0; n < BLKSZ; n++)
            {
                if (!ok[n])
                    continue;

                float complex pred = 0;
                for (int q = 0; q < num; q++)
                    pred += w[q] * g[q][n];
                err += normf(g[p][n] - pred) * inv_s2[p];
                cnt++;
            }
        }

        if (cnt > 0)
        {
            float *avg = &st->freq_loo[side][c];
            err /= (float)cnt;
            *avg = (*avg > 0) ? 0.8f * *avg + 0.2f * err : err;
        }
        if (st->freq_loo[side][c] < st->freq_loo[side][best])
            best = c;
    }

    return best;
}

// Channel estimate of every bin of one sideband (into eq.h): the smoothed
// reference tones, interpolated across frequency with the kernel picked by
// choose_freq_kernel_fm, after removing the overall phase slope across the
// band so that the interpolation stays accurate. The noise variance of the
// references is interpolated linearly (into eq.ref_s2).
static void interp_pilots_fm(sync_t *st, const ref_est_t *refs, int side)
{
    int ppb = refs->num_per_band - 1;
    int num_bins = ppb * PARTITION_WIDTH_FM + 1;
    float complex z_slope = 0;
    float complex g[MAX_REFS_PER_BAND][BLKSZ];
    float inv_s2[MAX_REFS_PER_BAND];

    for (int p = 0; p < ppb; p++)
    {
        int r0 = sb_ref(side, ppb, p), r1 = sb_ref(side, ppb, p + 1);
        float w = pair_weight(st, r0, r1);
        for (int n = 0; n < BLKSZ; n++)
            z_slope += refs->h[r1][n] * conjf(refs->h[r0][n]) * w;
    }

    float beta = cargf(z_slope) / (float)PARTITION_WIDTH_FM;
    float complex step = cexpf(I * beta);
    float complex rot = 1;
    for (int idx = 0; idx < num_bins; idx++)
    {
        st->eq.rot[idx] = rot;
        rot *= step;
    }

    for (int p = 0; p <= ppb; p++)
    {
        float complex derot = conjf(st->eq.rot[p * PARTITION_WIDTH_FM]);
        float s2 = st->ref_noise_var[sb_ref(side, ppb, p)];

        inv_s2[p] = (s2 > 0) ? 1.0f / s2 : 1.0f;
        for (int n = 0; n < BLKSZ; n++)
            g[p][n] = refs->h[sb_ref(side, ppb, p)][n] * derot;
    }

    float sigma = ref_freq_sigma[choose_freq_kernel_fm(st, side, g, ppb + 1, inv_s2, refs->ok)];

    for (int p = 0; p < ppb; p++)
    {
        float s2_0 = st->ref_noise_var[sb_ref(side, ppb, p)];
        float s2_1 = st->ref_noise_var[sb_ref(side, ppb, p + 1)];

        for (int k = 1; k < PARTITION_WIDTH_FM; k++)
        {
            int idx = p * PARTITION_WIDTH_FM + k;
            float u = (float)k / (float)PARTITION_WIDTH_FM;
            float w[MAX_REFS_PER_BAND];

            st->eq.ref_s2[idx] = (1.0f - u) * s2_0 + u * s2_1;
            freq_kernel_weights((float)p + u, ppb + 1, sigma, inv_s2, -1, w);

            for (int n = 0; n < BLKSZ; n++)
            {
                float complex acc = 0;
                for (int q = 0; q <= ppb; q++)
                    acc += w[q] * g[q][n];
                st->eq.h[idx][n] = acc * st->eq.rot[idx];
            }
        }
    }
}

// Weights of the 5x5 (frequency x time) decision-directed smoothing kernel
static const float dd_w[5] = { 0.4f, 0.8f, 1.0f, 0.8f, 0.4f };

// tanh(x), saturated to exactly +/-1 beyond |x| = 5 (tanh(5) = 0.9999) so the
// call is skipped for confident decisions.
static inline float tanh_sat(float x)
{
    if (x >= 5.0f)
        return 1.0f;
    if (x <= -5.0f)
        return -1.0f;
    return tanhf(x);
}

// Decision-directed residuals of every bin of one sideband (into eq.num and
// eq.den, relative to the interpolated estimate and in its derotated frame):
// each data sample is compared with its soft QPSK decision, weighted by how
// confident that decision is. Reference bins only carry their own weight.
static void dd_residuals_fm(sync_t *st, const ref_est_t *refs, int side)
{
    int ppb = refs->num_per_band - 1;
    int bin0 = sb_first_bin(side, ppb);

    for (int p = 0; p <= ppb; p++)
    {
        float ref_w = 0.5f / st->ref_noise_var[sb_ref(side, ppb, p)];
        for (int n = 0; n < BLKSZ; n++)
        {
            st->eq.num[p * PARTITION_WIDTH_FM][n] = 0;
            st->eq.den[p * PARTITION_WIDTH_FM][n] = ref_w;
        }
    }

    for (int p = 0; p < ppb; p++)
    {
        partition_noise_t pn;
        partition_noise_fm(st, refs, side, p, &pn);

        for (int k = 1; k < PARTITION_WIDTH_FM; k++)
        {
            int idx = p * PARTITION_WIDTH_FM + k;
            float base_s2 = fmaxf(st->eq.ref_s2[idx], pn.bin_s2[k]);
            float complex derot = conjf(st->eq.rot[idx]);

            for (int n = 0; n < BLKSZ; n++)
            {
                if (!refs->ok[n])
                {
                    st->eq.num[idx][n] = 0;
                    st->eq.den[idx][n] = 0;
                    continue;
                }

                float inv_s2 = eff_inv_sigma2(base_s2, pn.sym_err[n], pn.ref_s2);
                float complex h = st->eq.h[idx][n];
                float complex y = qpsk_rot(st->prev_buffer[bin0 + idx][n]);
                float complex z = y * conjf(h);
                float complex s = CMPLXF(tanh_sat(crealf(z) * inv_s2), tanh_sat(cimagf(z) * inv_s2));
                // y * conj(s) is about 2 h for a confident decision (|s|^2 = 2)
                float wt = 0.5f * normf(s) * 0.5f * inv_s2;

                st->eq.num[idx][n] = (y * conjf(s) - 2.0f * h) * derot * wt;
                st->eq.den[idx][n] = 2.0f * wt;
            }
        }
    }
}

// Smooth one row of the residual grid over time with the dd_w kernel.
static void smooth_time_row_fm(const float complex num[BLKSZ], const float den[BLKSZ],
                               float complex out_num[BLKSZ], float out_den[BLKSZ])
{
    for (int n = 0; n < BLKSZ; n++)
    {
        out_num[n] = 0;
        out_den[n] = 0;
        for (int dt = -2; dt <= 2; dt++)
        {
            if (n + dt >= 0 && n + dt < BLKSZ)
            {
                out_num[n] += dd_w[dt + 2] * num[n + dt];
                out_den[n] += dd_w[dt + 2] * den[n + dt];
            }
        }
    }
}

// Refine the channel estimate of data bin idx from the residuals around it: a
// 5x5 weighted average that leaves out the bin's own residual, shrunk toward
// the interpolated estimate (prior variance 12% of its power).
static void dd_refine_bin_fm(sync_t *st, int idx, int num_bins)
{
    int f_lo = (idx >= 2) ? -2 : -idx;
    int f_hi = (idx + 2 < num_bins) ? 2 : num_bins - 1 - idx;

    for (int n = 0; n < BLKSZ; n++)
    {
        float complex num = -st->eq.num[idx][n];
        float den = -st->eq.den[idx][n];
        float complex h = st->eq.h[idx][n];
        float prior = 0.12f * normf(h);

        for (int df = f_lo; df <= f_hi; df++)
        {
            num += dd_w[df + 2] * st->eq.tnum[idx + df][n];
            den += dd_w[df + 2] * st->eq.tden[idx + df][n];
        }

        if (prior > 0)
        {
            float inv = 1.0f / (1.0f / prior + fmaxf(den, 0.0f));
            st->eq.h[idx][n] = h + num * inv * st->eq.rot[idx];
        }
    }
}

// Equalize one sideband of the buffered block and replace its data samples in
// prev_buffer with soft bits (I and Q LLRs), weighted by the channel state of
// each bin and symbol. The pilot-interpolated channel estimate is refined with
// soft decision-directed residuals of the surrounding data bins.
static void equalize_sideband_fm(sync_t *st, const ref_est_t *refs, int side, eq_stats_t *stats)
{
    int ppb = refs->num_per_band - 1;
    int num_bins = ppb * PARTITION_WIDTH_FM + 1;
    int bin0 = sb_first_bin(side, ppb);

    interp_pilots_fm(st, refs, side);
    dd_residuals_fm(st, refs, side);
    for (int idx = 0; idx < num_bins; idx++)
        smooth_time_row_fm(st->eq.num[idx], st->eq.den[idx], st->eq.tnum[idx], st->eq.tden[idx]);

    for (int p = 0; p < ppb; p++)
    {
        partition_noise_t pn;

        for (int k = 1; k < PARTITION_WIDTH_FM; k++)
            dd_refine_bin_fm(st, p * PARTITION_WIDTH_FM + k, num_bins);
        partition_noise_fm(st, refs, side, p, &pn);

        for (int k = 1; k < PARTITION_WIDTH_FM; k++)
        {
            int idx = p * PARTITION_WIDTH_FM + k;
            float base_s2 = fmaxf(st->eq.ref_s2[idx], pn.bin_s2[k]);

            for (int n = 0; n < BLKSZ; n++)
            {
                float inv_s2 = eff_inv_sigma2(base_s2, pn.sym_err[n], pn.ref_s2);
                float complex h = st->eq.h[idx][n];
                float complex z = qpsk_rot(st->prev_buffer[bin0 + idx][n]) * conjf(h);
                float snr = normf(h) * inv_s2;
                // cap each LLR at 3x the local SNR so a bad estimate cannot dominate
                float cap = 3.0f * snr;

                st->prev_buffer[bin0 + idx][n] = CMPLXF(clampf(crealf(z) * inv_s2, -cap, cap),
                                                        clampf(cimagf(z) * inv_s2, -cap, cap));
                stats->sig[side] += 2.0f * normf(h);
                if (refs->ok[n])
                {
                    stats->snr_sum += snr;
                    stats->snr_cnt++;
                }
            }
        }
        for (int n = 0; n < BLKSZ; n++)
            stats->err[side] += pn.sym_err[n];
    }
}

// Quantize the LLRs of count partitions starting at start_bin for symbol n.
// Returns the number of soft bits written.
static int pack_partitions_fm(const sync_t *st, int n, int start_bin, int count, float scale, int8_t *out)
{
    int len = 0;

    for (int p = 0; p < count; p++)
    {
        for (int j = 1; j < PARTITION_WIDTH_FM; j++)
        {
            float complex c = st->prev_buffer[start_bin + p * PARTITION_WIDTH_FM + j][n];
            out[len++] = soft_bit(crealf(c) * scale);
            out[len++] = soft_bit(cimagf(c) * scale);
        }
    }
    return len;
}

// Equalize and demodulate the buffered block, now that the current block's
// reference tones are available to smooth its channel estimate.
static void demod_buffered_block_fm(sync_t *st, const float complex h_curr[MAX_REFS][BLKSZ])
{
    ref_est_t refs;
    eq_stats_t stats = { { 0, 0 }, { 0, 0 }, 0, 0 };

    smooth_refs_fm(st, h_curr, &refs);
    equalize_sideband_fm(st, &refs, 0, &stats);
    equalize_sideband_fm(st, &refs, 1, &stats);

    check_block_mer(st, stats.sig[0] + stats.sig[1], stats.err[0] + stats.err[1]);

    st->signal_lb += stats.sig[0];
    st->error_lb += stats.err[0];
    st->signal_ub += stats.sig[1];
    st->error_ub += stats.err[1];

    // Display average MER for each sideband
    if (++st->mer_cnt == 16)
    {
        float mer_db_lb = 10 * log10f(st->signal_lb / st->error_lb);
        float mer_db_ub = 10 * log10f(st->signal_ub / st->error_ub);

        nrsc5_report_mer(st->input->radio, mer_db_lb, mer_db_ub);

        st->mer_cnt = 0;
        st->signal_lb = 0;
        st->signal_ub = 0;
        st->error_lb = 0;
        st->error_ub = 0;
    }

    // Scale the LLRs by the mean SNR so they use the int8 range well. P1 is
    // decoded from the 16 blocks of a frame together, so the scale is held for
    // the whole frame (set from the previous frame's mean SNR): a scale that
    // changed within the frame would weight its blocks wrongly against each
    // other. The running mean stands in until a full frame has been seen.
    float snr = (stats.snr_cnt > 0) ? stats.snr_sum / (float)stats.snr_cnt : 1.0f;
    st->llr_snr_iir = (st->llr_snr_iir > 0) ? 0.93f * st->llr_snr_iir + 0.07f * snr : snr;
    if (st->prev_bc == 0)
    {
        if (st->llr_frame_cnt > 0)
        {
            st->llr_frame_snr = st->llr_frame_sum / (float)st->llr_frame_cnt;
            st->llr_frame_have = 1;
        }
        st->llr_frame_sum = 0;
        st->llr_frame_cnt = 0;
    }
    st->llr_frame_sum += snr;
    st->llr_frame_cnt++;
    float basis = st->llr_frame_have ? st->llr_frame_snr : st->llr_snr_iir;
    float scale = clampf(32.0f / fmaxf(basis, 0.25f), 0.05f, 32.0f);

    int8_t buffer_pm[PM_BLOCK_SIZE];
    int8_t buffer_px1[P3_FRAME_LEN_MP3_MP11];
    int8_t buffer_px2[P3_FRAME_LEN_MP3_MP11];
    int out_pm = 0, out_px1 = 0, out_px2 = 0;
    int cmode = compatibility_mode[st->prev_psmi];

    for (int n = 0; n < BLKSZ; n++)
    {
        out_pm += pack_partitions_fm(st, n, LB_START, PM_PARTITIONS, scale, &buffer_pm[out_pm]);
        out_pm += pack_partitions_fm(st, n, UB_END - PM_PARTITIONS * PARTITION_WIDTH_FM, PM_PARTITIONS, scale, &buffer_pm[out_pm]);

        if (cmode == 2)
        {
            out_px1 += pack_partitions_fm(st, n, LB_START + PM_PARTITIONS * PARTITION_WIDTH_FM, 1, scale, &buffer_px1[out_px1]);
            out_px1 += pack_partitions_fm(st, n, UB_END - (PM_PARTITIONS + 1) * PARTITION_WIDTH_FM, 1, scale, &buffer_px1[out_px1]);
        }
        else if (cmode == 3 || cmode == 11)
        {
            out_px1 += pack_partitions_fm(st, n, LB_START + PM_PARTITIONS * PARTITION_WIDTH_FM, 2, scale, &buffer_px1[out_px1]);
            out_px1 += pack_partitions_fm(st, n, UB_END - (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM, 2, scale, &buffer_px1[out_px1]);
        }

        if (cmode == 11)
        {
            out_px2 += pack_partitions_fm(st, n, LB_START + (PM_PARTITIONS + 2) * PARTITION_WIDTH_FM, 2, scale, &buffer_px2[out_px2]);
            out_px2 += pack_partitions_fm(st, n, UB_END - (PM_PARTITIONS + 4) * PARTITION_WIDTH_FM, 2, scale, &buffer_px2[out_px2]);
        }
    }

    decode_push_pm(&st->input->decode, buffer_pm, st->prev_bc);
    if (out_px1 > 0)
        decode_push_px1(&st->input->decode, buffer_px1, out_px1, st->prev_bc);
    if (out_px2 > 0)
        decode_push_px2(&st->input->decode, buffer_px2, out_px2, st->prev_bc);
}

// Track the carrier frequency, symbol timing and sample clock from the
// stripped reference tones of the current block. Through fades (low
// coherence) the frequency is held and the clock drift extrapolated.
static void update_tracking_fm(sync_t *st, const float complex h_curr[MAX_REFS][BLKSZ], float sync_coh)
{
    if (sync_coh > COH_TRACK)
    {
        ref_window_t w;
        float w_err, w_slope;
        float complex z_tau = 0;

        w.num_per_band = partitions_for_psmi(st->psmi) + 1;
        w.lo = 0;
        w.hi = BLKSZ - 1;
        for (int r = 0; r < MAX_REFS; r++)
            memcpy(w.h[r], h_curr[r], sizeof(float complex) * BLKSZ);
        mark_clean_symbols_fm(&w);

        if (estimate_drift_fm(st, &w, &w_err, &w_slope))
        {
            float sco_rate = -w_slope * ((float)FFT_FM / (2.0f * FLOAT_PI)) * (float)BLKSZ;
            st->tau_rate = 0.80f * st->tau_rate + 0.20f * clampf(sco_rate, -12.0f, 12.0f);
        }
        st->angle = clampf(0.50f * w_err * ((float)FFT_FM / (float)FFTCP_FM), -0.5f, 0.5f);

        // Timing error from the phase slope between adjacent reference tones
        // (each pair taken from lower to higher frequency).
        for (int p = 0; p < w.num_per_band - 1; p++)
        {
            int lb_lo = ref_idx(0, p), lb_hi = ref_idx(0, p + 1);
            int ub_lo = ref_idx(1, p + 1), ub_hi = ref_idx(1, p);
            float w_lb = pair_weight(st, lb_lo, lb_hi);
            float w_ub = pair_weight(st, ub_lo, ub_hi);

            for (int n = 0; n < BLKSZ; n++)
            {
                if (!w.ok[n])
                    continue;
                z_tau += w.h[lb_hi][n] * conjf(w.h[lb_lo][n]) * w_lb;
                z_tau += w.h[ub_hi][n] * conjf(w.h[ub_lo][n]) * w_ub;
            }
        }

        float tau_err = -cargf(z_tau) * ((float)FFT_FM / (2.0f * FLOAT_PI * (float)PARTITION_WIDTH_FM));
        tau_err = clampf(tau_err, -12.0f, 12.0f);

        st->tau_rate = clampf(st->tau_rate + 0.03f * tau_err, -12.0f, 12.0f);
        st->tau_acc += 0.35f * tau_err + st->tau_rate;
    }
    else
    {
        st->angle = 0;
        st->tau_acc += st->tau_rate;
    }

    int adj = clampi((int)lroundf(st->tau_acc), -16, 16);
    st->tau_acc -= (float)adj;
    st->samperr = adj;
}

// Keep the current block until the next one arrives (fine sync runs one block
// behind so that the reference tones can be smoothed across both sides).
static void save_block_fm(sync_t *st, const float complex h_curr[MAX_REFS][BLKSZ])
{
    int num_per_band = partitions_for_psmi(st->psmi) + 1;

    if (st->has_prev_block)
    {
        // the end of the buffered block, at the timing of the current one
        for (int side = 0; side < 2; side++)
        {
            for (int i = 0; i < num_per_band; i++)
            {
                int r = ref_idx(side, i);
                float complex fwd = bin_shift_phasor(-st->sample_adj, ref_bin_fm(side, i));
                for (int k = 0; k < REF_FIR_HALF; k++)
                    st->h_raw_tail[r][k] = st->h_raw_mid[r][BLKSZ - REF_FIR_HALF + k] * fwd;
            }
        }
        st->has_prev_tail = 1;
    }

    for (int i = 0; i < MAX_PARTITIONS * PARTITION_WIDTH_FM + 1; i++)
    {
        memcpy(st->prev_buffer[LB_START + i], st->buffer[LB_START + i], sizeof(float complex) * BLKSZ);
        memcpy(st->prev_buffer[UB_END - i], st->buffer[UB_END - i], sizeof(float complex) * BLKSZ);
    }
    memcpy(st->h_raw_mid, h_curr, sizeof(st->h_raw_mid));
    st->prev_bc = st->bc;
    st->prev_psmi = st->psmi;
    st->has_prev_block = 1;
}

// Fine-sync processing of one block: track, demodulate the buffered block,
// then buffer this one.
static void fine_block_fm(sync_t *st, float sync_coh)
{
    float complex h_curr[MAX_REFS][BLKSZ];

    strip_refs_fm(st, h_curr);
    update_tracking_fm(st, h_curr, sync_coh);
    if (st->has_prev_block)
        demod_buffered_block_fm(st, h_curr);

    if (st->input->sync_state == SYNC_STATE_FINE)
    {
        save_block_fm(st, h_curr);
        st->bc = (st->bc + 1) % 16;
    }
}

static void sync_process_fm(sync_t *st)
{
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
                st->prev_psmi = ctrl.psmi;
                memcpy(st->ref_ctrl, ctrl.ctrl, sizeof(st->ref_ctrl));
                reset_fine_sync(st);
                st->last_sync_coh = ctrl.sync_coh;

                input_set_sync_state(st->input, SYNC_STATE_FINE);
                decode_reset(&st->input->decode);
                frame_reset(&st->input->frame);

                fine_block_fm(st, ctrl.sync_coh);
                return;
            }

            st->coarse_prev_bc = (int)ctrl.bc;
            st->coarse_prev_psmi = ctrl.psmi;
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

        if (st->cfo_wait == 0 || st->coarse_prev_bc >= 0)
        {
            for (int bin = COARSE_LB_LO; bin <= COARSE_LB_HI; bin++)
                memcpy(st->prev_buffer[bin], st->buffer[bin], sizeof(float complex) * BLKSZ);
            for (int bin = COARSE_UB_LO; bin <= COARSE_UB_HI; bin++)
                memcpy(st->prev_buffer[bin], st->buffer[bin], sizeof(float complex) * BLKSZ);
            st->coarse_has_prev = 1;
        }
    }
    else if (st->input->sync_state == SYNC_STATE_FINE)
    {
        decode_control_fm(st, &ctrl);
        st->last_sync_coh = ctrl.sync_coh;
        int wrong_bc = (ctrl.sync_coh > COH_WRONG_BC && ctrl.bc != st->bc);
        int bc_weight = 1;

        // A block count misread in a fade is off by a random amount, while a
        // real slip is off by the same amount on every block: count a wrong
        // block count as 4 bad blocks only when it repeats the last offset.
        if (wrong_bc)
        {
            int offset = (int)((ctrl.bc + 16 - st->bc) % 16);
            bc_weight = (offset == st->wrong_bc_offset) ? 4 : 1;
            st->wrong_bc_offset = offset;
        }

        if (ctrl.sync_coh > COH_GOOD && ctrl.bc == st->bc)
        {
            st->bad_sync_blocks = 0;
            st->wrong_bc_offset = -1;

            if (ctrl.sync_coh > COH_CTRL)
            {
                // Accept new control bits only after 3 consistent blocks. A
                // bit decided wrong in a fade would invert part of every
                // stripped reference tone, and with it the channel estimate.
                if (memcmp(ctrl.ctrl, st->ref_ctrl, sizeof(st->ref_ctrl)) == 0)
                {
                    st->ctrl_confirm_cnt = 0;
                }
                else if (st->ctrl_confirm_cnt == 0
                         || memcmp(ctrl.ctrl, st->ctrl_candidate, sizeof(st->ctrl_candidate)) != 0)
                {
                    memcpy(st->ctrl_candidate, ctrl.ctrl, sizeof(st->ctrl_candidate));
                    st->ctrl_confirm_cnt = 1;
                }
                else if (++st->ctrl_confirm_cnt >= 3)
                {
                    memcpy(st->ref_ctrl, ctrl.ctrl, sizeof(st->ref_ctrl));
                    st->ctrl_confirm_cnt = 0;
                }

                // Accept a new PSMI only after 3 consistent blocks.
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
                    st->psmi_confirm_cnt = 0;
                }
            }
        }
        else if (ctrl.sync_coh < COH_LOST || wrong_bc)
        {
            st->bad_sync_blocks += wrong_bc ? bc_weight : 1;
            if (st->bad_sync_blocks >= MAX_BAD_SYNC_BLOCKS)
            {
                input_set_sync_state(st->input, SYNC_STATE_NONE);
                return;
            }
        }

        fine_block_fm(st, ctrl.sync_coh);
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

    if (st->input->sync_state == SYNC_STATE_COARSE)
    {
        if (st->cfo_wait == 0)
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
    st->sample_adj = sample_adj;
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
    memset(st->h_raw_mid, 0, sizeof(st->h_raw_mid));
    memset(st->h_raw_tail, 0, sizeof(st->h_raw_tail));
    memset(st->ref_ctrl, 0, sizeof(st->ref_ctrl));

    st->idx = 0;
    st->psmi = 1;
    st->prev_psmi = 1;
    st->pli = -1;
    st->hppi = -1;
    st->aabi = -1;
    st->rdbi = -1;
    st->cfo_wait = 0;
    st->bc = 0;
    st->prev_bc = 0;
    st->offset_history = 0;
    st->samperr = 0;
    st->angle = 0;
    st->sample_adj = 0;
    st->coarse_has_prev = 0;
    st->coarse_prev_bc = -1;
    st->coarse_prev_psmi = -1;
    reset_fine_sync(st);
    st->mer_cnt = 0;
    st->signal_lb = 0;
    st->signal_ub = 0;
    st->error_lb = 0;
    st->error_ub = 0;
}

void sync_init(sync_t *st, input_t *input)
{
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
