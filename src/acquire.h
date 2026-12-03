#pragma once

#include <complex.h>
#include <fftw3.h>
#include "firdecim_cf32.h"

#define FAC_HALF 23
#define FAC_TAPS (2 * FAC_HALF + 1)

// State of one first-adjacent canceller (see acquire.c)
typedef struct
{
    float complex bb_delay[2 * FAC_TAPS]; // baseband delay line, stored twice for the FIR
    float theta;           // PLL phase
    float omega;           // PLL frequency (radians per sample)
    float complex carrier; // tracked FM, after the PLL
    float fm_pwr;          // power of the tracked FM
    float rem_pwr;         // power left after removing it
    float mag_avg;         // average envelope
    float pwr_avg;         // average power
    float omega_avg;       // average frequency
    float blend;           // share of the estimate that is subtracted (0..1)
} fac_channel_t;

typedef struct
{
    struct input_t *input;
    firdecim_cf32 filter_am;
    float complex in_buffer[FFTCP_FM * (ACQUIRE_SYMBOLS + 1)];
    float complex buffer[FFTCP_FM * (ACQUIRE_SYMBOLS + 1)];
    float complex sb_lb[FFTCP_FM + FFT_FM];
    float complex sb_ub[FFTCP_FM + FFT_FM];
    float complex sums[FFTCP_FM];
    float complex sums_ub[FFTCP_FM];
    float eng[FFTCP_FM];
    float eng_ub[FFTCP_FM];
    float complex *fftin;
    float complex *fftout;
    float *shape;
    float shape_fm[FFTCP_FM];
    float shape_am[FFTCP_AM];
    fftwf_plan fft_plan_fm;
    fftwf_plan fft_plan_am;

    // First-adjacent cancellers for the stations 200 kHz above (pos) and
    // below (neg) the tuned frequency
    float complex fac_raw_delay[FAC_TAPS];
    float complex fac_osc;
    float complex fac_osc_step;
    float complex fac_osc_back;
    unsigned int fac_ptr;
    unsigned int fac_renorm;
    int fac_hold_pos;
    int fac_hold_neg;
    fac_channel_t fac_pos;
    fac_channel_t fac_neg;

    // Host canceller
    int host_hold;
    float hann_fm[FFT_FM];
    float complex host_fft[FFT_FM];

    unsigned int idx;
    float prev_angle;
    float complex phase;
    int keep_extra;
    int cfo;

    int mode;
    int fft;
    int fftcp;
    int cp;
} acquire_t;

void acquire_process(acquire_t *st);
void acquire_keep_extra(acquire_t *st, int extra);
void acquire_cfo_adjust(acquire_t *st, int cfo);
unsigned int acquire_push(acquire_t *st, const float complex *buf, unsigned int length);
void acquire_reset(acquire_t *st);
void acquire_init(acquire_t *st, struct input_t *input);
void acquire_set_mode(acquire_t *st, int mode);
void acquire_free(acquire_t *st);
