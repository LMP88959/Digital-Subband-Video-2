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

#define OBMC_P 6
#define OBMC_ROUND (1 << (OBMC_P - 1))
#define DSV_OBMC_OVERLAP(dim) ((dim) / 4)
#define DSV_MAX_OBMC_SIZE (DSV_MAX_BLOCK_SIZE + 2 * DSV_OBMC_OVERLAP(DSV_MAX_BLOCK_SIZE))
#define OBMC_WEIGHT_MAX 8

static uint8_t
clamp_u8(int v)
{
    return v > 255 ? 255 : v < 0 ? 0 : v;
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
/* D.5.2 Filtering */

#define FILTER_DIM 4 /* do not touch, filters are hardcoded as 4x4 operations */

#define FILTER_EDGE(ptr, stride, tE, tF, r)                                \
    do {                                                                   \
        int i2, i1, i0, e0, e1, e2, avg;                                   \
        int d0e, d0i, d1e, d1i, d2e, d2i, m, n1, n0, ni;                   \
        uint8_t *curp = ptr;                                               \
                                                                           \
        e2 = curp[-3 * (stride)];                                          \
        e1 = curp[-2 * (stride)];                                          \
        e0 = curp[-1 * (stride)];                                          \
        i0 = curp[ 0 * (stride)];                                          \
        i1 = curp[ 1 * (stride)];                                          \
        i2 = curp[ 2 * (stride)];                                          \
                                                                           \
        avg = (4 * (i0 + e0) + 3 * (e1 + i1) + (e2 + i2) + 8) >> 4;   \
                                                                           \
        d0e = e0 - avg;                                                    \
        d0i = i0 - avg;                                                    \
        d1e = e1 - avg;                                                    \
        d1i = i1 - avg;                                                    \
        d2e = e2 - avg;                                                    \
        d2i = i2 - avg;                                                    \
        /* no branch; can't predict */                                     \
        m = -((d0e < (tE)) & (-d0e < (tE)) &                               \
              (d0i < (tE)) & (-d0i < (tE)) &                               \
              (d1e < (tF)) & (-d1e < (tF)) &                               \
              (d1i < (tF)) & (-d1i < (tF)) &                               \
              (d2e < (tF)) & (-d2e < (tF)) &                               \
              (d2i < (tF)) & (-d2i < (tF)));                               \
        n1 = (4 * e1 + 2 * e2 + i0 + e0 + r) >> 3;                         \
        n0 = (2 * (i0 + e0 + e1) + i1 + e2 + r) >> 3;                      \
        ni = (2 * (i1 + i2 + e1) + e0 + i0 + r) >> 3;                      \
        curp[-2 * (stride)] = e1 + ((n1 - e1) & m);                        \
        curp[-1 * (stride)] = e0 + ((n0 - e0) & m);                        \
        curp[ 0 * (stride)] = i0 + ((ni - i0) & m);                        \
    } while (0)


static void
ihfilter4x4(DSV_PLANE *dp, int x, int y, int threshE, int threshF, int temporal_flag)
{
    uint8_t *p, *data;
    int s, f;
    int r = temporal_flag ? 4 : 2;

    if (threshE <= 0 || threshF <= 0) {
        return;
    }

    data = dp->data;
    s = dp->stride;
    p = data + x + y * s;

    for (f = 0; f < FILTER_DIM; f++) {
        FILTER_EDGE(p, 1, threshE, threshF, r);
        FILTER_EDGE(p + FILTER_DIM, -1, threshE, threshF, r);
        p += s;
    }
}


static void
ivfilter4x4(DSV_PLANE *dp, int x, int y, int threshE, int threshF, int temporal_flag)
{
    uint8_t *p, *data;
    int s, f;
    int r = temporal_flag ? 4 : 2;

    if (threshE <= 0 || threshF <= 0) {
        return;
    }

    data = dp->data;
    s = dp->stride;
    p = data + x + y * s;

    for (f = 0; f < FILTER_DIM; f++) {
        FILTER_EDGE(p, s, threshE, threshF, r);
        FILTER_EDGE(p + FILTER_DIM * s, -s, threshE, threshF, r);
        p++;
    }
}

static int
haar2L(uint8_t *a, int as, int *psh, int *psv, int *pslh, int *pslv)
{
    int dsp0, dsp1, dsp2, dsp3;
    int x0, x1, x2, x3;
    int s0, s1, d0, d1;
    int h = 0, v = 0, hh;
    int min01, max01, min23, max23;
    uint8_t *r0, *r1, *r2, *r3;

    r0 = a + 0 * as;
    r1 = a + 1 * as;
    r2 = a + 2 * as;
    r3 = a + 3 * as;

#define HAAR_2X2(r0, r1, idx, dsp) do { \
    x0 = r0[idx + 0];                   \
    x1 = r0[idx + 1];                   \
    x2 = r1[idx + 0];                   \
    x3 = r1[idx + 1];                   \
    s0 = x0 + x1;                       \
    s1 = x2 + x3;                       \
    d0 = x0 - x1;                       \
    d1 = x2 - x3;                       \
    hh = (d0 - d1) / 2;                 \
    h += d0 + d1 + hh;                  \
    v += s0 - s1 + hh;                  \
    dsp = (s0 + s1 + 2) >> 2;           \
} while (0)

    HAAR_2X2(r0, r1, 0, dsp0);
    HAAR_2X2(r0, r1, 2, dsp1);
    HAAR_2X2(r2, r3, 0, dsp2);
    HAAR_2X2(r2, r3, 2, dsp3);

    hh = (dsp0 - dsp1 - dsp2 + dsp3) / 2;
    /* faster MIN/MAX of 4 values */
    if (dsp0 < dsp1) {
        min01 = dsp0;
        max01 = dsp1;
    } else {
        min01 = dsp1;
        max01 = dsp0;
    }

    if (dsp2 < dsp3) {
        min23 = dsp2;
        max23 = dsp3;
    } else {
        min23 = dsp3;
        max23 = dsp2;
    }

    *psh  = abs(h);
    *psv  = abs(v);
    *pslh = abs(dsp0 - dsp1 + dsp2 - dsp3 + hh);
    *pslv = abs(dsp0 + dsp1 - dsp2 - dsp3 + hh);
    return 4 * (MAX(max01, max23) - MIN(min01, min23));
}

extern void
dsv_intra_filter(int q, DSV_PARAMS *p, DSV_FMETA *fm, DSV_PLANE *dp, int do_filter)
{
    int i, j, x, y;
    int nsbx, nsby;
    int fthresh, lowt;
    int flags, fx, fy, blkshift_h, blkshift_v;
    uint8_t *tcache = NULL;

    if (p->lossless) {
        return;
    }
    if (!do_filter) {
        return;
    }
    nsbx = dp->w / FILTER_DIM;
    nsby = dp->h / FILTER_DIM;
    blkshift_h = dsv_lb2(p->blk_w / FILTER_DIM);
    blkshift_v = dsv_lb2(p->blk_h / FILTER_DIM);
    tcache = dsv_alloc(nsbx * sizeof(*tcache));
    if (tcache == NULL) {
        DSV_ERROR(("out of memory"));
    }
    fthresh = q * dsv_lb2(q * 16) / (16 * 64);
    if (q < 128) {
        fthresh -= (128 - q) / 8;
    }
    fthresh = CLAMP(fthresh, 0, 16);
    lowt = MIN((q >> 8), 16);
    for (j = 1; j < nsby - 1; j++) {
        fy = j >> blkshift_v;
        y = j * FILTER_DIM;

        memset(tcache, 0, nsbx * sizeof(*tcache));
        for (i = 1; i < nsbx - 1; i++) {
            fx = i >> blkshift_h;

            flags = fm->blockdata[fx + fy * p->nblocks_h];

            if (!(flags & DSV_IS_RINGING)) {
                int sh, sv, shl, svl, span;
                int tt = 0, avg_energy;
                x = i * FILTER_DIM;
                span = haar2L(DSV_GET_XY(dp, x, y), dp->stride, &sh, &sv, &shl, &svl);
                avg_energy = DSV_UAVG4(sh, shl, sv, svl);

                if (span < (3 * MAX(lowt, avg_energy))) {
                    tt = (avg_energy * abs(shl - svl)) / 2;
                    tt = CLAMP(tt, lowt, fthresh);
                    tcache[i] = clamp_u8(tt);
                    ihfilter4x4(dp, x, y, tcache[i] / 2, tcache[i], 1);
                }
            }
        }
        for (i = 1; i < nsbx - 1; i++) {
            if (tcache[i]) {
                x = i * FILTER_DIM;
                ivfilter4x4(dp, x, y, tcache[i] / 2, tcache[i], 1);
            }
        }
    }
    dsv_free(tcache);
}

/* fast median of 9 values using network of 25 comparisons */
static int
median9(uint8_t *src, int x, int y, int stride)
{
    uint8_t v[9];

    memcpy(v + 0, src + (x - 1) + (y - 1) * stride, 3 * sizeof(uint8_t));
    memcpy(v + 3, src + (x - 1) + (y - 0) * stride, 3 * sizeof(uint8_t));
    memcpy(v + 6, src + (x - 1) + (y + 1) * stride, 3 * sizeof(uint8_t));

#define SORT2(a, b) do {\
        if ((b) < (a)) {\
            uint8_t t;  \
            t = (a);    \
            (a) = (b);  \
            (b) = t;    \
        }} while (0)

    SORT2(v[0], v[3]);
    SORT2(v[1], v[7]);
    SORT2(v[2], v[5]);
    SORT2(v[4], v[8]);
    SORT2(v[0], v[7]);

    SORT2(v[2], v[4]);
    SORT2(v[3], v[8]);
    SORT2(v[5], v[6]);
    SORT2(v[0], v[2]);
    SORT2(v[1], v[3]);

    SORT2(v[4], v[5]);
    SORT2(v[7], v[8]);
    SORT2(v[1], v[4]);
    SORT2(v[3], v[6]);
    SORT2(v[5], v[7]);

    SORT2(v[0], v[1]);
    SORT2(v[2], v[4]);
    SORT2(v[3], v[5]);
    SORT2(v[6], v[8]);
    SORT2(v[2], v[3]);

    SORT2(v[4], v[5]);
    SORT2(v[6], v[7]);
    SORT2(v[1], v[2]);
    SORT2(v[3], v[4]);
    SORT2(v[5], v[6]);

    return v[4];
}

static void
filter_mc_err(uint8_t *src, int stride, int w, int h, int thresh)
{
    uint8_t tmp[(DSV_MAX_BLOCK_SIZE + 2) * (DSV_MAX_BLOCK_SIZE + 2)];
    uint8_t *tmpp;
    int src_w, src_h;
    int x, y;

    /* shouldn't happen but who knows... */
    if (w <= 0 || h <= 0) {
        return;
    }
    thresh = (48 - CLAMP(thresh, 0, 48));
    if (thresh == 0) {
        return;
    }

    src_w = w + 2;
    src_h = h + 2;
    tmpp = tmp + src_w + 1;

    for (y = 0; y < src_h; y++) {
        memcpy(tmp + y * src_w, src - 1 + (y - 1) * stride, src_w);
    }
    /* this bad boy gets auto-vectorized (at least in clang) */
    for (y = 0; y < h; y++) {
        int top, cur, bot;

        top = (y - 1) * src_w;
        cur = (y + 0) * src_w;
        bot = (y + 1) * src_w;

        for (x = 0; x < w; x++) {
            int c, l, r, u, d;
            int lo, hi;
            int str, med;

            c = tmpp[cur + x];
            l = tmpp[cur + x - 1];
            r = tmpp[cur + x + 1];
            u = tmpp[top + x];
            d = tmpp[bot + x];

            lo = MIN(l, r);
            hi = MAX(l, r);

            str = thresh;

            if (c > lo && c < hi) {
                lo = MIN(u, d);
                hi = MAX(u, d);

                if (c > lo && c < hi) {
                    str >>= 1;
                }
            }
            med = median9(tmpp, x, y, src_w);
            src[x + y * stride] = clamp_u8(c + ((med - c) * str / 64));
        }
    }
}

#define EDGE_4x4        3
#define EDGE_SUB        2
#define EDGE_BLOCK      1
#define EDGE_HALF_BIT   (1 << 2) /* 0 = left/top half, 1 = right/bottom half */

static int
classify_edge(int coord, int block_dim)
{
    if ((coord & (block_dim - 1)) == 0) {
        /* on block boundary */
        return EDGE_BLOCK;
    }
    if ((coord & ((block_dim / 2) - 1)) == 0) {
        /* on subblock boundary AND NOT on block boundary */
        return EDGE_SUB;
    }
    /* on 4x4 boundary AND NOT on block OR subblock boundary */
    if ((coord & (block_dim - 1)) < (block_dim / 2)) {
        return EDGE_4x4; /* left/top */
    }
    return EDGE_4x4 | EDGE_HALF_BIT; /* right/bottom */
}

static unsigned
locate_subblock(int edgehh, int edgevv)
{
    switch (edgehh) {
        case EDGE_BLOCK:
        case EDGE_4x4:
            return ((edgevv == EDGE_SUB || (edgevv & EDGE_HALF_BIT)) ? DSV_MASK_INTRA10 : DSV_MASK_INTRA00);
        case EDGE_SUB:
        case EDGE_4x4 | EDGE_HALF_BIT:
            return ((edgevv == EDGE_SUB || (edgevv & EDGE_HALF_BIT)) ? DSV_MASK_INTRA11 : DSV_MASK_INTRA01);
        default:
            break;
    }
    DSV_ASSERT(0);
    return 0;
}

#define F_BLOCK_UNALIGNED_W 1
#define F_BLOCK_UNALIGNED_H 2
#define F_BLOCK_BOTTOMMOST  4
#define F_BLOCK_RIGHTMOST   8

#define F_AUX_ND_MASK 0x1f /* mask to get neighbordif out of mv->aux */
#define F_AUX_STR_H_SHIFT 10
#define F_AUX_STR_V_SHIFT 8

static void
luma_filter(DSV_MV *vecs, int q, DSV_PARAMS *p, DSV_PLANE *dp)
{
    int i, j, x, y;
    int nsbx, nsby;
    uint8_t *tcache = NULL;
    int align_flags, pos_flags;
    int fthreshE, fthreshF;
    unsigned tq = (1 + DSV_MAX_QP) - q;
    int psyf;
    int logq = dsv_lb2(q);
    int blkshift_h, blkshift_v;
    int tmc = p->temporal_mc;

    if (p->lossless) {
        return;
    }
    nsbx = dp->w / FILTER_DIM;
    nsby = dp->h / FILTER_DIM;
    blkshift_h = dsv_lb2(p->blk_w / FILTER_DIM);
    blkshift_v = dsv_lb2(p->blk_h / FILTER_DIM);
    align_flags = 0;
    if (dp->w % p->blk_w) {
        align_flags |= F_BLOCK_UNALIGNED_W;
    }
    if (dp->h % p->blk_h) {
        align_flags |= F_BLOCK_UNALIGNED_H;
    }
    tcache = dsv_alloc(nsbx * sizeof(*tcache));
    if (tcache == NULL) {
        DSV_ERROR(("out of memory"));
    }
    psyf = dsv_spatial_psy_factor(p, -1) >= 32;
    tq = MAX(tq, 1);
    fthreshE = q >> (DSV_MAX_QP_BITS - 8);
    fthreshF = 32 - (dsv_flb2(tq / 256) >> 3) / 6;
    fthreshE = CLAMP(fthreshE, 0, 0x7f);
    fthreshF = CLAMP(fthreshF, 0, 0x7f);
    for (j = 0; j < p->nblocks_v; j++) {
        int errmvy = 0;

        pos_flags = align_flags;
        if (j == (p->nblocks_v - 1)) {
            pos_flags |= F_BLOCK_BOTTOMMOST;
        }
        if ((pos_flags & (F_BLOCK_UNALIGNED_H | F_BLOCK_BOTTOMMOST)) == (F_BLOCK_UNALIGNED_H | F_BLOCK_BOTTOMMOST)) {
            errmvy = -p->nblocks_h;
        }
        for (i = 0; i < p->nblocks_h; i++) {
            DSV_MV *mv = &vecs[i + j * p->nblocks_h];
            int nd, intra;
            int errmvx = 0;
            mv->aux = 0;
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            intra = DSV_MV_IS_INTRA(mv);
            nd = dsv_neighbordif(vecs, p, i, j) >> psyf;
            nd = dsv_lb2(CLAMP(nd, 0, 65535));
            mv->aux = MAX(nd + p->vidmeta->filter_strength, 0);
            if (i > 0) { /* left */
                DSV_MV *leftmv = (mv - 1);
                int str = 0;
                if (intra || (leftmv->flags & ((1 << DSV_MV_BIT_INTRA) | (1 << DSV_MV_BIT_SKIP)))) {
                    str++;
                }
                if (DSV_IS_SUBPEL(leftmv)) {
                    str++;
                }
                mv->aux |= str << F_AUX_STR_H_SHIFT;
            }
            if (j > 0) { /* top */
                DSV_MV *topmv = (mv - p->nblocks_h);
                int str = 0;
                if (intra || (topmv->flags & ((1 << DSV_MV_BIT_INTRA) | (1 << DSV_MV_BIT_SKIP)))) {
                    str++;
                }
                if (DSV_IS_SUBPEL(topmv)) {
                    str++;
                }
                mv->aux |= str << F_AUX_STR_V_SHIFT;
            }
            if (i == (p->nblocks_h - 1)) {
                pos_flags |= F_BLOCK_RIGHTMOST;
            }
            /* mv error is unreliable on bottom/right edge blocks in frames whose width/height is not an exact multiple of the block's dimensions */
            if ((pos_flags & (F_BLOCK_UNALIGNED_W | F_BLOCK_RIGHTMOST)) == (F_BLOCK_UNALIGNED_W | F_BLOCK_RIGHTMOST)) {
                errmvx = -1;
            }
            mv->err[0] = clamp_u8(((mv + errmvx + errmvy)->err[0] << logq) >> 9);

            x = i * p->blk_w;
            y = j * p->blk_h;
            if (mv->err[0] && nd) {
                filter_mc_err(DSV_GET_XY(dp, x, y), dp->stride, p->blk_w, p->blk_h, q / mv->err[0]);
            }
        }
    }
    /* two horizontal passes to avoid step-like filtering artifacts */
    for (j = 0; j < nsby; j++) {
        DSV_MV *mvrow;
        int edgevtype, fy;
        fy = j >> blkshift_v;
        y = j * FILTER_DIM;

        edgevtype = classify_edge(y, p->blk_h);

        mvrow = vecs + fy * p->nblocks_h;
        for (i = 0; i < nsbx; i++) {
            int edgehtype, fx, nd;
            DSV_MV *mv;
            int tt, ht, vt;
            fx = i >> blkshift_h;
            x = i * FILTER_DIM;
            mv = mvrow + fx;
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            edgehtype = classify_edge(x, p->blk_w);
            nd = mv->aux & F_AUX_ND_MASK;

            tt = mv->err[0];
            if (DSV_MV_IS_INTRA(mv) && (mv->submask & locate_subblock(edgehtype, edgevtype))) {
                tt += fthreshF;
                tt = MIN(tt, fthreshE);
                ht = tt;
                vt = tt;
            } else {
                int edgeh, edgev;

                edgeh = (edgehtype & ~EDGE_HALF_BIT) == EDGE_BLOCK;
                edgev = (edgevtype & ~EDGE_HALF_BIT) == EDGE_BLOCK;

                tt = (tt << nd) >> 4;
                tt = MIN(tt, fthreshF);
                ht = tt;
                vt = tt;

                if (edgeh || edgev) {
                    int sh, sv, shl, svl, span;
                    int strh, strv;
                    strh = ((mv->aux >> F_AUX_STR_H_SHIFT) & 0x3);
                    strv = ((mv->aux >> F_AUX_STR_V_SHIFT) & 0x3);

                    span = haar2L(DSV_GET_XY(dp, x - 2, y - 2), dp->stride, &sh, &sv, &shl, &svl);

                    if (edgeh) {
                        ht = ((abs(span - sh) + abs(span - shl) * 2) << (nd + strh)) >> 6;
                        ht = MIN(ht, fthreshE);
                    }
                    if (edgev) {
                        vt = ((abs(span - sv) + abs(span - svl) * 2) << (nd + strv)) >> 6;
                        vt = MIN(vt, fthreshE);
                    }
                    if (sh > 2 * sv) {
                        ht >>= 1;
                    }
                    if (sv > 2 * sh) {
                        vt >>= 1;
                    }
                }
            }
            tcache[i] = vt;
            ihfilter4x4(dp, x, y, ht, MIN(ht, fthreshF), !tmc);
        }
        for (i = 0; i < nsbx; i++) {
            DSV_MV *mv;
            x = i * FILTER_DIM;
            mv = mvrow + (i >> blkshift_h);
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            ivfilter4x4(dp, x, y, tcache[i], MIN(tcache[i], fthreshF), tmc);
        }
    }
    dsv_free(tcache);
}

static void
chroma_filter(DSV_MV *vecs, int q, DSV_PARAMS *p, DSV_PLANE *dp)
{
    int i, j, x, y, sh, sv;
    int nsbx, nsby;
    int align_flags, pos_flags;
    int fthresh;
    int logq = dsv_lb2(q);
    int blkshift_h, blkshift_v;
    int tmc = p->temporal_mc;

    if (p->lossless) {
        return;
    }
    nsbx = dp->w / FILTER_DIM;
    nsby = dp->h / FILTER_DIM;

    sh = DSV_FORMAT_H_SHIFT(p->vidmeta->subsamp);
    sv = DSV_FORMAT_V_SHIFT(p->vidmeta->subsamp);
    blkshift_h = dsv_lb2((p->blk_w >> sh) / FILTER_DIM);
    blkshift_v = dsv_lb2((p->blk_h >> sv) / FILTER_DIM);
    align_flags = 0;
    if (dp->w % (p->blk_w >> sh)) {
        align_flags |= F_BLOCK_UNALIGNED_W;
    }
    if (dp->h % (p->blk_h >> sv)) {
        align_flags |= F_BLOCK_UNALIGNED_H;
    }
    fthresh = q >> (DSV_MAX_QP_BITS - 8);
    fthresh = CLAMP(fthresh, 0, 0x7f);
    for (j = 0; j < p->nblocks_v; j++) {
        int errmvy = 0;

        pos_flags = align_flags;
        if (j == (p->nblocks_v - 1)) {
            pos_flags |= F_BLOCK_BOTTOMMOST;
        }
        if ((pos_flags & (F_BLOCK_UNALIGNED_H | F_BLOCK_BOTTOMMOST)) == (F_BLOCK_UNALIGNED_H | F_BLOCK_BOTTOMMOST)) {
            errmvy = -p->nblocks_h;
        }
        for (i = 0; i < p->nblocks_h; i++) {
            DSV_MV *mv, *emv;
            int errmvx = 0;
            int thr, nd;
            mv = &vecs[i + j * p->nblocks_h];
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            if (i == (p->nblocks_h - 1)) {
                pos_flags |= F_BLOCK_RIGHTMOST;
            }
            /* mv error is unreliable on bottom/right edge blocks in frames whose width/height is not an exact multiple of the block's dimensions */
            if ((pos_flags & (F_BLOCK_UNALIGNED_W | F_BLOCK_RIGHTMOST)) == (F_BLOCK_UNALIGNED_W | F_BLOCK_RIGHTMOST)) {
                errmvx = -1;
            }
            emv = mv + errmvx + errmvy;
            nd = mv->aux & F_AUX_ND_MASK;
            thr = (((emv->err[1] << logq) >> 9) + 1) << nd;
            mv->err[1] = MIN(thr, fthresh);
            thr = (((emv->err[2] << logq) >> 9) + 1) << nd;
            mv->err[2] = MIN(thr, fthresh);
        }
    }
    /* two horizontal passes to avoid step-like filtering artifacts */
    for (j = 0; j < nsby; j++) {
        DSV_MV *mvrow;
        int fy;
        fy = j >> blkshift_v;
        y = j * FILTER_DIM;

        mvrow = vecs + fy * p->nblocks_h;
        for (i = 0; i < nsbx; i++) {
            DSV_MV *mv;
            mv = mvrow + (i >> blkshift_h);
            x = i * FILTER_DIM;
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            ihfilter4x4(dp + 0, x, y, mv->err[1], mv->err[1] >> 2, tmc);
            ihfilter4x4(dp + 1, x, y, mv->err[2], mv->err[2] >> 2, tmc);
        }
        for (i = 0; i < nsbx; i++) {
            DSV_MV *mv;
            mv = mvrow + (i >> blkshift_h);
            x = i * FILTER_DIM;
            if (DSV_MV_IS_SKIP(mv)) {
                continue;
            }
            ivfilter4x4(dp + 0, x, y, mv->err[1], mv->err[1] >> 2, !tmc);
            ivfilter4x4(dp + 1, x, y, mv->err[2], mv->err[2] >> 2, !tmc);
        }
    }
}

/* copy directly from reference block (full-pel) */
static void
cpyblk(uint8_t *dec, uint8_t *ref, int dw, int rw, int w, int h)
{
    while (h-- > 0) {
        memcpy(dec, ref, w);
        ref += rw;
        dec += dw;
    }
}

#define BF_SHIFT  (DSV_HP_SHF + 1)
#define BF_MULADD (1 << DSV_HP_SHF)

/* filter & linear blend as one 4 tap filter; constant for whole block */
static void
qp_taps(int *k, int frac, int smooth)
{
    int in = smooth ? 19 : 20;
    int out = smooth ? -3 : -4;
    int fmul = (frac & 1) ? 1 : frac;

    k[0] = out * fmul;
    k[1] = in * fmul;
    k[2] = in * fmul;
    k[3] = out * fmul;
    if (!(frac & 2)) {
        k[1] += BF_MULADD * (2 - frac);
    } else {
        k[2] += BF_MULADD * (frac - 2);
    }
}

static void
luma_qp_n(uint8_t *DSV_RESTRICT dec, int ds,
        uint8_t *DSV_RESTRICT ref, int rs,
        int bw, int bh,
        int dx, int dy, int tmc)
{
    int16_t tbuf[(DSV_MAX_OBMC_SIZE + 3) * DSV_MAX_OBMC_SIZE];
    int16_t *tmp;
    int x, y, large_mv, k[4], k0, k1, k2, k3;
    tmp = tbuf;

    large_mv = abs(dx) >= 8 || abs(dy) >= 8;
    dx &= 3;
    dy &= 3;

    /* subpixel filtering is done with two different filters for each direction:
     * A - less sharp
     * B - more sharp
     *
     * large motion OR half-pel OR (temporal MC flag % 2) gets the smoother filter
     *
     * temporal MC allows alternating between sightly sharper and softer filters
     * every frame which generally averages out to a better approximation over
     * longer subpel motion sequences.
     */
    /* no fraction in one direction: only other one needs a pass */
    if (!dx || !dy) {
        int step = dy ? rs : 1;

        ref += dy ? 1 : rs;
        qp_taps(k, dx | dy, large_mv || !((dx | dy) & 1) || (tmc & 1));
        k0 = k[0];
        k1 = k[1];
        k2 = k[2];
        k3 = k[3];
        for (y = 0; y < bh; y++) {
            for (x = 0; x < bw; x++) {
                dec[x] = clamp_u8((k0 * ref[x + 0 * step] + k1 * ref[x + 1 * step] +
                                   k2 * ref[x + 2 * step] + k3 * ref[x + 3 * step] + BF_MULADD) >> BF_SHIFT);
            }
            dec += ds;
            ref += rs;
        }
        return;
    }

    qp_taps(k, dx, large_mv || !(dx & 1) || (tmc & 1));
    k0 = k[0];
    k1 = k[1];
    k2 = k[2];
    k3 = k[3];
    for (y = 0; y < bh + 3; y++) {
        for (x = 0; x < bw; x++) {
            tmp[x] = (k0 * ref[x + 0] + k1 * ref[x + 1] +
                      k2 * ref[x + 2] + k3 * ref[x + 3] + BF_MULADD) >> BF_SHIFT;
        }
        tmp += DSV_MAX_OBMC_SIZE;
        ref += rs;
    }
    tmp -= (bh + 3) * DSV_MAX_OBMC_SIZE;

    qp_taps(k, dy, large_mv || !(dy & 1) || (tmc & 1));
    k0 = k[0];
    k1 = k[1];
    k2 = k[2];
    k3 = k[3];
    for (y = 0; y < bh; y++) {
        for (x = 0; x < bw; x++) {
            dec[x] = clamp_u8((k0 * tmp[x + 0 * DSV_MAX_OBMC_SIZE] +
                               k1 * tmp[x + 1 * DSV_MAX_OBMC_SIZE] +
                               k2 * tmp[x + 2 * DSV_MAX_OBMC_SIZE] +
                               k3 * tmp[x + 3 * DSV_MAX_OBMC_SIZE] + BF_MULADD) >> BF_SHIFT);
        }
        dec += ds;
        tmp += DSV_MAX_OBMC_SIZE;
    }
}

static void
luma_qp(uint8_t *dec, int ds,
        uint8_t *ref, int rs,
        int bw, int bh,
        int dx, int dy, int tmc)
{
    /* const widths to vectorize whole rows;
     * blocks are 16/32 wide; 24/48 with overlap */
    switch (bw) {
        case 16:
            luma_qp_n(dec, ds, ref, rs, 16, bh, dx, dy, tmc);
            break;
        case 24:
            luma_qp_n(dec, ds, ref, rs, 24, bh, dx, dy, tmc);
            break;
        case 32:
            luma_qp_n(dec, ds, ref, rs, 32, bh, dx, dy, tmc);
            break;
        default:
            luma_qp_n(dec, ds, ref, rs, 48, bh, dx, dy, tmc);
            break;
    }
}

/* D.1 Chroma Sub-Pixel Filter */
static void
bilinear_sp_n(
        uint8_t *DSV_RESTRICT dec, int ds,
        uint8_t *DSV_RESTRICT ref, int rs,
        int w, int h, int dx, int dy, int sh, int sv, int tmc)
{
    int hf, vf, hbits, vbits;
    /* 1/4-pel for no subsamp,
     * 1/8-pel for half resolution,
     * 1/16-pel for quarter resolution */
    hbits = (2 + sh);
    vbits = (2 + sv);
    hf = 1 << hbits;
    vf = 1 << vbits;
    dx &= hf - 1;
    dy &= vf - 1;

    if (dx | dy) {
        int x, y, f0, f1, f2, f3, af, sf;

        f0 = (hf - dx) * (vf - dy);
        f1 = dx * (vf - dy);
        f2 = (hf - dx) * dy;
        f3 = dx * dy;

        sf = (hbits + vbits);
        af = 1 << (sf - 2 + (tmc & 1));
        for (y = 0; y < h; y++) {
            for (x = 0; x < w; x++) {
                dec[x] = (f0 * ref[x] +
                          f1 * ref[x + 1] +
                          f2 * ref[rs + x] +
                          f3 * ref[rs + x + 1] + af) >> sf;
            }
            dec += ds;
            ref += rs;
        }
    } else {
        cpyblk(dec, ref, ds, rs, w, h);
    }
}

static void
bilinear_sp(
        uint8_t *dec, int ds,
        uint8_t *ref, int rs,
        int w, int h, int dx, int dy, int sh, int sv, int tmc)
{
	/* const widths to vectorize whole rows */
    switch (w) {
        case 8:
            bilinear_sp_n(dec, ds, ref, rs, 8, h, dx, dy, sh, sv, tmc);
            break;
        case 12:
            bilinear_sp_n(dec, ds, ref, rs, 12, h, dx, dy, sh, sv, tmc);
            break;
        case 16:
            bilinear_sp_n(dec, ds, ref, rs, 16, h, dx, dy, sh, sv, tmc);
            break;
        case 24:
            bilinear_sp_n(dec, ds, ref, rs, 24, h, dx, dy, sh, sv, tmc);
            break;
        default:
            bilinear_sp_n(dec, ds, ref, rs, w, h, dx, dy, sh, sv, tmc);
            break;
    }
}

static int
clip_w_pad(int coord, int dim, int len)
{
    int lo = -DSV_FRAME_BORDER;
    int hi = dim - len + DSV_FRAME_BORDER - 1;

    return CLAMP(coord, lo, hi);
}

static void
predict_block(
        DSV_MV *mv, DSV_PARAMS *p, int c, DSV_FRAME *ref,
        uint8_t *dst, int stride, int wx, int wy,
        int ww, int wh, /* for OBMC, this is the expanded OBMC window dimensions, otherwise it's identical to ow, oh */
        int ox, int oy, /* overlap amount (on each side) */
        int ow, int oh)
{
    DSV_PLANE *rp = ref->planes + c;
    int sh = 0, sv = 0;
    int y, px, py, cx, cy;

    if (c != 0) {
        sh = DSV_FORMAT_H_SHIFT(p->vidmeta->subsamp);
        sv = DSV_FORMAT_V_SHIFT(p->vidmeta->subsamp);
    }

    px = wx + DSV_SAR(mv->u.mv.x, 2 + sh);
    py = wy + DSV_SAR(mv->u.mv.y, 2 + sv);
    cx = clip_w_pad(px, rp->w, ww);
    cy = clip_w_pad(py, rp->h, wh);

    if (DSV_MV_IS_INTRA(mv)) {
        if (mv->submask == DSV_MASK_ALL_INTRA) {
            int avgc;
            if (c == 0 && (mv->dc & DSV_SRC_DC_PRED)) {
                avgc = mv->dc & 0xff;
            } else {
                avgc = fastavg(DSV_GET_XY(rp, cx, cy), rp->stride, ww, wh);
            }
            for (y = 0; y < wh; y++) {
                memset(dst + y * stride, avgc, ww);
            }
        } else {
            uint8_t sb_preds[4], *ref_ptr;
            uint8_t masks[4] = {
                    DSV_MASK_INTRA00,
                    DSV_MASK_INTRA01,
                    DSV_MASK_INTRA10,
                    DSV_MASK_INTRA11,
            };
            int sbw, sbh;

            sbw = ow / 2;
            sbh = oh / 2;

            ref_ptr = rp->data + cx + cy * rp->stride;

            if (c == 0 && (mv->dc & DSV_SRC_DC_PRED)) {
                memset(sb_preds, mv->dc & 0xff, sizeof(sb_preds));
            } else {
                int x0, x1, y0, y1;

                x0 = cx + ox;
                y0 = cy + oy;

                x1 = x0 + sbw;
                y1 = y0 + sbh;

                sb_preds[0] = fastavg(DSV_GET_XY(rp, x0, y0), rp->stride, sbw, sbh);
                sb_preds[1] = fastavg(DSV_GET_XY(rp, x1, y0), rp->stride, sbw, sbh);
                sb_preds[2] = fastavg(DSV_GET_XY(rp, x0, y1), rp->stride, sbw, sbh);
                sb_preds[3] = fastavg(DSV_GET_XY(rp, x1, y1), rp->stride, sbw, sbh);
            }
            sbw += ox;
            sbh += oy;
            /* top two subblocks */
            for (y = 0; y < sbh; y++) {
                if (mv->submask & masks[0]) {
                    memset(dst, sb_preds[0], sbw);
                } else {
                    memcpy(dst, ref_ptr, sbw);
                }
                if (mv->submask & masks[1]) {
                    memset(dst + sbw, sb_preds[1], sbw);
                } else {
                    memcpy(dst + sbw, ref_ptr + sbw, sbw);
                }
                dst += stride;
                ref_ptr += rp->stride;
            }
            /* bottom two subblocks */
            for (y = 0; y < sbh; y++) {
                if (mv->submask & masks[2]) {
                    memset(dst, sb_preds[2], sbw);
                } else {
                    memcpy(dst, ref_ptr, sbw);
                }
                if (mv->submask & masks[3]) {
                    memset(dst + sbw, sb_preds[3], sbw);
                } else {
                    memcpy(dst + sbw, ref_ptr + sbw, sbw);
                }
                dst += stride;
                ref_ptr += rp->stride;
            }
        }
    } else {
        if (c == 0) {
            if (!DSV_IS_SUBPEL(mv)) {
                cpyblk(dst, DSV_GET_XY(rp, cx, cy), stride, rp->stride, ww, wh);
            } else {
                luma_qp(dst, stride, DSV_GET_XY(rp,
                        clip_w_pad(px - 1, rp->w, ww),
                        clip_w_pad(py - 1, rp->h, wh)), rp->stride, ww, wh, mv->u.mv.x, mv->u.mv.y, p->temporal_mc);
            }
        } else {
            bilinear_sp(dst, stride, DSV_GET_XY(rp, cx, cy), rp->stride, ww, wh, mv->u.mv.x, mv->u.mv.y, sh, sv, p->temporal_mc);
        }
    }
}

static int
cubic_gradient(int x, int offset)
{
    int len, mirror, t, w;

    if (offset <= 0) {
        return OBMC_WEIGHT_MAX;
    }
    if (offset == 1) {
        /* hardcode a 2 sample gradient */
        return (x == 0) ? (OBMC_WEIGHT_MAX * 3 / 8) : (OBMC_WEIGHT_MAX * 5 / 8);
    }
    len = 2 * offset - 1;
    mirror = (x >= offset);
    t = ((mirror ? (len - x) : x) * 256 + len / 2) / len;
    w = (t * t * ((3 * 256) - 2 * t)) >> 16;
    w = 1 + ((OBMC_WEIGHT_MAX - 2) * w + 128) / 256;
    w = CLAMP(w, 1, (OBMC_WEIGHT_MAX - 1));
    return mirror ? (OBMC_WEIGHT_MAX - w) : w;
}

static void
generate_weights(uint8_t *wx, uint8_t *wy, uint8_t *wxy, int bw, int bh, int ox, int oy, int w_w, int w_h)
{
    int i, j;

    for (i = 0; i < 2 * ox; i++) {
        wx[i] = cubic_gradient(i, ox);
    }
    for (i = 2 * ox; i < bw; i++) {
        wx[i] = OBMC_WEIGHT_MAX;
    }
    for (i = bw; i < w_w; i++) {
        wx[i] = OBMC_WEIGHT_MAX - cubic_gradient(i - bw, ox);
    }

    for (j = 0; j < 2 * oy; j++) {
        wy[j] = cubic_gradient(j, oy);
    }
    for (j = 2 * oy; j < bh; j++) {
        wy[j] = OBMC_WEIGHT_MAX;
    }
    for (j = bh; j < w_h; j++) {
        wy[j] = OBMC_WEIGHT_MAX - cubic_gradient(j - bh, oy);
    }

    for (j = 0; j < w_h; j++) {
        uint8_t *wxyp = wxy + j * w_w;

        for (i = 0; i < w_w; i++) {
            wxyp[i] = wx[i] * wy[j];
        }
    }
}

static void
normalize_frame(uint8_t *dst, int dst_stride, uint16_t *acc, int frame_w, int frame_h)
{
    int i, j;

    for (j = 0; j < frame_h; j++) {
        for (i = 0; i < frame_w; i++) {
            dst[i] = (acc[i] + OBMC_ROUND) >> OBMC_P;
        }
        dst += dst_stride;
        acc += frame_w;
    }
}

static int
obmc_blend(int cur, int neigh, unsigned blend_reduce_fac, int shift)
{
    int dif, err;

    dif = neigh - cur;
    err = abs(dif) >> blend_reduce_fac;
    err = (abs(dif) * MIN(err, (1 << shift))) >> shift;
    return dif < 0 ? cur - err : cur + err;
}

static void
obmc_acc_edge_blend_n(uint16_t *DSV_RESTRICT dst, uint8_t *src, uint8_t *xweight, uint8_t *yweight, uint8_t *neigh,
        int acc_w, int w_w, int ylen, int len, int blend_shift, int blend_reduce_fac)
{
    int i, j;

    for (j = 0; j < ylen; j++) {
        for (i = 0; i < len; i++) {
            dst[i] += obmc_blend(src[i], neigh[i], blend_reduce_fac, blend_shift) * xweight[i] * yweight[0];
        }
        yweight++;
        neigh += w_w;
        src += w_w;
        dst += acc_w;
    }
}

static void
obmc_acc_edge_blend(uint16_t *acc, int acc_w,
                    uint8_t *pred, uint8_t *neigh, int blend_shift, int blend_reduce_fac,
                    int x0, int y0, int beg, int len, int top, int bot,
                    int neigh_i, int neigh_j, int bw, int bh, int ox, int oy, int w_w,
                    uint8_t *wx, uint8_t *wy)
{
    int ylen = bot - top;
    uint16_t *dst = acc + (x0 + beg) + (y0 + top) * acc_w;
    uint8_t *src = pred + beg + top * w_w;
    uint8_t *xweight = wx + beg;
    uint8_t *yweight = wy + top;

    neigh += ((x0 - neigh_i * bw + ox + beg) + (y0 - neigh_j * bh + oy) * w_w) + top * w_w;

    /* only these lengths exist besides clipped ones */
    switch (len) {
        case 2:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, 2, blend_shift, blend_reduce_fac);
            break;
        case 4:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, 4, blend_shift, blend_reduce_fac);
            break;
        case 8:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, 8, blend_shift, blend_reduce_fac);
            break;
        case 16:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, 16, blend_shift, blend_reduce_fac);
            break;
        case 32:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, 32, blend_shift, blend_reduce_fac);
            break;
        default:
            obmc_acc_edge_blend_n(dst, src, xweight, yweight, neigh, acc_w, w_w, ylen, len, blend_shift, blend_reduce_fac);
            break;
    }
}

static void
obmc_acc_center_blend_n(uint16_t *DSV_RESTRICT dst, uint8_t *src, uint8_t *weight, uint8_t *neigh,
        int acc_w, int w_w, int ylen, int len, int blend_shift, int blend_reduce_fac)
{
    int i, j;

    for (j = 0; j < ylen; j++) {
        for (i = 0; i < len; i++) {
            dst[i] += obmc_blend(src[i], neigh[i], blend_reduce_fac, blend_shift) * weight[i];
        }
        weight += w_w;
        neigh += w_w;
        src += w_w;
        dst += acc_w;
    }
}

static void
obmc_acc_center_blend(uint16_t *acc, int acc_w,
                      uint8_t *pred, uint8_t *neigh,
                      uint8_t *weights, int blend_shift, int blend_reduce_fac,
                      int x0, int y0, int beg, int len, int top, int bot,
                      int neigh_i, int neigh_j, int bw, int bh, int ox, int oy, int w_w)
{
    int ylen = bot - top;
    uint16_t *dst = acc + (x0 + beg) + (y0 + top) * acc_w;
    uint8_t *src = pred + beg + top * w_w;
    uint8_t *weight = weights + beg + top * w_w;

    neigh += ((x0 - neigh_i * bw + ox + beg) + (y0 - neigh_j * bh + oy) * w_w) + top * w_w;

    /* only these lengths exist besides clipped ones */
    switch (len) {
        case 2:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, 2, blend_shift, blend_reduce_fac);
            break;
        case 4:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, 4, blend_shift, blend_reduce_fac);
            break;
        case 8:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, 8, blend_shift, blend_reduce_fac);
            break;
        case 16:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, 16, blend_shift, blend_reduce_fac);
            break;
        case 32:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, 32, blend_shift, blend_reduce_fac);
            break;
        default:
            obmc_acc_center_blend_n(dst, src, weight, neigh, acc_w, w_w, ylen, len, blend_shift, blend_reduce_fac);
            break;
    }
}

static void
obmc_acc_edge_n(uint16_t *DSV_RESTRICT dst, uint8_t *src, uint8_t *xweight, uint8_t *yweight,
        int acc_w, int w_w, int ylen, int len)
{
    int i, j;

    for (j = 0; j < ylen; j++) {
        for (i = 0; i < len; i++) {
            dst[i] += src[i] * xweight[i] * yweight[0];
        }
        yweight++;
        src += w_w;
        dst += acc_w;
    }
}

static void
obmc_acc_edge(uint16_t *acc, int acc_w, uint8_t *pred,
              int x0, int y0, int beg, int len, int top, int bot, int w_w, uint8_t *wx, uint8_t *wy)
{
    int ylen = bot - top;
    uint16_t *dst = acc + (x0 + beg) + (y0 + top) * acc_w;
    uint8_t *src = pred + beg + top * w_w;
    uint8_t *xweight = wx + beg;
    uint8_t *yweight = wy + top;

    /* only these lengths exist besides clipped ones */
    switch (len) {
        case 2:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, 2);
            break;
        case 4:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, 4);
            break;
        case 8:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, 8);
            break;
        case 16:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, 16);
            break;
        case 32:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, 32);
            break;
        default:
            obmc_acc_edge_n(dst, src, xweight, yweight, acc_w, w_w, ylen, len);
            break;
    }
}

static void
obmc_acc_center_n(uint16_t *DSV_RESTRICT dst, uint8_t *src, uint8_t *weight,
        int acc_w, int w_w, int ylen, int len)
{
    int i, j;

    for (j = 0; j < ylen; j++) {
        for (i = 0; i < len; i++) {
            dst[i] += src[i] * weight[i];
        }
        weight += w_w;
        src += w_w;
        dst += acc_w;
    }
}

static void
obmc_acc_center(uint16_t *acc, int acc_w, uint8_t *pred, uint8_t *weights,
                int x0, int y0, int beg, int len, int top, int bot, int w_w)
{
    int ylen = bot - top;
    uint16_t *dst = acc + (x0 + beg) + (y0 + top) * acc_w;
    uint8_t *src = pred + beg + top * w_w;
    uint8_t *weight = weights + beg + top * w_w;

    /* only these lengths exist besides clipped ones */
    switch (len) {
        case 2:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, 2);
            break;
        case 4:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, 4);
            break;
        case 8:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, 8);
            break;
        case 16:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, 16);
            break;
        case 32:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, 32);
            break;
        default:
            obmc_acc_center_n(dst, src, weight, acc_w, w_w, ylen, len);
            break;
    }
}

static void
calc_edge_weights(uint8_t *dst, uint8_t *src, int len, int beg_clipped, int end_clipped, int overlap, int dim)
{
    int i;

    for (i = 0; i < len; i++) {
        if ((beg_clipped && i < (2 * overlap)) || (end_clipped && i >= dim)) {
            dst[i] = OBMC_WEIGHT_MAX;
        } else {
            dst[i] = src[i];
        }
    }
}

static void
gen_pred_row(uint8_t *pred_row, int row, DSV_MV *vecs, DSV_PARAMS *p,
             int c, DSV_FRAME *ref,
             int bw, int bh, int nblocks_h,
             int ox, int oy, int w_w, int w_h,
             int pred_stride)
{
    DSV_MV *mv_row = vecs + row * nblocks_h;
    int i, obx, oby;

    obx = -ox;
    oby = row * bh - oy;
    for (i = 0; i < nblocks_h; i++) {
        predict_block(mv_row, p, c, ref, pred_row, w_w, obx, oby, w_w, w_h, ox, oy, bw, bh);
        mv_row++;
        pred_row += pred_stride;
        obx += bw;
    }
}

static void
predict(DSV_MV *vecs, DSV_PARAMS *p, int c, int q, DSV_FRAME *ref, DSV_PLANE *dp)
{
    int i, j, ox, oy;
    int pred_stride, row_stride;
    int sh = (c == 0) ? 0 : DSV_FORMAT_H_SHIFT(p->vidmeta->subsamp);
    int sv = (c == 0) ? 0 : DSV_FORMAT_V_SHIFT(p->vidmeta->subsamp);
    int bw = p->blk_w >> sh;
    int bh = p->blk_h >> sv;
    int nblocks_h = p->nblocks_h;
    int nblocks_v = p->nblocks_v;
    int frame_w = bw * nblocks_h;
    int frame_h = bh * nblocks_v;
    int w_w, w_h;
    uint8_t wx[DSV_MAX_OBMC_SIZE], wy[DSV_MAX_OBMC_SIZE];
    uint8_t wxy[DSV_MAX_OBMC_SIZE * DSV_MAX_OBMC_SIZE];
    uint16_t *acc;
    uint8_t *preds;
    int blend_shift;

    ox = DSV_OBMC_OVERLAP(bw);
    oy = DSV_OBMC_OVERLAP(bh);

    /* window dimensions (window = block + overlap on all sides) */
    w_w = bw + (ox * 2);
    w_h = bh + (oy * 2);
    if (w_w > DSV_MAX_OBMC_SIZE || w_h > DSV_MAX_OBMC_SIZE) {
        DSV_ASSERT(0);
        return;
    }

    if (!(p->reserved & DSV_ADAPTIVE_OBMC_BIT)) {
        /* no OBMC, standard block motion compensation */
        for (j = 0; j < p->nblocks_v; j++) {
            for (i = 0; i < p->nblocks_h; i++) {
                DSV_MV *mv = &vecs[i + j * p->nblocks_h];
                int fx, fy;
                fx = i * bw;
                fy = j * bh;
                predict_block(mv, p, c, ref, DSV_GET_XY(dp, fx, fy), dp->stride, fx, fy, bw, bh, 0, 0, bw, bh);
            }
        }
        return;
    }

    if (q > 256) {
        blend_shift = 4;
    } else {
        blend_shift = 3;
    }

    /* full prediction blocks are placed next to each other */
    pred_stride = w_w * w_h;
    row_stride = nblocks_h * pred_stride;

    acc = dsv_alloc(frame_w * frame_h * sizeof(*acc));
    /* ring buffer of 3 rows of predictions (above, current, below) + 1 dud row to be able to "& 3" it instead of "% 3" */
    preds = dsv_alloc((3 + 1) * row_stride);

    generate_weights(wx, wy, wxy, bw, bh, ox, oy, w_w, w_h);

    /* generate extended (window size) prediction for rows 0 and 1 */
    gen_pred_row(preds, 0, vecs, p, c, ref, bw, bh, nblocks_h, ox, oy, w_w, w_h, pred_stride);
    if (nblocks_v > 1) {
        gen_pred_row(preds + row_stride, 1, vecs, p, c, ref, bw, bh, nblocks_h, ox, oy, w_w, w_h, pred_stride);
    }

    for (j = 0; j < nblocks_v; j++) {
        int oby = j * bh - oy;
        int ybeg = MAX(0, -oby);
        int yend = MIN(w_h, frame_h - oby);
        uint8_t *cur_row = preds + (j & 3) * row_stride;

        for (i = 0; i < nblocks_h; i++) {
            uint8_t xedge[DSV_MAX_OBMC_SIZE];
            uint8_t yedge[DSV_MAX_OBMC_SIZE];
            uint8_t *x_weights, *y_weights, *pred, *weight_grid;
            int suby, idx;
            int xbeg, xend, obx; /* overlapped block coordinates */
            int blend_reduce_fac;

            obx = i * bw - ox;
            xbeg = MAX(0, -obx);
            xend = MIN(w_w, frame_w - obx);
            x_weights = wx;
            y_weights = wy;
            weight_grid = wxy;
            idx = i + j * nblocks_h;
            if (xbeg != 0 || xend != w_w) {
                x_weights = xedge;
                calc_edge_weights(xedge, wx, w_w, xbeg != 0, xend != w_w, ox, bw);
                weight_grid = NULL;
            }

            if (ybeg != 0 || yend != w_h) {
                y_weights = yedge;
                calc_edge_weights(yedge, wy, w_h, ybeg != 0, yend != w_h, oy, bh);
                weight_grid = NULL;
            }

            blend_reduce_fac = 1 + !DSV_MV_IS_INTRA(&vecs[idx]) + !!DSV_IS_SUBPEL(&vecs[idx]);

            pred = cur_row + i * pred_stride;

            for (suby = 0; suby < 3; suby++) {
                int top, bot;
                int neigh_j;
                int subx;

                top = MAX((suby == 0) ?  0 : (suby == 1) ? oy      : bh + oy, ybeg);
                bot = MIN((suby == 0) ? oy : (suby == 1) ? bh + oy : w_h,     yend);

                if (top >= bot) {
                    continue;
                }

                neigh_j = CLAMP(j + suby - 1, 0, nblocks_v - 1);

                for (subx = 0; subx < 3; subx++) {
                    int beg, end;
                    int neigh_i;
                    uint8_t *neigh_pred;
                    int do_blend;

                    beg = MAX((subx == 0) ? 0  : (subx == 1) ? ox      : bw + ox, xbeg);
                    end = MIN((subx == 0) ? ox : (subx == 1) ? bw + ox : w_w,     xend);

                    if (beg >= end) {
                        continue;
                    }

                    neigh_i = CLAMP(i + subx - 1, 0, nblocks_h - 1);
                    neigh_pred = preds + neigh_i * pred_stride + (neigh_j & 3) * row_stride;
                    do_blend = (neigh_i != i || neigh_j != j);
                    if (weight_grid) {
                        if (do_blend) {
                            obmc_acc_center_blend(acc, frame_w, pred, neigh_pred, weight_grid, blend_shift, blend_reduce_fac,
                                            obx, oby, beg, end - beg, top, bot,
                                            neigh_i, neigh_j, bw, bh, ox, oy, w_w);
                        } else {
                            obmc_acc_center(acc, frame_w, pred, weight_grid, obx, oby, beg, end - beg, top, bot, w_w);
                        }
                    } else {
                        if (do_blend) {
                            obmc_acc_edge_blend(acc, frame_w, pred, neigh_pred, blend_shift, blend_reduce_fac,
                                          obx, oby, beg, end - beg, top, bot,
                                          neigh_i, neigh_j, bw, bh, ox, oy, w_w, x_weights, y_weights);
                        } else {
                            obmc_acc_edge(acc, frame_w, pred, obx, oby, beg, end - beg, top, bot, w_w, x_weights, y_weights);
                        }
                    }
                }
            }
        }
        /* reuse memory that contained row (j - 1) to store row (j + 2) */
        if ((j + 2) < nblocks_v) {
            gen_pred_row(preds + ((j + 2) & 3) * row_stride, (j + 2), vecs, p, c, ref,
                         bw, bh, nblocks_h, ox, oy, w_w, w_h, pred_stride);
        }
    }
    normalize_frame(dp->data, dp->stride, acc, frame_w, frame_h);

    dsv_free(acc);
    dsv_free(preds);
}

/* source = (pred + residual); always in-place, 'out' holds either of them */
static unsigned
reconstruct_block_n(uint8_t *DSV_RESTRICT out, int os, uint8_t *DSV_RESTRICT in, int is, int w, int h, int scale, int out_is_res)
{
    unsigned lerr = 0;
    int x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            int pred = out_is_res ? in[x] : out[x];
            int true_resid = scale * ((out_is_res ? out[x] : in[x]) - 128);

            lerr += abs(true_resid);
            out[x] = clamp_u8(pred + true_resid);
        }
        out += os;
        in += is;
    }
    return lerr;
}

static unsigned
reconstruct_block(uint8_t *out, int os, uint8_t *in, int is, int w, int h, int scale, int out_is_res)
{
	/* const widths to vectorize whole rows */
    switch (w) {
        case 8:
            return reconstruct_block_n(out, os, in, is, 8, h, scale, out_is_res);
        case 16:
            return reconstruct_block_n(out, os, in, is, 16, h, scale, out_is_res);
        case 32:
            return reconstruct_block_n(out, os, in, is, 32, h, scale, out_is_res);
        default:
            return reconstruct_block_n(out, os, in, is, w, h, scale, out_is_res);
    }
}

static void
reconstruct(DSV_MV *vecs, DSV_PARAMS *p, int c, DSV_PLANE *resp, DSV_PLANE *predp, DSV_PLANE *outp)
{
    int i, j, x, y, bw, bh, areashift, sh, sv;
    DSV_MV *mv;

    if (c == 0) {
        sh = 0;
        sv = 0;
    } else {
        sh = DSV_FORMAT_H_SHIFT(p->vidmeta->subsamp);
        sv = DSV_FORMAT_V_SHIFT(p->vidmeta->subsamp);
    }
    bw = p->blk_w >> sh;
    bh = p->blk_h >> sv;
    areashift = dsv_lb2(bw * bh);

    for (j = 0; j < p->nblocks_v; j++) {
        y = j * bh;
        for (i = 0; i < p->nblocks_h; i++) {
            int m, n;
            uint8_t *res, *pred, *out;

            x = i * bw;
            mv = &vecs[i + j * p->nblocks_h];

            res = DSV_GET_XY(resp, x, y);
            pred = DSV_GET_XY(predp, x, y);
            out = DSV_GET_XY(outp, x, y);
            if (p->lossless) {
                for (n = 0; n < bh; n++) {
                    for (m = 0; m < bw; m++) {
                        out[m] = (pred[m] + res[m] - 128);
                    }
                    pred += predp->stride;
                    res += resp->stride;
                    out += outp->stride;
                }
            } else {
                /* D.4 Reconstruction */
                int scale = (!DSV_MV_IS_EPRM(mv) || (!DSV_MV_IS_INTRA(mv) && DSV_MV_IS_SKIP(mv))) ? 1 : 2;
                unsigned lerr;

                if (out == pred) {
                    lerr = reconstruct_block(out, outp->stride, res, resp->stride, bw, bh, scale, 0);
                } else {
                    lerr = reconstruct_block(out, outp->stride, pred, predp->stride, bw, bh, scale, 1);
                }
                mv->err[c] = lerr >> areashift;
            }
        }
    }
}

static void
subtract_block(uint8_t *DSV_RESTRICT res, int rs, uint8_t *DSV_RESTRICT pred, int ps, int w, int h)
{
    int x, y;

    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            res[x] = clamp_u8(res[x] - pred[x] + 128);
        }
        res += rs;
        pred += ps;
    }
}

static void
subtract(DSV_MV *vecs, DSV_PARAMS *p, int c, DSV_PLANE *resp, DSV_PLANE *predp)
{
    int i, j, x, y, bw, bh, sh, sv;
    DSV_MV *mv;

    if (c == 0) {
        sh = 0;
        sv = 0;
    } else {
        sh = DSV_FORMAT_H_SHIFT(p->vidmeta->subsamp);
        sv = DSV_FORMAT_V_SHIFT(p->vidmeta->subsamp);
    }
    bw = p->blk_w >> sh;
    bh = p->blk_h >> sv;

    for (j = 0; j < p->nblocks_v; j++) {
        y = j * bh;
        for (i = 0; i < p->nblocks_h; i++) {
            uint8_t *res;
            int m, n;

            x = i * bw;
            mv = &vecs[i + j * p->nblocks_h];

            res = DSV_GET_XY(resp, x, y);
            if (p->lossless) {
                uint8_t *pred = DSV_GET_XY(predp, x, y);
                for (n = 0; n < bh; n++) {
                    for (m = 0; m < bw; m++) {
                        res[m] = (res[m] - pred[m] + 128);
                    }
                    res += resp->stride;
                    pred += predp->stride;
                }
            } else {
                if (!DSV_MV_IS_INTRA(mv) && (DSV_MV_IS_SKIP(mv) ||
                        ((c == 0 && DSV_MV_IS_NOXMITY(mv)) ||
                         (c != 0 && DSV_MV_IS_NOXMITC(mv))))) {
                    for (n = 0; n < bh; n++) {
                        memset(res, 128, bw);
                        res += resp->stride;
                    }
                } else {
                    uint8_t *pred = DSV_GET_XY(predp, x, y);
                    if (DSV_MV_IS_EPRM(mv)) {
                        for (n = 0; n < bh; n++) {
                            for (m = 0; m < bw; m++) {
                                res[m] = clamp_u8((res[m] - pred[m] + 256) >> 1);
                            }
                            res += resp->stride;
                            pred += predp->stride;
                        }
                    } else {
                        subtract_block(res, resp->stride, pred, predp->stride, bw, bh);
                    }
                }
            }
        }
    }
}

extern void
dsv_sub_pred(DSV_MV *mv, DSV_PARAMS *p, int q, DSV_FRAME *pred, DSV_FRAME *resd, DSV_FRAME *ref)
{
    DSV_PLANE *pp, *rp;
    int c;

    for (c = 0; c < 3; c++) {
        pp = pred->planes + c;
        rp = resd->planes + c;

        predict(mv, p, c, q, ref, pp);
        subtract(mv, p, c, rp, pp);
    }
}

/* called by encoder */
extern void
dsv_add_res(DSV_MV *mv, DSV_FMETA *fm, int q, DSV_FRAME *resd, DSV_FRAME *pred, int do_filter)
{
    DSV_PLANE *pp, *rp;
    int c;

    for (c = 0; c < 3; c++) {
        pp = pred->planes + c;
        rp = resd->planes + c;

        reconstruct(mv, fm->params, c, rp, pp, rp);
    }
    if (do_filter) {
        dsv_extend_frame(resd);
        luma_filter(mv, q, fm->params, resd->planes + 0);
        chroma_filter(mv, q, fm->params, resd->planes + 1);
    }
}

/* called by decoder */
extern void
dsv_add_pred(DSV_MV *mv, DSV_FMETA *fm, int q, DSV_FRAME *resd, DSV_FRAME *out, DSV_FRAME *ref, int do_filter)
{
    DSV_PLANE *rp, *op;
    int c;

    for (c = 0; c < 3; c++) {
        rp = resd->planes + c;
        op = out->planes + c;

        predict(mv, fm->params, c, q, ref, op); /* make prediction onto temp frame (out) */
        reconstruct(mv, fm->params, c, rp, op, op);
    }
    if (do_filter) {
        dsv_extend_frame(out);
        luma_filter(mv, q, fm->params, out->planes + 0);
        chroma_filter(mv, q, fm->params, out->planes + 1);
    }
}
