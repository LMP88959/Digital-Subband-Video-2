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

#include "dsv_encoder.h"

/* Hierarchical Motion Estimation */

/* 1 = disable sending luma residuals,
 * 2 = disable sending luma+chroma residuals
 */
#define NO_RESIDUALS 0

#define METRIC_MODE_SAD 1
#define METRIC_MODE_SSE 2
#define METRIC_MODE_PSY 3
#define METRIC_MODE METRIC_MODE_PSY

#define DO_NOXMIT 1

#define MAX_CANDS 64

#define AVG2(a, b) (((a) + (b)) / 2)
#define UAVG2(a, b) ((unsigned) ((a) + (b) + 1) >> 1)
#define AVG4(a, b, c, d) (((a) + (b) + (c) + (d)) / 4)
#define MV_LT(v, t) (abs((v)->u.mv.x) < (t) && abs((v)->u.mv.y) < (t)) /* less than */
#define MV_GT(v, t) (abs((v)->u.mv.x) > (t) && abs((v)->u.mv.y) > (t)) /* greater than */
#define MV_MAG(v) UAVG2(abs((v)->u.mv.x), abs((v)->u.mv.y)) /* not actual mag */
#define MV_CMP(v, vx, vy, t) (abs((v)->u.mv.x - (int) (vx)) < (t) && abs((v)->u.mv.y - (int) (vy)) < (t))
#define MV_DIFLT(a, b, t) (abs((int) (a)->u.mv.x - (int) (b)->u.mv.x) < (t) && abs((int) (a)->u.mv.y - (int) (b)->u.mv.y) < (t))
#define MK_MV_COMP(fp, hp, qp) ((fp) * 4 + (hp) * 2 + (qp))
#define SQR(x) ((x) * (x))
#define MIN4(a, b, c, d) MIN(MIN(a, b), MIN(c, d))
#define MAX4(a, b, c, d) MAX(MAX(a, b), MAX(c, d))
#define USUB(usn, sub) MAX(((int) (usn) - (int) (sub)), 0)

/* for blending luma / chroma motion estimation error scores */
#define BLEND_SCORES(lscore, cscore) ((lscore) = (lscore) + (cscore))

#define READONLY /* used for code readability */

/* qpel to fpel */
#define QP2FP(fpel, qpel)                             \
    do {                                              \
        (fpel)->u.mv.x = DSV_SAR_R((qpel)->u.mv.x, 2);\
        (fpel)->u.mv.y = DSV_SAR_R((qpel)->u.mv.y, 2);\
    } while (0)

#define ABSDIF(a, b) ((a) > (b) ? (a) - (b) : (b) - (a))
typedef struct {
    /* green/brown in color, our eyes are more sensitive to greener colors */
    int nature;
    /* high frequency colors (blue, violet), our eyes are less sensitive to these */
    int hifreq;
    /* almost achromatic, (I think) our eyes can notice chroma error more in greyish regions */
    int greyish;
    /* similar in hue to human skin, important to keep these better quality */
    int skinnish;
} CHROMA_PSY;

typedef struct {
    int err_weight; /* weight of per pixel SSD */
    int tex_weight; /* weight of delta differences in 2x2 area */
    int avg_weight; /* weight of 2x2 average SSD */
} PSY_COEFS;

#define N_SEARCH_PTS 9

static READONLY int rectx[N_SEARCH_PTS] = { 0, 1, -1, 0,  0, -1,  1, -1, 1 };
static READONLY int recty[N_SEARCH_PTS] = { 0, 0,  0, 1, -1, -1, -1,  1, 1 };
static READONLY PSY_COEFS chroma_me_psy = { 2, 0, 0 };

static void
chroma_analysis(DSV_META *meta, CHROMA_PSY *c, int y, int u, int v)
{
    if (meta->colorspace == DSV_COLORSPACE_BC2) {
        /* for BC2, y=br, u=cs, v=ci */
        c->nature = /*abs(y - 80) < 80 &&*/u > 90 && v < 150;
        c->greyish = abs(u - 128) < 8 && abs(v - 128) < 8;
        c->skinnish = (y < 220) &&
                abs(u - 96) <= 24 &&
                abs(v - 120) <= 16; /* terrible approximation */
        c->hifreq = (v > 128) && !c->greyish && !c->skinnish;
    } else {
        c->nature = u < 128 && v < 160;
        c->greyish = abs(u - 128) < 8 && abs(v - 128) < 8;
        c->skinnish = (y < 230) &&
                          abs(u - 108) < 24 &&
                          abs(v - 148) < 24; /* another terrible approximation */
        c->hifreq = (u > 160) && !c->greyish && !c->skinnish;
    }
}

static uint8_t
clamp_u8(int v)
{
    return v > 255 ? 255 : v < 0 ? 0 : v;
}

#define SP_SAD_SZ DSV_MIN_BLOCK_SIZE /* sub-pixel SAD size */

#define SP_DIM    (SP_SAD_SZ + 1)
#define HP_DIM    (SP_DIM * 2)
#define HP_BUF_STRIDE (HP_DIM + 2)

/* conversion from full-pel coords to quarter pel */
#define QP_OFFSET(fpx, fpy) ((4 * (fpx) + (4 * (fpy)) * QP_STRIDE))

#define HP_STRIDE (SP_DIM * 2)
#define QP_STRIDE (SP_DIM * 4)

static unsigned
iisqrt(unsigned n)
{
    unsigned pos, res, rem;

    if (n == 0) {
        return 0;
    }
    res = 0;
    pos = 1 << 30;
    rem = n;

    while (pos > rem) {
        pos >>= 2;
    }
    while (pos) {
        unsigned dif = res + pos;
        res >>= 1;
        if (rem >= dif) {
            rem -= dif;
            res += pos;
        }
        pos >>= 2;
    }
    return res;
}

#define METRIC_RETURN_SAD(a, w, h) (a)
#define METRIC_RETURN_SSE(a, w, h) (iisqrt(a)*2*(w)*(h)/((w)+(h)))
#define METRIC_RETURN_PSY(a, w, h) (iisqrt(a)*2*(w)*(h)/((w)+(h)))

#define PSY_NORM_FAC 4

#define METR_TEX_INTER(tex) do {                                                \
        int d0, d1, d2, d3;                                                     \
        int ht, vt, diag;                                                       \
        d0 = a1 - b1;                                                           \
        d1 = a2 - b2;                                                           \
        d2 = a3 - b3;                                                           \
        d3 = a4 - b4;                                                           \
        ht = d3 - d0;                                                           \
        vt = d1 - d2;                                                           \
        diag = (d0 + d3) - (d1 + d2);                                           \
        (tex) = (((SQR(ht) + SQR(vt)) << 2) + SQR(diag)) >> 4;                  \
    } while (0)

#define METR_TEX_INTRA(tex) do {                                                \
        int ht, vt, diag;                                                       \
        ht = a4 - a1;                                                           \
        vt = a2 - a3;                                                           \
        diag = (a1 + a4) - (a2 + a3);                                           \
        (tex) = (((SQR(ht) + SQR(vt)) << 2) + SQR(diag)) >> 4;                  \
    } while (0)

#define METR_CALC(acce, acct, acca) do {                                                     \
        int tex, se;/* texture, squared error */                                \
        se = DSV_UAVG4(SQR(a1 - b1), SQR(a2 - b2), SQR(a3 - b3), SQR(a4 - b4)); \
        METR_TEX_INTER(tex);                                                    \
        (acce) += se << err_weight;                                              \
        (acct) += tex << tex_weight;                                             \
        (acca) += SQR(s0 - s1) << avg_weight;                                    \
} while (0)

static unsigned
metr_wxh(uint8_t *a, int as, uint8_t *b, int bs, int w, int h, PSY_COEFS *psy)
{
    int i, j;
    unsigned acce = 0, acct = 0, acca = 0;
    int err_weight = psy->err_weight;
    int tex_weight = psy->tex_weight;
    int avg_weight = psy->avg_weight;

    for (j = 0; j < h / 2; j++) {
        uint8_t *acur = a;
        uint8_t *anxt = a + as;
        uint8_t *bcur = b;
        uint8_t *bnxt = b + bs;
        for (i = 0; i < w / 2; i++) {
            int a1, a2, a3, a4, b1, b2, b3, b4, s0, s1;
            a1 = *acur++;
            a2 = *acur++;
            a3 = *anxt++;
            a4 = *anxt++;
            s0 = DSV_UAVG4(a1, a2, a3, a4);
            b1 = *bcur++;
            b2 = *bcur++;
            b3 = *bnxt++;
            b4 = *bnxt++;
            s1 = DSV_UAVG4(b1, b2, b3, b4);
            METR_CALC(acce, acct, acca);
        }
        a += 2 * as;
        b += 2 * bs;
    }
    return METRIC_RETURN_PSY(((acce + acct + acca) * PSY_NORM_FAC >> (err_weight + tex_weight + avg_weight)), w, h);
}

static int
block_avg(uint8_t *a, int as, int w, int h)
{
    int i, j;
    int avg = 0;
    if (w == 0 || h == 0) {
        return 0;
    }
    for (j = 0; j < h; j++) {
        for (i = 0; i < w; i++) {
            avg += a[i];
        }
        a += as;
    }
    return avg / (w * h);
}

static int
fastavg(uint8_t *a, int as, int w, int h)
{
#define MAKE_AVG_CASE(sz)                            \
        case sz:                                     \
            switch (h) {                             \
                case sz:                             \
                    return block_avg(a, as, sz, sz); \
                default:                             \
                    return block_avg(a, as, sz, h);  \
            }                                        \
            break
    switch (w) {
        MAKE_AVG_CASE(4);
        MAKE_AVG_CASE(8);
        MAKE_AVG_CASE(16);
        MAKE_AVG_CASE(32);
        default:
            break;
    }
    return block_avg(a, as, w, h);
}

/* psychovisual metric */
static int
block_detail(uint8_t *a, int as, int w, int h, int dc)
{
    int i, j;
    unsigned acce = 0;

#if METRIC_MODE == METRIC_MODE_SAD
    {
        for (j = 0; j < h ; j++) {
            for (i = 0; i < w; i++) {
                int dif = (a[i] - dc);
                acce += abs(dif);
            }
            a += as;
        }
        return METRIC_RETURN_SAD(acce, w, h);
    }
#elif METRIC_MODE == METRIC_MODE_SSE
    {
        for (j = 0; j < h ; j++) {
            for (i = 0; i < w; i++) {
                int dif = (a[i] - dc);
                acce += dif * dif;
            }
            a += as;
        }
        return METRIC_RETURN_SSE(acce, w, h);
    }
#elif METRIC_MODE == METRIC_MODE_PSY
    unsigned acct = 0, acca = 0;

    for (j = 0; j < h / 2; j++) {
        uint8_t *acur = a;
        uint8_t *anxt = a + as;
        for (i = 0; i < w / 2; i++) {
            int a1, a2, a3, a4, s0, tex, se;/* texture, squared error */
            a1 = *acur++;
            a2 = *acur++;
            a3 = *anxt++;
            a4 = *anxt++;
            s0 = DSV_UAVG4(a1, a2, a3, a4);
            se = DSV_UAVG4(SQR(a1 - dc), SQR(a2 - dc), SQR(a3 - dc), SQR(a4 - dc));
            METR_TEX_INTRA(tex);
            acce += se;
            acct += tex;
            acca += SQR(s0 - dc);
        }
        a += 2 * as;
    }
    return METRIC_RETURN_PSY((acce + acct + acca), w, h);
#endif
}

static int
fastdetail(uint8_t *a, int as, int w, int h, unsigned *avg)
{
    int dc;

    if (w == 0 || h == 0) {
        return 0;
    }
    dc = fastavg(a, as, w, h);
    *avg = dc;
#define MAKE_DETAIL_CASE(sz)                                \
        case sz:                                            \
            switch (h) {                                    \
                case sz:                                    \
                    return block_detail(a, as, sz, sz, dc); \
                default:                                    \
                    return block_detail(a, as, sz, h, dc);  \
            }                                               \
            break
    switch (w) {
        MAKE_DETAIL_CASE(4);
        MAKE_DETAIL_CASE(8);
        MAKE_DETAIL_CASE(16);
        default:
            break;
    }
    return block_detail(a, as, w, h, dc);
}

static unsigned
fastmetr(uint8_t *a, int as, uint8_t *b, int bs, int w, int h, PSY_COEFS *psy)
{
    if (w == 0 || h == 0) {
        return INT_MAX;
    }
#if METRIC_MODE == METRIC_MODE_SAD
    {
        int i, j;
        unsigned acc = 0;
        for (j = 0; j < h ; j++) {
            for (i = 0; i < w; i++) {
                int dif = (a[i] - b[i]);
                acc += abs(dif);
            }
            a += as;
            b += bs;
        }
        (void) psy;
        return METRIC_RETURN_SAD(acc, w, h);
    }
#elif METRIC_MODE == METRIC_MODE_SSE
    {
        int i, j;
        unsigned acc = 0;
        for (j = 0; j < h ; j++) {
            for (i = 0; i < w; i++) {
                int dif = (a[i] - b[i]);
                acc += dif * dif;
            }
            a += as;
            b += bs;
        }
        (void) psy;
        return METRIC_RETURN_SSE(acc, w, h);
    }
#elif METRIC_MODE == METRIC_MODE_PSY
#define MAKE_METR_CASE(sz)                                        \
        case sz:                                                  \
            switch (h) {                                          \
                case sz:                                          \
                    return metr_wxh(a, as, b, bs, sz, sz, psy);   \
                default:                                          \
                    return metr_wxh(a, as, b, bs, sz, h, psy);    \
            }                                                     \
            break
    switch (w) {
        MAKE_METR_CASE(4);
        MAKE_METR_CASE(8);
        MAKE_METR_CASE(16);
        MAKE_METR_CASE(32);
        default:
            break;
    }
    return metr_wxh(a, as, b, bs, w, h, psy);
#endif
}

static unsigned
metr_sp(uint8_t *a, int as, uint8_t *b, PSY_COEFS *psy)
{
#if (METRIC_MODE == METRIC_MODE_SAD) || (METRIC_MODE == METRIC_MODE_SSE)
    return fastmetr(a, as, b, SP_SAD_SZ, SP_SAD_SZ, SP_SAD_SZ, psy);
#elif METRIC_MODE == METRIC_MODE_PSY
    int i, j;
    unsigned acce = 0, acct = 0, acca = 0;
    int err_weight = psy->err_weight;
    int tex_weight = psy->tex_weight;
    int avg_weight = psy->avg_weight;

    for (j = 0; j < (SP_SAD_SZ / 2); j++) {
        uint8_t *acur = a;
        uint8_t *anxt = a + as;
        uint8_t *bcur = b;
        uint8_t *bnxt = b + SP_SAD_SZ;
        for (i = 0; i < (SP_SAD_SZ / 2); i++) {
            int a1, a2, a3, a4, b1, b2, b3, b4, s0, s1;
            a1 = *acur++;
            a2 = *acur++;
            a3 = *anxt++;
            a4 = *anxt++;
            s0 = DSV_UAVG4(a1, a2, a3, a4);
            b1 = *bcur++;
            b2 = *bcur++;
            b3 = *bnxt++;
            b4 = *bnxt++;
            s1 = DSV_UAVG4(b1, b2, b3, b4);
            METR_CALC(acce, acct, acca);
        }
        a += 2 * as;
        b += 2 * SP_SAD_SZ;
    }
    return METRIC_RETURN_PSY(((acce + acct + acca) * PSY_NORM_FAC >> (err_weight + tex_weight + avg_weight)), SP_SAD_SZ, SP_SAD_SZ);
#endif
}

static int
mv_cost(DSV_MV *vecs, DSV_PARAMS *p, int i, int j, int mx, int my, int q)
{
    int cost;

    cost = dsv_mv_cost(vecs, p, i, j, mx, my, q);
    return MIN(cost, 1 << 19);
}

#define EPRM_I (1 << 0) /* intra */
#define EPRM_D (1 << 1) /* coded DC */
#define EPRM_R (1 << 2) /* inter */

/* determine if this block needs EPRM */
static void
calc_EPRM(uint8_t *srcp, int src_stride, uint8_t *mvrp, int mvr_stride, int avg_src, int avg_ref, int w, int h, int *eprm)
{
    int i, j, clipi = 0, clipd = 0, clipr = 0;

    avg_src -= 128;
    avg_ref -= 128;

    for (j = 0; j < h; j++) {
        /* nice and auto-vectorizable */
        for (i = 0; i < w; i++) {
            int sp = srcp[i];
            int mp = mvrp[i];
            int diff = sp - mp;
            /* see if MV pred or intra pred would clip and require EPRM */
            clipr |= (diff > 127) | (diff < -128);
            clipi |= (avg_ref > sp) | (avg_ref < (sp - 255));
            clipd |= (avg_src > sp) | (avg_src < (sp - 255));
        }
        if (clipi && clipd && clipr) {
            *eprm = EPRM_I | EPRM_D | EPRM_R;
            return;
        }
        srcp += src_stride;
        mvrp += mvr_stride;
    }
    *eprm = (clipi ? EPRM_I : 0) | (clipd ? EPRM_D : 0) | (clipr ? EPRM_R : 0);
}

/* downsample block */
static void
dsb(uint8_t *a, int as, int bw, int bh, uint8_t *out, int os)
{
    int i, j;
    uint8_t *abp0, *abp1;

    bw /= 2;
    bh /= 2;
    for (j = 0; j < bh; j++) {
        abp0 = a;
        abp1 = a + as;
        for (i = 0; i < bw; i++) {
            out[i] = DSV_UAVG4(abp0[0], abp0[1], abp1[0], abp1[1]);
            abp0 += 2;
            abp1 += 2;
        }
        out += os;
        a += 2 * as;
    }
}

#define BUF_DIM (SP_DIM + 1)
/* upsample reference block 2x (to hpel resolution) */
static void
subpel2x(uint8_t *hp, uint8_t *ref, int rs)
{
    int16_t buf[(BUF_DIM + 3) * BUF_DIM];
    int i, j;

    for (j = 0; j < BUF_DIM + 3; j++) {
        uint8_t *r = ref + (j - 1) * rs;
        for (i = 0; i < BUF_DIM; i++) {
            buf[i + j * BUF_DIM] = DSV_HPF_ME(r[i - 1], r[i], r[i + 1], r[i + 2]);
        }
    }

    for (j = 0; j < BUF_DIM; j++) {
        uint8_t *hp0, *hp1;

        hp0 = hp + (2 * j) * HP_BUF_STRIDE;
        hp1 = hp0 + HP_BUF_STRIDE;

        for (i = 0; i < BUF_DIM; i++) {
            int x, h, v, hv, i2;

            x = i + j * BUF_DIM;
            h = buf[x + BUF_DIM];
            v = DSV_HPF_ME(ref[i - rs], ref[i], ref[i + rs], ref[i + 2 * rs]);
            hv = DSV_HPF_ME(buf[x], buf[x + BUF_DIM], buf[x + 2 * BUF_DIM], buf[x + 3 * BUF_DIM]);

            i2 = i * 2;
            hp0[i2 + 0] = ref[i];
            hp0[i2 + 1] = clamp_u8((h + DSV_ME_HP_ADD) >> DSV_ME_HP_SHF);
            hp1[i2 + 0] = clamp_u8((v + DSV_ME_HP_ADD) >> DSV_ME_HP_SHF);
            hp1[i2 + 1] = clamp_u8((hv + (1 << (2 * DSV_ME_HP_SHF - 1))) >> (2 * DSV_ME_HP_SHF));
        }
        ref += rs;
    }
}

static void
bilinear_qpel(uint8_t *dst, uint8_t *src, int dxq, int dyq)
{
    int i, j, idx;
    uint8_t *l0, *l1;
    /* (1,1) offset */
    dxq += 4;
    dyq += 4;
    l0 = src + (dxq >> 1) + (dyq >> 1) * HP_BUF_STRIDE;
    switch ((dxq & 1) | ((dyq & 1) << 1)) {
        case 0:
            for (j = 0; j < SP_SAD_SZ; j++) {
                for (i = 0; i < SP_SAD_SZ; i++) {
                    dst[i] = l0[i * 2];
                }
                dst += SP_SAD_SZ;
                l0 += 2 * HP_BUF_STRIDE;
            }
            break;
        case 1:
            for (j = 0; j < SP_SAD_SZ; j++) {
                for (i = 0; i < SP_SAD_SZ; i++) {
                    idx = i * 2;
                    dst[i] = UAVG2(l0[idx], l0[idx + 1]);
                }
                dst += SP_SAD_SZ;
                l0 += 2 * HP_BUF_STRIDE;
            }
            break;
        case 2:
            for (j = 0; j < SP_SAD_SZ; j++) {
                l1 = l0 + HP_BUF_STRIDE;
                for (i = 0; i < SP_SAD_SZ; i++) {
                    dst[i] = UAVG2(l0[i * 2], l1[i * 2]);
                }
                dst += SP_SAD_SZ;
                l0 += 2 * HP_BUF_STRIDE;
            }
            break;
        default:
            for (j = 0; j < SP_SAD_SZ; j++) {
                l1 = l0 + HP_BUF_STRIDE;
                for (i = 0; i < SP_SAD_SZ; i++) {
                    idx = i * 2;
                    dst[i] = DSV_UAVG4(l0[idx], l0[idx + 1], l1[idx], l1[idx + 1]);
                }
                dst += SP_SAD_SZ;
                l0 += 2 * HP_BUF_STRIDE;
            }
            break;
    }
}

typedef struct {
    unsigned total_energy; /* src + rec combined */
    unsigned total_energy_dc, total_energy_ac;
    unsigned energy_src, energy_rec; /* DC + AC combined */
    DSV_SBC signed_dc;
} HAAR_REPORT;

static void
haar_row_n(DSV_SBC *spA, DSV_SBC *spB,
        DSV_SBC *DSV_RESTRICT ll, DSV_SBC *DSV_RESTRICT lh,
        DSV_SBC *DSV_RESTRICT hl, DSV_SBC *DSV_RESTRICT hh, int n)
{
    int x;

    for (x = 0; x < n; x++) {
        int s0, s1, d0, d1;

        s0 = spA[2 * x] + spA[2 * x + 1];
        s1 = spB[2 * x] + spB[2 * x + 1];
        d0 = spA[2 * x] - spA[2 * x + 1];
        d1 = spB[2 * x] - spB[2 * x + 1];

        ll[x] = s0 + s1;
        lh[x] = d0 + d1;
        hl[x] = s0 - s1;
        hh[x] = d0 - d1;
    }
}

/* block sizes are pow of 2; so are lengths */
#define MAKE_LEN_CASES(fn, n, args)   \
    switch (n) {                      \
        case 1:  fn args(1);  break;  \
        case 2:  fn args(2);  break;  \
        case 4:  fn args(4);  break;  \
        case 8:  fn args(8);  break;  \
        case 16: fn args(16); break;  \
        default: fn args(n);  break;  \
    }

static void
haar_row(DSV_SBC *spA, DSV_SBC *spB, DSV_SBC *ll, DSV_SBC *lh, DSV_SBC *hl, DSV_SBC *hh, int n)
{
#define HAAR_ARGS(z) (spA, spB, ll, lh, hl, hh, z)
    MAKE_LEN_CASES(haar_row_n, n, HAAR_ARGS)
}

static void
haar(DSV_SBC *src, DSV_SBC *dst, int width, int height, int lvl)
{
    int y, woff, hoff, ws, hs;
    int n2x2_w, n2x2_h;
    DSV_SBC *spLL;

    woff = DSV_ROUND_SHIFT(width, lvl);
    hoff = DSV_ROUND_SHIFT(height, lvl);

    ws = DSV_ROUND_SHIFT(width, lvl - 1);
    hs = DSV_ROUND_SHIFT(height, lvl - 1);

    n2x2_w = (ws - (ws & 1)) >> 1; /* down to nearest even */
    n2x2_h = (hs - (hs & 1)) >> 1;
    if (n2x2_w == 0 || n2x2_h == 0) {
        return;
    }
    spLL = src;
    for (y = 0; y < n2x2_h; y++) {
        haar_row(src, src + width, dst, dst + woff, dst + hoff * width, dst + woff + hoff * width, n2x2_w);
        /* LL is source of next lvl, its row was already read */
        memcpy(spLL, dst, n2x2_w * sizeof(*dst));
        src += 2 * width;
        spLL += width;
        dst += width;
    }
}

static void
diff_row(DSV_SBC *DSV_RESTRICT d, uint8_t *a, uint8_t *b, int n)
{
    int x;

    for (x = 0; x < n; x++) {
        d[x] = a[x] - b[x];
    }
}

static void
diff_dc_row(DSV_SBC *DSV_RESTRICT d, uint8_t *a, int dc, int n)
{
    int x;

    for (x = 0; x < n; x++) {
        d[x] = a[x] - dc;
    }
}

static void
subband_energy_n(DSV_SBC *sp, int stride, unsigned lq, unsigned *src, unsigned *rec, int hs, int ws)
{
    int x, y;
    unsigned esrc = 0, erec = 0;

    for (y = 0; y < hs; y++) {
        for (x = 0; x < ws; x++) {
            unsigned tmp = abs(sp[x]);
            esrc += tmp;
            erec += tmp * lq >> 15;
        }
        sp += stride;
    }
    *src = esrc;
    *rec = erec;
}

static void
subband_energy(DSV_SBC *sp, int stride, unsigned lq, unsigned *src, unsigned *rec, int hs, int ws)
{
#define ENERGY_ARGS(z) (sp, stride, lq, src, rec, hs, z)
    MAKE_LEN_CASES(subband_energy_n, ws, ENERGY_ARGS)
}

static void
haar_energy(DSV_HME *hme, uint8_t *a, int as, uint8_t *b, int bs, int w, int h,
        int intra, HAAR_REPORT *report, int chroma)
{
    int lvls, l, s, y;
    DSV_SBC temp_src[SQR(DSV_MAX_BLOCK_SIZE)];
    DSV_SBC temp_dst[SQR(DSV_MAX_BLOCK_SIZE)];
    unsigned mx, en_src = 0, en_rec = 0, unsigned_dc;
    DSV_SBC *d;
    DSV_FMETA *fm = hme->fm;
    /* make even */
    w -= (w & 1);
    h -= (h & 1);
    if (w == 0 || h == 0) {
        memset(report, 0, sizeof(*report));
        return;
    }
    fm->cur_plane = chroma;

    d = temp_src;

    if (intra >= 0) {
        for (y = 0; y < h; y++) {
            diff_dc_row(d, a, intra, w);
            d += w;
            a += as;
        }
    } else {
        for (y = 0; y < h; y++) {
            diff_row(d, a, b, w);
            d += w;
            a += as;
            b += bs;
        }
    }
    mx = MAX(w, h);
    lvls = dsv_lb2(mx);
    if (mx > (1 << lvls)) {
        lvls++;
    }
    for (l = 1; l <= lvls; l++) {
        haar(temp_src, temp_dst, w, h, l);
    }
    report->signed_dc = temp_src[0];
    unsigned_dc = abs(temp_src[0]);
    report->total_energy_dc = 2 * unsigned_dc;
    en_src += unsigned_dc;
    en_rec += unsigned_dc;

    report->total_energy_ac = 0;
    for (l = 0; l < lvls; l++) {
        int ws, hs, hoffset;
        /* approximately match P quant (hzcc.c) */
        unsigned lq = hme->rdo_iquant[chroma][l];
        ws = DSV_ROUND_SHIFT(w, lvls - l);
        hs = DSV_ROUND_SHIFT(h, lvls - l);
        hoffset = hs * w;
        /* go thru LH,HL,HH subbands */
        for (s = 1; s < 4; s++) {
            DSV_SBC *sp;
            unsigned sb_energy_src = 0;
            unsigned sb_energy_rec = 0;
            int offset = 0;

            if (s & 1) { /* L */
                offset += ws;
            }
            if (s & 2) { /* H */
                offset += hoffset;
            }
            sp = temp_dst + offset;
            subband_energy(sp, w, lq, &sb_energy_src, &sb_energy_rec, hs, ws);
            report->total_energy_ac += sb_energy_src + sb_energy_rec;
            en_src += sb_energy_src;
            en_rec += sb_energy_rec;
        }
    }

    report->energy_src = en_src;
    report->energy_rec = en_rec;
    report->total_energy = en_src + en_rec;
}

static void
fasthaar(DSV_HME *hme, uint8_t *a, int as, uint8_t *b, int bs, int w, int h,
        int intra, HAAR_REPORT *report, int chroma)
{
#define MAKE_HAAR_CASE(sz)                                                           \
        case sz:                                                                     \
            switch (h) {                                                             \
                case sz:                                                             \
                    haar_energy(hme, a, as, b, bs, sz, sz, intra, report, chroma);   \
                    break;                                                           \
                default:                                                             \
                    haar_energy(hme, a, as, b, bs, sz, h, intra, report, chroma);    \
                    break;                                                           \
            }                                                                        \
            break

    switch (w) {
        MAKE_HAAR_CASE(4);
        MAKE_HAAR_CASE(8);
        MAKE_HAAR_CASE(16);
        MAKE_HAAR_CASE(32);
        default:
            haar_energy(hme, a, as, b, bs, w, h, intra, report, chroma);
            break;
    }
}

#define INTRA_SB_FAC(var) (255 - clamp_u8(128 - abs((dsv_flb2(var) >> 3) - 128)))
#define INTER_SB_FAC(var, err) clamp_u8((dsv_flb2(((var) + 1) * 8) * 2) / (1 + (err)))

/* compute per-subblock factors used for AQ in hzcc.c */
static void
calc_sb_facs(uint8_t *facs, int nxb, unsigned vars[4], unsigned luma_resid[4], unsigned yarea)
{
    int sb00, sb10, sb01, sb11;
    sb00 = 0;
    sb10 = 1;
    sb01 = nxb * 2;
    sb11 = 1 + nxb * 2;
    if (luma_resid == NULL) {
        /* intra */
        facs[sb00] = INTRA_SB_FAC(vars[0] * 4 / yarea);
        facs[sb10] = INTRA_SB_FAC(vars[1] * 4 / yarea);
        facs[sb01] = INTRA_SB_FAC(vars[2] * 4 / yarea);
        facs[sb11] = INTRA_SB_FAC(vars[3] * 4 / yarea);
        return;
    }
    /* inter */
    facs[sb00] = INTER_SB_FAC(vars[0], luma_resid[0]);
    facs[sb10] = INTER_SB_FAC(vars[1], luma_resid[1]);
    facs[sb01] = INTER_SB_FAC(vars[2], luma_resid[2]);
    facs[sb11] = INTER_SB_FAC(vars[3], luma_resid[3]);
}

/* full-pel error of luma and chroma */
static void
yuv_residual_energy(DSV_HME *hme, unsigned err_src[3], unsigned err_rec[3],
        unsigned luma_total_energies[4], unsigned sub_src[4],
        DSV_FRAME *src, DSV_FRAME *ref,
        int bx, int by, int brx, int bry, int bw, int bh,
        int cbx, int cby, int cbrx, int cbry, int cbw, int cbh)
{
    int f, g, z, subpos;
    DSV_PLANE *sp, *rp;
    unsigned sub_rec[4];

    sp = src->planes;
    rp = ref->planes;

    bw /= 2;
    bh /= 2;
    subpos = 0;
    for (g = 0; g <= bh; g += (bh + !bh)) {
        for (f = 0; f <= bw; f += (bw + !bw)) {
            HAAR_REPORT report;

            fasthaar(hme,
                    DSV_GET_XY(sp + 0, bx + f, by + g), sp[0].stride,
                    DSV_GET_XY(rp + 0, brx + f, bry + g), rp[0].stride,
                    bw, bh, -1, &report, 0);

            sub_src[subpos] = report.energy_src;
            sub_rec[subpos] = report.energy_rec;
            luma_total_energies[subpos] = report.total_energy;
            subpos++;
        }
    }
    DSV_ASSERT(subpos == 4);
    err_src[0] = MAX4(sub_src[0], sub_src[1], sub_src[2], sub_src[3]);
    err_rec[0] = MAX4(sub_rec[0], sub_rec[1], sub_rec[2], sub_rec[3]);
    for (z = 1; z < 3; z++) {
        HAAR_REPORT report;

        fasthaar(hme,
                DSV_GET_XY(sp + z, cbx, cby), sp[z].stride,
                DSV_GET_XY(rp + z, cbrx, cbry), rp[z].stride,
                cbw, cbh, -1, &report, z);

        err_src[z] = report.energy_src;
        err_rec[z] = report.energy_rec;
    }
}

#define N_SUBVARS (4 + 1 + 1)
#define SUBVAR_U (4 + 0)
#define SUBVAR_V (4 + 1)

static void
subblock_details(unsigned vars[N_SUBVARS], unsigned avgs[N_SUBVARS],
        DSV_FRAME *src,
        int bx, int by, int bw, int bh,
        int cbx, int cby, int cbw, int cbh)
{
    int f, g;
    int subpos = 0;
    DSV_PLANE *sp;

    sp = src->planes;
    bw /= 2;
    bh /= 2;

    memset(vars, 0, N_SUBVARS * sizeof(unsigned));
    memset(avgs, 0, N_SUBVARS * sizeof(unsigned));

    for (g = 0; g <= bh; g += (bh + !bh)) {
        for (f = 0; f <= bw; f += (bw + !bw)) {
            vars[subpos] = fastdetail(DSV_GET_XY(sp, bx + f, by + g), sp->stride, bw, bh, &avgs[subpos]);
            subpos++;
        }
    }

    vars[4 + 0] = fastdetail(DSV_GET_XY(&sp[1], cbx, cby), sp[1].stride, cbw, cbh, &avgs[4 + 0]);
    vars[4 + 1] = fastdetail(DSV_GET_XY(&sp[2], cbx, cby), sp[2].stride, cbw, cbh, &avgs[4 + 1]);
}

static int
outofbounds(int i, int j, int nxb, int nyb, int y_w, int y_h, DSV_MV *mv)
{
    int dx = mv->u.mv.x;
    int dy = mv->u.mv.y;
    int px, py, limx, limy;

    limx = ((nxb - 1) * y_w) - 1;
    limy = ((nyb - 1) * y_h) - 1;
    px = i * y_w + DSV_SAR(dx, 2);
    py = j * y_h + DSV_SAR(dy, 2);

    return (px < 0 || py < 0 || px >= limx || py >= limy);
}

static int
invalid_block(DSV_FRAME *f, int bx, int by, int bw, int bh, int pad)
{
    int b = f->border * DSV_FRAME_BORDER;
    return (bx - pad) < -b ||
           (by - pad) < -b ||
           (bx + bw + pad) >= (f->width + b) ||
           (by + bh + pad) >= (f->height + b);
}

static int
test_skip_mode(unsigned skip_block_thresh, DSV_MV *refmv, DSV_MV *mv,
        unsigned var_src, int nochange, int good_enough,
        unsigned ydif, unsigned udif, unsigned vdif, unsigned yarea, unsigned carea,
        unsigned residual_energy_src[3], unsigned quant_rd)
{
    unsigned cth, sth;
    int temp_stab, nomotion, tshift = 0;

    sth = 48;
    if (good_enough) {
        sth += 16;
    }
    nomotion = (refmv && MV_LT(refmv, 4)) || !refmv;
    temp_stab = nomotion && MV_LT(mv, 4) && (good_enough || (refmv && DSV_MV_IS_INTRA(refmv)));
    sth *= iisqrt(MAX(var_src, 1) * (quant_rd >> 9));
    sth += yarea * skip_block_thresh;
    sth = MIN(sth, (quant_rd >> (DSV_MAX_QP_BITS + 1)));
    ydif *= yarea;
    udif *= carea;
    vdif *= carea;
    tshift = 7 - (!!temp_stab + !!nochange) * 3;
    sth >>= tshift;
    sth += (quant_rd >> 19) * var_src;
    cth = (sth * carea / yarea);

    if ((residual_energy_src[0] + ydif) <= sth &&
        (residual_energy_src[1] + udif) <= cth &&
        (residual_energy_src[2] + vdif) <= cth
        ) {
        DSV_MV_SET_SKIP(mv, 1);
        mv->u.all = 0;
        mv->err[0] = 0;
        return 1;
    }
    return 0;
}

static void
test_subblock_intra_y(DSV_HME *hme, DSV_MV *mv,
        uint8_t *src_ptr, int src_stride, int nochange,
        int bw, int bh,
        unsigned vars[N_SUBVARS], unsigned avgs[N_SUBVARS],
        unsigned inter_energy[4], unsigned avgs_ref[N_SUBVARS])
{
    int f, g, sbw, sbh, sub_id;
    unsigned err_sub = 0, err_src = 0, err_inter = 0;
    unsigned mask_src = 0, mask_sub = 0;
    unsigned dc_w[4], dc_v[4];
    unsigned base_costs[4];
    unsigned static_factor;
    unsigned avg_quant;
    unsigned quant_sq, qsf_denom, qp_denom;
    int intra_possible = 0;
    unsigned src_savings = 0, sub_savings = 0, src_savings_var = 0, sub_savings_var = 0;
    uint8_t bits[4] = {
        DSV_MASK_INTRA00,
        DSV_MASK_INTRA01,
        DSV_MASK_INTRA10,
        DSV_MASK_INTRA11,
    };

    avg_quant = hme->avg_quant;
    sbw = bw / 2;
    sbh = bh / 2;
    if (sbw == 0 || sbh == 0) {
        return;
    }

    qsf_denom = 4 * bw * bh;
    qp_denom = (SQR(avg_quant) >> DSV_MAX_QP_BITS) + 1;
    static_factor = ((nochange ? 8 : 2) * qsf_denom) / qp_denom;
    quant_sq = SQR(MIN(avg_quant, 1024));

    for (sub_id = 0; sub_id < 4; sub_id++) {
        unsigned qsfv;
        qsfv = (quant_sq + vars[sub_id]) / qsf_denom;
        base_costs[sub_id] = qsfv + vars[sub_id] + static_factor;
        if (inter_energy[sub_id] > base_costs[sub_id]) {
            intra_possible = 1;
        }
    }

    if (!intra_possible) {
        return;
    }

    sub_id = 0;
    for (g = 0; g <= sbh; g += sbh) {
        for (f = 0; f <= sbw; f += sbw) {
            unsigned avg_src, avg_sub;
            HAAR_REPORT src_report, sub_report;
            unsigned src_bias;
            unsigned src_cost, sub_cost;
            int sub_better, src_better;

            src_bias = SQR(MIN(vars[sub_id] + 64, 65535)) / qp_denom;
            avg_src = avgs[sub_id];
            avg_sub = avgs_ref[sub_id];

            err_inter += inter_energy[sub_id];

            fasthaar(hme, src_ptr + f + g * src_stride, src_stride, NULL, 0, sbw, sbh, avg_src, &src_report, 0);

            if (avg_src == avg_sub) {
                sub_report = src_report;
            } else {
                DSV_SBC old_dc, new_dc;
                int ac_src, ac_rec;
                /* (relatively accurately) reproduce DC energy shift caused by different DC prediction instead of recomputing Haar energy */
                new_dc = src_report.signed_dc + ((int) avg_src - (int) avg_sub) * (sbw * sbh);
                sub_report.signed_dc = new_dc;

                old_dc = abs(src_report.signed_dc);
                new_dc = abs(new_dc);

                ac_src = (int) src_report.energy_src - old_dc;
                ac_rec = (int) src_report.energy_rec - old_dc;

                sub_report.energy_src = ac_src + new_dc;
                sub_report.energy_rec = ac_rec + new_dc;
                sub_report.total_energy_dc = 2 * new_dc;
                sub_report.total_energy_ac = src_report.total_energy_ac;
                sub_report.total_energy = src_report.total_energy - src_report.total_energy_dc + sub_report.total_energy_dc;
            }
            src_report.total_energy += src_bias;
            src_cost = src_report.total_energy + base_costs[sub_id];
            sub_cost = sub_report.total_energy + base_costs[sub_id];
            src_better = src_cost < inter_energy[sub_id];
            sub_better = sub_cost < inter_energy[sub_id];
            if (src_better) {
                mask_src |= bits[sub_id];
                src_savings += inter_energy[sub_id] - src_cost;
                src_savings_var += vars[sub_id];
            }
            if (sub_better) {
                mask_sub |= bits[sub_id];
                sub_savings += inter_energy[sub_id] - sub_cost;
                sub_savings_var += vars[sub_id];
            }

            err_src += src_report.total_energy;
            err_sub += sub_report.total_energy;
            dc_w[sub_id] = src_report.total_energy;
            dc_v[sub_id] = avg_src;

            sub_id++;
        }
    }

    if (mask_src || mask_sub) {
        int src_worthwhile, sub_worthwhile;
        unsigned minvar = MIN4(vars[0], vars[1], vars[2], vars[3]);
        src_savings = MIN(src_savings, 32768);
        sub_savings = MIN(sub_savings, 32768);
        src_worthwhile = (4 * src_savings) > (src_savings_var + (quant_sq >> 9));
        sub_worthwhile = (4 * sub_savings) > (sub_savings_var + (quant_sq >> 9));
        if ((src_worthwhile && mask_src) || (sub_worthwhile && mask_sub)) {
            int sub_better = (err_sub + minvar + static_factor) < 2 * err_inter;
            int src_better = (err_src + minvar + static_factor) < 2 * err_inter;

            if (sub_better || src_better) {
                if (src_better && (err_src < 2 * err_sub)) {
                    unsigned best_dc = 0;
                    unsigned i, w, dc_tot = 0;
                    for (i = 0; i < 4; i++) {
                        w = MAX(dc_w[i], 1);
                        w = ((1 << 19) / w);  /* inverse weights */
                        dc_tot += w;
                        best_dc += w * dc_v[i];
                    }
                    best_dc /= dc_tot;

                    DSV_ASSERT(best_dc <= 255);
                    mv->submask = mask_src;
                    mv->dc = best_dc | DSV_SRC_DC_PRED;
                } else if (sub_better) {
                    mv->submask = mask_sub;
                    mv->dc = 0;
                }
                if (mv->submask) {
                    DSV_MV_SET_INTRA(mv, 1);
                }
            }
        }
    }
}

#define NNEIGH 9
static void
set_neighbor(DSV_MV *mv, DSV_MV *vecs, int x, int y, int nbx, int nby)
{
    mv->u.all = 0;

    if ((unsigned) x >= (unsigned) nbx ||
        (unsigned) y >= (unsigned) nby) {
        return;
    }
    *mv = vecs[x + y * nbx];
}

static void
get_neighbors(DSV_MV *vecs, DSV_HME *hme, int x, int y, int step, DSV_MV *n, int isref)
{
    int i, nbx, nby;
    DSV_PARAMS *curp;

    curp = hme->params;

    for (i = 0; i < NNEIGH; i++) {
        n[i].u.all = 0;
    }
    if (isref) {
        DSV_PARAMS *refp;
        int refx, refy;

        refp = hme->ref_params;
        dsv_get_refmv_coords(refp, curp, x, y, &refx, &refy);
        x = refx;
        y = refy;
        nbx = refp->nblocks_h;
        nby = refp->nblocks_v;
    } else {
        nbx = curp->nblocks_h;
        nby = curp->nblocks_v;
    }
    if ((unsigned) x >= (unsigned) nbx ||
        (unsigned) y >= (unsigned) nby) {
        return;
    }

    if (isref) {
        /* simple box around x,y */
        set_neighbor(&n[0], vecs, x, y, nbx, nby);
        set_neighbor(&n[1], vecs, x + step, y, nbx, nby);
        set_neighbor(&n[2], vecs, x - step, y + step, nbx, nby);
        set_neighbor(&n[3], vecs, x, y + step, nbx, nby);
        set_neighbor(&n[4], vecs, x + step, y + step, nbx, nby);
    } else {
        /* only use left/up neighbors */
        set_neighbor(&n[0], vecs, x - 2 * step, y, nbx, nby);
        set_neighbor(&n[1], vecs, x, y - 2 * step, nbx, nby);
        set_neighbor(&n[2], vecs, x - 2 * step, y - step, nbx, nby);
        set_neighbor(&n[3], vecs, x + step, y - 2 * step, nbx, nby);
        set_neighbor(&n[4], vecs, x + 2 * step, y - step, nbx, nby);
    }

    set_neighbor(&n[5], vecs, x - step, y, nbx, nby);
    set_neighbor(&n[6], vecs, x, y - step, nbx, nby);
    set_neighbor(&n[7], vecs, x - step, y - step, nbx, nby);
    set_neighbor(&n[8], vecs, x + step, y - step, nbx, nby);
}

static int
calc_zero_bias(int has_ref, DSV_MV nei[NNEIGH], DSV_MV neiref[NNEIGH], int qthresh)
{
    /* correlate local motion for jitter suppression */
    int ne, nz = 0;
    int zero_bias = 0;

    if (qthresh == 0) {
        return 0;
    }

    for (ne = 0; ne < NNEIGH; ne++) {
        if (nei[ne].u.all == 0) {
            nz += 1;
        }
        if (has_ref && neiref[ne].u.all == 0) {
            nz += ((ne == 0) ? 2 : 1);
        }
    }
    zero_bias = nz * qthresh / (4 * (NNEIGH - 1));
    return MAX(zero_bias, 0);
}

#define MV_NOT_CACHED 0

#define MV_HASH(x, y) ((DSV_S2U(x) + 17 * DSV_S2U(y)) & (DSV_MV_CACHE_SIZE - 1))

static void
clear_mv_cache(DSV_HME *hme)
{
    int b;
    for (b = 0; b < DSV_MV_CACHE_SIZE; b++) {
        hme->mv_cache.score[b] = MV_NOT_CACHED;
    }
}

static void
put_mv_cache(DSV_HME *hme, int x, int y, unsigned score)
{
    uint32_t i = MV_HASH(x, y);
    hme->mv_cache.x[i] = x;
    hme->mv_cache.y[i] = y;
    hme->mv_cache.score[i] = score ? score : 1; /* avoid zero (aka MV_NOT_CACHED) */
}

static unsigned
get_mv_cache(DSV_HME *hme, int x, int y)
{
    uint32_t i = MV_HASH(x, y);
    if (hme->mv_cache.x[i] == x && hme->mv_cache.y[i] == y) {
        return hme->mv_cache.score[i];
    }
    return MV_NOT_CACHED;
}

static unsigned
subpixel_ME(
        DSV_HME *hme,
        DSV_MV *mvf, /* motion vector field */
        DSV_MV *mv, /* OUTPUT: will return just the subpel components */
        int fpelx, int fpely,
        DSV_FRAME *src, DSV_FRAME *ref,
        int i, int j,
        unsigned best, unsigned var_src, unsigned qthresh,
        int bx, int by, int bw, int bh,
        int has_ref, DSV_MV nei[NNEIGH], DSV_MV neiref[NNEIGH], PSY_COEFS *psy)
{
    uint8_t halfpel[SQR(HP_BUF_STRIDE)];
    uint8_t qpelref[SQR(SP_SAD_SZ)];
    static READONLY int dx[4] = { 1, -1, 0,  0 };
    static READONLY int dy[4] = { 0,  0, 1, -1 };
    int xx, yy, n;
    unsigned score, quad[4];
    unsigned yarea, ms1, ms2;
    int pri[2], sec[2], diag[2], bestv[2];
    int *testv[3];
    int area_ratio, iarea_ratio;
    DSV_PARAMS *params = hme->params;
    int zero_bias = 0;
    uint8_t *src_sp;
    int srcstride;

    mv->u.mv.x = 0; /* set default result as full pel */
    mv->u.mv.y = 0;

    if (best == 0) {
        return best;
    }

    if (fpelx == 0 && fpely == 0) {
        zero_bias = calc_zero_bias(has_ref, nei, neiref, qthresh);
        if ((unsigned) zero_bias >= best) {
            return best;
        }
        best -= zero_bias;
    }
    testv[0] = pri;
    testv[1] = sec;
    testv[2] = diag;
    yarea = bw * bh;

    /* scale down to match area */
    area_ratio = 8 * (SP_SAD_SZ * SP_SAD_SZ) / yarea;
    iarea_ratio = 8 * yarea / (SP_SAD_SZ * SP_SAD_SZ);
    best = best * area_ratio >> 3;

    for (n = 0; n < 4; n++) {
        int vx, vy;

        vx = bx + fpelx + dx[n];
        vy = by + fpely + dy[n];
        quad[n] = get_mv_cache(hme, vx, vy);
        if (quad[n] == MV_NOT_CACHED) {
            quad[n] = fastmetr(
                    DSV_GET_XY(src->planes + 0, bx, by), src->planes[0].stride,
                    DSV_GET_XY(ref->planes + 0, vx, vy), ref->planes[0].stride, bw, bh, psy);
            put_mv_cache(hme, vx, vy, quad[n]);
        }
    }

    xx = bx + ((bw >> 1) - ((SP_SAD_SZ + 1) / 2));
    yy = by + ((bh >> 1) - ((SP_SAD_SZ + 1) / 2));
    src_sp = DSV_GET_XY(src->planes + 0, xx, yy);
    srcstride = src->planes[0].stride;
    /* interpolate into half-pel */
    /* offset by 1 in x and y so we can do negative hpel */
    subpel2x(halfpel, DSV_GET_XY(ref->planes + 0,
            xx + fpelx - 1,
            yy + fpely - 1), ref->planes[0].stride);

#define SETVXY(v, x, y) v[0] = x; v[1] = y
#define SETVV(v, n) v[0] = n[0]; v[1] = n[1]

    SETVXY(bestv, 0,  0);
    SETVXY(pri,   0, -1);
    SETVXY(sec,  -1,  0);

    ms1 = quad[1];
    ms2 = quad[3];

    if (quad[3] >= quad[2]) {
        SETVXY(pri, 0, 1);
        ms2 = quad[2];
    }
    if (quad[1] >= quad[0]) {
        SETVXY(sec, 1, 0);
        ms1 = quad[0];
    }
    if (ms2 > ms1) {
        int tv[2]; /* swap */
        SETVV(tv, sec);
        SETVV(sec, pri);
        SETVV(pri, tv);
    }

    SETVXY(diag, pri[0] + sec[0], pri[1] + sec[1]);

    for (n = 0; n <= 6; n++) {
        int t[2];
        unsigned mvscore, spbias = 0;
        int qpel;

        if (n == 6) {
            t[0] = pri[0] + diag[0];
            t[1] = pri[1] + diag[1];
        } else {
            int hpel = !(n & 1);
            t[0] = testv[n >> 1][0] * (1 << hpel);
            t[1] = testv[n >> 1][1] * (1 << hpel);
        }
        qpel = (t[0] | t[1]) & 1;

        if (qpel && params->effort < 8) { /* skip qpel at low effort */
            continue;
        }
        /* bias against/for subpel depending on source detail */
        if (!hme->params->lossless) {
            spbias = (var_src * ((((fpelx == 0 && fpely == 0)) ? 8 : 1) + !(t[0] & t[1] & 2)) / 512);
        }
        mvscore = mv_cost(mvf, params, i, j,
                MK_MV_COMP(fpelx, 0, t[0]),
                MK_MV_COMP(fpely, 0, t[1]), hme->avg_quant);
        if ((spbias + mvscore) >= best) {
            continue; /* no point in trying since the bias will make the comparison fail */
        }
        bilinear_qpel(qpelref, halfpel, t[0], t[1]);
        score = metr_sp(src_sp, srcstride, qpelref, psy);
        score += mvscore;

        if (best > score + spbias) {
            best = score;
            SETVV(bestv, t);
        }
    }
    mv->u.mv.x = bestv[0];
    mv->u.mv.y = bestv[1];
    /* add bias back so it doesn't influence error analysis */
    return (best * iarea_ratio >> 3) + zero_bias;
}

static int
remove_dupes(DSV_MV **list, int n)
{
    int i, j, newn = 0;

    for (j = 0; j < n; j++) {
        DSV_MV *mv = list[j];
        for (i = 0; i < newn; i++) {
            if (mv->u.all == list[i]->u.all) {
                break;
            }
        }
        if (i == newn) {
            list[newn++] = mv;
        }
    }
    return newn;
}

/* NOTE: assumes 'vx, vy' are fpel */
#define ADD_MV_XY(list, vx, vy)               \
do {                                          \
    DSV_MV tmv;                               \
    tmv.u.mv.x = (vx) * 4;                    \
    tmv.u.mv.y = (vy) * 4;                    \
    n = add_mv_to_list(hme, list, n, &tmv);   \
} while(0)

/* NOTE: assumes 'mv' is qpel */
static int
add_mv_to_list(DSV_HME *hme, DSV_MV **list, int n, DSV_MV *mv)
{
    list[n] = &hme->mv_bank[hme->n_mv_bank_used++];
    QP2FP(list[n], mv);
    return n + 1;
}

static int
add_neighbors(int n, DSV_MV **list, DSV_MV nei[NNEIGH], DSV_HME *hme)
{
    int ne;

    for (ne = 0; ne < NNEIGH; ne++) {
        n = add_mv_to_list(hme, list, n, &nei[ne]);
    }
    return n;
}

static int
add_spatial_prediction(int i, int j, int n, DSV_MV **list, DSV_MV *mvf, DSV_HME *hme)
{
    DSV_MV tmv;
    int px, py;

    dsv_movec_pred(mvf, hme->params, i, j, &px, &py);
    tmv.u.mv.x = px;
    tmv.u.mv.y = py;
    return add_mv_to_list(hme, list, n, &tmv);
}

/* prune vectors that don't conform with the rest and take the new list's average */
static int
find_inliers(DSV_MV **list, DSV_MV **newl, int n, int *ax, int *ay)
{
    int i;
    unsigned dist[16], avgd = 0, sad = 0, thresh;
    int avgx, avgy;
    int nin = 0;

    if (n == 0) {
        return 0;
    }
    if (n > 16) {
        DSV_ASSERT(0);
        return 0;
    }
    avgx = *ax;
    avgy = *ay;
    for (i = 0; i < n; i++) {
        dist[i] = (ABSDIF(list[i]->u.mv.x, avgx) + ABSDIF(list[i]->u.mv.y, avgy));
        avgd += dist[i];
    }
    avgd /= n;
    for (i = 0; i < n; i++) {
        sad += ABSDIF(dist[i], avgd);
    }
    thresh = avgd + sad / n; /* average dist + average absolute dist = thresh */
    avgx = 0;
    avgy = 0;
    for (i = 0; i < n; i++) {
        if (dist[i] <= thresh) {
            avgx += list[i]->u.mv.x;
            avgy += list[i]->u.mv.y;
            newl[nin] = list[i];
            nin++;
        }
    }
    if (nin == 0) {
        return 0;
    }
    *ax = avgx / nin;
    *ay = avgy / nin;
    return nin;
}

static int
refine_best_fpel_cand(DSV_HME *hme, int level, int i, int j,
       /* both input and output: */ int *bestx, int *besty, unsigned *best,
        unsigned good_enough_thresh, unsigned minthresh,
        uint8_t *src_ptr, int src_stride,
        int bx, int by, int bw, int bh, PSY_COEFS *psy,
        int cbx, int cby, int cbw, int cbh)
{
    int k, tvx, tvy, step;
    DSV_FRAME *src, *ref;
    DSV_PLANE *rp;
    step = 1 << level;
    src = hme->src[level];
    ref = hme->ref[level];
    rp = ref->planes + 0;

    while (1) {
        unsigned score;
        int found_new_best = 0;

        for (k = 0; k < (N_SEARCH_PTS / 2 + 1); k++) {
            int pvx, pvy;

            tvx = *bestx + rectx[k]; /* relative (to the block) vector */
            tvy = *besty + recty[k];
            pvx = bx + tvx; /* 'picture' space vector */
            pvy = by + tvy;

            if (invalid_block(ref, pvx, pvy, bw, bh, 0)) {
                continue;
            }

            score = get_mv_cache(hme, pvx, pvy);
            if (score == MV_NOT_CACHED) {
                score = fastmetr(src_ptr, src_stride,
                        DSV_GET_XY(rp, pvx, pvy), rp->stride, bw, bh, psy);
                if (hme->enc->do_chroma_me && level != 0) {
                    int cpl, hs, vs;
                    int cbmx, cbmy;
                    unsigned cscore = 0;
                    hs = DSV_FORMAT_H_SHIFT(hme->params->vidmeta->subsamp);
                    vs = DSV_FORMAT_V_SHIFT(hme->params->vidmeta->subsamp);
                    cbmx = cbx + DSV_SAR(tvx, hs);
                    cbmy = cby + DSV_SAR(tvy, vs);
                    for (cpl = 1; cpl <= 2; cpl++) {
                        cscore += fastmetr(
                                DSV_GET_XY(src->planes + cpl, cbx, cby),
                                (src->planes + cpl)->stride,
                                DSV_GET_XY(ref->planes + cpl, cbmx, cbmy),
                                (ref->planes + cpl)->stride, cbw, cbh, &chroma_me_psy);
                    }
                    BLEND_SCORES(score, cscore);
                }

                put_mv_cache(hme, pvx, pvy, score);
            }
            /* good enough */
            if (level == 0 && (!tvx && !tvy) && (score <= good_enough_thresh || score <= minthresh)) {
                *bestx = tvx;
                *besty = tvy;
                *best = score;
                return (score <= good_enough_thresh);
            }
            score += mv_cost(hme->mvf[level], hme->params, i, j,
                    MK_MV_COMP(tvx * step, 0, 0),
                    MK_MV_COMP(tvy * step, 0, 0), hme->avg_quant);
            if (*best > score) {
                *best = score;
                *bestx = tvx;
                *besty = tvy;
                found_new_best = 1;
                break;
            }
        }
        if (!found_new_best) {
            return 0;
        }
    }
}

typedef struct {
    unsigned total_err, n_in_avg, n_active;
    int nintra, ndiff, num_eligible_blocks;
    int total_ivar, total_var, total_active_var;
} HME_FRAME_STATS;

/* mode decision + block metric gathering
 * src = source block
 * ogr = original ref frame block at full-pel motion (x, y)
 * ref = reconstructed ref frame block at full-pel motion (x, y)
 */
static int
mode_decision(DSV_HME *hme, uint8_t *src_ptr, int src_stride,
        DSV_MV *mv, int level,
        int bx, int by, int bw, int bh,
        int cbx, int cby, int cbmx, int cbmy, int cbw, int cbh,
        unsigned best,
        unsigned avg_src, unsigned var_src,
        unsigned avg_ref, unsigned var_ref,
        int picvx, int picvy,
        unsigned vars[N_SUBVARS], unsigned avgs[N_SUBVARS],
        unsigned avgs_ref[N_SUBVARS],
        int good_enough, int i, int j, int nxb, int nyb,
        unsigned quant_rd)
{
    unsigned yarea, carea;
    DSV_MV *refmv = NULL;
    unsigned residual_energy_src[3];
    unsigned residual_energy_rec[3];
    unsigned luma_total_energies[4];
    unsigned luma_sub[4];
    int nochange, doskip;
    uint8_t *sb_facs = hme->enc->sb_facs + (i * 2) + (j * 2) * nxb * 2;
    unsigned doskipthresh = ((1 << 30) / (SQR(hme->avg_quant) + 1));
    DSV_FRAME *src, *ref;

    src = hme->src[level];
    ref = hme->ref[level];

    refmv = dsv_get_refmv(hme->ref_mvf, hme->ref_params, hme->params, i, j);

    yarea = bw * bh;
    carea = cbw * cbh;

    DSV_MV_SET_SIMCMPLX(mv, 0);

    yuv_residual_energy(hme, residual_energy_src, residual_energy_rec,
            luma_total_energies, luma_sub, src, ref,
            bx, by, picvx, picvy, bw, bh,
            cbx, cby, cbmx, cbmy, cbw, cbh);

    calc_sb_facs(sb_facs, nxb, vars, luma_sub, yarea);

    nochange = !hme->enc->diff_map[(i << hme->enc->curr_h_scale) + (j << hme->enc->curr_v_scale) * hme->params->max_blocks_h];

    doskipthresh = CLAMP(doskipthresh, 0, 256);
    doskip = (var_src >= doskipthresh || var_ref >= doskipthresh);
    if (doskip && (good_enough || mv->u.all == 0) && hme->enc->skip_block_thresh >= 0 && !hme->params->lossless) {
        if (test_skip_mode(
                hme->enc->skip_block_thresh, refmv, mv,
                var_src, nochange, good_enough,
                SQR(ABSDIF(avg_src, avg_ref)), /* Y */
                SQR(ABSDIF(avgs[SUBVAR_U], avgs_ref[SUBVAR_U])), /* U */
                SQR(ABSDIF(avgs[SUBVAR_V], avgs_ref[SUBVAR_V])), /* V */
                yarea, carea,
                residual_energy_src, quant_rd
                )) {
            /* don't bother with anything else if we're skipping the block anyway */
            return 0;
        }
    }

    /* see if we can afford to zero out the residuals */
    if (DO_NOXMIT && (!good_enough || mv->u.all) &&
        !outofbounds(i, j, nxb, nyb, hme->params->blk_w, hme->params->blk_h, mv) && !hme->params->lossless) {
        unsigned xth = (quant_rd >> 19) * yarea;

        xth += var_ref;
        xth = USUB(xth, (yarea * 2));
        xth = xth * hme->avg_quant >> (DSV_MAX_QP_BITS + 3);

        if (avg_src < 64) {
            xth = (xth * avg_src) >> 6;
        }
        if (residual_energy_rec[0] < xth) {
            DSV_MV_SET_NOXMITY(mv, 1);
        }

        xth = xth * carea / (8 * yarea);
        if (residual_energy_rec[1] < xth && residual_energy_rec[2] < xth) {
            DSV_MV_SET_NOXMITC(mv, 1);
        }


#if NO_RESIDUALS
        DSV_MV_SET_NOXMITY(mv, 1);
#if NO_RESIDUALS == 2
        DSV_MV_SET_NOXMITC(mv, 1);
#endif
#endif
    }

#if 1 /* have intra blocks */
    if (!DSV_MV_IS_NOXMITY(mv)) {
        test_subblock_intra_y(hme, mv, src_ptr, src_stride, nochange, bw, bh, vars, avgs, luma_total_energies, avgs_ref);
    }
#endif
    if (!DSV_MV_IS_INTRA(mv)) {
        if (best <= var_ref) {
            DSV_MV_SET_SIMCMPLX(mv, 1);
        }
    } else {
        DSV_PLANE *ogr;
        HAAR_REPORT mv_report;
        int is_fade;

        ogr = hme->ogr[level]->planes + 0;
        /* inter test with source reference */
        fasthaar(hme, src_ptr, src_stride, DSV_GET_XY(ogr, picvx, picvy), ogr->stride,
                    bw, bh, -1, &mv_report, 0);

        is_fade = mv_report.total_energy_dc > 3 * mv_report.total_energy_ac;
        /* if fading, then do all intra so that a fade is actually performed
         * instead of having one or two subblocks a different color
         */
        if (is_fade) {
            mv->submask = DSV_MASK_ALL_INTRA;
        }
    }
    return 1;
}

static void
estimate_block(DSV_HME *hme, int level, int i, int j, int nxb, int nyb,
        DSV_MV *parent, int gx, int gy,
        unsigned quant_rd, HME_FRAME_STATS *stats)
{
    uint8_t *src_ptr;
    int src_stride;
    int dx, dy;
    int bx, by, bw, bh; /* luma block */
    int cbx, cby, cbw, cbh; /* chroma block */
    int k, n = 0;
    DSV_MV *cands[MAX_CANDS];
    unsigned best, score_zero, score_la, score_g, best_score;
    unsigned qthresh, minthresh, good_enough = 0;
    int lax = 0, lay = 0, motion_bias;
    PSY_COEFS psy;
    unsigned var_src = 0, avg_src = 0;
    unsigned vars[N_SUBVARS], avgs[N_SUBVARS];
    unsigned zo_score = 0, yarea;
    DSV_MV *mv, *mvf;
    int hs, vs;
    DSV_FRAME *src, *ref, *ogr;
    unsigned parent_mask;
    int y_w, y_h;
    unsigned nzeros = NNEIGH;
    DSV_MV nei[NNEIGH];
    DSV_MV neiref[NNEIGH];
    int has_ref;
    int step;

    y_w = hme->params->blk_w;
    y_h = hme->params->blk_h;

    src = hme->src[level];
    ref = hme->ref[level];
    ogr = hme->ogr[level];

    step = 1 << level;
    parent_mask = ~(unsigned) ((step << 1) - 1);

    mvf = hme->mvf[level];

    hs = DSV_FORMAT_H_SHIFT(hme->params->vidmeta->subsamp);
    vs = DSV_FORMAT_V_SHIFT(hme->params->vidmeta->subsamp);

    bx = (i * y_w) >> level;
    by = (j * y_h) >> level;
    cbx = bx >> hs;
    cby = by >> vs;

    hme->n_mv_bank_used = 0;
    clear_mv_cache(hme);

    src_ptr = DSV_GET_XY(src->planes + 0, bx, by);
    src_stride = src->planes[0].stride;

    bw = CLAMP(y_w, 0, src->planes[0].w - bx);
    bh = CLAMP(y_h, 0, src->planes[0].h - by);
    cbw = CLAMP(y_w >> hs, 0, src->planes[1].w - cbx);
    cbh = CLAMP(y_h >> vs, 0, src->planes[1].h - cby);

    /* bounds check for safety */
    if (bw <= 1 || bh <= 1 || cbw <= 1 || cbh <= 1 || (bx >= src->width) || (by >= src->height)) {
        /* mvf is zero-initialized (which is what we want in this case) */
        return;
    }
    yarea = bw * bh;

    subblock_details(vars, avgs, src,
            bx, by, bw, bh,
            cbx, cby, cbw, cbh);
    var_src = DSV_SUM4(vars[0], vars[1], vars[2], vars[3]);
    avg_src = DSV_UAVG4(avgs[0], avgs[1], avgs[2], avgs[3]);

    if (level == 0) {
        psy.err_weight = 2;
        psy.tex_weight = 1;
        psy.avg_weight = 0;
    } else if (level == 1) {
        psy.err_weight = 1;
        psy.tex_weight = 0;
        psy.avg_weight = 0;
    } else {
        psy.err_weight = 1;
        psy.tex_weight = 0;
        psy.avg_weight = 1;
    }

    if (var_src <= (unsigned) (yarea * hme->avg_quant >> 6)) {
        motion_bias = 0; /* zero it to keep smooth motion smooth */
    } else {
        motion_bias = (var_src * hme->avg_quant) / ((128 + (abs(gx) + abs(gy))) * yarea);
    }
    has_ref = (hme->ref_mvf != NULL);
    get_neighbors(mvf, hme, i, j, step, nei, 0);
    if (has_ref) { /* if we have access to the previous frame's MVs */
        get_neighbors(hme->ref_mvf, hme, i, j, step, neiref, 1);
    }
    /* add zero vector first */
    ADD_MV_XY(cands, 0, 0);
    if (parent != NULL) {
#define N_POINTS (1 + 8)
        static READONLY int pt[N_POINTS * 2] = { 0, 0,
                -2,  0,   2, 0,   0, -2,    0, 2,
                -2, -2,   2, 2,   2, -2,   -2, 2 };
        int m, x, y, pi, pj;
        int sumx = 0, sumy = 0, npar = 0;
        DSV_MV *lcand[16];

        pi = i & parent_mask;
        pj = j & parent_mask;
        for (m = 0; m < N_POINTS; m++) {
            x = pi + pt[(m << 1) + 0] * step;
            y = pj + pt[(m << 1) + 1] * step;
            if (x >= 0 && x < nxb && y >= 0 && y < nyb) {
                DSV_MV *pmv = parent + x + y * nxb;
                sumx += pmv->u.mv.x;
                sumy += pmv->u.mv.y;
                lcand[npar] = pmv;
                npar++;
            }
        }
        if (npar) {
            int nl;
            DSV_MV *newl[16];
            lax = sumx / npar;
            lay = sumy / npar;
            nl = find_inliers(lcand, newl, npar, &lax, &lay);
            ADD_MV_XY(cands, lax, lay);
            lax = DSV_SAR(lax, level);
            lay = DSV_SAR(lay, level);
            if (level == 0) {
                n = add_spatial_prediction(i, j, n, cands, mvf, hme);
            }
            /* add spatial and temporal neighbors as predictions */
            n = add_neighbors(n, cands, nei, hme);
            if (has_ref && hme->params->effort > 5) {
                n = add_neighbors(n, cands, neiref, hme);
            }
            ADD_MV_XY(cands, gx, gy);

            for (m = 0; m < nl; m++) {
                ADD_MV_XY(cands, newl[m]->u.mv.x, newl[m]->u.mv.y);
            }
        }
    }
    /* scale candidates down to the resolution of the current pyramid level */
    for (k = 0; k < n; k++) {
        cands[k]->u.mv.x = DSV_SAR(cands[k]->u.mv.x, level);
        cands[k]->u.mv.y = DSV_SAR(cands[k]->u.mv.y, level);
    }
    DSV_ASSERT(n <= MAX_CANDS);
    /* we only care about unique non-zero vectors */
    n = remove_dupes(cands, n);

    best = 0;
    best_score = score_zero = score_la = score_g = UINT_MAX;
    /* find best candidate */
    for (k = 0; k < n; k++) {
        int pvx, pvy;
        unsigned score;

        dx = cands[k]->u.mv.x;
        dy = cands[k]->u.mv.y;

        pvx = bx + dx;
        pvy = by + dy;
        if (invalid_block(ref, pvx, pvy, bw, bh, 0)) {
            continue;
        }
        score = get_mv_cache(hme, pvx, pvy);
        if (score == MV_NOT_CACHED) {
            score = fastmetr(src_ptr, src_stride,
                            DSV_GET_XY(ref->planes + 0, pvx, pvy),
                            (ref->planes + 0)->stride, bw, bh, &psy);
            if (hme->enc->do_chroma_me && level != 0) {
                int cbmx, cbmy;
                int cpl;
                unsigned cscore = 0;

                cbmx = cbx + DSV_SAR(dx, hs);
                cbmy = cby + DSV_SAR(dy, vs);
                for (cpl = 1; cpl <= 2; cpl++) {
                    cscore += fastmetr(
                            DSV_GET_XY(src->planes + cpl, cbx, cby),
                            (src->planes + cpl)->stride,
                            DSV_GET_XY(ref->planes + cpl, cbmx, cbmy),
                            (ref->planes + cpl)->stride, cbw, cbh, &chroma_me_psy);
                }
                BLEND_SCORES(score, cscore);
            }
            put_mv_cache(hme, pvx, pvy, score);
        }

        if (dx == 0 && dy == 0) {
            score_zero = score;
        }
        score += mv_cost(mvf, hme->params, i, j,
                MK_MV_COMP(dx * step, 0, 0),
                MK_MV_COMP(dy * step, 0, 0), hme->avg_quant);
        if (dx == lax && dy == lay) {
            score = USUB(score, (motion_bias >> level));
            score_la = score;
        }
        if (dx == gx && dy == gy) {
            score += 16 * yarea / MAX(k, 1); /* k can't be zero here but why not be extra safe? */
            score_g = score;
        }
        if (best_score > score) {
            best_score = score;
            best = k;
        }
    }

    dx = cands[best]->u.mv.x;
    dy = cands[best]->u.mv.y;

    mv = &mvf[i + j * nxb];

    best = best_score;

    qthresh = (unsigned) (MIN(hme->avg_quant, 1024) * yarea >> 11);
    if ((best < (qthresh * MAX(64, 255 - avg_src) / 64)) && (score_la < (1 << 20))) {
        if (score_la <= best || ABSDIF(best, score_la) <= (var_src / 2)) {
            best = (level == 0) ? score_la : 0;
            dx = lax;
            dy = lay;
        }
    }

    /* increase threshold depending on the motion of neighboring blocks */
    for (k = 0; k < NNEIGH; k++) {
        nzeros -= (nei[k].u.all != 0);
    }

    qthresh = MAX(qthresh, (((SQR(level + 1) * yarea * SQR(nzeros)) + 32) >> 6));

    /* compare to source reference frame */
    zo_score = fastmetr(src_ptr, src_stride,
            DSV_GET_XY(&ogr->planes[0], bx, by),
            ogr->planes[0].stride, bw, bh, &psy);
    if (hme->enc->do_chroma_me) {
        int cpl;
        unsigned cscore = 0;
        for (cpl = 1; cpl <= 2; cpl++) {
            cscore += fastmetr(
                    DSV_GET_XY(src->planes + cpl, cbx, cby),
                    (src->planes + cpl)->stride,
                    DSV_GET_XY(ogr->planes + cpl, cbx, cby),
                    (ogr->planes + cpl)->stride, cbw, cbh, &chroma_me_psy);
        }
        BLEND_SCORES(zo_score, cscore);
    }

    if (zo_score <= qthresh) {
        /* bias towards zero vector */
        best = (level == 0) ? (score_zero - (score_zero >> (1 + NNEIGH - nzeros))) : 0;
        dx = 0;
        dy = 0;
    }
    minthresh = 0;
    if (lax == 0 && lay == 0 && gx == 0 && gy == 0) {
        minthresh = (SQR(MIN(hme->avg_quant, 1024)) * 8 / (ABSDIF(score_g, score_la) + zo_score + 1));
    }
    /* try to improve upon the best candidate vector by
     * searching in a rectangular fashion around it */
    good_enough = refine_best_fpel_cand(hme, level, i, j,
            &dx, &dy, &best, qthresh, minthresh,
            src_ptr, src_stride,
            bx, by, bw, bh, &psy, cbx, cby, cbw, cbh);

    /* scale vector back to full-resolution */
    mv->u.mv.x = dx * step;
    mv->u.mv.y = dy * step;

    /* mode decision and potential subpixel motion estimation at base level */
    if (level == 0) {
        int fpelx, fpely, cbmx, cbmy; /* full-pel MV coords & chroma versions of them */
        int picvx, picvy; /* absolute (picture-space) vector */
        unsigned var_ref = 0, avg_ref = 0;
        unsigned vars_ref[N_SUBVARS], avgs_ref[N_SUBVARS];
        int eprm = 0;

        fpelx = mv->u.mv.x;
        fpely = mv->u.mv.y;
        if (fpelx == lax && fpely == lay) {
            best += motion_bias;
        }
        mv->u.all = 0;
        /* try subpel ? */
        if (hme->params->effort >= 4) {
            /* first search local average from parents */
            if (score_la <= best && hme->params->effort >= 8 &&
                    !invalid_block(ref, bx + lax, by + lay, bw, bh, 4)) {
                best = subpixel_ME(hme, mvf, mv, lax, lay, src, ref, i, j,
                        best, var_src, qthresh, bx, by, bw, bh, has_ref, nei, neiref, &psy);
                if (mv->u.all) { /* found a subpel */
                    fpelx = lax;
                    fpely = lay;
                }
            }
            if (!mv->u.all && !good_enough && !(fpelx == lax && fpely == lay) &&
                    !invalid_block(ref, bx + fpelx, by + fpely, bw, bh, 4)) {
                /* if nothing so far, search final MV from HME */
                best = subpixel_ME(hme, mvf, mv, fpelx, fpely, src, ref, i, j,
                        best, var_src, qthresh, bx, by, bw, bh, has_ref, nei, neiref, &psy);
            }
        }

        mv->u.mv.x = MK_MV_COMP(fpelx, 0, mv->u.mv.x);
        mv->u.mv.y = MK_MV_COMP(fpely, 0, mv->u.mv.y);

        picvx = bx + fpelx;
        picvy = by + fpely;

        cbmx = cbx + DSV_SAR(fpelx, hs);
        cbmy = cby + DSV_SAR(fpely, vs);
        subblock_details(vars_ref, avgs_ref, ref,
                         picvx, picvy, bw, bh,
                         cbmx, cbmy, cbw, cbh);
        var_ref = DSV_SUM4(vars_ref[0], vars_ref[1], vars_ref[2], vars_ref[3]);
        avg_ref = DSV_UAVG4(avgs_ref[0], avgs_ref[1], avgs_ref[2], avgs_ref[3]);
        /* end-of-block stats */
        if (mode_decision(hme,
                src_ptr, src_stride,
                mv, level,
                bx, by, bw, bh,
                cbx, cby, cbmx, cbmy, cbw, cbh,
                best,
                avg_src, var_src, avg_ref, var_ref,
                picvx, picvy,
                vars, avgs,
                avgs_ref, good_enough, i, j, nxb, nyb,
                quant_rd)) {
            /* block will be coded, gather some extra stats */
            unsigned merr = DSV_UDIV_ROUND(best, yarea);
            mv->err[0] = merr;
            stats->total_err += merr;
            if (merr) {
                stats->n_in_avg++;
            }
            merr = DSV_UDIV_ROUND(var_src, yarea);
            mv->err[1] = clamp_u8(merr);
            stats->total_active_var += merr;
            if (mv->u.all) {
                stats->n_active++;
            }
            /* more difference, more likely to need a scene change */
            stats->ndiff += (zo_score * 7 * hme->avg_quant) >= (3 * (yarea << (DSV_MAX_QP_BITS + 4)));
        }
        calc_EPRM(src_ptr, src_stride,
                DSV_GET_XY(ref->planes + 0, picvx, picvy), ref->planes[0].stride,
                mv->dc & 0xff, avg_ref, bw, bh, &eprm);

        if (best > 0) {
            stats->num_eligible_blocks++;
        }
        stats->total_var += DSV_UDIV_ROUND(USUB(var_src, var_ref), yarea);
        if (DSV_MV_IS_INTRA(mv)) {
            int merged = (mv->dc & DSV_SRC_DC_PRED) ? (eprm & EPRM_D) : (eprm & EPRM_I);
            if (mv->submask != DSV_MASK_ALL_INTRA) {
                merged |= (eprm & EPRM_R);
            }
            DSV_MV_SET_EPRM(mv, !!merged);
            stats->nintra++;
            /* intra does not have subpel precision */
            mv->u.mv.x = MK_MV_COMP(fpelx, 0, 0);
            mv->u.mv.y = MK_MV_COMP(fpely, 0, 0);
            stats->total_ivar += DSV_UDIV_ROUND(var_src, yarea);
        } else {
            if (mv->submask) {
                DSV_ASSERT(0); /* should never happen because inter blocks don't have submasks */
            }
            DSV_MV_SET_EPRM(mv, !!(eprm & EPRM_R));
        }
    }
}

static int
refine_level(DSV_HME *hme, int level, int gx, int gy)
{
    DSV_MV *mvf, *parent = NULL;
    DSV_PARAMS *params = hme->params;
    int i, j, nxb, nyb, step;
    unsigned quant_rd = SQR(hme->avg_quant);
    HME_FRAME_STATS stats;

    memset(&stats, 0, sizeof(stats));

    nxb = params->nblocks_h;
    nyb = params->nblocks_v;

    hme->mvf[level] = dsv_alloc(sizeof(DSV_MV) * nxb * nyb);

    mvf = hme->mvf[level];

    if (level < hme->enc->pyramid_levels) {
        parent = hme->mvf[level + 1];
    }

    step = 1 << level;
    for (j = 0; j < nyb; j += step) {
        for (i = 0; i < nxb; i += step) {
            estimate_block(hme, level, i, j, nxb, nyb, parent, gx, gy, quant_rd, &stats);
        }
    }
    if (level == 0) {
        unsigned err_var = 0;
        if (stats.num_eligible_blocks == 0) {
            stats.num_eligible_blocks = 1;
        }
        hme->mes->scene_change_blocks = stats.ndiff * 100 / stats.num_eligible_blocks;
        hme->mes->avg_err = stats.total_err / MAX(stats.n_in_avg, 1);
        for (j = 0; j < nyb; j++) {
            for (i = 0; i < nxb; i++) {
                DSV_MV *mv = &mvf[i + j * nxb];
                if (mv->err[0]) {
                    err_var += ABSDIF(mv->err[0], hme->mes->avg_err);
                }
            }
        }
        hme->mes->var_err = err_var / MAX(stats.n_in_avg, 1);
        hme->mes->tot_var = stats.total_var / (nxb * nyb);
        hme->mes->tot_ivar = (stats.total_ivar >> 4) * stats.nintra / MAX(1, nxb * nyb >> 4);
        hme->mes->tot_active_var = stats.total_active_var / MAX(stats.n_active, 1);
        hme->mes->intra_pct = stats.nintra * 100 / (nxb * nyb);
    }
    return 0;
}

static void
global_motion(DSV_MV *vecs, DSV_PARAMS *p, int level, int *gx, int *gy)
{
    int i, j;
    int avgx = 0, avgy = 0;
    int nblk = 0;
    DSV_MV *mv;
    int step;
    step = 1 << level;

    for (j = 0; j < p->nblocks_v; j += step) {
        for (i = 0; i < p->nblocks_h; i += step) {
            mv = &vecs[i + j * p->nblocks_h];

            avgx += mv->u.mv.x;
            avgy += mv->u.mv.y;
            nblk++;
        }
    }
    if (nblk) {
        *gx = avgx / nblk;
        *gy = avgy / nblk;
    } else {
        *gx = 0;
        *gy = 0;
    }
}

extern void
dsv_hme(DSV_HME *hme)
{
    int i = hme->enc->pyramid_levels;
    int globalx = 0, globaly = 0;

    while (i >= 0) {
        refine_level(hme, i, globalx, globaly);
        if (i != 0) {
            global_motion(hme->mvf[i], hme->params, i, &globalx, &globaly);
        }
        i--;
    }
    hme->global_motion->u.mv.x = CLAMP(globalx, -16384, 16384);
    hme->global_motion->u.mv.y = CLAMP(globaly, -16384, 16384);
}

extern DSV_MV *
dsv_intra_analysis(DSV_FRAME *src, DSV_PARAMS *params, uint8_t *sb_facs)
{
    int i, j, y_w, y_h, nxb, nyb, scale;
    DSV_MV *ba;
    unsigned bound_scale;
    y_w = params->blk_w;
    y_h = params->blk_h;

    nxb = params->nblocks_h;
    nyb = params->nblocks_v;

    ba = dsv_alloc(nxb * nyb * sizeof(DSV_MV));
    scale = dsv_spatial_psy_factor(params, -1);
    bound_scale = CLAMP(scale, 256, 512);
    for (j = 0; j < nyb; j++) {
        for (i = 0; i < nxb; i++) {
            uint8_t *src_ptr;
            int src_stride;
            int bx, by, bw, bh;
            DSV_MV *mv;
            unsigned var_t;
            int cbx, cby, cbw, cbh, subsamp;
            CHROMA_PSY cpsy;
            int maintain = 1;
            int keep_hf = 1;
            int ringing = 0;
            unsigned yarea;
            unsigned avgvar, maxvar = 0;
            uint8_t ds2[SQR(DSV_MAX_BLOCK_SIZE / 2 + 1)];
            uint8_t ds4[SQR(DSV_MAX_BLOCK_SIZE / 4 + 1)];
            unsigned vars[N_SUBVARS];
            unsigned avgs[N_SUBVARS];

            bx = (i * y_w);
            by = (j * y_h);

            mv = &ba[i + j * nxb];

            mv->flags &= ~(unsigned) (1 << DSV_MV_BIT_SKIP);
            mv->flags &= ~(unsigned) (1 << DSV_MV_BIT_MAINTAIN);
            mv->flags &= ~(unsigned) (1 << DSV_MV_BIT_RINGING);

            if ((bx >= src->width) || (by >= src->height)) {
                continue;
            }

            src_ptr = DSV_GET_XY(src->planes + 0, bx, by);
            src_stride = src->planes[0].stride;
            bw = CLAMP(y_w, 0, src->planes[0].w - bx);
            bh = CLAMP(y_h, 0, src->planes[0].h - by);
            yarea = bw * bh;

            subsamp = params->vidmeta->subsamp;
            cbx = i * (y_w >> DSV_FORMAT_H_SHIFT(subsamp));
            cby = j * (y_h >> DSV_FORMAT_V_SHIFT(subsamp));
            cbw = CLAMP(y_w >> DSV_FORMAT_H_SHIFT(subsamp), 0, src->planes[1].w - cbx);
            cbh = CLAMP(y_h >> DSV_FORMAT_V_SHIFT(subsamp), 0, src->planes[1].h - cby);

            subblock_details(vars, avgs, src,
                    bx, by, bw, bh,
                    cbx, cby, cbw, cbh);
            avgvar = DSV_UAVG4(vars[0], vars[1], vars[2], vars[3]);
            maxvar = MAX4(vars[0], vars[1], vars[2], vars[3]);

            calc_sb_facs(sb_facs + (i * 2) + (j * 2) * nxb * 2, nxb, vars, NULL, yarea);

            avgvar = USUB(vars[0] + vars[1] + vars[2] + vars[3] + vars[4] + vars[5], avgvar);

            dsb(src_ptr, src_stride, bw, bh, ds2, DSV_MAX_BLOCK_SIZE / 2);
            dsb(ds2, DSV_MAX_BLOCK_SIZE / 2, bw / 2, bh / 2, ds4, DSV_MAX_BLOCK_SIZE / 4);
            if (params->do_psy & (DSV_PSY_ADAPTIVE_RINGING | DSV_PSY_CONTENT_ANALYSIS)) {
                int skip_tones;
                unsigned dum0, dum1;
                unsigned var2, var4;
                unsigned luma_avg;

                var2 = fastdetail(ds2, DSV_MAX_BLOCK_SIZE / 2, bw / 2, bh / 2, &dum0);
                var4 = fastdetail(ds4, DSV_MAX_BLOCK_SIZE / 4, bw / 4, bh / 4, &dum1);

                luma_avg = DSV_UAVG4(avgs[0], avgs[1], avgs[2], avgs[3]);

                chroma_analysis(params->vidmeta, &cpsy, luma_avg, avgs[SUBVAR_U], avgs[SUBVAR_V]);

                ringing = 0;
                if (cpsy.nature) {
                    ringing |= var2 > yarea;
                    ringing &= var4 < yarea * 3 / 4;
                } else {
                    ringing |= var2 > yarea;
                    ringing &= var4 < yarea / 4;
                }

                if (MIN4(vars[0], vars[1], vars[2], vars[3]) <= maxvar / 4) {
                    ringing = 0;
                }

                /* avoid giving more bits to high freq colors since we are
                 *    less sensitive to the spatial frequencies of them anyway.
                 */
                skip_tones = cpsy.hifreq;
                if ((params->do_psy & DSV_PSY_ADAPTIVE_RINGING) &&
                        !skip_tones && ringing) {
                    DSV_MV_SET_RINGING(mv, 1);
                }

                var_t = 8;
                if (cpsy.nature || cpsy.greyish || cpsy.skinnish) {
                    var_t += 12;
                } else if (!cpsy.hifreq) {
                    var_t += 8;
                }
            } else {
                var_t = 16;
            }

            if (params->do_psy & (DSV_PSY_CONTENT_ANALYSIS | DSV_PSY_ADAPTIVE_QUANT)) {
                var_t = var_t * 256 / bound_scale;
                keep_hf &= (maxvar <= yarea * (128 * 256) / bound_scale);
                maintain = (avgvar < var_t * yarea);
            }
            DSV_MV_SET_MAINTAIN(mv, !!maintain);
            DSV_MV_SET_SKIP(mv, !!keep_hf); /* reusing the skip flag */
        }
    }
    return ba;
}
