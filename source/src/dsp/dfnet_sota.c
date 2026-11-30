#include "dsp/dfnet_sota.h"

#include <math.h>
#include <string.h>
#include "dsp/simd.h"

#define FEAT_SCALE 480.0f

static inline float sigm(float x) { return 1.0f / (1.0f + expf(-x)); }
static inline float silu(float x) { return x / (1.0f + expf(-x)); }

static int gn_groups(int ch)
{
    int g = ch < 8 ? ch : 8;
    while (g > 1 && ch % g != 0) g--;
    return g;
}

int vf_sota_init(VfSota *n, const VfSotaWeights *w)
{
    memset(n, 0, sizeof *n);
    if (!w || w->V != VF_SOTA_V || w->nb != VF_SOTA_NB || w->D != VF_SOTA_D ||
        w->F_lat != VF_SOTA_FLAT || w->dp_ch != VF_SOTA_DPCH || w->enc_ch != VF_SOTA_ENCH ||
        w->dp_blocks != VF_SOTA_BLOCKS || w->h_erb != VF_SOTA_HERB || w->h_df != VF_SOTA_HDF ||
        w->order != VF_SOTA_ORDER)
        return -1;
    n->w = w;
    (void)vf_simd_avx2();
    return 0;
}

void vf_sota_reset(VfSota *n)
{
    memset(n->h_dp, 0, sizeof n->h_dp);
    memset(n->h_erb, 0, sizeof n->h_erb);
    memset(n->c1, 0, sizeof n->c1);
    memset(n->c2, 0, sizeof n->c2);
    memset(n->c3, 0, sizeof n->c3);
    memset(n->h_df, 0, sizeof n->h_df);
    memset(n->hist_re, 0, sizeof n->hist_re);
    memset(n->hist_im, 0, sizeof n->hist_im);
}

static void layer_norm(float *y, const float *x, const VfNormWeights *nw, int C)
{
    float mu = 0.0f;
    for (int c = 0; c < C; c++) mu += x[c];
    mu /= (float)C;
    float var = 0.0f;
    for (int c = 0; c < C; c++) { const float d = x[c] - mu; var += d * d; }
    const float inv = 1.0f / sqrtf(var / (float)C + 1e-5f);
    for (int c = 0; c < C; c++) y[c] = (x[c] - mu) * inv * nw->w[c] + nw->b[c];
}

static void group_norm_silu(float *x, const VfNormWeights *nw, int C, int Fq)
{
    const int G = gn_groups(C), cg = C / G, N = cg * Fq;
    for (int g = 0; g < G; g++) {
        const int c0 = g * cg;
        float mu = 0.0f;
        for (int c = 0; c < cg; c++) {
            const float *row = x + (long)(c0 + c) * Fq;
            for (int f = 0; f < Fq; f++) mu += row[f];
        }
        mu /= (float)N;
        float var = 0.0f;
        for (int c = 0; c < cg; c++) {
            const float *row = x + (long)(c0 + c) * Fq;
            for (int f = 0; f < Fq; f++) { const float d = row[f] - mu; var += d * d; }
        }
        const float inv = 1.0f / sqrtf(var / (float)N + 1e-5f);
        for (int c = 0; c < cg; c++) {
            const float gw = nw->w[c0 + c], gb = nw->b[c0 + c];
            float *row = x + (long)(c0 + c) * Fq;
            for (int f = 0; f < Fq; f++) row[f] = silu((row[f] - mu) * inv * gw + gb);
        }
    }
}

static void qdense(float *y, const VfQMat *M, const float *b, const float *x)
{
    const int rows = M->rows, cols = M->cols;
    for (int r = 0; r < rows; r++)
        y[r] = M->sc[r] * vf_dot_i8(M->q + (long)r * cols, x, cols) + b[r];
}

static void qgru_step(VfSota *n, float *h, const float *x, const VfGruWeights *g)
{
    const int H = g->whh.cols;
    qdense(n->gi, &g->wih, g->bih, x);
    qdense(n->gh, &g->whh, g->bhh, h);
    for (int i = 0; i < H; i++) {
        const float r = sigm(n->gi[i] + n->gh[i]);
        const float z = sigm(n->gi[H + i] + n->gh[H + i]);
        const float c = tanhf(n->gi[2 * H + i] + r * n->gh[2 * H + i]);
        h[i] = (1.0f - z) * c + z * h[i];
    }
}

static void conv1d_k1(float *out, const float *in, int cin, int lin, const float *w, const float *b, int cout)
{
    for (int o = 0; o < cout; o++) {
        const float *wo = w + (long)o * cin;
        float *yo = out + (long)o * lin;
        for (int j = 0; j < lin; j++) yo[j] = b[o];
        for (int c = 0; c < cin; c++) vf_axpy(yo, in + (long)c * lin, wo[c], lin);
    }
}

static void conv1d_k3(float *out, const float *in, int cin, int lin, const float *w, const float *b, int cout)
{
    for (int o = 0; o < cout; o++) {
        float *yo = out + (long)o * lin;
        for (int j = 0; j < lin; j++) yo[j] = b[o];
        for (int c = 0; c < cin; c++) {
            const float *wk = w + ((long)o * cin + c) * 3;
            const float *xc = in + (long)c * lin;
            if (lin > 1) {
                vf_axpy(yo + 1, xc, wk[0], lin - 1);
                vf_axpy(yo, xc + 1, wk[2], lin - 1);
            }
            vf_axpy(yo, xc, wk[1], lin);
        }
    }
}

static void convt1d_k3_s2(float *out, const float *in, int cin, int lin, const float *w, const float *b, int cout)
{
    const int lout = 2 * lin;
    for (int o = 0; o < cout; o++) {
        float *yo = out + (long)o * lout;
        for (int j = 0; j < lout; j++) yo[j] = b[o];
    }
    for (int c = 0; c < cin; c++) {
        const float *xc = in + (long)c * lin;
        for (int o = 0; o < cout; o++) {
            const float *wk = w + ((long)c * cout + o) * 3;
            float *yo = out + (long)o * lout;
            for (int i = 0; i < lin; i++) {
                const float v = xc[i];
                const int j0 = 2 * i - 1;
                if (j0 >= 0) yo[j0] += wk[0] * v;
                yo[j0 + 1] += wk[1] * v;
                if (j0 + 2 < lout) yo[j0 + 2] += wk[2] * v;
            }
        }
    }
}

static void causal_conv2d_block(VfSota *n, float *out, float *cache, const float *in,
                                int cin, int cout, int fin, const VfCausalConv2dWeights *cw)
{
    const int fout = fin / 2;
    for (int o = 0; o < cout; o++) {
        float *yo = out + (long)o * fout;
        for (int j = 0; j < fout; j++) yo[j] = cw->conv_b[o];
        for (int c = 0; c < cin; c++) {
            const float *w0 = cw->conv_w + ((long)o * cin + c) * 6;
            const float *w1 = w0 + 3;
            const float *p0 = cache + (long)c * fin;
            const float *p1 = in + (long)c * fin;
            for (int j = 0; j < fout; j++) {
                float s = 0.0f;
                const int base = 2 * j - 1;
                if (base >= 0) s += w0[0] * p0[base] + w1[0] * p1[base];
                s += w0[1] * p0[base + 1] + w1[1] * p1[base + 1];
                if (base + 2 < fin) s += w0[2] * p0[base + 2] + w1[2] * p1[base + 2];
                yo[j] += s;
            }
        }
    }
    memcpy(cache, in, (size_t)((long)cin * fin) * sizeof(float));
    group_norm_silu(out, &cw->norm1, cout, fout);
    conv1d_k3(n->conv_tmp, out, cout, fout, cw->ref_w, cw->ref_b, cout);
    group_norm_silu(n->conv_tmp, &cw->norm2, cout, fout);
    const int tot = cout * fout;
    for (int i = 0; i < tot; i++) out[i] += n->conv_tmp[i];
}

float vf_sota_step(VfSota *n, const float *re, const float *im, float floor_lin, float *yr, float *yi)
{
    const VfSotaWeights *w = n->w;
    const int V = w->V, nb = w->nb, D = w->D, F_lat = w->F_lat, C = w->dp_ch, E = w->enc_ch, order = w->order;

    /* --- 1. Feature extraction: ERB log10 band power + compressed complex low bins --- */
    for (int j = 0; j < nb; j++) n->band[j] = 0.0f;
    for (int k = 0; k < V; k++) {
        const float p = re[k] * re[k] + im[k] * im[k];
        vf_axpy(n->band, w->erb_fwd + (long)k * nb, p, nb);
    }
    for (int j = 0; j < nb; j++)
        n->fa[j] = (log10f(n->band[j] / FEAT_SCALE + 1e-10f) - w->mean[j]) / w->std_[j];

    const float exp_k = 0.5f * (w->compress - 1.0f);
    for (int k = 0; k < D; k++) {
        const float p = re[k] * re[k] + im[k] * im[k];
        const float mag = sqrtf(p + 1e-12f);
        const float sc = powf(p + 1e-12f, exp_k);
        n->fine_in[k] = re[k] * sc;
        n->fine_in[D + k] = im[k] * sc;
        n->fine_in[2 * D + k] = log10f(mag + 1e-6f);
    }

    /* --- 2a. ERB branch: Conv1d+GN+SiLU x2 -> Linear(nb -> F_lat) --- */
    conv1d_k3(n->e1, n->fa, 1, nb, w->erb_c1.w, w->erb_c1.b, E);
    group_norm_silu(n->e1, &w->erb_c1.gn, E, nb);
    conv1d_k3(n->e2, n->e1, E, nb, w->erb_c2.w, w->erb_c2.b, C);
    group_norm_silu(n->e2, &w->erb_c2.gn, C, nb);
    for (int c = 0; c < C; c++) {
        const float *ec = n->e2 + (long)c * nb;
        for (int f = 0; f < F_lat; f++)
            n->x[f * C + c] = vf_dot(w->erb_to_lat_w + (long)f * nb, ec, nb) + w->erb_to_lat_b[f];
    }

    /* --- 2b. Complex Fine branch: 3x CausalConv2dBlock + fuse into x[F_lat][C] --- */
    causal_conv2d_block(n, n->s1, n->c1, n->fine_in, 3, E, D, &w->fine1);
    causal_conv2d_block(n, n->s2, n->c2, n->s1, E, 2 * E, D / 2, &w->fine2);
    causal_conv2d_block(n, n->s3, n->c3, n->s2, 2 * E, C, D / 4, &w->fine3);
    for (int f = 0; f < F_lat; f++)
        for (int c = 0; c < C; c++)
            n->x[f * C + c] += n->s3[(long)c * F_lat + f];

    /* --- 3. Causal Dual-Path Time-Frequency Backbone (4 blocks) --- */
    const int H2 = C / 2;
    float tmp[VF_SOTA_DPCH], hfw[VF_SOTA_DPCH / 2], hbw[VF_SOTA_DPCH / 2];
    for (int b = 0; b < w->dp_blocks; b++) {
        const VfDualPathWeights *blk = &w->blocks[b];

        /* Frequency path: LayerNorm -> BiGRU over F_lat -> Linear + residual */
        for (int f = 0; f < F_lat; f++)
            layer_norm(n->z + f * C, n->x + f * C, &blk->freq_norm, C);
        memset(hfw, 0, sizeof hfw);
        for (int f = 0; f < F_lat; f++) {
            qgru_step(n, hfw, n->z + f * C, &blk->freq_gru_fw);
            memcpy(n->z2 + f * C, hfw, (size_t)H2 * sizeof(float));
        }
        memset(hbw, 0, sizeof hbw);
        for (int f = F_lat - 1; f >= 0; f--) {
            qgru_step(n, hbw, n->z + f * C, &blk->freq_gru_bw);
            memcpy(n->z2 + f * C + H2, hbw, (size_t)H2 * sizeof(float));
        }
        for (int f = 0; f < F_lat; f++) {
            qdense(tmp, &blk->freq_proj_w, blk->freq_proj_b, n->z2 + f * C);
            for (int c = 0; c < C; c++) n->x[f * C + c] += tmp[c];
        }

        /* Time path: LayerNorm -> causal GRU per F_lat slot -> Linear + residual */
        for (int f = 0; f < F_lat; f++) {
            layer_norm(n->z + f * C, n->x + f * C, &blk->time_norm, C);
            float *ht = n->h_dp[b] + f * C;
            qgru_step(n, ht, n->z + f * C, &blk->time_gru);
            qdense(tmp, &blk->time_proj_w, blk->time_proj_b, ht);
            for (int c = 0; c < C; c++) n->x[f * C + c] += tmp[c];
        }

        /* Channel FFN: LayerNorm -> Linear(C->2C) -> SiLU -> Linear(2C->C) + residual */
        for (int f = 0; f < F_lat; f++) {
            layer_norm(n->z + f * C, n->x + f * C, &blk->ffn_norm, C);
            qdense(n->ffn_mid, &blk->ffn_w1, blk->ffn_b1, n->z + f * C);
            for (int i = 0; i < 2 * C; i++) n->ffn_mid[i] = silu(n->ffn_mid[i]);
            qdense(tmp, &blk->ffn_w2, blk->ffn_b2, n->ffn_mid);
            for (int c = 0; c < C; c++) n->x[f * C + c] += tmp[c];
        }
    }

    /* --- 4. Stage 1: Full-band ERB gains + VAD --- */
    qdense(n->q_erb, &w->erb_in_w, w->erb_in_b, n->x);
    for (int i = 0; i < w->h_erb; i++) n->q_erb[i] = silu(n->q_erb[i]);
    qgru_step(n, n->h_erb, n->q_erb, &w->erb_gru);

    memcpy(n->erb_cat, n->h_erb, (size_t)w->h_erb * sizeof(float));
    float *skip_dst = n->erb_cat + w->h_erb;
    conv1d_k1(skip_dst, n->e2, C, nb, w->erb_skip_w, w->erb_skip_b, E);
    for (int i = 0; i < E * nb; i++) skip_dst[i] = silu(skip_dst[i]);

    qdense(n->erb_h256, &w->out_erb_w1, w->out_erb_b1, n->erb_cat);
    for (int i = 0; i < 256; i++) n->erb_h256[i] = silu(n->erb_h256[i]);
    qdense(n->gb, &w->out_erb_w2, w->out_erb_b2, n->erb_h256);
    for (int j = 0; j < nb; j++) n->gb[j] = sigm(n->gb[j]);

    /* VAD head: mean over F_lat -> Linear(96->48) -> SiLU -> Linear(48->1) -> sigmoid */
    memset(tmp, 0, sizeof tmp);
    for (int f = 0; f < F_lat; f++)
        for (int c = 0; c < C; c++) tmp[c] += n->x[f * C + c];
    for (int c = 0; c < C; c++) tmp[c] /= (float)F_lat;
    float vad_h[VF_SOTA_DPCH / 2], vad_out[1];
    qdense(vad_h, &w->out_vad_w1, w->out_vad_b1, tmp);
    for (int i = 0; i < H2; i++) vad_h[i] = silu(vad_h[i]);
    qdense(vad_out, &w->out_vad_w2, w->out_vad_b2, vad_h);
    const float vad = sigm(vad_out[0]);

    /* Apply Stage-1 ERB gains across all 481 bins (full-band 0..24 kHz) */
    for (int k = 0; k < V; k++) {
        float g = 0.0f;
        for (int j = 0; j < nb; j++) g += n->gb[j] * w->erb_inv[(long)j * V + k];
        if (g < floor_lin) g = floor_lin;
        n->y1r[k] = re[k] * g;
        n->y1i[k] = im[k] * g;
    }

    /* --- 5. Stage 2: Complex Multi-Frame Deep Filter U-Net Decoder --- */
    qdense(n->q_erb, &w->df_in_w, w->df_in_b, n->x);
    for (int i = 0; i < w->h_df; i++) n->q_erb[i] = silu(n->q_erb[i]);
    qgru_step(n, n->h_df, n->q_erb, &w->df_gru);
    qdense(n->z, &w->df_out_w, w->df_out_b, n->h_df);

    /* d_buf = [d (C x F_lat), s3 (C x F_lat)] -> [2*C x F_lat] */
    for (int c = 0; c < C; c++)
        for (int f = 0; f < F_lat; f++)
            n->d_buf[(long)c * F_lat + f] = n->x[f * C + c] + n->z[f * C + c];
    memcpy(n->d_buf + (long)C * F_lat, n->s3, (size_t)((long)C * F_lat) * sizeof(float));

    /* dec3 (1x1: 2C->C) -> up1 (ConvT: C->2E, 24->48) */
    conv1d_k1(n->d_buf2, n->d_buf, 2 * C, F_lat, w->dec3.w, w->dec3.b, C);
    group_norm_silu(n->d_buf2, &w->dec3.gn, C, F_lat);
    convt1d_k3_s2(n->d_buf, n->d_buf2, C, F_lat, w->up1.w, w->up1.b, 2 * E);
    group_norm_silu(n->d_buf, &w->up1.gn, 2 * E, 2 * F_lat);

    /* concat s2 (2E x 48) -> dec2 (k=3: 4E->2E) -> up2 (ConvT: 2E->E, 48->96) */
    memcpy(n->d_buf + (long)(2 * E) * (2 * F_lat), n->s2, (size_t)((long)(2 * E) * (2 * F_lat)) * sizeof(float));
    conv1d_k3(n->d_buf2, n->d_buf, 4 * E, 2 * F_lat, w->dec2.w, w->dec2.b, 2 * E);
    group_norm_silu(n->d_buf2, &w->dec2.gn, 2 * E, 2 * F_lat);
    convt1d_k3_s2(n->d_buf, n->d_buf2, 2 * E, 2 * F_lat, w->up2.w, w->up2.b, E);
    group_norm_silu(n->d_buf, &w->up2.gn, E, 4 * F_lat);

    /* concat s1 (E x 96) -> dec1 (k=3: 2E->E) -> up3 (ConvT: E->E, 96->192) -> df_head (k=3: E->2*order) */
    memcpy(n->d_buf + (long)E * (4 * F_lat), n->s1, (size_t)((long)E * (4 * F_lat)) * sizeof(float));
    conv1d_k3(n->d_buf2, n->d_buf, 2 * E, 4 * F_lat, w->dec1.w, w->dec1.b, E);
    group_norm_silu(n->d_buf2, &w->dec1.gn, E, 4 * F_lat);
    convt1d_k3_s2(n->d_buf, n->d_buf2, E, 4 * F_lat, w->up3.w, w->up3.b, E);
    group_norm_silu(n->d_buf, &w->up3.gn, E, D);
    conv1d_k3(n->taps, n->d_buf, E, D, w->df_head_w, w->df_head_b, 2 * order);
    for (int i = 0; i < 2 * order * D; i++) n->taps[i] = tanhf(n->taps[i]);

    /* --- 6. Apply 5-tap complex deep filter on bins 0..D-1 --- */
    for (int k = 0; k < D; k++) {
        float ar = n->y1r[k], ai = n->y1i[k];
        for (int i = 0; i < order; i++) {
            const float sr = i == 0 ? n->y1r[k] : n->hist_re[(order - 1 - i) * D + k];
            const float si = i == 0 ? n->y1i[k] : n->hist_im[(order - 1 - i) * D + k];
            const float cr = n->taps[i * D + k], ci = n->taps[(order + i) * D + k];
            ar += cr * sr - ci * si;
            ai += cr * si + ci * sr;
        }
        yr[k] = ar;
        yi[k] = ai;
    }
    for (int k = D; k < V; k++) { yr[k] = n->y1r[k]; yi[k] = n->y1i[k]; }

    /* Shift complex history buffer */
    for (int j = 0; j + 1 < order - 1; j++) {
        memcpy(n->hist_re + (long)j * D, n->hist_re + (long)(j + 1) * D, (size_t)D * sizeof(float));
        memcpy(n->hist_im + (long)j * D, n->hist_im + (long)(j + 1) * D, (size_t)D * sizeof(float));
    }
    memcpy(n->hist_re + (long)(order - 2) * D, n->y1r, (size_t)D * sizeof(float));
    memcpy(n->hist_im + (long)(order - 2) * D, n->y1i, (size_t)D * sizeof(float));
    return vad;
}
