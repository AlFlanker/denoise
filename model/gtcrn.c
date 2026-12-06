/* Streaming inference for Xiaobin Rong's GTCRN. See upstream MIT notice.
 * All checkpoint weights use PyTorch row-major order. Convolution features
 * are channel-major; LayerNorm, Linear and the grouped RNNs use bin-major
 * vectors. There is one persistent state for one mono audio stream. */
#include "model.h"
#include "weights.h"
#include <math.h>
#include <string.h>

enum { BINS = 257, LOW = 65, HIGH = 192, BANDS = 129, WIDTH = 33,
       CHANNELS = 16, PLANE = WIDTH * CHANNELS, WIDE = LOW * CHANNELS };

typedef struct { const float *weight, *bias; } Linear;
typedef struct { const float *gain, *offset, *mean, *variance; } BatchNorm;
typedef struct { const float *ih, *hh, *ib, *hb; } Gru;
typedef struct {
    Linear conv;
    BatchNorm bn;
    const float *slope;
} ConvBlock;
typedef struct {
    Linear point1, depth, point2;
    BatchNorm bn1, bn_depth, bn2;
    const float *slope1, *slope_depth;
    Gru attention;
    Linear gate;
} TemporalBlock;
typedef struct {
    Gru intra[2][2], inter[2];
    Linear intra_fc, intra_ln, inter_fc, inter_ln;
} DualPath;

#define LINEAR(p) { p##_weight, p##_bias }
#define BN(p) { p##_weight, p##_bias, p##_running_mean, p##_running_var }
#define GRU(p,s) { p##_weight_ih_l0##s, p##_weight_hh_l0##s, p##_bias_ih_l0##s, p##_bias_hh_l0##s }
#define CONV(p,act) { LINEAR(p##_conv), BN(p##_bn), act }
#define TEMPORAL(p) { LINEAR(p##_point_conv1), LINEAR(p##_depth_conv), LINEAR(p##_point_conv2), \
    BN(p##_point_bn1), BN(p##_depth_bn), BN(p##_point_bn2), \
    p##_point_act_weight, p##_depth_act_weight, GRU(p##_tra_att_gru,), LINEAR(p##_tra_att_fc) }
#define DUAL(p) { \
    {{GRU(p##_intra_rnn_rnn1,), GRU(p##_intra_rnn_rnn1,_reverse)}, \
     {GRU(p##_intra_rnn_rnn2,), GRU(p##_intra_rnn_rnn2,_reverse)}}, \
    {GRU(p##_inter_rnn_rnn1,), GRU(p##_inter_rnn_rnn2,)}, \
    LINEAR(p##_intra_fc), LINEAR(p##_intra_ln), LINEAR(p##_inter_fc), LINEAR(p##_inter_ln) }

static const ConvBlock convs[] = {
    CONV(W_encoder_en_convs_0, W_encoder_en_convs_0_act_weight),
    CONV(W_encoder_en_convs_1, W_encoder_en_convs_1_act_weight),
    CONV(W_decoder_de_convs_3, W_decoder_de_convs_3_act_weight),
    CONV(W_decoder_de_convs_4, NULL)
};
static const TemporalBlock temporal[] = {
    TEMPORAL(W_encoder_en_convs_2), TEMPORAL(W_encoder_en_convs_3), TEMPORAL(W_encoder_en_convs_4),
    TEMPORAL(W_decoder_de_convs_0), TEMPORAL(W_decoder_de_convs_1), TEMPORAL(W_decoder_de_convs_2)
};
static const DualPath duals[] = { DUAL(W_dpgrnn1), DUAL(W_dpgrnn2) };

/* Each temporal block stores two dilation intervals. head points at the
 * oldest plane in its segment, overwritten only after convolution. */
static struct {
    float history[32][PLANE];
    unsigned head[6];
    float attention[6][16];
    float inter[2][WIDTH][CHANNELS];
} state;
static struct {
    float mapped[3 * BANDS], magnitude[BINS];
    float unfolded[9 * BANDS]; /* also holds 24 x 33 features */
    float wide[WIDE], skip_wide[WIDE], skip[4][PLANE];
    float work[PLANE], point[PLANE], depth[PLANE], rnn[PLANE];
} scratch;

/* Center a third-order Taylor expansion at the nearest 1/32 grid point.
 * |d| <= 1/64. The coefficient of d^4 is bounded by one on this interval
 * for tanh, giving truncation error below 6e-8 apart from FP32 rounding.
 * The table belongs to the model, independently of recurrent state. */
enum { TANH_GRID = 32, TANH_LIMIT = 10 };
static float tanh_table[TANH_GRID * TANH_LIMIT + 1];

void gtcrn_reset(void)
{
    if (tanh_table[TANH_GRID] == 0.0f) {
        for (unsigned i = 0; i <= TANH_GRID * TANH_LIMIT; ++i)
            tanh_table[i] = tanhf((float)i / TANH_GRID);
    }
    memset(&state, 0, sizeof(state));
}

static inline float activation_tanh(float x)
{
    float a = fabsf(x);
    if (!(a < TANH_LIMIT)) return isnan(x) ? x : copysignf(1.0f, x);
    unsigned i = (unsigned)(a * TANH_GRID + 0.5f);
    float d = a - (float)i / TANH_GRID;
    float t = tanh_table[i], square = t * t;
    float correction = 1.0f - t * d + (square - 1.0f / 3.0f) * d * d;
    return copysignf(t + (1.0f - square) * d * correction, x);
}

static float dot(const float *x, const float *w, int n)
{
    float y = 0;
    for (int i = 0; i < n; ++i) y += x[i] * w[i];
    return y;
}

static inline float sigmoid(float x)
{
    return 0.5f + 0.5f * activation_tanh(0.5f * x);
}

static void linear(const Linear *l, const float *x, int inputs, float *y, int outputs)
{
    for (int j = 0; j < outputs; ++j)
        y[j] = l->bias[j] + dot(x, l->weight + j * inputs, inputs);
}

/* PyTorch gate order is reset/update/new. The reset gate scales the
 * hidden projection including its bias, before tanh. */
static void gru_step(const Gru *g, const float *x, int inputs, float *hidden, int size)
{
    float next[16];
    for (int j = 0; j < size; ++j) {
        float a[3], b[3];
        for (int k = 0; k < 3; ++k) {
            int row = k * size + j;
            a[k] = g->ib[row] + dot(x, g->ih + row * inputs, inputs);
            b[k] = g->hb[row] + dot(hidden, g->hh + row * size, size);
        }
        float reset = sigmoid(a[0] + b[0]);
        float update = sigmoid(a[1] + b[1]);
        float candidate = activation_tanh(a[2] + reset * b[2]);
        next[j] = candidate + update * (hidden[j] - candidate);
    }
    memcpy(hidden, next, (size_t)size * sizeof(float));
}

enum Activation { IDENTITY, PRELU, TANH };
static void normalize(const BatchNorm *bn, float *x, int channels, int bins,
                      enum Activation activation, const float *slope)
{
    for (int c = 0; c < channels; ++c) {
        float scale = bn->gain[c] / sqrtf(bn->variance[c] + 1e-5f);
        for (int f = 0; f < bins; ++f) {
            float v = (x[f] - bn->mean[c]) * scale + bn->offset[c];
            if (activation == TANH) v = activation_tanh(v);
            if (activation == PRELU && v < 0) v *= *slope;
            x[f] = v;
        }
        x += bins;
    }
}

/* Three adjacent bins per channel in the same order as nn.Unfold. */
static void unfold(const float *x, int channels, int bins, float *y)
{
    for (int c = 0; c < channels; ++c, x += bins, y += 3 * bins) {
        y[0] = y[3 * bins - 1] = 0;
        memcpy(y + 1, x, (size_t)(bins - 1) * sizeof(float));
        memcpy(y + bins, x, (size_t)bins * sizeof(float));
        memcpy(y + 2 * bins, x + 1, (size_t)(bins - 1) * sizeof(float));
    }
}

/* Frequency-only 5-tap stride-2 convolution or its transpose. Padding
 * is two bins; group channels are contiguous on both sides. */
static void strided(const ConvBlock *b, const float *x, int nx, int cx,
                    float *y, int ny, int cy, int groups, int transpose)
{
    int ix = cx / groups, oy = cy / groups;
    for (int oc = 0; oc < cy; ++oc) {
        float *out = y + oc * ny;
        for (int f = 0; f < ny; ++f) out[f] = b->conv.bias[oc];
        int base = (oc / oy) * ix;
        for (int j = 0; j < ix; ++j) {
            int ic = base + j;
            const float *in = x + ic * nx;
            int pair = transpose ? (ic * oy + oc % oy) : (oc * ix + j);
            for (int k = 0; k < 5; ++k) {
                float w = b->conv.weight[pair * 5 + k];
                /* Valid 2*f + k - 2 in the full-resolution tensor. */
                int full = transpose ? ny : nx;
                int half = transpose ? nx : ny;
                int first = k < 2 ? (3 - k) / 2 : 0;
                int end = (full + 3 - k) / 2;
                if (end > half) end = half;
                if (transpose) {
                    for (int f = first; f < end; ++f)
                        out[2 * f + k - 2] += w * in[f];
                } else {
                    for (int f = first; f < end; ++f)
                        out[f] += w * in[2 * f + k - 2];
                }
            }
        }
    }
    normalize(&b->bn, y, cy, ny, b->slope ? PRELU : TANH, b->slope);
}

static void pointwise(const Linear *l, const float *x, int cx, float *y, int cy, int transpose)
{
    /* Accumulate four output channels in registers. Each input sample feeds
     * all four MACs; no partial sums are stored between input channels. */
    for (int oc = 0; oc < cy; oc += 4) {
        for (int f = 0; f < WIDTH; ++f) {
            float a = l->bias[oc], b = l->bias[oc + 1];
            float c = l->bias[oc + 2], d = l->bias[oc + 3];
            const float *base = l->weight + (transpose ? oc : oc * cx);
            int output_stride = transpose ? 1 : cx;
            for (int ic = 0; ic < cx; ++ic) {
                const float *w = base + ic * (transpose ? cy : 1);
                float v = x[ic * WIDTH + f];
                a += v * w[0];
                b += v * w[output_stride];
                c += v * w[2 * output_stride];
                d += v * w[3 * output_stride];
            }
            y[oc * WIDTH + f] = a;
            y[(oc + 1) * WIDTH + f] = b;
            y[(oc + 2) * WIDTH + f] = c;
            y[(oc + 3) * WIDTH + f] = d;
        }
    }
}

static void temporal_block(int block, const float *x, float *y)
{
    static const int dilation[] = {1, 2, 5, 5, 2, 1};
    static const int offset[] = {0, 2, 6, 16, 26, 30};
    const TemporalBlock *b = temporal + block;
    int transpose = block >= 3;
    int d = dilation[block];
    int write = (int)state.head[block];
    float (*history)[PLANE] = state.history + offset[block];
    unfold(x, 8, WIDTH, scratch.unfolded);
    pointwise(&b->point1, scratch.unfolded, 24, scratch.point, 16, transpose);
    normalize(&b->bn1, scratch.point, 16, WIDTH, PRELU, b->slope1);
    const float *taps[] = { history[write], history[(write + d) % (2 * d)], scratch.point };
    for (int c = 0; c < 16; ++c) {
        float *out = scratch.depth + c * WIDTH;
        for (int f = 0; f < WIDTH; ++f) out[f] = b->depth.bias[c];
        for (int t = 0; t < 3; ++t) {
            const float *in = taps[t] + c * WIDTH;
            for (int k = 0; k < 3; ++k) {
                int tap = 3 * t + k;
                float w = b->depth.weight[c * 9 + (transpose ? 8 - tap : tap)];
                int first = (k == 0), end = WIDTH - (k == 2);
                for (int f = first; f < end; ++f) out[f] += w * in[f + k - 1];
            }
        }
    }
    memcpy(history[write], scratch.point, sizeof scratch.point);
    state.head[block] = (unsigned)((write + 1) % (2 * d));
    normalize(&b->bn_depth, scratch.depth, 16, WIDTH, PRELU, b->slope_depth);
    pointwise(&b->point2, scratch.depth, 16, scratch.point, 8, transpose);
    normalize(&b->bn2, scratch.point, 8, WIDTH, IDENTITY, NULL);
    float power[8], gates[8];
    for (int c = 0; c < 8; ++c) {
        const float *row = scratch.point + c * WIDTH;
        power[c] = dot(row, row, WIDTH) / WIDTH;
    }
    gru_step(&b->attention, power, 8, state.attention[block], 16);
    linear(&b->gate, state.attention[block], 16, gates, 8);
    for (int c = 0; c < 8; ++c) {
        float gain = sigmoid(gates[c]);
        for (int f = 0; f < WIDTH; ++f) y[(2 * c) * WIDTH + f] = gain * scratch.point[c * WIDTH + f];
        memcpy(y + (2 * c + 1) * WIDTH, x + (8 + c) * WIDTH, WIDTH * sizeof(float));
    }
}

/* Project the RNN outputs, normalize over the entire [33,16] plane,
 * then add to a residual in bin-major layout. */
static void project_residual(const Linear *fc, const Linear *ln, float *residual)
{
    float *projected = scratch.depth;
    float mean = 0, variance = 0;
    for (int f = 0; f < WIDTH; ++f)
        linear(fc, scratch.rnn + f * CHANNELS, CHANNELS, projected + f * CHANNELS, CHANNELS);
    for (int i = 0; i < PLANE; ++i) mean += projected[i];
    mean /= PLANE;
    for (int i = 0; i < PLANE; ++i) {
        float delta = projected[i] - mean;
        variance += delta * delta;
    }
    float scale = 1.0f / sqrtf(variance / PLANE + 1e-8f);
    for (int i = 0; i < PLANE; ++i)
        residual[i] += (projected[i] - mean) * scale * ln->weight[i] + ln->bias[i];
}

static void dual_path(int block, float *features)
{
    const DualPath *dp = duals + block;
    float *bins = scratch.point;
    for (int f = 0; f < WIDTH; ++f)
        for (int c = 0; c < CHANNELS; ++c)
            bins[f * CHANNELS + c] = features[c * WIDTH + f];
    for (int group = 0; group < 2; ++group) {
        for (int reverse = 0; reverse < 2; ++reverse) {
            float hidden[4] = {0};
            for (int t = 0; t < WIDTH; ++t) {
                int f = reverse ? WIDTH - 1 - t : t;
                gru_step(&dp->intra[group][reverse], bins + CHANNELS * f + 8 * group, 8, hidden, 4);
                memcpy(scratch.rnn + CHANNELS * f + 8 * group + 4 * reverse, hidden, sizeof hidden);
            }
        }
    }
    project_residual(&dp->intra_fc, &dp->intra_ln, bins);
    for (int f = 0; f < WIDTH; ++f) {
        for (int group = 0; group < 2; ++group) {
            float *hidden = state.inter[block][f] + 8 * group;
            gru_step(&dp->inter[group], bins + CHANNELS * f + 8 * group, 8, hidden, 8);
            memcpy(scratch.rnn + CHANNELS * f + 8 * group, hidden, 8 * sizeof(float));
        }
    }
    project_residual(&dp->inter_fc, &dp->inter_ln, bins);
    for (int f = 0; f < WIDTH; ++f)
        for (int c = 0; c < CHANNELS; ++c)
            features[c * WIDTH + f] = bins[f * CHANNELS + c];
}

static void add(float *x, const float *skip, int n)
{
    for (int i = 0; i < n; ++i) x[i] += skip[i];
}

void gtcrn_frame(const float real[BINS], const float imag[BINS],
                 float out_real[BINS], float out_imag[BINS])
{
    for (int f = 0; f < BINS; ++f)
        scratch.magnitude[f] = sqrtf(real[f] * real[f] + imag[f] * imag[f] + 1e-12f);
    const float *features[] = { scratch.magnitude, real, imag };
    for (int c = 0; c < 3; ++c) {
        float *mapped = scratch.mapped + c * BANDS;
        memcpy(mapped, features[c], LOW * sizeof(float));
        float *high = mapped + LOW;
        memset(high, 0, (BANDS - LOW) * sizeof(float));
        for (int k = 0; k < HIGH; ++k) {
            int band = W_erb_band[k];
            float sample = features[c][LOW + k];
            high[band] += sample * W_erb_gain[2 * k];
            high[band + 1] += sample * W_erb_gain[2 * k + 1];
        }
    }

    unfold(scratch.mapped, 3, BANDS, scratch.unfolded);
    strided(&convs[0], scratch.unfolded, BANDS, 9, scratch.skip_wide, LOW, CHANNELS, 1, 0);
    strided(&convs[1], scratch.skip_wide, LOW, CHANNELS, scratch.skip[0], WIDTH, CHANNELS, 2, 0);
    for (int i = 0; i < 3; ++i) temporal_block(i, scratch.skip[i], scratch.skip[i + 1]);
    memcpy(scratch.work, scratch.skip[3], sizeof scratch.work);
    dual_path(0, scratch.work);
    dual_path(1, scratch.work);

    /* The temporal block needs its input during shuffling: ping-pong
     * into encoder skip planes whose residuals have already been used. */
    float *x = scratch.work;
    for (int i = 3; i < 6; ++i) {
        float *consumed_skip = scratch.skip[6 - i];
        add(x, consumed_skip, PLANE);
        temporal_block(i, x, consumed_skip);
        x = consumed_skip;
    }
    add(x, scratch.skip[0], PLANE);
    strided(&convs[2], x, WIDTH, CHANNELS, scratch.wide, LOW, CHANNELS, 2, 1);
    add(scratch.wide, scratch.skip_wide, WIDE);
    strided(&convs[3], scratch.wide, LOW, CHANNELS, scratch.mapped, BANDS, 2, 1, 1);
    for (int f = 0; f < BINS; ++f) {
        float mr, mi;
        if (f < LOW) {
            mr = scratch.mapped[f];
            mi = scratch.mapped[BANDS + f];
        } else {
            int k = f - LOW;
            const float *band = scratch.mapped + LOW + W_erb_band[k];
            const float *gain = W_erb_gain + 2 * k;
            mr = band[0] * gain[0] + band[1] * gain[1];
            mi = band[BANDS] * gain[0] + band[BANDS + 1] * gain[1];
        }
        float r = real[f], i = imag[f];
        out_real[f] = r * mr - i * mi;
        out_imag[f] = i * mr + r * mi;
    }
}
