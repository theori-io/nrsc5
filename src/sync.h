#pragma once

#include "config.h"

#include <complex.h>

#define MAX_PARTITIONS 14
#define MAX_REFS_PER_BAND (MAX_PARTITIONS + 1)
#define MAX_REFS (2 * MAX_REFS_PER_BAND)
#define MAX_SB_BINS (MAX_PARTITIONS * PARTITION_WIDTH_FM + 1)
#define CFO_SEARCH_HALF (2 * PARTITION_WIDTH_FM)
#define CFO_SEARCH_LEN (2 * CFO_SEARCH_HALF + 1)
#define COARSE_SB_BINS (PM_PARTITIONS * PARTITION_WIDTH_FM + 2 * CFO_SEARCH_HALF + 1)
#define REF_FIR_HALF 5
#define REF_FREQ_KERNELS 4

typedef struct
{
    struct input_t *input;
    float complex buffer[FFT_FM][BLKSZ];

    // FM fine sync runs one block behind: the block in prev_buffer is
    // equalized once the reference tones of the next block are known.
    float complex prev_buffer[FFT_FM][BLKSZ];
    float complex h_raw_mid[MAX_REFS][BLKSZ];         // its stripped reference tones
    float complex h_raw_tail[MAX_REFS][REF_FIR_HALF]; // end of the block before it
    float ref_noise_var[MAX_REFS];
    // Leave-one-out error of each frequency kernel per sideband, averaged over blocks
    float freq_loo[2][REF_FREQ_KERNELS];

    // Coarse CFO search scratch, per sideband: differential products over two
    // blocks, and the pattern/RSID scores of every (CFO, block offset) candidate.
    struct
    {
        float complex diff[COARSE_SB_BINS][2 * BLKSZ];
        float mag[COARSE_SB_BINS][2 * BLKSZ];
        float score[2][CFO_SEARCH_LEN][BLKSZ];
        float rsid[2][CFO_SEARCH_LEN][BLKSZ];
    } cfo_search;

    // Equalizer scratch for one sideband: channel estimate of every bin, the
    // phase ramp removed before interpolating, the reference noise interpolated
    // to every bin, and the decision-directed residuals (raw and time-smoothed).
    struct
    {
        float complex h[MAX_SB_BINS][BLKSZ];
        float complex rot[MAX_SB_BINS];
        float ref_s2[MAX_SB_BINS];
        float complex num[MAX_SB_BINS][BLKSZ];
        float den[MAX_SB_BINS][BLKSZ];
        float complex tnum[MAX_SB_BINS][BLKSZ];
        float tden[MAX_SB_BINS][BLKSZ];
    } eq;

    unsigned int idx;
    int psmi;
    int prev_psmi;
    int pli;
    int hppi;
    int aabi;
    int rdbi;
    int cfo_wait;
    unsigned int bc;
    unsigned int prev_bc;
    unsigned int offset_history;
    int samperr;
    float angle;

    // Auxiliary control bits from Table 11-1 in 1011s.pdf (positions 7, 12, 15, 23, 24)
    unsigned int ref_ctrl[5];

    int coarse_has_prev;
    int coarse_prev_bc;
    int coarse_prev_psmi;
    int has_prev_block;
    int has_prev_tail;
    int sample_adj;

    float tau_acc;
    float tau_rate;

    float llr_snr_iir;
    // LLR scale basis held for one P1 interleaver frame (16 blocks)
    float llr_frame_snr;
    float llr_frame_sum;
    int llr_frame_cnt;
    int llr_frame_have;
    float last_sync_coh;
    int bad_sync_blocks;
    int bad_p1_frames;
    int bad_mer_blocks;
    int timing_check;
    int psmi_confirm_cnt;
    int psmi_candidate;
    unsigned int ctrl_candidate[5];
    int ctrl_confirm_cnt;
    int wrong_bc_offset;

    int mer_cnt;
    float signal_lb;
    float signal_ub;
    float error_lb;
    float error_ub;
} sync_t;

void sync_adjust(sync_t *st, int sample_adj);
void sync_push(sync_t *st, float complex *fft);
void sync_reset(sync_t *st);
void sync_init(sync_t *st, struct input_t *input);
void sync_p1_frame_ok(sync_t *st);
void sync_p1_frame_bad(sync_t *st);
