/*****************************************************************************/
/*
 * Digital Subband Video 2
 *   DSV-2
 *
 *     -
 *    =--  2024-2026 EMMIR
 *   ==---  Envel Graphics
 *  ===----
 *
 *   GitHub : https://github.com/LMP88959
 *   YouTube: https://www.youtube.com/@EMMIR_KC/videos
 *   Discord: https://discord.com/invite/hdYctSmyQJ
 */
/*****************************************************************************/

#include "dsv_internal.h"

#define IS_P    (fm->isP)
#define IS_LUMA (fm->cur_plane == 0)
#define ALL_FEASIBLE_LEVELS (l >= 1 && l <= (lvls - 2) && (sw > 1 && sh > 1))
#define LLI_CONDITION  (IS_LUMA  && !IS_P && (l == 3 || l == 4))
#define L2A_CONDITION  (IS_LUMA  && !IS_P && (l == 2))
#define CC_CONDITION   (!IS_LUMA && !IS_P && ALL_FEASIBLE_LEVELS)
#define L1_CONDITION   (IS_LUMA  && !IS_P && (l == 1))

/* overflow safety */
#define OVF_SAFETY_CONDITION (l >= 5 && !fm->params->lossless)

/* C.3 Subband Transforms
 *
 * P frames are exclusively Haar
 * I frames have some non-Haar filters.
 *    - the highest frequency level of the luma plane uses the
 *        Asymmetric Subband Filter.
 *    - the second highest frequency level of the luma plane has
 *        support for adaptive filtering.
 *    - the third and fourth highest frequency levels of the luma plane do not use Haar.
 *    - chroma is mostly non-Haar.
 *
 * The second level is very important psychovisually. It is the 'bridge' between
 * blurry and sharp and should be preserved and emphasized as much as possible.
 */

static void
cpysub(DSV_SBC *dst, DSV_SBC *src, unsigned w, unsigned h, unsigned stride)
{
    unsigned i;

    if (stride == w) { /* the full image: the most important case with the most data being transferred */
        memcpy(dst, src, w * h * sizeof(DSV_SBC));
        return;
    }
    w *= sizeof(DSV_SBC);
    for (i = 0; i < h; i++) {
        memcpy(dst, src, w);
        src += stride;
        dst += stride;
    }
}

/* C.3 Rounding Division */
static int
rounded_div(int v, int d)
{
    return (v + (v < 0 ? -(d / 2) : (d / 2))) / d;
}

static int
truncated_div(int v, int d)
{
    return v / d;
}

#define select_div(v, d, trunc) ((trunc) ? truncated_div(v, d) : rounded_div(v, d))

/* pos/neg reflect */
#define RP(i, n, s) (((i) >= (n) ? (2 * (n) - (i) - 2) : (i)) * (s))
#define RN(i, s) (((i) < 0 ? -(i) : (i)) * (s))
#define RNP(i, n, s) ((i) < 0 ? RN((i), (s)) : RP((i), (n), (s)))

#define IN_BOUNDS(index, length) ((unsigned)(index) < (unsigned)(length))

#define LOOP_SUMDIV(beg, end, dst, op, src0, src1, div) do {         \
        for (x = (beg); x < (end); x++) {                            \
            (dst)[x] op truncated_div((src0)[x] + (src1)[x], div);   \
        }                                                            \
    } while (0)

#define FWD_FILTER_ROW(dstp, srcp, width, l_end, h_beg, scaleL, scaleH)                                   \
    do {                                                                                                  \
        for (x = 0; x < (l_end); x++) {                                                                   \
            srcp[x] = dstp[x * 2];                                                                        \
            srcp[x + (h_beg)] = dstp[x * 2 + 1];                                                          \
        }                                                                                                 \
        if ((width) & 1) {                                                                                \
            srcp[x] = dstp[x * 2];                                                                        \
        }                                                                                                 \
        for (x = 0; x < (h_beg - 1); x++) {                                                               \
            dstp[(h_beg) + x] = srcp[(h_beg) + x] + truncated_div(-(srcp[x] + srcp[x + 1]), 2);           \
        }                                                                                                 \
        if (!((width) & 1)) {                                                                             \
            dstp[(h_beg) + x] = srcp[(h_beg) + x] - srcp[x];                                              \
        }                                                                                                 \
        dstp[0] = (srcp[0] + truncated_div(dstp[(h_beg)], 2)) * (scaleL);                                 \
        for (x = 1; x < (l_end); x++) {                                                                   \
            dstp[x] = (srcp[x] + truncated_div(dstp[(h_beg) + x - 1] + dstp[(h_beg) + x], 4)) * (scaleL); \
        }                                                                                                 \
        if ((width) & 1) {                                                                                \
            dstp[(l_end)] = (srcp[(l_end)] + truncated_div(dstp[(h_beg) + (l_end) - 1], 2)) * (scaleL);   \
        }                                                                                                 \
        for (x = (h_beg); x < (width); x++) {                                                             \
            dstp[x] *= (scaleH);                                                                          \
        }                                                                                                 \
    } while (0)

#define INV_FILTER_ROW(dstp, srcp, width, l_end, h_beg, scaleL, scaleH, trunc)   \
    do {                                                                         \
        for (x = 0; x < (l_end); x++) {                                          \
            srcp[x * 2] = select_div(dstp[x], (scaleL), (trunc));                \
            srcp[x * 2 + 1] = select_div(dstp[x + (h_beg)], (scaleH), (trunc));  \
        }                                                                        \
        if ((width) & 1) {                                                       \
            srcp[x * 2] = select_div(dstp[x], (scaleL), (trunc));                \
        }                                                                        \
        dstp[0] = srcp[0] - truncated_div(srcp[1], 2);                           \
        for (x = 2; x < (width) - 1; x += 2) {                                   \
            dstp[x] = srcp[x] - truncated_div(srcp[x - 1] + srcp[x + 1], 4);     \
            dstp[x - 1] = srcp[x - 1] + truncated_div(dstp[x - 2] + dstp[x], 2); \
        }                                                                        \
        if ((width) & 1) {                                                       \
            dstp[x] = srcp[x] - truncated_div(srcp[x - 1], 2);                   \
            dstp[x - 1] = srcp[x - 1] + truncated_div(dstp[x - 2] + dstp[x], 2); \
        } else {                                                                 \
            dstp[x - 1] = srcp[x - 1] + dstp[x - 2];                             \
        }                                                                        \
    } while (0)

/* faster 2D DWT that takes better advantage of cache locality */
#define FWD_FILTER_LVL(src_img, line_tmp, tmp_img, width, height, stride, scaleL, scaleH) \
    do {                                                                                  \
        DSV_SBC *img = (src_img);                                                         \
        DSV_SBC *line = (line_tmp);                                                       \
        DSV_SBC *tmp = (tmp_img);                                                         \
        int l_end = (width) >> 1;                                                         \
        int h_beg = ((width) + 1) >> 1;                                                   \
        int n_lo = ((height) + 1) >> 1;                                                   \
        int x, y;                                                                         \
        DSV_SBC *r0, *r1, *r2, *r3;                                                       \
        r0 = img + RN(-3, stride);                                                        \
        r1 = img + RN(-2, stride);                                                        \
        for (y = -2; y < (height); y += 2) {                                              \
            r2 = img + RNP(y + 1, height, stride);                                        \
            r3 = img + RNP(y + 2, height, stride);                                        \
            if (IN_BOUNDS(y + 1, height)) {                                               \
                FWD_FILTER_ROW(r2, line, width, l_end, h_beg, scaleL, scaleH);            \
            }                                                                             \
            if (IN_BOUNDS(y + 2, height)) {                                               \
                FWD_FILTER_ROW(r3, line, width, l_end, h_beg, scaleL, scaleH);            \
            }                                                                             \
            if (IN_BOUNDS(y + 1, height)) {                                               \
                LOOP_SUMDIV(0, width, r2, -=, r1, r3, 2);                                 \
            }                                                                             \
            if (IN_BOUNDS(y + 0, height)) {                                               \
                LOOP_SUMDIV(0, width, r1, +=, r0, r2, 4);                                 \
            }                                                                             \
            r0 = r2;                                                                      \
            r1 = r3;                                                                      \
        }                                                                                 \
        for (y = 0; y < n_lo; y++) {                                                      \
            DSV_SBC *srcp = img + (2 * y) * (stride);                                     \
            DSV_SBC *dstp = tmp + y * (width);                                            \
            for (x = 0; x < (width); x++) {                                               \
                dstp[x] = srcp[x] * (scaleL);                                             \
            }                                                                             \
        }                                                                                 \
        for (y = 0; y < (height) / 2; y++) {                                              \
            DSV_SBC *srcp = img + (2 * y + 1) * (stride);                                 \
            DSV_SBC *dstp = tmp + (n_lo + y) * (width);                                   \
            for (x = 0; x < (width); x++) {                                               \
                dstp[x] = srcp[x] * (scaleH);                                             \
            }                                                                             \
        }                                                                                 \
        for (y = 0; y < (height); y++) {                                                  \
            memcpy(img + y * (stride), tmp + y * (width), (width) * sizeof(*tmp));        \
        }                                                                                 \
    } while (0)

#define INV_FILTER_LVL(src_img, tmp_line, tmp_img, width, height, stride, scaleL, scaleH, trunc) \
    do {                                                                                         \
        DSV_SBC *img = (src_img);                                                                \
        DSV_SBC *line = (tmp_line);                                                              \
        DSV_SBC *tmp = (tmp_img);                                                                \
        int l_end = (width) >> 1;                                                                \
        int h_beg = ((width) + 1) >> 1;                                                          \
        int n_lo = ((height) + 1) >> 1;                                                          \
        int x, y;                                                                                \
        DSV_SBC *r0, *r1, *r2, *r3;                                                              \
        for (y = 0; y < n_lo; y++) {                                                             \
            DSV_SBC *srcp = img + y * (stride);                                                  \
            DSV_SBC *dstp = tmp + (2 * y) * (width);                                             \
            for (x = 0; x < (width); x++) {                                                      \
                dstp[x] = select_div(srcp[x], (scaleL), (trunc));                                \
            }                                                                                    \
        }                                                                                        \
        for (y = 0; y < (height) / 2; y++) {                                                     \
            DSV_SBC *srcp = img + (n_lo + y) * (stride);                                         \
            DSV_SBC *dstp = tmp + (2 * y + 1) * (width);                                         \
            for (x = 0; x < (width); x++) {                                                      \
                dstp[x] = select_div(srcp[x], (scaleH), (trunc));                                \
            }                                                                                    \
        }                                                                                        \
        for (y = 0; y < (height); y++) {                                                         \
            memcpy(img + y * (stride), tmp + y * (width), (width) * sizeof(*tmp));               \
        }                                                                                        \
        r0 = img + RN(-2, stride);                                                               \
        r1 = img + RN(-1, stride);                                                               \
        for (y = -1; y <= (height); y += 2) {                                                    \
            r2 = img + RNP(y + 1, height, stride);                                               \
            r3 = img + RNP(y + 2, height, stride);                                               \
            if (y + 1 < (height)) {                                                              \
                LOOP_SUMDIV(0, width, r2, -=, r1, r3, 4);                                        \
            }                                                                                    \
            if (IN_BOUNDS(y, height)) {                                                          \
                LOOP_SUMDIV(0, width, r1, +=, r0, r2, 2);                                        \
            }                                                                                    \
            if (IN_BOUNDS(y - 1, height)) {                                                      \
                INV_FILTER_ROW(r0, line, width, l_end, h_beg, scaleL, scaleH, trunc);            \
            }                                                                                    \
            if (IN_BOUNDS(y, height)) {                                                          \
                INV_FILTER_ROW(r1, line, width, l_end, h_beg, scaleL, scaleH, trunc);            \
            }                                                                                    \
            r0 = r2;                                                                             \
            r1 = r3;                                                                             \
        }                                                                                        \
    } while (0)

/* filter defines, 'x' means any character
 *
 * filters for L2 and greater are of the form:
 * [ 1, xx0, CENTER_SAMPLE, xx0, 1 ]
 *
 * xx0 = main filter coefficient
 * xxS = filter normalization shift
 * xxA = filter rounding addition
 */

/* a poor filter with heavy ringing actually gives us benefits
 * with regard to perceptual quality for natural images by
 * giving the image noise around high frequency details --
 * preserving them better while also creating a general illusion of detail */

/* L2 ringing filter */
#define R20 3
#define R2S 3
#define R2A (1 << (R2S - 1))

/* L2 standard filter */
#define S20 9
#define S2S 5
#define S2A (1 << (S2S - 1))

/* scaling + reordering coefficients from LHLHLHLH to LLLLHHHH */
#define SCALE_PACK(in, out, scaleL, scaleH, n, si, so)      \
  for (i = 0; i < even_n; i += 2) {                         \
      out[(i +    0) / 2 * so] = in[(i + 0) * si] * scaleL; \
      out[(i + half) / 2 * so] = in[(i + 1) * si] * scaleH; \
  }                                                         \
  if (n & 1) {                                              \
      out[(n - 1) / 2 * so] = in[(n - 1) * si] * scaleL;    \
  }

#define UNSCALE_UNPACK(in, out, scaleL, scaleH, n, si, so, trunc)             \
  for (i = 0; i < even_n; i += 2) {                                           \
      out[(i + 0) * so] = select_div(in[(i +    0) / 2 * si], scaleL, trunc); \
      out[(i + 1) * so] = select_div(in[(i + half) / 2 * si], scaleH, trunc); \
  }                                                                           \
  if (n & 1) {                                                                \
      out[(n - 1) * so] = select_div(in[(n - 1) / 2 * si], scaleL, trunc);    \
  }

/* simple 3 tap low/high pass filters */
#define DO_SIMPLE_HI(v, op, s)                                                \
  for (i = 1; i < n - 1; i += 2) {                                            \
      v[i * s] op truncated_div(v[(i - 1) * s] + v[(i + 1) * s], 2);          \
  }                                                                           \
  if (!(n & 1)) {                                                             \
      v[(n - 1) * s] op v[(n - 2) * s];                                       \
  }

/* 5 tap low/high pass filters with/without adaptive ringing */
#define MAKE_5_TAP(v, C0, CA, CS, op, s)            \
  v[i * s] op truncated_div(-v[RN(i - 3, s)] +      \
          C0 * (v[(i - 1) * s] + v[(i + 1) * s]) -  \
                v[RP(i + 3, n, s)], (1 << CS))

#define DO_5_TAP_LO_A(v, C0, CA, CS, R0, RA, RS, op, s)             \
  delta *= 2;                                                       \
  v[0] op truncated_div(v[s], 2);                                   \
  for (i = 2; i < even_n; i += 2) {                                 \
      int bv = sb[(sbp >> DSV_BLOCK_INTERP_P) * sbs];               \
      if (bv & DSV_IS_RINGING) {                                    \
          MAKE_5_TAP(v, R0, RA, RS, op, s);                         \
      } else {                                                      \
          MAKE_5_TAP(v, C0, CA, CS, op, s);                         \
      }                                                             \
      sbp += delta;                                                 \
  }

/* Filter coefficients for this encoder's ASF analysis implementation.
 * These coefficients and forward filtering methods can be unique to each
 * encoder since the decoder simply does a 3-tap synthesis. */
/* 16*(-1,2,6,2,-1) and 32*(-1,2,-1) (same as normal LeGall-Tabatabai 5/3) */
#define LPF_VHI_A 96
#define LPF_VHI_B 32
#define LPF_VHI_C 16
#define LPF_VHI_D 0
#define LPF_VHI_E 0

#define HPF_VHI_A 64
#define HPF_VHI_B 32
#define HPF_VHI_C 0
#define HPF_VHI_D 0
#define HPF_VHI_E 0

/* low pass coeffs for different quality ranges */
#define LPF_HI_A 96
#define LPF_HI_B 33
#define LPF_HI_C 16
#define LPF_HI_D 1
#define LPF_HI_E 0

#define LPF_MHI_A 98
#define LPF_MHI_B 33
#define LPF_MHI_C 17
#define LPF_MHI_D 1
#define LPF_MHI_E 0

#define LPF_MED_A 98
#define LPF_MED_B 34
#define LPF_MED_C 17
#define LPF_MED_D 2
#define LPF_MED_E 0

#define LPF_MLO_A 100
#define LPF_MLO_B 37
#define LPF_MLO_C 19
#define LPF_MLO_D 5
#define LPF_MLO_E 1

#define LPF_LO_A 100
#define LPF_LO_B 38
#define LPF_LO_C 19
#define LPF_LO_D 6
#define LPF_LO_E 1

#define LPF_VLO_A 100
#define LPF_VLO_B 39
#define LPF_VLO_C 19
#define LPF_VLO_D 7
#define LPF_VLO_E 1

#define HPF_GEN_A 66
#define HPF_GEN_B 32
#define HPF_GEN_C 1
#define HPF_GEN_D 0
#define HPF_GEN_E 0

#define ASFNORM 7

#define ASF_A_LO(i, vs, s, coef)                                      \
                  (coef##A *  vs[RN(i + 0, s)]                        \
                 + coef##B * (vs[RN(i - 1, s)] + vs[RP(i + 1, n, s)]) \
                 - coef##C * (vs[RN(i - 2, s)] + vs[RP(i + 2, n, s)]) \
                 - coef##D * (vs[RN(i - 3, s)] + vs[RP(i + 3, n, s)]) \
                 + coef##E * (vs[RN(i - 4, s)] + vs[RP(i + 4, n, s)]))

#define ASF_A_HI(i, vs, s, coef)                                      \
                  (coef##A *  vs[RN(i + 0, s)]                        \
                 - coef##B * (vs[RN(i - 1, s)] + vs[RP(i + 1, n, s)]) \
                 - coef##C * (vs[RN(i - 2, s)] + vs[RP(i + 2, n, s)]) \
                 + coef##D * (vs[RN(i - 3, s)] + vs[RP(i + 3, n, s)]) \
                 + coef##E * (vs[RN(i - 4, s)] + vs[RP(i + 4, n, s)]))

static void
filterL2_a(DSV_SBC *out, DSV_SBC *in, int n, int s, uint8_t *sb, int delta, int sbs)
{
    int i, sbp = 0, even_n = n & ~1, half = n + (n & 1);
    DO_SIMPLE_HI(in, -=, s);
    DO_5_TAP_LO_A(in, S20, S2A, S2S, R20, R2A, R2S, +=, s);
    SCALE_PACK(in, out, 2, 2, n, s, s);
}

static void
ifilterL2_a(DSV_SBC *out, DSV_SBC *in, int n, int s, uint8_t *sb, int delta, int sbs)
{
    int i, sbp = 0, even_n = n & ~1, half = n + (n & 1);
    UNSCALE_UNPACK(in, out, 2, 2, n, s, s, 0);
    DO_5_TAP_LO_A(out, S20, S2A, S2S, R20, R2A, R2S, -=, s);
    DO_SIMPLE_HI(out, +=, s);
}

/* ASF_A adaptive asymmetric subband filter.
 *
 * 'n' is guaranteed to be even here because this is the highest freq subband
 * (full frame size) and is only applied to the luma plane (which the spec
 * requires to have even dimensions) */
static void
filterL1(DSV_SBC *out, DSV_SBC *in, int n, int s, int quant)
{
    int i, L, H;
    int quant_category;
    /* experimentally determined */
    if (quant < 64) {
        quant_category = 0;
    } else if (quant < 162) {
        quant_category = 1;
    } else if (quant < 440) {
        quant_category = 2;
    } else if (quant < 880) {
        quant_category = 3;
    } else if (quant < 1000) {
        quant_category = 4;
    } else if (quant < 1700) {
        quant_category = 5;
    } else {
        quant_category = 6;
    }
    for (i = 1; i < n - 2; i += 2) {
        switch (quant_category) {
            case 0: /* very high -- q90+ */
                L = ASF_A_LO((i - 1), in, s, LPF_VHI_);
                H = ASF_A_HI((i - 0), in, s, HPF_VHI_);
                break;
            case 1: /* high -- q70+ */
                L = ASF_A_LO((i - 1), in, s, LPF_HI_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
            case 2: /* medium-high -- q50+ */
                L = ASF_A_LO((i - 1), in, s, LPF_MHI_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
            case 3: /* medium -- q40+ */
                L = ASF_A_LO((i - 1), in, s, LPF_MED_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
            case 4: /* medium-low -- q30+ */
                L = ASF_A_LO((i - 1), in, s, LPF_MLO_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
            case 5: /* low -- q20+ */
                L = ASF_A_LO((i - 1), in, s, LPF_LO_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
            case 6: /* very low -- the rest */
                L = ASF_A_LO((i - 1), in, s, LPF_VLO_);
                H = ASF_A_HI((i - 0), in, s, HPF_GEN_);
                break;
        }
        out[(i + 0) / 2 * s] = truncated_div(L, (1 << (ASFNORM - 1)));
        out[(i + n) / 2 * s] = truncated_div(H, (1 << (ASFNORM - 3)));
    }
    /* deal with edges */
    in[1 * s] -= truncated_div(in[0 * s] + in[2 * s], 2);
    in[(n - 3) * s] -= truncated_div(in[(n - 4) * s] + in[(n - 2) * s], 2);
    if (!(n & 1)) {
        in[(n - 1) * s] -= in[(n - 2) * s];
    }
    in[0 * s] += truncated_div(in[1 * s], 2);
    in[2 * s] += truncated_div(in[1 * s] + in[3 * s], 4);
    in[(n - 2) * s] += truncated_div(in[(n - 3) * s] + in[(n - 1) * s], 4);

    out[0 / 2 * s] = in[0 * s] * 2;
    out[n / 2 * s] = in[1 * s] * 4;

    out[((n - 2) + 0) / 2 * s] = in[((n - 2) + 0) * s] * 2;
    out[((n - 2) + n) / 2 * s] = in[((n - 2) + 1) * s] * 4;
}

static void
fwd_L1a_2d(DSV_SBC *tmp, DSV_SBC *in, int sW, int sH, int lvl, int q)
{
    int i, j, w, h;

    w = DSV_ROUND_SHIFT(sW, lvl - 1);
    h = DSV_ROUND_SHIFT(sH, lvl - 1);

    for (j = 0; j < h; j++) {
        filterL1(tmp + sW * j, in + sW * j, w, 1, q);
    }
    for (i = 0; i < w; i++) {
        filterL1(in + i, tmp + i, h, sW, q);
    }
}

/* adaptive */
static void
fwd_L2a_2d(DSV_SBC *tmp, DSV_SBC *in, int sW, int sH, int lvl, DSV_FMETA *fm)
{
    int i, j, bx = 0, by = 0, dbx, dby, w, h;
    uint8_t *line;

    w = DSV_ROUND_SHIFT(sW, lvl - 1);
    h = DSV_ROUND_SHIFT(sH, lvl - 1);

    /* stretch blockdata to fit sub-image */
    dbx = (fm->params->nblocks_h << DSV_BLOCK_INTERP_P) / w;
    dby = (fm->params->nblocks_v << DSV_BLOCK_INTERP_P) / h;
    for (j = 0; j < h; j++) {
        line = fm->blockdata + (by >> DSV_BLOCK_INTERP_P) * fm->params->nblocks_h;
        filterL2_a(tmp + sW * j, in + sW * j, w, 1, line, dbx, 1);
        by += dby;
    }
    for (i = 0; i < w; i++) {
        line = fm->blockdata + (bx >> DSV_BLOCK_INTERP_P);
        filterL2_a(in + i, tmp + i, h, sW, line, dby, fm->params->nblocks_h);
        bx += dbx;
    }
}

static void
inv_L2a_2d(DSV_SBC *tmp, DSV_SBC *in, int sW, int sH, int lvl, DSV_FMETA *fm)
{
    int i, j, bx = 0, by = 0, dbx, dby, w, h;
    uint8_t *line;

    w = DSV_ROUND_SHIFT(sW, lvl - 1);
    h = DSV_ROUND_SHIFT(sH, lvl - 1);

    dbx = (fm->params->nblocks_h << DSV_BLOCK_INTERP_P) / w;
    dby = (fm->params->nblocks_v << DSV_BLOCK_INTERP_P) / h;
    for (i = 0; i < w; i++) {
        line = fm->blockdata + (bx >> DSV_BLOCK_INTERP_P);
        ifilterL2_a(tmp + i, in + i, h, sW, line, dby, fm->params->nblocks_h);
        bx += dbx;
    }
    for (j = 0; j < h; j++) {
        line = fm->blockdata + (by >> DSV_BLOCK_INTERP_P) * fm->params->nblocks_h;
        ifilterL2_a(in + sW * j, tmp + sW * j, w, 1, line, dbx, 1);
        by += dby;
    }
}

static void
fwd_row(DSV_SBC *spA, DSV_SBC *spB,
        DSV_SBC *DSV_RESTRICT ll, DSV_SBC *DSV_RESTRICT lh,
        DSV_SBC *DSV_RESTRICT hl, DSV_SBC *DSV_RESTRICT hh, int n, int ovf_safety)
{
    int x;

    for (x = 0; x < n; x++) {
        int s0, s1, d0, d1;

        s0 = spA[2 * x] + spA[2 * x + 1];
        s1 = spB[2 * x] + spB[2 * x + 1];
        d0 = spA[2 * x] - spA[2 * x + 1];
        d1 = spB[2 * x] - spB[2 * x + 1];

        ll[x] = DSV_SAR(s0 + s1, ovf_safety); /* LL */
        lh[x] = d0 + d1;                      /* LH */
        hl[x] = s0 - s1;                      /* HL */
        hh[x] = d0 - d1;                      /* HH */
    }
}

static void
fwd(DSV_SBC *src, DSV_SBC *dst_ll, DSV_SBC *dst, int width, int height, int lvl, int ovf_safety)
{
    int x, y, woff, hoff, ws, hs, oddw, oddh;
    int x0, x1, x2;
    int n2x2_w, n2x2_h;
    DSV_SBC *ll, *lh, *hl, *hh;
    DSV_SBC *dpLL, *dpLH, *dpHL, *dpHH;

    woff = DSV_ROUND_SHIFT(width, lvl);
    hoff = DSV_ROUND_SHIFT(height, lvl);

    ws = DSV_ROUND_SHIFT(width, lvl - 1);
    hs = DSV_ROUND_SHIFT(height, lvl - 1);
    oddw = ws & 1;
    oddh = hs & 1;
    n2x2_w = ws - oddw;
    n2x2_h = hs - oddh;

    dpLL = dst_ll;
    dpLH = dst + woff;
    dpHL = dst + hoff * width;
    dpHH = dst + woff + hoff * width;
    for (y = 0; y < n2x2_h; y += 2) {
        DSV_SBC *spA, *spB;

        ll = dpLL;
        lh = dpLH;
        hl = dpHL;
        hh = dpHH;

        spA = src + y * width;
        spB = spA + width;
        /* inter frames pass src as dst_ll, so LL would overlap the input row, which
         * fwd_row does not allow (DSV_RESTRICT). write LL to its unused area in dst
         * first, then copy it to dst_ll */
        fwd_row(spA, spB, dst + (y >> 1) * width, lh, hl, hh, n2x2_w >> 1, ovf_safety);
        if (dst_ll != dst) {
            memcpy(ll, dst + (y >> 1) * width, (n2x2_w >> 1) * sizeof(*ll));
        }
        ll += n2x2_w >> 1;
        hl += n2x2_w >> 1;
        spA += n2x2_w;
        spB += n2x2_w;
        if (oddw) {
            x0 = spA[0];
            x2 = spB[0];
            ll[0] = DSV_SAR((x0 + x2) * 2, ovf_safety); /* LL */
            hl[0] = (x0 - x2) * 2;                      /* HL */
        }
        dpLL += width;
        dpLH += width;
        dpHL += width;
        dpHH += width;
    }
    if (oddh) {
        DSV_SBC *spA = src + (hs - 1) * width;
        ll = dpLL;
        lh = dpLH;
        for (x = 0; x < n2x2_w; x += 2) {
            x0 = spA[0];
            x1 = spA[1];
            ll[0] = DSV_SAR((x0 + x1) * 2, ovf_safety); /* LL */
            lh[0] = (x0 - x1) * 2;                      /* LH */
            ll++;
            lh++;
            spA += 2;
        }
        if (oddw) {
            ll[0] = DSV_SAR(spA[0] * 4, ovf_safety); /* LL */
        }
    }
    if (dst_ll == dst) {
        cpysub(src, dst, ws, hs, width);
    }
}

static int
is_monotonic(int da, int dc, int hqp)
{
    int lo = MIN(da, dc);
    int hi = MAX(da, dc);

    /* both rising or both falling; ensures gradient is monotonous and exists (not partially or totally flat)
     * hqp ensures start & end values in gradient are not wildly different (better edge preservation)
     * no short circuit; all unpredictable */
    return ((lo > 0) & (hi < hqp)) | ((hi < 0) & (lo > -hqp));
}

/* n 2x2 blocks of a row; hqp 0 = no smoothing in that direction */
static void
inv_row(DSV_SBC *DSV_RESTRICT dpA, DSV_SBC *DSV_RESTRICT dpB, DSV_SBC *ll, DSV_SBC *lh, DSV_SBC *hl, DSV_SBC *hh,
        int n, int width, int hqpLH, int hqpHL, int ovf_safety)
{
    int x;

    for (x = 0; x < n; x++) {
        int nudge, lp, ln;
        int s0, s1, d0, d1;
        int LL = ll[x] * (1 << ovf_safety);
        int LH = lh[x];
        int HL = hl[x];
        int HH = hh[x];

        if (hqpLH) {
            lp = ll[x - 1] * (1 << ovf_safety); /* prev */
            ln = ll[x + 1] * (1 << ovf_safety); /* next */
            nudge = ((lp - ln) / 8) - LH;
            /* nudge LH to smooth it */
            LH += CLAMP(nudge, -hqpLH, hqpLH) & -is_monotonic(LL - lp, ln - LL, 8 * hqpLH);
        }
        if (hqpHL) { /* do the same as above but in the Y direction */
            lp = ll[x - width] * (1 << ovf_safety);
            ln = ll[x + width] * (1 << ovf_safety);
            nudge = ((lp - ln) / 8) - HL;
            /* nudge HL to smooth it */
            HL += CLAMP(nudge, -hqpHL, hqpHL) & -is_monotonic(LL - lp, ln - LL, 8 * hqpHL);
        }

        s0 = LL + HL;
        s1 = LL - HL;
        d0 = LH + HH;
        d1 = LH - HH;

        dpA[2 * x + 0] = (s0 + d0) / 4;
        dpA[2 * x + 1] = (s0 - d0) / 4;
        dpB[2 * x + 0] = (s1 + d1) / 4;
        dpB[2 * x + 1] = (s1 - d1) / 4;
    }
}

/* C.3.1.2 Haar Filtered Inverse Transform */
static void
inv(DSV_SBC *src, DSV_SBC *dst, int width, int height, int lvl, int hqpLH, int hqpHL, int ovf_safety)
{
    int x, y, woff, hoff, ws, hs, oddw, oddh;
    int LL, LH, HL;
    int n2x2_w, n2x2_h;
    DSV_SBC *ll, *lh, *hl, *hh;
    DSV_SBC *spLL, *spLH, *spHL, *spHH;

    woff = DSV_ROUND_SHIFT(width, lvl);
    hoff = DSV_ROUND_SHIFT(height, lvl);

    ws = DSV_ROUND_SHIFT(width, lvl - 1);
    hs = DSV_ROUND_SHIFT(height, lvl - 1);
    oddw = ws & 1;
    oddh = hs & 1;
    n2x2_w = ws - oddw;
    n2x2_h = hs - oddh;

    spLL = src;
    spLH = src + woff;
    spHL = src + hoff * width;
    spHH = src + woff + hoff * width;
    for (y = 0; y < n2x2_h; y += 2) {
        DSV_SBC *dpA, *dpB;
        int inY = hqpHL && (y > 0 && y < (n2x2_h - 1));

        ll = spLL;
        lh = spLH;
        hl = spHL;
        hh = spHH;

        dpA = dst + y * width;
        dpB = dpA + width;
        /* 1st column has no prev one; apart, so rest has no condition */
        if (n2x2_w > 0) {
            inv_row(dpA, dpB, ll, lh, hl, hh, 1, width, 0, inY ? hqpHL : 0, ovf_safety);
            inv_row(dpA + 2, dpB + 2, ll + 1, lh + 1, hl + 1, hh + 1, n2x2_w / 2 - 1, width, hqpLH, inY ? hqpHL : 0, ovf_safety);
            ll += n2x2_w / 2;
            hl += n2x2_w / 2;
            dpA += n2x2_w;
            dpB += n2x2_w;
        }
        if (oddw) {
            LL = ll[0] * (1 << ovf_safety);
            HL = hl[0];

            dpA[0] = (LL + HL) / 4;
            dpB[0] = (LL - HL) / 4;
        }
        spLL += width;
        spLH += width;
        spHL += width;
        spHH += width;
    }
    if (oddh) {
        DSV_SBC *dpA = dst + (hs - 1) * width;
        ll = spLL;
        lh = spLH;
        for (x = 0; x < n2x2_w; x += 2) {
            LL = ll[0] * (1 << ovf_safety);
            LH = lh[0];
            dpA[0] = (LL + LH) / 4;
            dpA[1] = (LL - LH) / 4;
            ll++;
            lh++;
            dpA += 2;
        }
        if (oddw) {
            LL = ll[0] * (1 << ovf_safety);
            dpA[0] = LL / 4;
        }
    }
    cpysub(src, dst, ws, hs, width);
}

/* pixel to subband coef */
static void
p2sbc(DSV_COEFS *dc, DSV_PLANE *p)
{
    int x, y;
    DSV_SBC *d;
    int dimw, dimh, stride;

    dimw = MIN(dc->width, p->w);
    dimh = MIN(dc->height, p->h);

    d = dc->data;
    stride = dc->width;
    for (y = 0; y < dimh; y++) {
        uint8_t *line = DSV_GET_LINE(p, y);
        for (x = 0; x < dimw; x++) {
            /* subtract 128 to center plane around zero */
            d[x] = line[x] - 128;
        }
        d += stride;
    }
}

/* C.3.3 Subband Recomposition */
static void
sbc2p(DSV_PLANE *p, DSV_COEFS *dc)
{
    int x, y;
    DSV_SBC *d, v;
    int dimw, dimh, stride;

    dimw = MIN(dc->width, p->w);
    dimh = MIN(dc->height, p->h);

    d = dc->data;
    stride = dc->width;
    for (y = 0; y < dimh; y++) {
        uint8_t *line = DSV_GET_LINE(p, y);
        for (x = 0; x < dimw; x++) {
            v = (d[x] + 128);
            line[x] = CLAMP(v, 0, 255);
        }
        d += stride;
    }
}

/* C.3.3 Subband Recomposition - num_levels */
static int
nlevels(int w, int h)
{
    int lb2, mx;

    mx = MAX(w, h);
    lb2 = dsv_lb2(mx);
    if (mx > (1 << lb2)) {
        lb2++;
    }
    return lb2;
}

extern void
dsv_fwd_sbt(DSV_PLANE *src, DSV_COEFS *dst, int q, DSV_FMETA *fm)
{
    int w, h, lvls, l, ovf_safety;
    DSV_SBC *temp_buf_pad, *temp_buf_line;

    w = dst->width;
    h = dst->height;
    if (fm->isP && !fm->params->lossless) {
        /* fastpath for lossy inter frames */
        DSV_COEFS tmp;
        tmp.data = fm->transform_buf + w;
        tmp.width = w;
        tmp.height = h;
        /* copy src plane into the tmp buf */
        p2sbc(&tmp, src);

        lvls = nlevels(w, h);
        for (l = 1; l <= lvls; l++) {
            ovf_safety = OVF_SAFETY_CONDITION;
            fwd(tmp.data, tmp.data, dst->data, w, h, l, ovf_safety);
        }
        /* copy LL over */
        dst->data[0] = tmp.data[0];
        return;
    }
    p2sbc(dst, src);

    lvls = nlevels(w, h);
    temp_buf_pad = fm->transform_buf + w;
    temp_buf_line = fm->transform_buf + ((w + 2) * (h + 2));

    for (l = 1; l <= lvls; l++) {
        int sw, sh;
        sw = DSV_ROUND_SHIFT(w, l - 1);
        sh = DSV_ROUND_SHIFT(h, l - 1);

        ovf_safety = OVF_SAFETY_CONDITION;
        if (fm->params->lossless) {
            if (ALL_FEASIBLE_LEVELS) {
                FWD_FILTER_LVL(dst->data, temp_buf_line, temp_buf_pad, sw, sh, w, 1, 1);
            } else {
                fwd(dst->data, temp_buf_pad, temp_buf_pad, w, h, l, ovf_safety);
            }
            continue;
        }
        if (LLI_CONDITION) {
            FWD_FILTER_LVL(dst->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 2);
        } else if (CC_CONDITION) {
            FWD_FILTER_LVL(dst->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 1);
        } else if (L2A_CONDITION) {
            fwd_L2a_2d(temp_buf_pad, dst->data, w, h, l, fm);
        } else if (L1_CONDITION) {
            fwd_L1a_2d(temp_buf_pad, dst->data, w, h, l, q);
        } else {
            fwd(dst->data, temp_buf_pad, temp_buf_pad, w, h, l, ovf_safety);
        }
    }
}

/* C.3.3 Subband Recomposition */
extern void
dsv_inv_sbt(DSV_PLANE *dst, DSV_COEFS *src, int q, DSV_FMETA *fm)
{
    int w, h, lvls, l, hqpLH, hqpHL, ovf_safety;
    DSV_SBC *temp_buf_pad, *temp_buf_line;

    w = src->width;
    h = src->height;

    lvls = nlevels(w, h);
    temp_buf_pad = fm->transform_buf + w;
    temp_buf_line = fm->transform_buf + ((w + 2) * (h + 2));

    for (l = lvls; l > 0; l--) {
        int sw, sh;
        sw = DSV_ROUND_SHIFT(w, l - 1);
        sh = DSV_ROUND_SHIFT(h, l - 1);

        if (l >= 4) {
            hqpLH = dsv_lfquant(fm, q);
            hqpHL = hqpLH;
        } else {
            hqpLH = dsv_hfquant(fm, q, 1, 3 - l);
            hqpHL = dsv_hfquant(fm, q, 2, 3 - l);
        }
        ovf_safety = OVF_SAFETY_CONDITION;

        if (fm->params->lossless) {
            if (ALL_FEASIBLE_LEVELS) {
                INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 1, 1, 0);
            } else {
                inv(src->data, temp_buf_pad, w, h, l, 0, 0, ovf_safety);
            }
            continue;
        }
        if (LLI_CONDITION) {
            if (l == 3) {
                INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 2, 1);
            } else {
                INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 2, 0);
            }
        } else if (CC_CONDITION) {
            if (l > 1) {
                INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 1, 1);
            } else {
                INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 1, 0);
            }
        } else if (L2A_CONDITION) {
            inv_L2a_2d(temp_buf_pad, src->data, w, h, l, fm);
        } else if (L1_CONDITION) {
            INV_FILTER_LVL(src->data, temp_buf_line, temp_buf_pad, sw, sh, w, 2, 4, 0);
        } else {
            inv(src->data, temp_buf_pad, w, h, l, hqpLH, hqpHL, ovf_safety);
        }
    }

    sbc2p(dst, src);
}
