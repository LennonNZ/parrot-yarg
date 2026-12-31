// dac_levels.h -- made by tools/mkdaclevels.py from dac3.h's measured
// ladder: 159 DAC levels around silence (index 79), chosen by
// dynamic programming so neighbouring levels use similar attenuation
// triples: the three volume writes land 52 T apart, and a triple swap
// between samples is heard as a static impulse (see the tool).
#pragma once
#include <stdint.h>
#define DAC_LEVELS 159
#define DAC_CENTRE 79
static const float dac_level[159] = {
    0.3467f, 0.3573f, 0.3694f, 0.3795f, 0.3887f, 0.3993f, 0.4114f, 0.4234f,
    0.4317f, 0.4409f, 0.4523f, 0.4666f, 0.4759f, 0.4851f, 0.4972f, 0.5092f,
    0.5175f, 0.5267f, 0.5405f, 0.5497f, 0.5611f, 0.5754f, 0.5824f, 0.5916f,
    0.6037f, 0.6157f, 0.6240f, 0.6332f, 0.6470f, 0.6562f, 0.6676f, 0.6819f,
    0.6988f, 0.7060f, 0.7152f, 0.7273f, 0.7393f, 0.7476f, 0.7568f, 0.7706f,
    0.7798f, 0.7912f, 0.8021f, 0.8113f, 0.8227f, 0.8370f, 0.8447f, 0.8548f,
    0.8654f, 0.8775f, 0.8895f, 0.8987f, 0.9070f, 0.9162f, 0.9300f, 0.9392f,
    0.9506f, 0.9615f, 0.9707f, 0.9821f, 0.9964f, 1.0133f, 1.0306f, 1.0412f,
    1.0533f, 1.0634f, 1.0726f, 1.0832f, 1.0946f, 1.1089f, 1.1152f, 1.1210f,
    1.1258f, 1.1412f, 1.1518f, 1.1639f, 1.1725f, 1.1831f, 1.1952f, 1.2072f,
    1.2164f, 1.2247f, 1.2286f, 1.2407f, 1.2527f, 1.2654f, 1.2760f, 1.2881f,
    1.3001f, 1.3176f, 1.3247f, 1.3310f, 1.3416f, 1.3537f, 1.3657f, 1.3721f,
    1.3832f, 1.3942f, 1.4062f, 1.4248f, 1.4354f, 1.4475f, 1.4595f, 1.4770f,
    1.4876f, 1.4983f, 1.5031f, 1.5178f, 1.5270f, 1.5344f, 1.5384f, 1.5527f,
    1.5696f, 1.5799f, 1.5956f, 1.6058f, 1.6150f, 1.6264f, 1.6407f, 1.6576f,
    1.6648f, 1.6740f, 1.6854f, 1.6958f, 1.7023f, 1.7103f, 1.7206f, 1.7265f,
    1.7309f, 1.7521f, 1.7707f, 1.7821f, 1.7961f, 1.8088f, 1.8194f, 1.8242f,
    1.8334f, 1.8448f, 1.8591f, 1.8668f, 1.8734f, 1.8792f, 1.8846f, 1.8993f,
    1.9149f, 1.9188f, 1.9286f, 1.9429f, 1.9672f, 1.9771f, 1.9818f, 1.9934f,
    2.0144f, 2.0245f, 2.0330f, 2.0412f, 2.0533f, 2.0653f, 2.0828f,
};
static const uint16_t dac_triple[159] = {
    0x5EF, 0x5DF, 0x5CF, 0x5EE, 0x5ED, 0x5DD, 0x5CD, 0x5BD,
    0x5AE, 0x5AD, 0x5AC, 0x5AB, 0x4DE, 0x4DD, 0x4CD, 0x4BD,
    0x4AE, 0x4AD, 0x49E, 0x49D, 0x49C, 0x49B, 0x3DE, 0x3DD,
    0x3CD, 0x3BD, 0x3AE, 0x3AD, 0x39E, 0x39D, 0x39C, 0x39B,
    0x39A, 0x2DE, 0x2DD, 0x2CD, 0x2BD, 0x2AE, 0x2AD, 0x29E,
    0x29D, 0x29C, 0x28E, 0x28D, 0x28C, 0x28B, 0x1CF, 0x1EE,
    0x1DE, 0x1CE, 0x1BE, 0x1BD, 0x1AE, 0x1AD, 0x19E, 0x19D,
    0x19C, 0x18E, 0x18D, 0x18C, 0x18B, 0x18A, 0x0EF, 0x0DF,
    0x0CF, 0x0EE, 0x0ED, 0x0DD, 0x0DC, 0x0DB, 0x0EA, 0x0CB,
    0x0DA, 0x0E9, 0x0D9, 0x0C9, 0x0E8, 0x0D8, 0x0C8, 0x0B8,
    0x099, 0x0A8, 0x0D7, 0x0C7, 0x0B7, 0x0E6, 0x0D6, 0x0C6,
    0x0B6, 0x0A6, 0x087, 0x0E5, 0x0D5, 0x0C5, 0x0B5, 0x086,
    0x0A5, 0x0F4, 0x095, 0x0E4, 0x0D4, 0x0C4, 0x0B4, 0x0A4,
    0x075, 0x057, 0x049, 0x03E, 0x03D, 0x048, 0x03C, 0x03B,
    0x03A, 0x047, 0x039, 0x11E, 0x11D, 0x11C, 0x11B, 0x11A,
    0x20E, 0x20D, 0x20C, 0x307, 0x405, 0x504, 0x512, 0x521,
    0x630, 0x820, 0x711, 0x313, 0x404, 0x305, 0x207, 0x10E,
    0x10D, 0x10C, 0x10B, 0x206, 0x115, 0x034, 0x043, 0x132,
    0x231, 0x321, 0x520, 0x250, 0x114, 0x033, 0x141, 0x330,
    0x420, 0x240, 0x160, 0x0D0, 0x0C0, 0x0B0, 0x0A0,
};
