/*
 * SwinSID-style backend for KungFuSID.
 *
 * This is a clean C adaptation of the audio behavior documented by the
 * reconstructed SwinSID Nano / Lazy Jones firmware in swinsid_reference.
 * Bus handling, SID register storage and POT sensing remain KungFuSID's.
 */

#include "swinsid_backend.h"

#include <string.h>

#include "sid.h"

#define SWINSID_VOICES       3U
#define SWINSID_TICK_CYCLES 24U /* 1 MHz / 24 = 41.667 kHz, as on SwinSID. */

typedef struct
{
    uint32_t phase;
    uint8_t control;
    uint8_t previous_gate;
    uint8_t wrapped;
    uint8_t envelope;
    uint8_t envelope_up;
    uint16_t ramp_position;
    uint16_t ramp_length;
    uint8_t ramp_counter;
    uint8_t ramp_counter_end;
    uint8_t last_waveform;
    uint8_t seed_a;
    uint8_t seed_b;
    uint8_t seed_c;
} swinsid_voice_t;

typedef struct
{
    swinsid_voice_t voice[SWINSID_VOICES];
    uint16_t tick_cycles;
    int16_t filter_low;
    int16_t filter_band;
    uint8_t previous_volume;
    uint8_t volume_change_progress;
} swinsid_state_t;

static swinsid_state_t swinsid;

/* Directly from SwinSID's decrel_rates table. Values are 41.667 kHz ticks. */
static const uint16_t swinsid_rates[16] =
{
       1,    1,    3,    4,    6,    9,   11,   13,
      16,   40,   81,  130,  162,  488,  813, 1302
};

static int8_t swinsid_sat8(int32_t value)
{
    if (value > 127) return 127;
    if (value < -128) return -128;
    return (int8_t)value;
}

static int16_t swinsid_sat16(int32_t value)
{
    if (value > 32767) return 32767;
    if (value < -32768) return -32768;
    return (int16_t)value;
}

/* SwinSID's exponential decay/release repeat count, represented compactly. */
static uint8_t swinsid_exponential_period(uint8_t level)
{
    if (level == 0U) return 1U;
    if (level < 7U) return 30U;
    if (level < 15U) return 16U;
    if (level < 27U) return 8U;
    if (level < 55U) return 4U;
    if (level < 94U) return 2U;
    return 1U;
}

static uint16_t swinsid_frequency(uint8_t channel)
{
    uint8_t base = (uint8_t)(channel * 7U);
    return (uint16_t)SID[base] | ((uint16_t)SID[base + 1U] << 8);
}

static void swinsid_begin_ramp(swinsid_voice_t* voice, uint8_t rate)
{
    voice->ramp_position = 0;
    voice->ramp_length = swinsid_rates[rate & 15U];
}

static void swinsid_clock_envelope(uint8_t channel)
{
    swinsid_voice_t* voice = &swinsid.voice[channel];
    uint8_t base = (uint8_t)(channel * 7U);
    uint8_t gate = SID[base + 4U] & 1U;
    uint8_t attack_decay = SID[base + 5U];
    uint8_t sustain_release = SID[base + 6U];
    uint8_t sustain = (uint8_t)((sustain_release & 0xF0U) |
                                (sustain_release >> 4));

    if (gate != voice->previous_gate)
    {
        voice->previous_gate = gate;
        voice->ramp_counter = 0;
        voice->ramp_counter_end = swinsid_exponential_period(voice->envelope);
        voice->envelope_up = gate;
        swinsid_begin_ramp(voice, gate ? (attack_decay >> 4) :
                                        sustain_release);
        return;
    }

    if (++voice->ramp_position < voice->ramp_length)
        return;
    voice->ramp_position = 0;

    if (voice->envelope_up)
    {
        if (voice->envelope == 255U)
        {
            voice->envelope_up = 0;
            voice->ramp_counter = 0;
            swinsid_begin_ramp(voice, attack_decay);
        }
        else
            ++voice->envelope;
        return;
    }

    if (++voice->ramp_counter < voice->ramp_counter_end)
        return;
    voice->ramp_counter = 0;

    if (voice->envelope != 0U && (!gate || voice->envelope >= sustain))
    {
        if (!gate)
            voice->ramp_length = swinsid_rates[sustain_release & 15U];
        --voice->envelope;
    }
    voice->ramp_counter_end = swinsid_exponential_period(voice->envelope);
}

static int8_t swinsid_noise(swinsid_voice_t* voice, uint8_t frequency_high)
{
    uint16_t sum = (uint16_t)voice->seed_c + frequency_high;
    uint8_t overflow = (uint8_t)(sum >> 8);
    sum = (uint8_t)sum + (frequency_high >> 1);
    overflow |= (uint8_t)(sum >> 8);
    voice->seed_c = (uint8_t)sum;

    if (overflow)
    {
        uint8_t feedback = (uint8_t)((((uint8_t)(voice->seed_b << 1) ^
                                        voice->seed_b) >> 7) & 1U);
        uint8_t carry;
        voice->seed_a = (uint8_t)((voice->seed_a & 0xFEU) | feedback);
        carry = voice->seed_a >> 7;
        voice->seed_a <<= 1;
        voice->seed_b = (uint8_t)((voice->seed_b << 1) | carry);
        voice->last_waveform =
            (uint8_t)((voice->seed_b & 0x80U) |
                      ((voice->seed_b & 0x20U) << 1) |
                      ((voice->seed_b & 0x02U) << 4));
    }

    return (int8_t)(voice->last_waveform - 128U);
}

static uint8_t swinsid_wave_at(uint8_t channel, uint32_t phase)
{
    uint8_t base = (uint8_t)(channel * 7U);
    uint8_t control = SID[base + 4U];
    uint8_t selected = (control >> 4) & 7U;
    uint8_t position = (uint8_t)(phase >> 16);
    uint8_t triangle = (position & 0x80U) ?
        (position == 255U ? 2U : (uint8_t)((255U - position) << 1)) :
        (uint8_t)(position << 1);
    uint8_t saw = position;
    uint8_t value;

    switch (selected)
    {
    case 1U: value = triangle; break;
    case 2U: value = saw; break;
    case 3U: value = triangle & saw; break;
    case 4U: value = 255U; break;
    case 5U: value = triangle; break;
    case 6U: value = saw; break;
    case 7U: value = triangle & saw; break;
    default: value = SID[base + 1U]; break;
    }

    if (selected & 4U)
    {
        uint8_t pulse = (uint8_t)(((SID[base + 3U] & 15U) << 4) |
                                  (SID[base + 2U] >> 4));
        if (position < pulse)
            value = 0;
    }
    return value;
}

static int16_t swinsid_voice_sample(uint8_t channel, uint32_t middle_phase)
{
    static const uint8_t ring_source[SWINSID_VOICES] = { 2, 0, 1 };
    swinsid_voice_t* voice = &swinsid.voice[channel];
    uint8_t base = (uint8_t)(channel * 7U);
    uint8_t control = SID[base + 4U];
    int8_t waveform;

    voice->control = control;
    if (control & 0x80U)
        waveform = swinsid_noise(voice, SID[base + 1U]);
    else if (control & 0x08U)
    {
        voice->phase = 0;
        voice->last_waveform = 0;
        waveform = 0;
    }
    else
    {
        uint8_t next = swinsid_wave_at(channel, voice->phase);
        uint8_t middle = swinsid_wave_at(channel, middle_phase);
        uint8_t average = (uint8_t)(((uint16_t)voice->last_waveform + next) >> 1);
        average = (uint8_t)(((uint16_t)average + middle) >> 1);
        voice->last_waveform = next;
        waveform = (int8_t)(average - 128U);
    }

    if ((control & 0x14U) == 0x14U &&
        (swinsid.voice[ring_source[channel]].phase & 0x800000UL))
        waveform = (int8_t)~waveform;

    return (int16_t)(((int16_t)waveform * voice->envelope) >> 2);
}

static int16_t swinsid_filter(int16_t input)
{
    int8_t input_high = swinsid_sat8(input >> 8);
    int8_t low_high = (int8_t)(swinsid.filter_low >> 8);
    int8_t band_high = (int8_t)(swinsid.filter_band >> 8);
    uint8_t resonance = SID[23] >> 4;
    uint8_t damping = (uint8_t)~(((uint16_t)(resonance | 15U) * 150U) >> 8);
    uint16_t cutoff = SID[22]; /* SwinSID intentionally ignores FC_LO. */
    int8_t high = swinsid_sat8((int16_t)input_high - low_high);
    int32_t output = 0;

    high = swinsid_sat8((int16_t)high -
                        (((int16_t)band_high * damping) >> 8));
    if (sid_model == MOS8580)
    {
        uint16_t curved = cutoff + cutoff - ((cutoff * cutoff) >> 8);
        cutoff = curved > 255U ? 255U : curved;
    }
    if (cutoff == 0U)
        cutoff = 1U;

    swinsid.filter_band = swinsid_sat16(
        (int32_t)swinsid.filter_band + (int16_t)high * cutoff);
    swinsid.filter_low = swinsid_sat16(
        (int32_t)swinsid.filter_low +
        (int16_t)(swinsid.filter_band >> 8) * cutoff);

    if (SID[24] & 0x10U) output -= swinsid.filter_low;
    if (SID[24] & 0x20U) output += swinsid.filter_band;
    if (SID[24] & 0x40U) output += (int32_t)high * 256;
    return swinsid_sat16(output);
}

static void swinsid_generate_sample(void)
{
    static const uint8_t sync_source[SWINSID_VOICES] = { 2, 0, 1 };
    uint32_t middle_phase[SWINSID_VOICES];
    int32_t filtered = 0;
    int32_t dry = 0;
    int32_t mixed;
    int32_t scaled;
    uint8_t channel;
    uint8_t volume = SID[24] & 15U;

    for (channel = 0; channel < SWINSID_VOICES; ++channel)
    {
        swinsid_voice_t* voice = &swinsid.voice[channel];
        uint32_t increment = (uint32_t)swinsid_frequency(channel) * 12U;
        uint32_t old;

        if ((SID[channel * 7U + 4U] & 0x02U) &&
            swinsid.voice[sync_source[channel]].wrapped)
            voice->phase = 0;
        old = voice->phase;
        middle_phase[channel] = (voice->phase + increment) & 0xFFFFFFUL;
        voice->phase = (middle_phase[channel] + increment) & 0xFFFFFFUL;
        voice->wrapped = voice->phase < old;
        swinsid_clock_envelope(channel);
    }

    for (channel = 0; channel < SWINSID_VOICES; ++channel)
    {
        int16_t sample = swinsid_voice_sample(channel, middle_phase[channel]);
        uint8_t route = SID[23] & (1U << channel);
        if (channel == 2U && (SID[24] & 0x80U) && !route)
            sample = 0;
        if (route) filtered += sample;
        else dry += sample;
    }

    mixed = swinsid_sat16(dry + swinsid_filter(swinsid_sat16(filtered)));

    if (volume != swinsid.previous_volume)
    {
        swinsid.previous_volume = volume;
        swinsid.volume_change_progress = 255U;
    }
    if (swinsid.volume_change_progress)
    {
        int8_t high = (int8_t)(mixed >> 8);
        --swinsid.volume_change_progress;
        high = swinsid_sat8((int16_t)high + ((int16_t)volume - 8) * 8);
        mixed = (int32_t)high * 256 + ((uint16_t)mixed & 0xFFU);
    }
    else if (volume == 0U)
        mixed = 0;

    scaled = ((mixed >> 4) * (int32_t)sid_output_gain_percent) / 100;
    if (scaled < -2048) scaled = -2048;
    if (scaled > 2047) scaled = 2047;
    main_volume = (uint16_t)(scaled + 2048);
    main_volume_32bit = main_volume;

    ADSR_volume_1 = swinsid.voice[0].envelope;
    ADSR_volume_2 = swinsid.voice[1].envelope;
    ADSR_volume_3 = swinsid.voice[2].envelope;
    SID[27] = swinsid.voice[2].last_waveform;
    SID[28] = swinsid.voice[2].envelope;
}

void swinsid_backend_reset(void)
{
    uint8_t channel;
    reset_SID();
    memset(&swinsid, 0, sizeof(swinsid));
    for (channel = 0; channel < SWINSID_VOICES; ++channel)
    {
        swinsid.voice[channel].seed_a = (uint8_t)(0xA7U + channel * 0x29U);
        swinsid.voice[channel].seed_b = (uint8_t)(0x5BU + channel * 0x50U);
        swinsid.voice[channel].seed_c = (uint8_t)(0x31U + channel * 0x35U);
        swinsid.voice[channel].ramp_length = 1U;
        swinsid.voice[channel].ramp_counter_end = 1U;
    }
    swinsid.previous_volume = SID[24] & 15U;
    main_volume = 2048U;
    main_volume_32bit = 2048U;
}

void swinsid_backend_write(uint8_t address, uint8_t value)
{
    /* Keep backend 0 register semantics, POTX/POTY handling and readback. */
    setreg(address, value);
}

void swinsid_backend_cycle(void)
{
    swinsid.tick_cycles = (uint16_t)(swinsid.tick_cycles + SID_MULTIPLIER);
    while (swinsid.tick_cycles >= SWINSID_TICK_CYCLES)
    {
        swinsid.tick_cycles -= SWINSID_TICK_CYCLES;
        swinsid_generate_sample();
    }
}
