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

#include <assert.h>
#include <math.h>
#include <string.h>

#include "defines.h"
#include "input.h"
#include "private.h"

/*
 * GNU Radio Filter Design Tool
 * FIR, Low Pass, Kaiser Window
 * Sample rate: 1488375
 * End of pass band: 372094
 * Start of stop band: 530000
 * Stop band attenuation: 40
 */
static float decim_taps[] = {
    0.6062333583831787,
    0,
    -0.13481467962265015,
    0,
    0.032919470220804214,
    0,
    -0.00410953676328063
};

void input_push(input_t *st, const float complex* buf, const uint32_t length)
{
    unsigned int consumed = 0;

    while (consumed < length)
    {
        consumed += acquire_push(&st->acq, buf + consumed, length - consumed);
        acquire_process(&st->acq);
    }
}

static unsigned int decimate_samples(input_t *st, const uint8_t* in, const uint32_t len, float complex *out)
{
    unsigned int avail = 0;

    for (uint32_t i = 0; i < len; i += 4)
    {
        float complex x[2];

        x[0] = CMPLXF(U8_F(in[i]), U8_F(in[i + 1]));
        x[1] = CMPLXF(U8_F(in[i + 2]), U8_F(in[i + 3]));

        if (st->radio->mode == NRSC5_MODE_FM)
        {
            halfband_cf32_execute(st->decim[0], x, &out[avail++]);
        }
        else
        {
            halfband_cf32_execute(st->decim[0], x, &st->stages[0][st->offset & 1]);
            if ((st->offset & 0x1) == 0x1) {
                halfband_cf32_execute(st->decim[1], st->stages[0], &st->stages[1][(st->offset >> 1) & 1]);
            }
            if ((st->offset & 0x3) == 0x3) {
                halfband_cf32_execute(st->decim[2], st->stages[1], &st->stages[2][(st->offset >> 2) & 1]);
            }
            if ((st->offset & 0x7) == 0x7) {
                halfband_cf32_execute(st->decim[3], st->stages[2], &st->stages[3][(st->offset >> 3) & 1]);
            }
            if ((st->offset & 0xf) == 0xf) {
                halfband_cf32_execute(st->decim[4], st->stages[3], &out[avail++]);
            }
            st->offset++;
        }
    }

    return avail;
}

void input_push_cu8(input_t *st, const uint8_t *buf, const uint32_t len)
{
    float complex out[FFTCP_FM];
    uint32_t consumed = 0;

    nrsc5_report_iq(st->radio, buf, len);

    assert(len % 4 == 0);

    while (consumed < len)
    {
        const uint32_t left = len - consumed;
        const uint32_t min = st->resample_input_size > left ? left : st->resample_input_size;

        assert(min % 4 == 0);

        const unsigned int avail = decimate_samples(st, buf + consumed, min, out);
        input_push(st, out, avail);

        consumed += min;
    }
}

void input_push_cs16(input_t *st, const int16_t *buf, const uint32_t len)
{
    float complex out[FFTCP_FM];
    uint32_t consumed = 0;

    assert(len % 2 == 0);

    while (consumed < len)
    {
        const uint32_t left = len - consumed;
        const uint32_t min = (FFTCP_FM * 2) > left ? left : (FFTCP_FM * 2);
        const cint16_t* in = (cint16_t*) (buf + consumed);

        for (uint32_t i = 0; i < min / 2; ++i)
        {
            out[i] = cq15_to_cf(in[i]);
        }

        input_push_cf32(st, (float*) out, min);

        consumed += min;
    }
}

void input_push_cf32(input_t *st, const float *buf, const uint32_t len)
{
    assert(len % 2 == 0);

    input_push(st, (float complex*) buf, len / 2);
}

void input_reset(input_t *st)
{
    st->offset = 0;
    st->resample_input_size = st->radio->mode == NRSC5_MODE_FM ? (FFTCP_FM * 2) : (FFTCP_AM * 32);

    input_set_sync_state(st, SYNC_STATE_NONE);
    for (int i = 0; i < AM_DECIM_STAGES; i++)
        firdecim_cf32_reset(st->decim[i]);
    acquire_reset(&st->acq);
    decode_reset(&st->decode);
    frame_reset(&st->frame);
    sync_reset(&st->sync);
}

void input_init(input_t *st, nrsc5_t *radio, output_t *output)
{
    st->radio = radio;
    st->output = output;
    st->sync_state = SYNC_STATE_NONE;

    for (int i = 0; i < AM_DECIM_STAGES; i++)
        st->decim[i] = firdecim_cf32_create(decim_taps, sizeof(decim_taps) / sizeof(decim_taps[0]));

    acquire_init(&st->acq, st);
    decode_init(&st->decode, st);
    frame_init(&st->frame, st);
    sync_init(&st->sync, st);

    input_reset(st);
}

void input_set_mode(input_t *st)
{
    acquire_set_mode(&st->acq, st->radio->mode);
    input_reset(st);
}

void input_free(input_t *st)
{
    acquire_free(&st->acq);
    frame_free(&st->frame);

    for (int i = 0; i < AM_DECIM_STAGES; i++)
        firdecim_cf32_free(st->decim[i]);
}

void input_set_sync_state(input_t *st, unsigned int new_state)
{
    if (st->sync_state == new_state)
        return;

    if (st->sync_state == SYNC_STATE_FINE)
    {
        nrsc5_report_lost_sync(st->radio);
        if (st->radio->mode == NRSC5_MODE_FM)
        {
            // Start the next FM acquisition from scratch.
            st->acq.prev_angle = 0;
            st->acq.cfo = 0;
            sync_reset(&st->sync);
        }
    }
    if (new_state == SYNC_STATE_FINE)
    {
        float freq_offset = (st->acq.prev_angle - 2 * (float)M_PI * st->acq.cfo)
                          * (st->radio->mode == NRSC5_MODE_FM ? (float)NRSC5_SAMPLE_RATE_NATIVE_FM : (float)NRSC5_SAMPLE_RATE_NATIVE_AM)
                          / (2 * (float)M_PI * st->acq.fft);
        nrsc5_report_sync(st->radio, freq_offset, st->sync.psmi, st->sync.pli, st->sync.hppi, st->sync.aabi, st->sync.rdbi);
    }

    st->sync_state = new_state;
}
