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

#define RC_QUAL_PCT(pct) ((pct) * DSV_RC_QUAL_SCALE)

#define FORCED_INTRA_NORMAL    1
#define FORCED_INTRA_IMPORTANT 2
#define FORCED_INTRA_TRIVIAL   3

#define SQR(x) ((x) * (x))

#define FREE_AND_NULL(ptr) \
    if (ptr) {             \
        dsv_free(ptr);     \
        ptr = NULL;        \
    }

static void
encdat_ref(DSV_ENCDATA *d)
{
    DSV_ASSERT(d && d->refcount > 0);
    d->refcount++;
}

static void
encdat_unref(DSV_ENCODER *enc, DSV_ENCDATA *d)
{
    int i;

    DSV_ASSERT(d && d->refcount > 0);
    d->refcount--;

    if (d->refcount != 0) {
        return;
    }

    if (d->padded_frame) {
        dsv_frame_ref_dec(d->padded_frame);
    }
    for (i = 0; i < enc->pyramid_levels; i++) {
        if (d->pyramid[i]) {
            dsv_frame_ref_dec(d->pyramid[i]);
        }
    }
    if (d->recon_frame) {
        dsv_frame_ref_dec(d->recon_frame);
        d->recon_frame = NULL;
    }
    if (d->residual) {
        dsv_frame_ref_dec(d->residual);
    }
    if (d->prediction) {
        dsv_frame_ref_dec(d->prediction);
    }
    if (d->refdata) {
        encdat_unref(enc, d->refdata);
        d->refdata = NULL;
    }
    FREE_AND_NULL(d->final_mvs);

    dsv_free(d);
}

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

static int
sample_point(int v)
{
    int whole, frac, ifrac, lo, hi, qp;
    v = (100 * DSV_RC_QUAL_SCALE) - v;
    whole = v / (10 * DSV_RC_QUAL_SCALE);
    frac = v % (10 * DSV_RC_QUAL_SCALE);
    ifrac = (10 * DSV_RC_QUAL_SCALE) - frac;
    lo = 1 << (whole + 2);
    hi = 1 << (whole + 3);
    qp = ((ifrac * lo + frac * hi) / (10 * DSV_RC_QUAL_SCALE)) - 1;

    return CLAMP(qp, 0, DSV_MAX_QP);
}

static int
qual_to_qp(int v)
{
    int a, b, actv, frac;
    /* hardcode highest quality points */
    int d_hi = (100 * DSV_RC_QUAL_SCALE) - v;
    if (d_hi <= 41) {
        return (d_hi + 21);
    }
    v *= 2;
    actv = v / 3;
    frac = v % 3;
    a = sample_point(actv);
    b = sample_point(actv + 1);

    return ((a * (3 - frac) + frac * b) / 3);
}

static unsigned
frame_luma_avg(DSV_FRAME *dst)
{
    int i, j;
    unsigned avg = 0;
    DSV_PLANE *d = dst->planes + 0;

    for (j = 0; j < d->h; j++) {
        uint8_t *dp;
        unsigned rav = 0;

        dp = DSV_GET_LINE(d, j);

        for (i = 0; i < d->w; i++) {
            rav += dp[i];
        }
        avg += rav / d->w;
    }
    return avg / d->h;
}

static unsigned
frame_weighted_MAE(DSV_FRAME *a, DSV_FRAME *b)
{
    int i, j, c;
    unsigned avgs[3] = { 0, 0, 0 };

    for (c = 0; c < 3; c++) {
        DSV_PLANE *ap = a->planes + c;
        DSV_PLANE *bp = b->planes + c;

        for (j = 0; j < ap->h; j++) {
            uint8_t *aptr, *bptr;
            unsigned rav = 0;

            aptr = DSV_GET_LINE(ap, j);
            bptr = DSV_GET_LINE(bp, j);

            for (i = 0; i < ap->w; i++) {
                rav += abs(aptr[i] - bptr[i]);
            }
            avgs[c] += rav / ap->w;
        }
        avgs[c] /= ap->h;
    }
    return (avgs[0] + ((avgs[1] + avgs[2]) / 4));
}

static unsigned
frame_weighted_energy(DSV_FRAME *src)
{
    int i, j, c;
    unsigned avgs[3] = { 0, 0, 0 };
    for (c = 0; c < 3; c++) {
        DSV_PLANE *s = src->planes + c;

        int w2 = s->w >> 1;
        int h2 = s->h >> 1;

        /* intentionally skipping last row/col if odd dimensions for simplicity */
        for (j = 0; j < h2; j++) {
            uint8_t *s0 = DSV_GET_LINE(s, j << 1);
            uint8_t *s1 = DSV_GET_LINE(s, (j << 1) + 1);
            unsigned rav = 0;
            for (i = 0; i < w2; i++) {
                int a1, a2, a3, a4;
                int tex, se, av;
                int ht, vt, diag;
                a1 = s0[0];
                a2 = s0[1];
                a3 = s1[0];
                a4 = s1[1];
                av = DSV_UAVG4(a1, a2, a3, a4);
                se = DSV_UAVG4(SQR(a1 - av), SQR(a2 - av), SQR(a3 - av), SQR(a4 - av));
                ht = a4 - a1;
                vt = a2 - a3;
                diag = (a1 + a4) - (a2 + a3);
                /* texture is given a bit more weight */
                tex = (((SQR(ht) + SQR(vt)) << 2) + SQR(diag)) >> 2;
                rav += se;
                rav += tex;

                s0 += 2;
                s1 += 2;
            }
            avgs[c] += rav / s->w;
        }
        avgs[c] /= s->h;
    }
    return (avgs[0] + ((avgs[1] + avgs[2]) / 4));
}

static int
avg_motion(DSV_ENCODER *enc, DSV_MV *vecs, DSV_PARAMS *p)
{
    int i, j;
    int avgx = 0, avgy = 0;
    int chaos = 0;
    int stat = 0;
    int nblk;
    DSV_MV *mv;
#define MV_LT(v, t) (abs((v)->u.mv.x) < (t) && abs((v)->u.mv.y) < (t)) /* less than */
    for (j = 0; j < p->nblocks_v; j++) {
        for (i = 0; i < p->nblocks_h; i++) {
            mv = &vecs[i + j * p->nblocks_h];

            if (!DSV_MV_IS_SKIP(mv)) {
                avgx += mv->u.mv.x;
                avgy += mv->u.mv.y;
            }

            if (DSV_MV_IS_SKIP(mv)) {
                stat++;
            } else {
                int ndx, ndy;
                dsv_neighbordif2(vecs, p, i, j, &ndx, &ndy);
                if ((ndx > 4) || (ndy > 4)) {
                    chaos++;
                } else {
                    stat++;
                }
            }
        }
    }
    nblk = p->nblocks_h * p->nblocks_v;
    avgx = (abs(avgx) + abs(avgy)) / (nblk * 2);
    avgx = MAX(avgx, 1);
    enc->curr_avgmot = avgx;
    stat = stat * 100 / nblk;
    chaos = chaos * 100 / nblk;
    if (enc->prev_chaos < 0) {
        enc->prev_chaos = chaos;
    } else {
        enc->prev_chaos = (enc->prev_chaos + enc->motion_chaos) / 2;
    }
    if (enc->prev_static < 0) {
        enc->prev_static = stat;
    } else {
        enc->prev_static = (enc->prev_static + enc->motion_static) / 2;
    }
    enc->motion_chaos = chaos;
    enc->motion_static = stat;
    return avgx;
}

/* all of this rate control stuff is highly experimental */
static int
scene_complexity(DSV_ENCODER *enc, DSV_MV *vecs, DSV_PARAMS *p)
{
    int i, j;
    int complexity = 0;
    int maxpot;
    DSV_MV *mv;

    if (enc->rc_mode == DSV_RATE_CONTROL_ABR) {
#define PENALIZE_COST 1
#if PENALIZE_COST
        maxpot = dsv_mv_cost(vecs, p, 0, 0, 64, 64, enc->prev_quant);
#else
        maxpot = 64 + 64;
#endif
        maxpot += 12; /* avg max intra penalty */
        maxpot += 64; /* avg max err guess */
        maxpot = (maxpot * (p->nblocks_h * p->nblocks_v) + 1) >> 1;
        for (j = 0; j < p->nblocks_v; j++) {
            for (i = 0; i < p->nblocks_h; i++) {
                mv = &vecs[i + j * p->nblocks_h];

                if (!DSV_MV_IS_SKIP(mv)) {
#if PENALIZE_COST
                    complexity += dsv_mv_cost(vecs, p, i, j, mv->u.mv.x, mv->u.mv.y, enc->prev_quant);
#else
                    complexity += abs(DSV_SAR(mv->u.mv.x, 2));
                    complexity += abs(DSV_SAR(mv->u.mv.y, 2));
#endif
                    complexity += (int) mv->err[0] - (int) enc->mes.avg_err;
                }

                if (DSV_MV_IS_INTRA(mv)) {
                    if (mv->submask == DSV_MASK_ALL_INTRA) {
                        complexity += 16;
                    } else {
                        complexity += 4;
                    }
                }
            }
        }
    } else if (enc->rc_mode == DSV_RATE_CONTROL_CRF) {
        maxpot = 70; /* avg max intra penalty */
        maxpot *= p->nblocks_h * p->nblocks_v;
        for (j = 0; j < p->nblocks_v; j++) {
            for (i = 0; i < p->nblocks_h; i++) {
                mv = &vecs[i + j * p->nblocks_h];

                if (DSV_MV_IS_SKIP(mv)) {
                    complexity -= 100;
                } else {
                    complexity += dsv_mv_cost(vecs, p, i, j, mv->u.mv.x, mv->u.mv.y, enc->prev_quant);
                    complexity += (int) mv->err[0] - (int) enc->mes.avg_err;
                }

                if (DSV_MV_IS_INTRA(mv)) {
                    if (mv->submask == DSV_MASK_ALL_INTRA) {
                        complexity += 100;
                    } else {
                        complexity += 40;
                    }
                }
            }
        }
    } else {
        complexity = 0;
    }

    if (complexity <= 0) {
        return 0;
    }
    return complexity * 100 / maxpot;
}

static int
active(DSV_MV *v)
{
    int x, y;
    int min_motion = 0;

    x = v->u.mv.x;
    y = v->u.mv.y;
    if (DSV_MV_IS_SKIP(v)) {
        return 1;
    }
    return SQR(x) + SQR(y) >= SQR(min_motion);
}

static int
similar(DSV_MV *a, DSV_MV *b)
{
    int dx, dy;
    int tolerance = 8;

    dx = a->u.mv.x - b->u.mv.x;
    dy = a->u.mv.y - b->u.mv.y;
    if (DSV_MV_IS_SKIP(a) || DSV_MV_IS_SKIP(b)) {
        return 1;
    }
    return SQR(dx) + SQR(dy) <= SQR(tolerance);
}

/* floodfill/breadth-first-search method to find largest coherent motion area */
static unsigned
mv_field_trackability(DSV_MV *mv, int width, int height, int *trackable_var)
{
    unsigned largest_region = 0;
    unsigned largest_region_var = 0;
    unsigned start, num_vecs;
    unsigned char *visited;
    unsigned *queue;
    int ox[4] = { -1, 1,  0, 0 };
    int oy[4] = {  0, 0, -1, 1 };

    *trackable_var = 0;

    num_vecs = width * height;

    visited = dsv_alloc(num_vecs * sizeof(*visited));
    queue = dsv_alloc(num_vecs * sizeof(*queue));

    for (start = 0; start < num_vecs; start++) {
        unsigned head = 0;
        unsigned tail = 0;
        unsigned var_total = 0;
        unsigned var_n = 0;

        if (visited[start] || !active(&mv[start])) {
            continue;
        }

        queue[tail++] = start;
        visited[start] = 1;

        while (head < tail) {
            unsigned i = queue[head++];
            int x, y, d;

            var_total += mv[i].err[1];
            var_n++;
            x = i % (unsigned) width;
            y = i / (unsigned) width;
            /* check directions */
            for (d = 0; d < 4; d++) {
                int nx = x + ox[d];
                int ny = y + oy[d];
                int idx;

                if (nx < 0 || nx >= width ||
                    ny < 0 || ny >= height) {
                    continue;
                }
                idx = nx + ny * width;

                if (!visited[idx] &&
                    active(&mv[idx]) &&
                    similar(&mv[i], &mv[idx])) {
                    visited[idx] = 1;
                    queue[tail++] = idx;
                }
            }
        }

        if (largest_region < tail) {
            largest_region = tail;
            largest_region_var = var_total / MAX(1, var_n);
        }
    }

    dsv_free(visited);
    dsv_free(queue);

    *trackable_var = largest_region_var;

    return largest_region * 100 / num_vecs;
}

static void
quality2quant(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_FNUM prev_I, int forced_intra)
{
    int q;
    int is_intra;
    /* please note that this entire function is a mess */

    if (d->params.has_ref) {
        DSV_INFO(("P FRAME! [%d]", d->fnum));
        is_intra = 0;
    } else {
        enc->total_P_quant = 0;
        enc->avg_P_quant = 0;
        enc->pframes_since_iframe = 0;
        DSV_INFO(("I FRAME! [%d]", d->fnum));
        is_intra = 1;
    }

    q = enc->rc_qual;

    if (enc->rc_mode == DSV_RATE_CONTROL_CRF) {
        int minq, maxq;
        int plex;
        int anchor;
        int fps, gop;
        DSV_META *vfmt = d->params.vidmeta;
        int stat100, scb100, sqs100;

        minq = !is_intra ? enc->min_quality : enc->min_I_frame_quality;
        maxq = !is_intra ? enc->max_quality : enc->max_I_frame_quality;
        anchor = CLAMP(enc->quality, minq, maxq);
        fps = (vfmt->fps_num << 5) / vfmt->fps_den;
        /* see how close we are to the previous I frame relative to the gop length */
        gop = CLAMP(enc->gop, 1, (10 * fps >> 5));

        stat100 = CLAMP((enc->motion_static + enc->prev_static) / 2, 0, 100);
        scb100 = CLAMP(enc->mes.scene_change_blocks, 0, 100);
        sqs100 = SQR(stat100) * SQR(100 - scb100) / (SQR(100) * 100);
        DSV_DEBUG(("scb= %d, sqs= %d", scb100, sqs100));

        if (is_intra) {
            if (d->fnum == 0) {
                plex = 0;
            } else {
                plex = ((enc->curr_trackability + enc->curr_settled) - enc->quality);
            }
            /* scale by gop to fps ratio */
            plex = (plex * gop * vfmt->fps_den) / MAX(1, (32 * vfmt->fps_num));
            DSV_DEBUG(("---Iplex=%d, mvplex=%d, sqs100=%d, track=%d, cursett=%d, chaos=%d", plex, enc->curr_complexity, sqs100, enc->curr_trackability, enc->curr_settled, enc->motion_chaos));
        } else {
            int num, den;
            int trackability, qualspan;
            DSV_PARAMS *p = &d->params;
            int active_var = 0;
            int sqrstat;
            trackability = mv_field_trackability(d->final_mvs, d->params.nblocks_h, d->params.nblocks_v, &active_var);
            trackability = SQR(trackability) / 100;
            qualspan = MAX(1, (maxq - minq));
            trackability = (trackability * (maxq - anchor)) / qualspan;
            enc->curr_trackability = (enc->curr_trackability * 7 + trackability) / 8;
            enc->curr_active_var = active_var;
            trackability = enc->curr_trackability;

            num = MAX(1, enc->mes.var_err) * MAX(1, trackability) * MAX(1, enc->curr_settlederr);
            num += (enc->mes.tot_ivar + enc->mes.tot_var);
            if (p->blk_w == DSV_MAX_BLOCK_SIZE) {
                num *= 2;
            }
            if (p->blk_h == DSV_MAX_BLOCK_SIZE) {
                num *= 2;
            }
            num = num * sqs100 / 25;
            den = MAX(1, enc->mes.avg_err) * MAX(1, enc->mes.tot_active_var / 2);
            den = MAX(den, 1);
            DSV_ASSERT(num >= 0 && den > 0);
            plex = (num / den);
            sqrstat = SQR(stat100) / 100;
            sqrstat = MAX(0, sqrstat - 90);
            plex = iisqrt(plex * ((dsv_flb2(1 + active_var / 2) >> 4))) + (sqrstat * 10);
            DSV_DEBUG(("avg_err=%d, var_err=%d, avg_mot=%d",
                    enc->mes.avg_err, enc->mes.var_err, enc->curr_avgmot));
            DSV_DEBUG(("plex=%d, n/d=%d/%d, s/c[%d,%d], pc[%d] scb=%d, cplx=%d, track=%d, actvar=%d, settled=%d/err=%d",
                    plex, num, den,
                    enc->motion_static, enc->motion_chaos, enc->prev_chaos,
                    enc->mes.scene_change_blocks, enc->curr_complexity,
                    trackability, active_var,
                    enc->curr_settled, enc->curr_settlederr));
        }

        if (enc->do_dark_boost) {
            if (!is_intra) {
                int la = frame_luma_avg(d->pyramid[enc->pyramid_levels - 1]);
                int ld = abs(enc->prev_la - (int) la);
                DSV_DEBUG(("FRAME AVG %d, delta: %d, pc: %d, cc: %d", la, ld, enc->prev_chaos, enc->motion_chaos));
                if (ld && ld <= 2 && enc->prev_chaos < 32 && enc->motion_chaos < 48) {
                    int adj = (SQR(stat100) * enc->curr_settled * ld / SQR(128));
                    DSV_DEBUG(("ADJUSTING BY %d",adj));
                    plex += adj;
                }
                enc->prev_la = la;
            }
        }

        q = anchor + plex;

        DSV_INFO(("   STATIC/CHAOS: [%d/%d]", enc->motion_static, enc->motion_chaos));
        DSV_INFO(("   ANCHOR: %d    PLEX: %d    RF_AVG: %d", anchor, plex, enc->rf_avg));
        DSV_INFO(("   FRAME_INTRA: %d", is_intra));
        DSV_INFO(("   PRE-CLAMP Q: %d", q));
        q = CLAMP(q, minq, maxq);
        enc->rc_qual = MAX(q, 0);
        if (is_intra && !forced_intra) {
            enc->prev_I_frame_quality = q;
        }
    } else if (enc->rc_mode == DSV_RATE_CONTROL_ABR) {
        DSV_META *vfmt = d->params.vidmeta;
        int fps, rf, target_rf, dir, delta, low_p, minq;

        fps = (vfmt->fps_num << 5) / vfmt->fps_den;
        if (fps == 0) {
            fps = 1;
        }
        if (enc->prev_complexity < 0) {
            enc->prev_complexity = enc->curr_complexity;
        }
        if (enc->rc_mode == DSV_RATE_CONTROL_CRF) { /* remnant of experimental RC mode, unreachable in its current state */
            /* CRF, targeting this quality level */
            target_rf = MAX(enc->quality, 1);
        } else {
            /* ABR, targeting this # of bytes per frame */
            target_rf = (((enc->bitrate << 5) / fps) >> 3);
        }
        rf = enc->rf_avg;
        if (rf == 0) {
            rf = target_rf;
        }

        dir = (rf - target_rf) > 0 ? -1 : 1;
        enc->min_q_step = CLAMP(enc->min_q_step, 1, DSV_RC_QUAL_MAX);
        enc->max_q_step = CLAMP(enc->max_q_step, 1, DSV_RC_QUAL_MAX);

        /* limit delta by a different amount depending on direction */
        if (is_intra) {
            if (enc->rc_mode == DSV_RATE_CONTROL_CRF) { /* remnant of experimental RC mode, unreachable in its current state */
                delta = (abs(rf - target_rf) * RC_QUAL_PCT(50)) / target_rf;
                if (dir < 0 && delta > RC_QUAL_PCT(2)) {
                    delta = 0;
                }
                q = MAX(q, enc->avg_P_frame_q) + dir * delta;
            } else {
                unsigned dif = abs(rf - target_rf);
                if (dif > 32768) {
                    dif = 32768;
                }
                delta = (dif * dif) / ((dir > 0 ? 32 : 64) * target_rf);

                if (delta > RC_QUAL_PCT(12)) {
                    delta -= RC_QUAL_PCT(8);
                } else if (delta > RC_QUAL_PCT(8)) {
                    delta -= RC_QUAL_PCT(4);
                } else if (delta > RC_QUAL_PCT(4)) {
                    delta -= RC_QUAL_PCT(2);
                }
            }

            delta = MIN(delta, RC_QUAL_PCT(25));
            q = MAX(q, enc->avg_P_frame_q) + dir * delta;
            /* hint towards expected future complexity */
            if (enc->prev_complexity < 15) {
                q += RC_QUAL_PCT(2);
            } else if (enc->prev_complexity < 30) {
                q += RC_QUAL_PCT(1);
            } else if (enc->prev_complexity > 40) {
                q -= RC_QUAL_PCT(1);
            } else if (enc->prev_complexity > 60) {
                q -= RC_QUAL_PCT(2);
            }
            enc->prev_I_frame_quality = q;
        } else {
            delta = (abs(rf - target_rf) * RC_QUAL_PCT(100)) / target_rf;

            if (dir < 0 && delta < enc->min_q_step) {
                delta = 0;
            }
            if (enc->rc_mode == DSV_RATE_CONTROL_CRF) { /* remnant of experimental RC mode, unreachable in its current state */
                delta = MIN(delta, enc->max_q_step * (dir > 0 ? 4 : 1));
            } else {
                delta = MIN(delta, enc->max_q_step * (dir > 0 ? 1 : 8));
            }
            q += dir * delta;
        }

        low_p = enc->avg_P_frame_q - RC_QUAL_PCT(4);
        low_p = CLAMP(low_p, enc->min_quality, enc->max_quality);
        minq = !is_intra ? low_p : enc->min_I_frame_quality;
        if (enc->do_dark_boost && is_intra) {
            unsigned la = frame_luma_avg(d->pyramid[enc->pyramid_levels - 1]);
            if (la < 80) {
                int step = (80 - la) / 5;
                q += CLAMP(step, 5, 16);
            }
        }

        q = CLAMP(q, minq, enc->max_quality);
        q = CLAMP(q, 0, DSV_RC_QUAL_MAX); /* double validate range */

        DSV_INFO(("pcom: %d, ccom: %d", enc->prev_complexity, enc->curr_complexity));
        DSV_INFO(("RC Q: %d, delta: %d, targ_rf: %d, avg_rf: %d, dif: %d",
                q, delta, target_rf, rf, abs(rf - target_rf)));
        enc->rc_qual = q;
        enc->prev_complexity = enc->curr_complexity;
        if (enc->rc_pergop) {
            q = enc->prev_I_frame_quality;
            q = CLAMP(q, enc->min_quality, enc->max_quality);
        } else if (d->fnum > 0 && !is_intra) {
            int dist, gop, closeness, qa, step, erradd;

            dist = abs((int) d->fnum - (int) prev_I);
            /* see how close we are to the previous I frame relative to the gop length */
            gop = CLAMP(enc->gop, 1, 60);
            if (dist >= enc->gop / 2) {
                step = RC_QUAL_PCT(8);
                dist = abs((int) d->fnum - ((int) prev_I + (int) gop / 2));
                closeness = (step * dist / MAX(gop / 2, 1));
                closeness = step - closeness;
            } else {
                step = RC_QUAL_PCT(8);
                dist = abs((int) d->fnum - (int) prev_I);
                closeness = (step * dist / MAX(gop / 2, 1));
            }
            qa = CLAMP(closeness, RC_QUAL_PCT(0), step);
            q += qa / 2;
            erradd = CLAMP((enc->mes.avg_err * enc->mes.avg_err) >> 1, RC_QUAL_PCT(0), RC_QUAL_PCT(16));
            q -= erradd;

            q = CLAMP(q, low_p, enc->max_quality);
            /* less than 2 sec gop length, anchor to I frame quality */
            if (enc->gop <= (2 * fps >> 5)) {
                /* prevent quality pulsing */
                if (enc->prev_I_frame_quality < q) {
                    q = enc->prev_I_frame_quality;
                } else {
                    q = (3 * q + 1 * enc->prev_I_frame_quality) >> 2;
                }
                q = CLAMP(q, enc->min_quality, enc->max_quality);
            }
        }
    } else {
        /* CQP */
        q = enc->quality;
        enc->rc_qual = q;
    }
    d->quant = qual_to_qp(q);
    if (d->params.lossless) {
        d->quant = 1;
    }
    enc->total_P_quant += d->quant;
    enc->pframes_since_iframe++;
    if (enc->pframes_since_iframe) {
        enc->avg_P_quant = enc->total_P_quant / enc->pframes_since_iframe;
    } else {
        enc->avg_P_quant = enc->total_P_quant;
    }
    enc->prev_quant = d->quant;

    DSV_INFO(("frame quant = %d from quality (%d/%d)%%", d->quant, q, DSV_RC_QUAL_SCALE));
}

/* B.1 Packet Header Link Offsets */
static void
set_link_offsets(DSV_ENCODER *enc, DSV_BUF *buffer, int is_eos)
{
    uint8_t *data = buffer->data;
    unsigned next_link;
    unsigned prev_start = DSV_PACKET_PREV_OFFSET;
    unsigned next_start = DSV_PACKET_NEXT_OFFSET;

    next_link = is_eos ? 0 : buffer->len;

    data[prev_start + 0] = (enc->prev_link >> 24) & 0xff;
    data[prev_start + 1] = (enc->prev_link >> 16) & 0xff;
    data[prev_start + 2] = (enc->prev_link >>  8) & 0xff;
    data[prev_start + 3] = (enc->prev_link >>  0) & 0xff;

    data[next_start + 0] = (next_link >> 24) & 0xff;
    data[next_start + 1] = (next_link >> 16) & 0xff;
    data[next_start + 2] = (next_link >>  8) & 0xff;
    data[next_start + 3] = (next_link >>  0) & 0xff;

    enc->prev_link = next_link;
}

static void
mk_pyramid(DSV_ENCODER *enc, DSV_FRAME *frame, DSV_FRAME **pyramid)
{
    int i, fmt;
    DSV_FRAME *prev;
    int orig_w, orig_h;

    fmt = frame->format;
    orig_w = frame->width;
    orig_h = frame->height;

    prev = frame;
    for (i = 0; i < enc->pyramid_levels; i++) {
        pyramid[i] = dsv_mk_frame(
                fmt,
                DSV_ROUND_SHIFT(orig_w, i + 1),
                DSV_ROUND_SHIFT(orig_h, i + 1),
                1);
        dsv_ds2x_frame(pyramid[i], prev);
        dsv_extend_frame(pyramid[i]);
        prev = pyramid[i];
    }
}

static int
scene_change_detection(DSV_ENCODER *enc, DSV_ENCDATA *d)
{
    int nlost = -1;
    DSV_PARAMS *p = &d->params;
    int detected = 0;
    int blks, closeness, scblocks;
    int i, j, sc;
    int gopdiv, complexity;
    int closefac, shift, raw_scb, likely_sc;
    int chaos, dchaos, divr, avgmot;
    int skipn = 0;
    int errthresh = SQR(d->quant) >> (DSV_MAX_QP_BITS + 2);
    int importance = 0;
    int sc_thresh;
    int total_settled_err = 0;

    enc->curr_settled = 0;
    enc->curr_settlederr = 0;
    errthresh = MAX(errthresh, 32);
    scblocks = enc->mes.scene_change_blocks;
    avgmot = avg_motion(enc, d->final_mvs, p);
    chaos = enc->motion_chaos;
    dchaos = SQR(chaos - enc->prev_chaos) >> 3;
    gopdiv = abs(enc->gop) * 3 / 4;
    closeness = (int) d->fnum - (int) enc->prev_gop;
    complexity = scene_complexity(enc, d->final_mvs, p);
    raw_scb = scblocks;
    closefac = closeness / MAX(gopdiv, 1);
    if (complexity > 256 && chaos < 5) {
        shift = 9;
    } else if (complexity > chaos * 2) {
        shift = 8;
    } else if (complexity > chaos) {
        shift = 7;
    } else {
        shift = 6;
    }
    likely_sc = 0;
    if (scblocks > enc->scene_change_pct && chaos < 34) {
        likely_sc++;
    }
    scblocks = SQR(scblocks) / MAX(enc->scene_change_pct, 1);
    shift = 1 + MAX(shift - likely_sc, 5);
    divr = 16;
    if (chaos > 90) {
        divr -= (chaos - 90);
        if (raw_scb > 40) {
            divr -= (raw_scb - 40) / 4;
        }
    }
    divr = MAX(divr, 1) * 8;
    blks = MAX(enc->curr_avgmot, scblocks) * MAX(complexity, 1) * MAX(closefac, 1);
    blks = CLAMP(blks, 1, 32768) * CLAMP((dchaos * enc->mes.avg_err) / divr, 1, 32768) >> shift;
    DSV_DEBUG(("frame %d --- MAX((%d + %d) / %d, 1) * MAX(%d, %d) * MAX(%d, 1) * MAX(%d, 1) >> %d",
               d->fnum, dchaos, enc->mes.avg_err, divr,
               enc->curr_avgmot, scblocks, complexity, closefac,
               shift));
    DSV_DEBUG(("frame %d --- err=%d, mot=%d, "
            "pchaos=%d%%, chaos=%d%%, cplx=%d, "
            "raw_scb=%d%%, adj_scb=%d%%, ipct=%d%%",
            d->fnum, enc->mes.avg_err, avgmot,
            enc->prev_chaos, chaos, complexity,
            raw_scb, blks, enc->mes.intra_pct));
    sc_thresh = enc->scene_change_pct * 2;
    sc = (enc->do_scd && (blks > sc_thresh));
    if (sc || (enc->mes.intra_pct >= enc->intra_pct_thresh)) {
        DSV_INFO(("scene change %d [%d > %d] || [%d >= %d]", closeness, blks, sc_thresh, enc->mes.intra_pct, enc->intra_pct_thresh));
        importance = 1; /* error is significant enough to warrant a guaranteed scene change */
        goto scene_change_detected;
    }

    DSV_ASSERT(enc->loss_map);
    nlost = 0;
    for (j = 0; j < p->nblocks_v; j++) {
        for (i = 0; i < p->nblocks_h; i++) {
            DSV_MV *mv;
            int currsmall, k, l;
            int idx = i + j * p->nblocks_h;
            int idx_full = (i << enc->curr_h_scale) + (j << enc->curr_v_scale) * p->max_blocks_h;
            int loss_state = 0;
            for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                    loss_state |= enc->loss_map[idx_full + k + l * p->max_blocks_h];
                }
            }
            mv = &d->final_mvs[idx];
            loss_state |= (!!DSV_MV_IS_INTRA(mv));
            loss_state |= (!!DSV_MV_IS_EPRM(mv));
            loss_state |= (mv->err[0] > errthresh);

            currsmall = (abs(mv->u.mv.x) <= 4 && abs(mv->u.mv.y) <= 4);
            if (!currsmall) {
                loss_state &= ~(1 << 1);
            }
            if (d->refdata && d->refdata->final_mvs) {
                DSV_MV *pmv;

                pmv = dsv_get_refmv(d->refdata->final_mvs, &d->refdata->params, p, i, j);
                if (pmv) {
                    int prevbig = (abs(pmv->u.mv.x) > 4 || abs(pmv->u.mv.y) > 4);
                    if (prevbig && currsmall) {
                        loss_state |= 1 << 1;
                    }
                }
            }

            if (loss_state & 2) {
                enc->curr_settled++;
                enc->curr_settlederr += mv->err[0];
                total_settled_err++;
                if (loss_state & 1) { /* 2x for intra */
                    enc->curr_settled++;
                }
            }

            if (loss_state & 1) {
                if (DSV_MV_IS_SKIP(mv) || mv->u.all == 0) {
                    nlost++;
                    skipn += (DSV_MV_IS_MAINTAIN(mv) ? 2 : 1);
                } else if (DSV_MV_IS_NOXMITY(mv) && DSV_MV_IS_MAINTAIN(mv)) {
                    nlost++;
                }
            }
            nlost += loss_state & 1;
            /* update state */
            for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                    enc->loss_map[idx_full + k + l * p->max_blocks_h] |= loss_state;
                }
            }
        }
    }
    enc->total_loss += ((enc->mes.tot_ivar + enc->mes.tot_var) / (2 * p->blk_w * p->blk_h));
    enc->curr_settled = (enc->curr_settled * 100) / (p->nblocks_h * p->nblocks_v);
    enc->curr_settlederr /= MAX(1, total_settled_err);
    nlost = (enc->total_loss * nlost) / (p->nblocks_h * p->nblocks_v);
    skipn = (skipn * 100) / (p->nblocks_h * p->nblocks_v);
    DSV_DEBUG(("total_loss = %d, nlost = %d", enc->total_loss, nlost));
    if ((nlost > 50 &&
        enc->curr_avgmot < 10 &&
        enc->motion_chaos <= CLAMP((enc->prev_chaos / 2) + skipn, 20, 40))) {
        DSV_INFO(("too much cumulative detail loss, inserting I frame %d%%", nlost));
        nlost = -1;
        goto scene_change_detected;
    }
    goto no_change_detected;

scene_change_detected:
    if (!enc->do_scd) {
        goto no_change_detected;
    }
    detected = importance ? FORCED_INTRA_IMPORTANT : FORCED_INTRA_NORMAL; /* say that we detected a scene change */
    p->has_ref = 0; /* set to intra (no reference) */
    DSV_INFO(("SETTING FRAME %d to INTRA", d->fnum));

no_change_detected:
    if (!detected) {
        /* only update complexity if intra frame was not inserted */
        enc->curr_complexity = complexity;
    }
    return detected;
}

static void
update_block_sizes(DSV_ENCODER *enc, DSV_ENCDATA *d, int blk_w, int blk_h)
{
    DSV_PARAMS *p = &d->params;

    p->blk_w = blk_w;
    p->blk_h = blk_h;
    p->nblocks_h = DSV_UDIV_ROUND_UP(d->padded_frame->width, p->blk_w);
    p->nblocks_v = DSV_UDIV_ROUND_UP(d->padded_frame->height, p->blk_h);
    if (p->blk_w == DSV_MAX_BLOCK_SIZE) {
        enc->curr_h_scale = 1;
    } else {
        enc->curr_h_scale = 0;
    }
    if (p->blk_h == DSV_MAX_BLOCK_SIZE) {
        enc->curr_v_scale = 1;
    } else {
        enc->curr_v_scale = 0;
    }
    /* per frame data, not accumulated throughout GOP */
    FREE_AND_NULL(enc->blockdata);
    FREE_AND_NULL(enc->sb_facs);

    enc->blockdata = dsv_alloc(p->nblocks_h * p->nblocks_v);
    enc->sb_facs = dsv_alloc((p->nblocks_h * 2) * (p->nblocks_v * 2));
}

/* returns 1 if the frame is not worth doing ME on (just code as intra) */
static int
pick_best_block_dimensions(DSV_ENCODER *enc, DSV_ENCDATA *d,
        DSV_FRAME **src_pyr, DSV_FRAME **ref_pyr)
{
    int lvls = enc->pyramid_levels;
    int best_w, best_h;
    unsigned fd3, fd2, fd1, fd0, reslim, npix;
    int width_too_small, height_too_small;
    int just_do_intra = 0;
    int agmx, agmy, gmx, gmy;

    DSV_ASSERT(lvls >= 3);
    if (enc->block_size_override_x >= 0 || enc->block_size_override_y >= 0) {
        return 0; /* user explicitly requested a certain size */
    }
    width_too_small = d->padded_frame->width < 500;
    height_too_small = d->padded_frame->height < 500;
    if (width_too_small && height_too_small) {
        return 0; /* likely to just make things worse */
    }
    gmx = enc->global_motion.u.mv.x;
    gmy = enc->global_motion.u.mv.y;
    agmx = abs(gmx);
    agmy = abs(gmy);
    npix = d->padded_frame->width * d->padded_frame->height;
    /* get MAE of src and ref frames at different resolutions to determine how noisy the video is */
    fd3 = frame_weighted_MAE(src_pyr[3], ref_pyr[3]);
    reslim = dsv_lb2(npix / 65536);
    reslim = MAX(reslim, 1);
    best_w = best_h = DSV_MIN_BLOCK_SIZE;
    fd2 = fd1 = fd0 = 0;
    /* progressively avoid doing more work than necessary */
    if (fd3 <= reslim) {
        fd2 = frame_weighted_MAE(src_pyr[2], ref_pyr[2]);
        if (fd2 <= reslim && fd3 <= fd2) {
            fd1 = frame_weighted_MAE(src_pyr[1], ref_pyr[1]);
            if ((fd2 <= (fd1 + 1) / 2)) {
                fd0 = frame_weighted_MAE(src_pyr[0], ref_pyr[0]); /* base level */
                if (((fd1 <= (fd0 + 1) / 2) && fd0 <= 1) &&
                    !(fd3 == 0 && fd2 == 0 && fd1 == 0 && fd0 == 1)) {
                    best_w = best_h = DSV_MAX_BLOCK_SIZE;
                }
            }
        }
    }
    if (enc->curr_trackability / MAX(enc->curr_active_var, 1) > 10) {
        best_w = best_h = DSV_MAX_BLOCK_SIZE;
    }
    /* determine block shape by looking at previous global motion */
    if (best_w == DSV_MAX_BLOCK_SIZE || best_h == DSV_MAX_BLOCK_SIZE) {
        if (abs(gmx - gmy) >= MIN(agmx, agmy)) { /* if the vectors are not too similar */
            if (enc->curr_complexity == 0) {
                best_w = d->params.blk_w;
                best_h = d->params.blk_h;
            } else if (enc->curr_complexity < 20) {
                if (agmx && !agmy) {
                    best_h = d->params.blk_h;
                }
                if (agmy && !agmx) {
                    best_w = d->params.blk_w;
                }
            }
        }
    }
    if (fd3 == 0 && fd2 == 0) {
        unsigned energy = frame_weighted_energy(src_pyr[0]);
        just_do_intra = (energy == 0);
        DSV_DEBUG(("%d %d ---- %d %d %d %d GM[%d, %d] -- energy = %d", best_w, best_h, fd3, fd2, fd1, fd0, gmx, gmy, energy));
    } else {
        DSV_DEBUG(("%d %d ---- %d %d %d %d GM[%d, %d]", best_w, best_h, fd3, fd2, fd1, fd0, gmx, gmy));
    }

    if (!just_do_intra) {
        update_block_sizes(enc, d, best_w, best_h);
    } else {
        DSV_INFO(("trivial frame, intra coding!"));
    }
    return just_do_intra;
}

static int
motion_est(DSV_ENCODER *enc, DSV_ENCDATA *d)
{
    DSV_HME *hme;
    DSV_ENCDATA *ref = d->refdata;
    int i, j, force_intra = 0;
    DSV_FRAME *rec_pyramid[DSV_MAX_PYRAMID_LEVELS];
    DSV_FMETA fm;

    memset(&rec_pyramid, 0, sizeof(rec_pyramid));
    hme = dsv_alloc(sizeof(*hme));
    hme->enc = enc;
    hme->params = &d->params;
    hme->prev_quant = enc->prev_quant;
    hme->avg_quant = enc->avg_P_quant;
    hme->src[0] = d->padded_frame;

    hme->ref_mvf = ref->final_mvs;
    hme->ref_params = &ref->params;
    hme->ref[0] = ref->recon_frame;
    hme->ogr[0] = ref->padded_frame;
    /* set up image pyramids for hierarchical motion estimation */
    mk_pyramid(enc, ref->recon_frame, rec_pyramid);
    for (i = 0; i < enc->pyramid_levels; i++) {
        hme->src[i + 1] = d->pyramid[i]; /* source frame */
        hme->ref[i + 1] = rec_pyramid[i]; /* reconstructed reference frame (what the decoder sees) */
        hme->ogr[i + 1] = ref->pyramid[i]; /* source reference frame */
    }
    if (pick_best_block_dimensions(enc, d, hme->src, hme->ref)) {
        force_intra = FORCED_INTRA_TRIVIAL;
    }
    memset(&enc->mes, 0, sizeof(enc->mes));
    hme->mes = &enc->mes;
    hme->global_motion = &enc->global_motion;

    memset(&fm, 0, sizeof(fm));
    fm.params = hme->params;
    fm.isP = 1;
    fm.psyfac[DSV_SUBBAND_LL] = 0;
    fm.psyfac[DSV_SUBBAND_LH] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_LH);
    fm.psyfac[DSV_SUBBAND_HL] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_HL);
    fm.psyfac[DSV_SUBBAND_HH] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_HH);
    hme->fm = &fm;
    /* precompute quants used in rate-distortion optimization */
    for (j = 0; j < 3; j++) {
        fm.cur_plane = j;
        for (i = 0; i < 5; i++) {
            unsigned lq;
            if (i >= 4) {
                lq = dsv_lfquant(&fm, hme->avg_quant);
            } else {
                lq = dsv_hfquant(&fm, hme->avg_quant, DSV_SUBBAND_HH, 3 - i);
            }
            hme->rdo_iquant[j][i] = (1 << 15) / (lq * 2);
        }
    }
    fm.cur_plane = 0; /* reset to luma */
    if (!force_intra) {
        dsv_hme(hme);
    }
    d->final_mvs = hme->mvf[0]; /* save result of HME */
    for (i = 1; i < enc->pyramid_levels + 1; i++) {
        if (hme->mvf[i]) {
            dsv_free(hme->mvf[i]);
        }
        if (rec_pyramid[i - 1]) {
            dsv_frame_ref_dec(rec_pyramid[i - 1]);
        }
    }
    FREE_AND_NULL(hme);
    return force_intra;
}

/* B.2.3.4 Motion Data */
static void
encode_motion(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_BS *bs, int *stats)
{
    uint8_t *bufs[DSV_SUB_NSUB];
    DSV_PARAMS *params = &d->params;
    int i, j;
    DSV_BS mbs[DSV_SUB_NSUB];
    DSV_ZBRLE rle, prrle;
    DSV_ZBRLE mvxrle, mvyrle;
    unsigned upperbound;
    int mesize = 0;
    int adv_mv_coding = (d->params.reserved & DSV_ADV_MV_CODING_BIT);
    unsigned vkx = 0, vavgx = 0;
    unsigned vky = 0, vavgy = 0;

    upperbound = (params->nblocks_h * params->nblocks_v * 32);

    for (i = 0; i < DSV_SUB_NSUB; i++) {
        bufs[i] = dsv_alloc(upperbound);
    }
    for (i = 0; i < (adv_mv_coding ? DSV_SUB_NSUB : (DSV_SUB_NSUB - 2)); i++) {
        if (i == DSV_SUB_MODE) {
            dsv_bs_init_rle(&rle, bufs[i]);
        } else if (adv_mv_coding && i == DSV_SUB_VF_X) {
            dsv_bs_init_rle(&mvxrle, bufs[i]);
        } else if (adv_mv_coding && i == DSV_SUB_VF_Y) {
            dsv_bs_init_rle(&mvyrle, bufs[i]);
        } else if (i == DSV_SUB_EPRM) {
            dsv_bs_init_rle(&prrle, bufs[i]);
        } else {
            dsv_bs_init(&mbs[i], bufs[i]);
        }
    }

    for (j = 0; j < params->nblocks_v; j++) {
        for (i = 0; i < params->nblocks_h; i++) {
            int idx = i + j * params->nblocks_h;
            DSV_MV *mv = &d->final_mvs[idx];

            enc->blockdata[idx] |= (!!DSV_MV_IS_EPRM(mv)) << DSV_EPRM_BIT;

            /* B.2.3.4 Motion Data - Motion Vector Prediction */
            if (!DSV_MV_IS_SKIP(mv)) {
                int cvx, cvy;
                int x, y;
                int intra = DSV_MV_IS_INTRA(mv);

                dsv_movec_pred(d->final_mvs, params, i, j, &x, &y);
                if (intra) {
                    /* remove sub-pel precision for intra blocks */
                    x = DSV_SAR_R(x, 2); /* intra vector pred uses rounding */
                    y = DSV_SAR_R(y, 2);
                    cvx = DSV_SAR(mv->u.mv.x, 2);
                    cvy = DSV_SAR(mv->u.mv.y, 2);
                    mv->u.mv.x = cvx * 4; /* rescale to make prediction possible */
                    mv->u.mv.y = cvy * 4;

                    /* B.2.3.4 Motion Data - Intra Sub-Block Mask */
                    if (mv->submask == DSV_MASK_ALL_INTRA) {
                        dsv_bs_put_bit(mbs + DSV_SUB_SBIM, 1);
                    } else {
                        dsv_bs_put_bit(mbs + DSV_SUB_SBIM, 0);
                        dsv_bs_put_bits(mbs + DSV_SUB_SBIM, 4, mv->submask);
                    }
                    if (mv->dc & DSV_SRC_DC_PRED) { /* use source DC prediction */
                        dsv_bs_put_bit(mbs + DSV_SUB_SBIM, 1);
                        dsv_bs_put_bits(mbs + DSV_SUB_SBIM, 8, mv->dc & 0xff);
                    } else {
                        dsv_bs_put_bit(mbs + DSV_SUB_SBIM, 0);
                    }
                } else {
                    cvx = mv->u.mv.x;
                    cvy = mv->u.mv.y;
                }
                if (adv_mv_coding) {
                    int vdx, vdy;

                    vdx = cvx - x;
                    vdy = cvy - y;
                    if (vdx) {
                        dsv_bs_put_rle(&mvxrle, (stats[DSV_MVX_FLAG_STAT] == DSV_ONE_MARKER) ? 1 : 0);
                        dsv_bs_put_nrice(mbs + DSV_SUB_MV_X, vdx, &vkx, &vavgx);
                    } else {
                        dsv_bs_put_rle(&mvxrle, (stats[DSV_MVX_FLAG_STAT] == DSV_ONE_MARKER) ? 0 : 1);
                    }
                    if (vdy) {
                        dsv_bs_put_rle(&mvyrle, (stats[DSV_MVY_FLAG_STAT] == DSV_ONE_MARKER) ? 1 : 0);
                        dsv_bs_put_nrice(mbs + DSV_SUB_MV_Y, vdy, &vky, &vavgy);
                    } else {
                        dsv_bs_put_rle(&mvyrle, (stats[DSV_MVY_FLAG_STAT] == DSV_ONE_MARKER) ? 0 : 1);
                    }
                } else {
                    dsv_bs_put_seg(mbs + DSV_SUB_MV_X, cvx - x);
                    dsv_bs_put_seg(mbs + DSV_SUB_MV_Y, cvy - y);
                }

                dsv_bs_put_rle(&rle, (stats[DSV_MODE_STAT] == DSV_ONE_MARKER) ? intra : !intra);
                dsv_bs_put_rle(&prrle, (stats[DSV_EPRM_STAT] == DSV_ONE_MARKER) ? DSV_MV_IS_EPRM(mv) : !DSV_MV_IS_EPRM(mv));
            } else {
                enc->blockdata[idx] |= (1 << DSV_STABLE_BIT);
            }
        }
    }

    for (i = 0; i < (adv_mv_coding ? DSV_SUB_NSUB : (DSV_SUB_NSUB - 2)); i++) {
        int bytes;
        uint8_t *data;

        dsv_bs_align(bs);
        if (i == DSV_SUB_MODE) {
            bytes = dsv_bs_end_rle(&rle, 0);
            data = bufs[i];
        } else if (adv_mv_coding && i == DSV_SUB_VF_X) {
            bytes = dsv_bs_end_rle(&mvxrle, 0);
            data = bufs[i];
        } else if (adv_mv_coding && i == DSV_SUB_VF_Y) {
            bytes = dsv_bs_end_rle(&mvyrle, 0);
            data = bufs[i];
        } else if (i == DSV_SUB_EPRM) {
            bytes = dsv_bs_end_rle(&prrle, 0);
            data = bufs[i];
        } else {
            dsv_bs_align(&mbs[i]);
            bytes = dsv_bs_ptr(&mbs[i]);
            data = mbs[i].start;
        }

        dsv_bs_put_ueg(bs, bytes);
        dsv_bs_align(bs);
        dsv_bs_concat(bs, data, bytes);
        mesize += bytes;
    }
    for (i = 0; i < DSV_SUB_NSUB; i++) {
        dsv_free(bufs[i]);
    }
    DSV_DEBUG(("encoded motion vectors (%dx%d) to %d bytes (adv ? %d)", d->params.blk_w, d->params.blk_h, mesize, adv_mv_coding));
}

/* B.2.3.1 Stability Blocks */
static void
encode_stable_blocks(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_BS *bs, DSV_MV *intramv, int *stats)
{
    uint8_t *stabbuf;
    DSV_PARAMS *params = &d->params;
    int i, j, nblk, avgdiv, bytes;
    DSV_ZBRLE stabrle;
    unsigned upperbound;
    int fps, dsf; /* downscale factor for stability */

    nblk = params->nblocks_h * params->nblocks_v;
    upperbound = (nblk * 32);

    stabbuf = dsv_alloc(upperbound);
    dsv_bs_init_rle(&stabrle, stabbuf);

    if (enc->refresh_ctr >= enc->stable_refresh) {
        enc->refresh_ctr = 0;
        memset(enc->stab_map, 0, sizeof(*enc->stab_map) * params->max_blocks_h * params->max_blocks_v);
    }
    avgdiv = MAX(enc->refresh_ctr, 1);

    fps = DSV_UDIV_ROUND(params->vidmeta->fps_num, params->vidmeta->fps_den);
    /* low framerate means we see individual frames longer so it's important
     * to increase the downscale factor to increase the threshold
     * at which motion is considered significant.
     *
     * and on the other end, high framerate means we see individual frames
     * for a shorter amount of time and so a smaller threshold makes sense.
     */
    if (fps <= 24) {
        dsf = 6;
    } else if (fps <= 30) {
        dsf = 4;
    } else if (fps <= 60) {
        dsf = 2;
    } else {
        dsf = 0;
    }
    for (j = 0; j < params->nblocks_v; j++) {
        for (i = 0; i < params->nblocks_h; i++) {
            int k, l;
            int stable = 0;
            int idx = i + j * params->nblocks_h;
            int idx_full = (i << enc->curr_h_scale) + (j << enc->curr_v_scale) * params->max_blocks_h;

            if (d->params.has_ref) {
                int did_change;
                DSV_MV *mv = &d->final_mvs[idx];
                enc->blockdata[idx] = 0;
                if (DSV_MV_IS_SKIP(mv)) {
                    mv->u.all = 0;
                }
                if (DSV_MV_IS_INTRA(mv)) {
                    stable = 0;
                    enc->blockdata[idx] |= DSV_IS_INTRA;
                } else {
                    stable = DSV_MV_IS_SKIP(mv);
                    if (!stable) {
                        int avgxy = ((abs(mv->u.mv.x) + abs(mv->u.mv.y) + 1) >> (1 + dsf));
                        for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                            for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                                enc->stab_map[idx_full + k + l * params->max_blocks_h] += avgxy;
                            }
                        }
                    } else {
                        mv->u.all = 0;
                    }
                }
                stable = !!stable;
                enc->blockdata[idx] |= stable << DSV_SKIP_BIT;
                enc->blockdata[idx] |= (!!DSV_MV_IS_SIMCMPLX(mv)) << DSV_SIMCMPLX_BIT;
                did_change = mv->err[0] | (mv->u.all != 0) | DSV_MV_IS_INTRA(mv);
                for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                    for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                        enc->diff_map[idx_full + k + l * params->max_blocks_h] |= did_change;
                    }
                }
            } else {
                DSV_MV *mv = &intramv[idx];
                if (d->fnum > 0 && enc->do_temporal_aq) {
                    for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                        for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                            if ((enc->stab_map[idx_full + k + l * params->max_blocks_h] / avgdiv) == 0) {
                                stable = 1;
                                break; /* not a big deal that we don't break out both loops */
                            }
                        }
                    }
                }
                stable |= !!DSV_MV_IS_SKIP(mv);
                enc->blockdata[idx] = stable << DSV_STABLE_BIT;
                for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                    for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                        enc->diff_map[idx_full + k + l * params->max_blocks_h] = 0;
                    }
                }
            }
            dsv_bs_put_rle(&stabrle, (stats[DSV_STABLE_STAT] == DSV_ONE_MARKER) ? (stable & 1) : !(stable & 1));
        }
    }
    dsv_bs_align(bs);
    bytes = dsv_bs_end_rle(&stabrle, 0);
    dsv_bs_put_ueg(bs, bytes);
    dsv_bs_align(bs);
    dsv_bs_concat(bs, stabbuf, bytes);
    dsv_free(stabbuf);
    DSV_DEBUG(("stab bytes %d", bytes));
}

/* B.2.3.2 Ringing Blocks & B.2.3.3 Maintain Blocks */
static void
encode_intra_meta(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_BS *bs, DSV_MV *intramv, int *stats)
{
    uint8_t *buf_r, *buf_m;
    DSV_PARAMS *params = &d->params;
    int i, nblk, bytes;
    DSV_ZBRLE rle_r, rle_m;
    unsigned upperbound;

    nblk = params->nblocks_h * params->nblocks_v;
    upperbound = (nblk * 32);

    buf_r = dsv_alloc(upperbound);
    buf_m = dsv_alloc(upperbound);
    dsv_bs_init_rle(&rle_r, buf_r);
    dsv_bs_init_rle(&rle_m, buf_m);

    for (i = 0; i < nblk; i++) {
        int ring, maintain;
        DSV_MV *mv = &intramv[i];

        ring = !!DSV_MV_IS_RINGING(mv);
        maintain = !!DSV_MV_IS_MAINTAIN(mv);

        enc->blockdata[i] |= (ring << DSV_RINGING_BIT);
        enc->blockdata[i] |= (maintain << DSV_MAINTAIN_BIT);

        dsv_bs_put_rle(&rle_r, (stats[DSV_RINGING_STAT] == DSV_ONE_MARKER) ? ring : !ring);
        dsv_bs_put_rle(&rle_m, (stats[DSV_MAINTAIN_STAT] == DSV_ONE_MARKER) ? maintain : !maintain);
    }

    dsv_bs_align(bs);
    bytes = dsv_bs_end_rle(&rle_r, 0);
    dsv_bs_put_ueg(bs, bytes);
    dsv_bs_align(bs);
    dsv_bs_concat(bs, buf_r, bytes);
    dsv_free(buf_r);
    DSV_DEBUG(("ringing bytes %d", bytes));

    dsv_bs_align(bs);
    bytes = dsv_bs_end_rle(&rle_m, 0);
    dsv_bs_put_ueg(bs, bytes);
    dsv_bs_align(bs);
    dsv_bs_concat(bs, buf_m, bytes);
    dsv_free(buf_m);
    DSV_DEBUG(("maintain bytes %d", bytes));
}

static void
encode_packet_hdr(DSV_BS *bs, int pkt_type)
{
    dsv_bs_put_bits(bs, 8, DSV_FOURCC_0);
    dsv_bs_put_bits(bs, 8, DSV_FOURCC_1);
    dsv_bs_put_bits(bs, 8, DSV_FOURCC_2);
    dsv_bs_put_bits(bs, 8, DSV_FOURCC_3);
    dsv_bs_put_bits(bs, 8, DSV_VERSION_MINOR);

    dsv_bs_put_bits(bs, 8, pkt_type);

    /* reserve space for link offsets */
    dsv_bs_put_bits(bs, 32, 0);
    dsv_bs_put_bits(bs, 32, 0);
}

/* B.2.1 Metadata Packet */
static void
encode_metadata(DSV_ENCODER *enc, DSV_BUF *buf)
{
    DSV_BS bs;
    unsigned next_link;
    DSV_META *meta = &enc->vidmeta;
    unsigned next_start = DSV_PACKET_NEXT_OFFSET;
    unsigned reserved_bits = meta->reserved;

    dsv_mk_buf(buf, 64);

    dsv_bs_init(&bs, buf->data);

    encode_packet_hdr(&bs, DSV_PT_META);

    dsv_bs_put_ueg(&bs, meta->width);
    dsv_bs_put_ueg(&bs, meta->height);

    dsv_bs_put_ueg(&bs, meta->subsamp);

    dsv_bs_put_ueg(&bs, meta->fps_num);
    dsv_bs_put_ueg(&bs, meta->fps_den);

    dsv_bs_put_ueg(&bs, meta->aspect_num);
    dsv_bs_put_ueg(&bs, meta->aspect_den);

    dsv_bs_put_ueg(&bs, DSV_S2U(meta->filter_strength));

    if (reserved_bits) {
        dsv_bs_put_bit(&bs, 1); /* signal there are more bits */
        dsv_bs_put_bits(&bs, 15, reserved_bits); /* signal that there will be color space info */
        /* bits go in order */
        if (reserved_bits & DSV_META_COLORSPACE_BIT) {
            dsv_bs_put_bits(&bs, 4, meta->colorspace & 0xf);
            dsv_bs_put_bits(&bs, 1, !!(meta->colorspace & DSV_COLORSPACE_FULLRANGE));
        }
        dsv_bs_align(&bs);
    } else {
        dsv_bs_put_bit(&bs, 0); /* signal no more bits */
        dsv_bs_align(&bs);
    }

    next_link = dsv_bs_ptr(&bs);
    buf->data[next_start + 0] = (next_link >> 24) & 0xff;
    buf->data[next_start + 1] = (next_link >> 16) & 0xff;
    buf->data[next_start + 2] = (next_link >>  8) & 0xff;
    buf->data[next_start + 3] = (next_link >>  0) & 0xff;

    buf->len = next_link; /* trim length to actual size */
}

/* used for entropy decisions */
static int
ueg_bits(unsigned v)
{
    int n_bits;
    unsigned x;

    v++;
    x = v;
    for (n_bits = -1; x; n_bits++) {
        x >>= 1;
    }
    return n_bits * 2 + 1;
}

static int
seg_bits(int v)
{
    int len;
    if (v < 0) {
        v = -v;
    }
    len = ueg_bits(v);
    if (v) {
        return len + 1;
    }
    return len;
}

static void
sim_init_rle(DSV_ZBRLE *rle)
{
    memset(rle, 0, sizeof(*rle));
}

static void
sim_put_rle(DSV_ZBRLE *rle, int b)
{
    if (b) {
        rle->bs.pos += ueg_bits(rle->nz);
        rle->nz = 0;
        return;
    }
    rle->nz++;
}

static int
sim_end_rle(DSV_ZBRLE *rle)
{
    rle->bs.pos += ueg_bits(rle->nz);
    rle->nz = 0;
    dsv_bs_align(&rle->bs);
    return dsv_bs_ptr(&rle->bs);
}

static unsigned
local_update_rice_k(unsigned avg)
{
    unsigned k = 0;
    avg >>= 3;
    while (avg >>= 1) {
        k++;
    }
    return k;
}

static unsigned
local_update_rice_state(unsigned ravg, unsigned v)
{
    return ravg - (ravg >> 3) + v;
}

static int
sim_rice_bits(unsigned v, unsigned *rk, unsigned *avg)
{
    unsigned k, q, bits = 0;

    k = (*rk);
    q = v >> k;
    bits += q + 1 + k;

    *avg = local_update_rice_state(*avg, v);
    *rk = local_update_rice_k(*avg);
    return bits;
}

static int
sim_nrice_bits(int v, unsigned *rk, unsigned *avg)
{
    return sim_rice_bits(DSV_S2U(v) - 1, rk, avg);
}

static int
gather_stats(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_MV *intramv, int *stats)
{
    DSV_PARAMS *params = &d->params;
    DSV_ZBRLE sim_x_rle[2], sim_y_rle[2]; /* try both zero and one marker and see which is better */
    int i, j, avgdiv, temp_rc;
    int use_adv_mv_coding = 0;
    int reg_mv_coding_bits[2] = { 0, 0 };
    int adv_mv_coding_bits[2] = { 0, 0 };
    unsigned vkx = 0, vavgx = 0;
    unsigned vky = 0, vavgy = 0;

    temp_rc = enc->refresh_ctr;
    if (enc->refresh_ctr >= enc->stable_refresh) {
        temp_rc = 0;
    }
    avgdiv = temp_rc;
    if (avgdiv <= 0) {
        avgdiv = 1;
    }
    sim_init_rle(&sim_x_rle[DSV_ONE_MARKER]);
    sim_init_rle(&sim_x_rle[DSV_ZERO_MARKER]);
    sim_init_rle(&sim_y_rle[DSV_ONE_MARKER]);
    sim_init_rle(&sim_y_rle[DSV_ZERO_MARKER]);
    for (j = 0; j < params->nblocks_v; j++) {
        for (i = 0; i < params->nblocks_h; i++) {
            int stable = 0;
            int idx = i + j * params->nblocks_h;
            int idx_full = (i << enc->curr_h_scale) + (j << enc->curr_v_scale) * params->max_blocks_h;
            if (d->params.has_ref) {
                DSV_MV *mv = &d->final_mvs[idx];
                if (DSV_MV_IS_INTRA(mv)) {
                    stable = 0;
                } else {
                    stable = !!DSV_MV_IS_SKIP(mv);
                }
                if (!DSV_MV_IS_SKIP(mv)) {
                    int cvx, cvy, px, py;
                    int vdx, vdy;
                    /* get stats on mode and EPRM bits */
                    stats[DSV_MODE_STAT] += (!!DSV_MV_IS_INTRA(mv)) ? 1 : -1;
                    stats[DSV_EPRM_STAT] += (!!DSV_MV_IS_EPRM(mv)) ? 1 : -1;
                    dsv_movec_pred(d->final_mvs, params, i, j, &px, &py);
                    if (DSV_MV_IS_INTRA(mv)) {
                        /* remove sub-pel precision for intra blocks */
                        px = DSV_SAR_R(px, 2); /* intra vector pred uses rounding */
                        py = DSV_SAR_R(py, 2);
                        cvx = DSV_SAR(mv->u.mv.x, 2);
                        cvy = DSV_SAR(mv->u.mv.y, 2);
                    } else {
                        cvx = mv->u.mv.x;
                        cvy = mv->u.mv.y;
                    }

                    vdx = cvx - px;
                    vdy = cvy - py;
                    if (vdx) {
                        sim_put_rle(&sim_x_rle[DSV_ONE_MARKER], 1);
                        sim_put_rle(&sim_x_rle[DSV_ZERO_MARKER], 0);
                        adv_mv_coding_bits[0] += sim_nrice_bits(vdx, &vkx, &vavgx);
                    } else {
                        sim_put_rle(&sim_x_rle[DSV_ONE_MARKER], 0);
                        sim_put_rle(&sim_x_rle[DSV_ZERO_MARKER], 1);
                    }
                    if (vdy) {
                        sim_put_rle(&sim_y_rle[DSV_ONE_MARKER], 1);
                        sim_put_rle(&sim_y_rle[DSV_ZERO_MARKER], 0);
                        adv_mv_coding_bits[1] += sim_nrice_bits(vdy, &vky, &vavgy);
                    } else {
                        sim_put_rle(&sim_y_rle[DSV_ONE_MARKER], 0);
                        sim_put_rle(&sim_y_rle[DSV_ZERO_MARKER], 1);
                    }
                    reg_mv_coding_bits[0] += seg_bits(vdx);
                    reg_mv_coding_bits[1] += seg_bits(vdy);
                }
            } else {
                DSV_MV *mv = &intramv[idx];
                if (d->fnum > 0 && enc->do_temporal_aq) {
                    int k, l;
                    for (l = 0; l < (1 << enc->curr_v_scale); l++) {
                        for (k = 0; k < (1 << enc->curr_h_scale); k++) {
                            if ((enc->stab_map[idx_full + k + l * params->max_blocks_h] / avgdiv) == 0) {
                                stable = 1;
                                break; /* not a big deal that we don't break out both loops */
                            }
                        }
                    }
                } else {
                    stable = !!DSV_MV_IS_SKIP(mv);
                }
                stats[DSV_MAINTAIN_STAT] += (!!DSV_MV_IS_MAINTAIN(mv)) ? 1 : -1;
                stats[DSV_RINGING_STAT] += (!!DSV_MV_IS_RINGING(mv)) ? 1 : -1;
            }
            stats[DSV_STABLE_STAT] += (stable & 1) ? 1 : -1;
        }
    }
    if (d->params.has_ref) {
        int mvx_bytes[2], mvy_bytes[2];
        int total_reg_bytes, total_adv_bytes;
        /* byte align and convert to bytes */
        for (i = 0; i < 2; i++) {
            reg_mv_coding_bits[i] = ((reg_mv_coding_bits[i] + (unsigned) 7) & (~(unsigned) 7));
            adv_mv_coding_bits[i] = ((adv_mv_coding_bits[i] + (unsigned) 7) & (~(unsigned) 7));
            reg_mv_coding_bits[i] /= 8;
            adv_mv_coding_bits[i] /= 8;
        }
        mvx_bytes[DSV_ONE_MARKER] = sim_end_rle(&sim_x_rle[DSV_ONE_MARKER]) + adv_mv_coding_bits[0];
        mvx_bytes[DSV_ZERO_MARKER] = sim_end_rle(&sim_x_rle[DSV_ZERO_MARKER]) + adv_mv_coding_bits[0];
        mvy_bytes[DSV_ONE_MARKER] = sim_end_rle(&sim_y_rle[DSV_ONE_MARKER]) + adv_mv_coding_bits[1];
        mvy_bytes[DSV_ZERO_MARKER] = sim_end_rle(&sim_y_rle[DSV_ZERO_MARKER]) + adv_mv_coding_bits[1];

        /* X + Y mv bytes */
        total_reg_bytes = reg_mv_coding_bits[0] + reg_mv_coding_bits[1];
        /* best score for each RLE marker type */
        total_adv_bytes = MIN(mvx_bytes[DSV_ONE_MARKER], mvx_bytes[DSV_ZERO_MARKER]) +
                          MIN(mvy_bytes[DSV_ONE_MARKER], mvy_bytes[DSV_ZERO_MARKER]);
        /* add 2 for potential signaling overhead */
        use_adv_mv_coding = (total_adv_bytes + 2) < total_reg_bytes;
        if (use_adv_mv_coding) {
            int bestx, besty;
            /* ok now we're definitely going to use adv mode,
             * now figure out which marker mode was the best
             */
            bestx = DSV_ZERO_MARKER;
            besty = DSV_ZERO_MARKER;
            if (mvx_bytes[DSV_ONE_MARKER] < mvx_bytes[DSV_ZERO_MARKER]) {
                bestx = DSV_ONE_MARKER;
            }
            if (mvy_bytes[DSV_ONE_MARKER] < mvy_bytes[DSV_ZERO_MARKER]) {
                besty = DSV_ONE_MARKER;
            }
            stats[DSV_MVX_FLAG_STAT] = (bestx == DSV_ZERO_MARKER) ? 1 : -1;
            stats[DSV_MVY_FLAG_STAT] = (besty == DSV_ZERO_MARKER) ? 1 : -1;
        }
    }
    return use_adv_mv_coding;
}

static void
encode_picture(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_BUF *output_buf)
{
    DSV_BS bs;
    unsigned upperbound;
    DSV_FMETA fm;
    DSV_COEFS coefs[3];
    int i;
    DSV_MV *intramv = NULL;
    int stats[DSV_MAX_STAT];
    int adv_mv_coding = 0;
    int adaptive_obmc = enc->do_adaptive_obmc;

    d->params.reserved = 0;

    upperbound = d->padded_frame->width * d->padded_frame->height;
    switch (enc->vidmeta.subsamp) {
        case DSV_SUBSAMP_444:
            upperbound *= 6;
            break;
        case DSV_SUBSAMP_422:
        case DSV_SUBSAMP_UYVY:
            upperbound *= 4;
            break;
        case DSV_SUBSAMP_420:
        case DSV_SUBSAMP_411:
        case DSV_SUBSAMP_410:
            upperbound *= 2;
            break;
        default:
            DSV_ASSERT(0);
            break;
    }

    dsv_mk_buf(output_buf, upperbound);

    dsv_bs_init(&bs, output_buf->data);
    dsv_bs_set_end(&bs, upperbound);
    /* B.2.3 Picture Packet */
    encode_packet_hdr(&bs, DSV_MAKE_PT(d->params.is_ref, d->params.has_ref));

    dsv_bs_align(&bs);
    dsv_bs_put_bits(&bs, 32, d->fnum);

    if (!d->params.has_ref) {
        intramv = dsv_intra_analysis(d->padded_frame, &d->params, enc->sb_facs);
    }

    memset(stats, DSV_ONE_MARKER, sizeof(stats));
    if (enc->effort >= 7) {
        adv_mv_coding = gather_stats(enc, d, intramv, stats);
        for (i = 0; i < DSV_MAX_STAT; i++) {
            stats[i] = stats[i] > 0 ? DSV_ZERO_MARKER : DSV_ONE_MARKER;
        }
    } else {
        /* any stat not listed here defaults to a one marker */
        stats[DSV_MAINTAIN_STAT] = DSV_ZERO_MARKER;
        stats[DSV_RINGING_STAT] = DSV_ZERO_MARKER;
    }

    dsv_bs_align(&bs);
    /* encode the block sizes */
    dsv_bs_put_ueg(&bs, dsv_lb2(d->params.blk_w) - 4);
    dsv_bs_put_ueg(&bs, dsv_lb2(d->params.blk_h) - 4);
    dsv_bs_align(&bs);

    dsv_bs_put_bit(&bs, stats[DSV_STABLE_STAT]);
    if (d->params.has_ref) {
        dsv_bs_put_bit(&bs, stats[DSV_MODE_STAT]);
        dsv_bs_put_bit(&bs, stats[DSV_EPRM_STAT]);
        dsv_bs_put_bit(&bs, (enc->do_inter_filter != 0));
    } else {
        dsv_bs_put_bit(&bs, stats[DSV_MAINTAIN_STAT]);
        dsv_bs_put_bit(&bs, stats[DSV_RINGING_STAT]);
        dsv_bs_put_bit(&bs, enc->do_intra_filter);
    }
    dsv_bs_put_bits(&bs, DSV_MAX_QP_BITS, d->quant);

    if (adv_mv_coding) {
        d->params.reserved |= DSV_ADV_MV_CODING_BIT;
    }
    if (adaptive_obmc) {
        d->params.reserved |= DSV_ADAPTIVE_OBMC_BIT;
    }
    if (d->params.has_ref && d->params.reserved) {
        dsv_bs_put_bit(&bs, 1); /* signal more bits */
        dsv_bs_put_bits(&bs, 15, d->params.reserved);
        /* bits go in order */
        if (d->params.reserved & DSV_ADV_MV_CODING_BIT) {
            dsv_bs_put_bit(&bs, stats[DSV_MVX_FLAG_STAT]);
            dsv_bs_put_bit(&bs, stats[DSV_MVY_FLAG_STAT]);
        }
    } else {
        dsv_bs_put_bit(&bs, 0); /* signal no more bits */
    }
    dsv_bs_align(&bs);

    /* encode AQ metadata */
    encode_stable_blocks(enc, d, &bs, intramv, stats);
    if (d->params.has_ref) {
        dsv_sub_pred(d->final_mvs, &d->params, d->quant, d->prediction, d->residual, d->refdata->recon_frame);
        dsv_bs_align(&bs);
        /* encode motion vecs and intra blocks */
        encode_motion(enc, d, &bs, stats);
    } else {
        encode_intra_meta(enc, d, &bs, intramv, stats);
        dsv_free(intramv);
        intramv = NULL;
    }

    /* B.2.3.5 Image Data */
    dsv_bs_align(&bs);
    fm.params = &d->params;
    fm.blockdata = enc->blockdata;
    fm.sb_facs = enc->sb_facs;
    fm.isP = d->params.has_ref;
    fm.psyfac[DSV_SUBBAND_LL] = 0;
    fm.psyfac[DSV_SUBBAND_LH] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_LH);
    fm.psyfac[DSV_SUBBAND_HL] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_HL);
    fm.psyfac[DSV_SUBBAND_HH] = dsv_spatial_psy_factor(fm.params, DSV_SUBBAND_HH);

    fm.fnum = d->fnum;
    if (fm.isP) {
        fm.mvs = d->final_mvs;
    } else {
        fm.mvs = NULL;
    }
    fm.transform_buf = enc->transform_buf;
    dsv_mk_coefs(coefs, d->padded_frame->format, d->padded_frame->width, d->padded_frame->height);

    /* encode the residual image */
    for (i = 0; i < 3; i++) {
        fm.cur_plane = i;
        dsv_fwd_sbt(&d->residual->planes[i], &coefs[i], d->quant, &fm);
        dsv_encode_plane(&bs, &coefs[i], d->quant, &fm);
        dsv_inv_sbt(&d->residual->planes[i], &coefs[i], d->quant, &fm);
    }
    if (!fm.isP) {
        dsv_intra_filter(d->quant, &d->params, &fm, &d->residual->planes[0], enc->do_intra_filter);
    }
    FREE_AND_NULL(coefs[0].data); /* only the first pointer is actual allocated data */

    dsv_bs_align(&bs);

    output_buf->len = dsv_bs_ptr(&bs);
    if (d->params.has_ref) {
        /* add cached prediction frame onto residual to reconstruct frame */
        dsv_add_res(d->final_mvs, &fm, d->quant,
                d->residual,
                d->prediction,
                (enc->do_inter_filter != 0));
    }
}

static int
size4dim(int dim)
{
    if (dim > 1280) {
        return DSV_MAX_BLOCK_SIZE;
    }
    return DSV_MIN_BLOCK_SIZE;
}

static int
encode_one_frame(DSV_ENCODER *enc, DSV_ENCDATA *d, DSV_BUF *output_buf)
{
    DSV_PARAMS *p;
    int i, w, h;
    int gop_start = 0;
    int forced_intra = 0;
    DSV_FNUM prev_I;
    unsigned xf_buf_sz;
    int fps;

    p = &d->params;
    p->vidmeta = &enc->vidmeta;
    p->effort = enc->effort;
    p->do_psy = enc->do_psy;
    prev_I = enc->prev_gop;
    p->temporal_mc = DSV_TEMPORAL_MC(d->fnum);
    p->lossless = (enc->quality == DSV_RC_QUAL_MAX);
    w = d->padded_frame->width;
    h = d->padded_frame->height;

    p->blk_w = size4dim(w);
    p->blk_h = size4dim(h);
    if (abs(w - h) < MIN(w, h)) {
        /* mostly square frame, give it square blocks */
        int mins = MIN(p->blk_w, p->blk_h);
        p->blk_w = p->blk_h = mins;
    }
    p->blk_w = CLAMP(p->blk_w, DSV_MIN_BLOCK_SIZE, DSV_MAX_BLOCK_SIZE);
    p->blk_h = CLAMP(p->blk_h, DSV_MIN_BLOCK_SIZE, DSV_MAX_BLOCK_SIZE);

    if (enc->block_size_override_x >= 0) {
        p->blk_w = 16 << enc->block_size_override_x;
        p->blk_w = CLAMP(p->blk_w, DSV_MIN_BLOCK_SIZE, DSV_MAX_BLOCK_SIZE);
    }
    if (enc->block_size_override_y >= 0) {
        p->blk_h = 16 << enc->block_size_override_y;
        p->blk_h = CLAMP(p->blk_h, DSV_MIN_BLOCK_SIZE, DSV_MAX_BLOCK_SIZE);
    }

    update_block_sizes(enc, d, p->blk_w, p->blk_h);

    p->max_blocks_h = DSV_ROUND_POW2(DSV_UDIV_ROUND_UP(w, DSV_MIN_BLOCK_SIZE), 1);
    p->max_blocks_v = DSV_ROUND_POW2(DSV_UDIV_ROUND_UP(h, DSV_MIN_BLOCK_SIZE), 1);

    /* (re)allocate if image is larger than what we currently have allocated */
    xf_buf_sz = (DSV_ROUND_POW2(w, 2) + 2) * (DSV_ROUND_POW2(h, 2) + 2) + MAX(DSV_ROUND_POW2(w, 2), DSV_ROUND_POW2(h, 2));
    if (enc->transform_buf_sz < xf_buf_sz) {
        enc->transform_buf_sz = xf_buf_sz;
        FREE_AND_NULL(enc->transform_buf);
        enc->transform_buf = dsv_alloc(enc->transform_buf_sz * sizeof(DSV_SBC));
        if (enc->transform_buf == NULL) {
            DSV_ERROR(("out of memory"));
        }
    }
    fps = (p->vidmeta->fps_num + p->vidmeta->fps_den / 2) / MAX(p->vidmeta->fps_den, 1);

    DSV_DEBUG(("gop length %d", enc->gop));

    if (enc->pyramid_levels == 0) {
        int maxdim, lvls;

        maxdim = MIN(w, h);
        lvls = dsv_lb2(maxdim);
        maxdim = MAX(p->nblocks_h, p->nblocks_v);
        /* important for HBM, otherwise we'll be doing extra work for no reason */
        while ((1 << lvls) > maxdim) {
            lvls--;
        }

        enc->pyramid_levels = CLAMP(lvls, 3, DSV_MAX_PYRAMID_LEVELS);
    }

    mk_pyramid(enc, d->padded_frame, d->pyramid);

    if (enc->force_metadata || ((enc->prev_gop + enc->gop) <= d->fnum)) {
        gop_start = 1;
        enc->prev_gop = d->fnum;
        enc->force_metadata = 0;
    }

    if (enc->gop == DSV_GOP_INTRA) {
        d->params.is_ref = 0;
        d->params.has_ref = 0;
    } else {
        d->params.is_ref = 1;
        if (gop_start) {
            d->params.has_ref = 0;
        } else {
            d->params.has_ref = 1;
            d->refdata = enc->ref;
            encdat_ref(d->refdata);
        }
        if (enc->ref) {
            encdat_unref(enc, enc->ref);
            enc->ref = NULL;
        }
        enc->ref = d;
        encdat_ref(d);
    }
    enc->mes.avg_err = 0;

    if (d->params.has_ref) {
        forced_intra = motion_est(enc, d);
        if (forced_intra == 0) {
            forced_intra = scene_change_detection(enc, d);
        } else {
            d->params.has_ref = 0;
        }
    }

    DSV_DEBUG(("block size %dx%d", p->blk_w, p->blk_h));

    if (enc->variable_i_interval) {
        if (forced_intra == FORCED_INTRA_NORMAL) {
            if (enc->no_i_frame_near_end && enc->total_fnum && (d->fnum + (fps / 2)) >= enc->total_fnum) {
                /* too close to the end of clip, don't intra */
                DSV_INFO(("RESETTING INTRA TO INTER: %d", d->fnum));

                d->params.has_ref = 1;
                forced_intra = 0;
            }
        }
    }
    /* was set to intra, reset prev_gop */
    if (!d->params.has_ref) {
        enc->prev_gop = d->fnum;
    }
    /* these are accumulated throughout GOP */
    if (enc->stab_map == NULL) {
        enc->stab_map = dsv_alloc(sizeof(*enc->stab_map) * p->max_blocks_h * p->max_blocks_v);
        enc->diff_map = dsv_alloc(sizeof(*enc->diff_map) * p->max_blocks_h * p->max_blocks_v);
        enc->loss_map = dsv_alloc(sizeof(*enc->loss_map) * p->max_blocks_h * p->max_blocks_v);
    }

    if (!d->params.has_ref) {
        /* reset loss/diff maps on new intra frame */
        memset(enc->loss_map, 0, sizeof(*enc->loss_map) * p->max_blocks_h * p->max_blocks_v);
        memset(enc->diff_map, 0, sizeof(*enc->diff_map) * p->max_blocks_h * p->max_blocks_v);
        enc->total_loss = 0;
    }
    quality2quant(enc, d, prev_I, forced_intra);

    dsv_frame_copy(d->residual, d->padded_frame);

    encode_picture(enc, d, output_buf);
    if (enc->frame_callback || (d->params.is_ref && enc->gop != DSV_GOP_INTRA)) {
        d->recon_frame = dsv_extend_frame(dsv_frame_ref_inc(d->residual));
    }
    if (enc->frame_callback) {
        enc->frame_callback(&enc->vidmeta, d->padded_frame, d->recon_frame);
    }

    if (d->refdata) {
        encdat_unref(enc, d->refdata);
        d->refdata = NULL;
    }

    if (!d->params.is_ref) {
        for (i = 0; i < enc->pyramid_levels; i++) {
            if (d->pyramid[i]) {
                dsv_frame_ref_dec(d->pyramid[i]);
                d->pyramid[i] = NULL;
            }
        }
    }
    return gop_start;
}

extern void
dsv_enc_init(DSV_ENCODER *enc)
{
    memset(enc, 0, sizeof(*enc));
    enc->prev_gop = ~(DSV_FNUM) 0;

    /* default config */
    enc->quality = DSV_QUALITY_PERCENT(80);
    enc->gop = 48;
    enc->effort = DSV_MAX_EFFORT;
    enc->pyramid_levels = 0;
    enc->rc_mode = DSV_RATE_CONTROL_CRF;
    enc->bitrate = INT_MAX;
    enc->rc_pergop = 0;
    enc->min_q_step = 2;
    enc->max_q_step = 1;
    enc->min_quality = enc->quality - DSV_USER_QUAL_TO_RC_QUAL(5);
    enc->max_quality = DSV_RC_QUAL_MAX;
    enc->min_I_frame_quality = enc->quality - DSV_USER_QUAL_TO_RC_QUAL(2);
    enc->rf_total = 0;
    enc->rf_avg = 0;
    enc->rf_reset_count = 256;
    enc->prev_chaos = -1;
    enc->prev_static = -1;
    enc->prev_complexity = -1;
    enc->curr_complexity = -1;
    enc->curr_trackability = 0;
    enc->curr_active_var = 0;
    enc->prev_quant = 0;
    enc->transform_buf_sz = 0;

    enc->intra_pct_thresh = 33;
    enc->stable_refresh = 24;
    enc->scene_change_pct = 85;
    enc->do_scd = 1;
    enc->variable_i_interval = 1;
    enc->skip_block_thresh = 0;
    enc->block_size_override_x = -1;
    enc->block_size_override_y = -1;
    enc->do_temporal_aq = 1;
    enc->do_psy = DSV_PSY_ALL;
    enc->do_dark_boost = 1;
    enc->no_i_frame_near_end = 0;
    enc->do_intra_filter = 1;
    enc->do_inter_filter = 1;
    enc->do_chroma_me = 1;
    enc->do_adaptive_obmc = 1;
    enc->total_fnum = 0;
}

extern void
dsv_enc_start(DSV_ENCODER *enc)
{
    enc->quality = CLAMP(enc->quality, 0, DSV_RC_QUAL_MAX);
    switch (enc->rc_mode) {
        case DSV_RATE_CONTROL_CRF:
            enc->rc_qual = CLAMP(enc->quality + RC_QUAL_PCT(5), enc->min_I_frame_quality, enc->max_quality);
            enc->rf_avg = enc->rc_qual;
            enc->avg_P_frame_q = enc->quality;
            enc->rf_reset_count = 256;
            break;
        case DSV_RATE_CONTROL_ABR:
            enc->rc_qual = enc->quality;
            enc->avg_P_frame_q = enc->quality * 4 / 5;
            enc->rf_reset_count = 256;
            break;
        case DSV_RATE_CONTROL_CQP:
            enc->rf_reset_count = 256;
            break;
    }
    if (enc->pyramid_levels != 0) {
        /* 3 is minimum required */
        enc->pyramid_levels = CLAMP(enc->pyramid_levels, 3, DSV_MAX_PYRAMID_LEVELS);
    }
    enc->stats.iminqq[0] = INT_MAX;
    enc->stats.iminqq[1] = INT_MAX;
    enc->stats.pminqq[0] = INT_MAX;
    enc->stats.pminqq[1] = INT_MAX;
    enc->stats.imins = INT_MAX;
    enc->stats.pmins = INT_MAX;

    enc->force_metadata = 1;
}

extern void
dsv_enc_free(DSV_ENCODER *enc)
{
    if (enc->ref) {
        encdat_unref(enc, enc->ref);
        enc->ref = NULL;
    }
    FREE_AND_NULL(enc->blockdata);
    FREE_AND_NULL(enc->sb_facs);
    FREE_AND_NULL(enc->stab_map);
    FREE_AND_NULL(enc->diff_map);
    FREE_AND_NULL(enc->loss_map);
    FREE_AND_NULL(enc->transform_buf);
}

extern void
dsv_enc_set_metadata(DSV_ENCODER *enc, DSV_META *md)
{
    memcpy(&enc->vidmeta, md, sizeof(DSV_META));
}

extern void
dsv_enc_force_metadata(DSV_ENCODER *enc)
{
    enc->force_metadata = 1;
}

/* B.2.2 End of Stream Packet */
extern void
dsv_enc_end_of_stream(DSV_ENCODER *enc, DSV_BUF *bufs)
{
    DSV_BS bs;

    dsv_mk_buf(&bufs[0], DSV_PACKET_HDR_SIZE);
    dsv_bs_init(&bs, bufs[0].data);

    encode_packet_hdr(&bs, DSV_PT_EOS);

    set_link_offsets(enc, &bufs[0], 1);
    DSV_INFO(("creating end of stream packet"));
}

extern int
dsv_enc(DSV_ENCODER *enc, DSV_FRAME *frame, DSV_BUF *bufs)
{
    DSV_ENCDATA *d;
    int fw, fh;
    int nbuf = 0;
    DSV_BUF outbuf;

    if (frame == NULL) {
        DSV_ERROR(("null frame passed to encoder!"));
        return 0;
    }
    if (bufs == NULL) {
        DSV_ERROR(("null buffer list passed to encoder!"));
        return 0;
    }
    d = dsv_alloc(sizeof(DSV_ENCDATA));

    d->refcount = 1;

    if ((enc->vidmeta.width != frame->width) || (enc->vidmeta.height != frame->height)) {
        DSV_ERROR(("metadata dimensions and input frame dimensions do not match. metadata=[%d x %d] inputframe=[%d x %d]", enc->vidmeta.width, enc->vidmeta.height, frame->width, frame->height));
        return 0;
    }
    if (enc->vidmeta.subsamp != frame->format) {
        DSV_ERROR(("metadata frame format and input frame format do not match. metadata=%d inputframe=%d", enc->vidmeta.subsamp, frame->format));
        return 0;
    }

    fw = frame->width;
    fh = frame->height;
    d->padded_frame = dsv_clone_frame(frame, 1);

    d->residual = dsv_mk_frame(frame->format, fw, fh, 1);
    d->prediction = dsv_mk_frame(frame->format, fw, fh, 1);
    dsv_extend_frame(d->padded_frame);

    dsv_frame_ref_dec(frame);

    d->fnum = enc->next_fnum++;

    if (encode_one_frame(enc, d, &outbuf)) {
        DSV_BUF metabuf;
        encode_metadata(enc, &metabuf);
        /* send metadata first, then compressed frame */
        bufs[nbuf++] = metabuf;
        set_link_offsets(enc, &bufs[nbuf - 1], 0);
    }
    bufs[nbuf++] = outbuf;
    set_link_offsets(enc, &bufs[nbuf - 1], 0);

    if (d->params.has_ref) {
        int i, j;
        DSV_PARAMS *p = &d->params;
        /* P frame */
        enc->stats.pnum++;
        enc->stats.pfnum += enc->do_inter_filter != 0;
        enc->stats.psize += outbuf.len;
        enc->stats.pqualquan[0] += enc->rc_qual;
        enc->stats.pqualquan[1] += d->quant;
        enc->stats.pmaxqq[0] = MAX(enc->rc_qual, enc->stats.pmaxqq[0]);
        enc->stats.pmaxqq[1] = MAX((unsigned) d->quant, enc->stats.pmaxqq[1]);
        enc->stats.pmaxs = MAX(outbuf.len, enc->stats.pmaxs);
        enc->stats.pminqq[0] = MIN(enc->rc_qual, enc->stats.pminqq[0]);
        enc->stats.pminqq[1] = MIN((unsigned) d->quant, enc->stats.pminqq[1]);
        enc->stats.pmins = MIN(outbuf.len, enc->stats.pmins);
        enc->stats.lbnum += (p->blk_w == DSV_MAX_BLOCK_SIZE) || (p->blk_h == DSV_MAX_BLOCK_SIZE);
        enc->stats.sbnum += (p->blk_w == DSV_MIN_BLOCK_SIZE) || (p->blk_h == DSV_MIN_BLOCK_SIZE);
        for (j = 0; j < p->nblocks_v; j++) {
            for (i = 0; i < p->nblocks_h; i++) {
                DSV_MV *mv;
                mv = &d->final_mvs[i + j * p->nblocks_h];
                if (DSV_MV_IS_EPRM(mv)) {
                    enc->stats.eprm++;
                }
                if (DSV_MV_IS_SKIP(mv)) {
                    enc->stats.skip++;
                } else {
                    if (DSV_MV_IS_INTRA(mv)) {
                        enc->stats.mbI++;
                        if (mv->dc & DSV_SRC_DC_PRED) {
                            enc->stats.mbdc++;
                        }
                        if (mv->submask != DSV_MASK_ALL_INTRA) {
                            enc->stats.mbsub++;
                            if (mv->submask & DSV_MASK_INTRA00) {
                                enc->stats.mbsubs[0]++;
                            }
                            if (mv->submask & DSV_MASK_INTRA01) {
                                enc->stats.mbsubs[1]++;
                            }
                            if (mv->submask & DSV_MASK_INTRA10) {
                                enc->stats.mbsubs[2]++;
                            }
                            if (mv->submask & DSV_MASK_INTRA11) {
                                enc->stats.mbsubs[3]++;
                            }
                        }
                    } else {
                        enc->stats.mbP++;
                        if (mv->u.mv.x & 1) {
                            enc->stats.qpx++;
                        } else {
                            if (mv->u.mv.x & 3) {
                                enc->stats.hpx++;
                            } else {
                                enc->stats.fpx++;
                            }
                        }
                        if (mv->u.mv.y & 1) {
                            enc->stats.qpy++;
                        } else {
                            if (mv->u.mv.y & 3) {
                                enc->stats.hpy++;
                            } else {
                                enc->stats.fpy++;
                            }
                        }
                    }
                }
            }
        }
        enc->stats.mb += p->nblocks_h * p->nblocks_v;
    } else {
        /* I frame */
        enc->stats.inum++;
        enc->stats.ifnum += !!enc->do_intra_filter;
        enc->stats.isize += outbuf.len;
        enc->stats.iqualquan[0] += enc->rc_qual;
        enc->stats.iqualquan[1] += d->quant;
        enc->stats.imaxqq[0] = MAX(enc->rc_qual, enc->stats.imaxqq[0]);
        enc->stats.imaxqq[1] = MAX((unsigned) d->quant, enc->stats.imaxqq[1]);
        enc->stats.imaxs = MAX(outbuf.len, enc->stats.imaxs);
        enc->stats.iminqq[0] = MIN(enc->rc_qual, enc->stats.iminqq[0]);
        enc->stats.iminqq[1] = MIN((unsigned) d->quant, enc->stats.iminqq[1]);
        enc->stats.imins = MIN(outbuf.len, enc->stats.imins);
    }
    if (d->params.has_ref) {
        enc->refresh_ctr++; /* for averaging stable blocks */
    }
    /* rate control statistics */
    if (enc->rc_mode != DSV_RATE_CONTROL_CQP) {
        if (enc->rc_mode == DSV_RATE_CONTROL_CRF) {
            enc->rf_total += enc->rc_qual;
        } else {
            enc->rf_total += outbuf.len;
        }
        enc->rf_reset++;
        if (d->params.has_ref) {
            enc->total_P_frame_q += enc->rc_qual;
            enc->avg_P_frame_q = enc->total_P_frame_q / enc->rf_reset;
        }
        enc->rf_avg = enc->rf_total / enc->rf_reset;
        if (enc->rf_reset >= enc->rf_reset_count) {
            enc->rf_total = enc->rf_avg;
            enc->total_P_frame_q = enc->total_P_frame_q / enc->rf_reset;
            enc->rf_reset = 1;
        }
    }

    encdat_unref(enc, d);

    return nbuf;
}
