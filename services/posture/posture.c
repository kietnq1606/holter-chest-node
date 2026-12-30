#include "posture.h"
#include <math.h>

struct filter {
    float z1, z2;
};

// Symmetric biquad (b2 = b0), initialized at the first sample's DC level.
static float lowpass(struct filter *s, float x, float b0, float b1,
                     float a1, float a2, int first)
{
    if (first) {
        float dc = x * (2 * b0 + b1) / (1 + a1 + a2);
        s->z1 = dc - b0 * x;
        s->z2 = b0 * x - a2 * dc;
    }
    float y = b0 * x + s->z1;
    s->z1 = b1 * x - a1 * y + s->z2;
    s->z2 = b0 * x - a2 * y;
    return y;
}

uint8_t posture_update(int16_t x, int16_t y, int16_t z)
{
    static struct filter filters[3][3];
    static float history[3][8], sum[3], activity, angle;
    static unsigned pos, count;
    static int first = 1;
    int16_t raw[] = {x, y, z};
    float g[3], mag2 = 0, motion2 = 0;

    for (int i = 0; i < 3; i++) {
        float a = raw[i] / 8192.0f;
        if (first) {
            for (int j = 0; j < 8; j++) {
                history[i][j] = a;
            }
            sum[i] = 8 * a;
        }
        sum[i] += a - history[i][pos];
        history[i][pos] = a;
        a = sum[i] / 8;

        // SciPy SOS at 100 Hz: Butterworth 2 Hz and elliptic 0.25 Hz.
        struct filter *f = filters[i];
        float b = lowpass(f, a, 1.32937289e-5f, 2.65874578e-5f,
                          -1.778313488f, 0.792447472f, first);
        float d = a - lowpass(f+1, b, 1, 2, -1.893415601f, 0.908464413f, first);
        g[i] = lowpass(f+2, a, 0.000629956557f, 0.001221289554f,
                       -1.929935949f, 0.932420010f, first);
        motion2 += d * d;
        mag2 += g[i] * g[i];
    }
    first = 0;
    pos = (pos + 1) % 8;
    activity += sqrtf(motion2);
    float cosine = g[1] / fmaxf(sqrtf(mag2), 1e-9f);
    angle += acosf(fminf(1, fmaxf(-1, cosine))) * 57.2957795f;

    if (++count < 50) {
        return POSTURE_UNKNOWN;
    }
    float mean = activity / count;
    float tilt = angle / count;
    activity = angle = 0;
    count = 0;

    if (mean > 0.340f) return POSTURE_RUN;
    if (mean > 0.067f) return POSTURE_WALK;
    if (tilt > 74) return POSTURE_LIE;
    return POSTURE_STAND;
}
