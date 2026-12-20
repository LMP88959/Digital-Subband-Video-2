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

char *dsv_lvlname[DSV_LEVEL_DEBUG + 1] = {
    "NONE",
    "ERROR",
    "WARNING",
    "INFO",
    "DEBUG"
};

static int lvl = DSV_LEVEL_ERROR;

extern void
dsv_set_log_level(int level)
{
    lvl = level;
}

extern int
dsv_get_log_level(void)
{
    return lvl;
}

#if DSV_MEMORY_STATS
static unsigned allocated = 0;
static unsigned freed = 0;
static int active_bytes = 0;
static int peak_alloc = 0;

#define DSV_ALIGNMENT 64

static void *
dsv_aligned_calloc(int32_t size)
{
    uint8_t *a = NULL;
    uint8_t *b = calloc(size + (DSV_ALIGNMENT - 1) + sizeof(void**), 1);
    if (!b) {
        DSV_ERROR(("failed to allocate memory"));
        return NULL;
    }
    a = b + (DSV_ALIGNMENT - 1) + sizeof(void**);
    a -= (intptr_t) a & (DSV_ALIGNMENT - 1);
    memcpy((void*) ((char *) a - sizeof(void*)), &b, sizeof(void*));
    return a;
}

static void
dsv_aligned_free(void *p)
{
    void *ptr;
    memcpy(&ptr, (void*) ((char*) p - sizeof(void*)), sizeof(void*));
    free(ptr);
}

extern void *
dsv_alloc(int32_t size)
{
    void *p;

    p = dsv_aligned_calloc(size + DSV_ALIGNMENT);
    if (!p) {
        return NULL;
    }
    *((int32_t *) p) = size;
    allocated++;
    active_bytes += size;
    if (peak_alloc < active_bytes) {
        peak_alloc = active_bytes;
    }
    return (uint8_t *) p + DSV_ALIGNMENT;
}

extern void
dsv_free(void *ptr)
{
    uint8_t *p;
    int32_t nbytes;

    if (ptr == NULL) {
        DSV_ERROR(("attempting to free null pointer!"));
        return;
    }
    freed++;
    p = ((uint8_t *) ptr) - DSV_ALIGNMENT;
    memcpy(&nbytes, p, sizeof(int32_t));
    active_bytes -= nbytes;

    if (peak_alloc < active_bytes) {
        peak_alloc = active_bytes;
    }
    dsv_aligned_free(p);
}

extern void
dsv_memory_report(void)
{
    DSV_DEBUG(("n alloc: %u", allocated));
    DSV_DEBUG(("n freed: %u", freed));
    DSV_DEBUG(("bytes not freed: %d", active_bytes));
    DSV_DEBUG(("peak alloc: %d", peak_alloc));
}
#else
extern void *
dsv_alloc(int32_t size)
{
    return calloc(1, size);
}

extern void
dsv_free(void *ptr)
{
    free(ptr);
}

extern void
dsv_memory_report(void)
{
    DSV_DEBUG(("memory stats are disabled"));
}
#endif

extern int
dsv_yuv_write(FILE *out, int fno, DSV_PLANE *p)
{
    size_t lens[3];
    size_t offset, framesz;
    int c, y;

    if (out == NULL) {
        return -1;
    }
    if (fno < 0) {
        return -1;
    }
    lens[0] = p[0].w * p[0].h;
    lens[1] = p[1].w * p[1].h;
    lens[2] = p[2].w * p[2].h;
    framesz = lens[0] + lens[1] + lens[2];
    offset = fno * framesz;

    if (fseek(out, offset, SEEK_SET)) {
        return -1;
    }
    for (c = 0; c < 3; c++) {
        for (y = 0; y < p[c].h; y++) {
            uint8_t *line = DSV_GET_LINE(&p[c], y);
            if (fwrite(line, p[c].w, 1, out) != 1) {
                return -1;
            }
        }
    }
    return 0;
}

extern int
dsv_yuv_write_seq(FILE *out, DSV_PLANE *p)
{
    int c, y;

    if (out == NULL) {
        return -1;
    }
    for (c = 0; c < 3; c++) {
        for (y = 0; y < p[c].h; y++) {
            uint8_t *line = DSV_GET_LINE(&p[c], y);
            if (fwrite(line, p[c].w, 1, out) != 1) {
                return -1;
            }
        }
    }
    return 0;
}

extern int
dsv_yuv_read(FILE *in, int fno, uint8_t *o, int width, int height, int subsamp)
{
    size_t npix, offset, chrsz = 0;
    size_t nread;

    if (in == NULL) {
        return -1;
    }
    if (fno < 0) {
        return -1;
    }

    npix = width * height;

    /* special case, UYVY 4:2:2 */
    if (subsamp == DSV_SUBSAMP_UYVY) {
        uint8_t *y = o;
        uint8_t *u = o + width * height;
        uint8_t *v = u + (width / 2) * height;
        uint8_t *tline;
        int i, j;
        unsigned linebytes = width * 2;

        tline = dsv_alloc(linebytes);
        offset = fno * npix * 2;
        if (fseek(in, offset, SEEK_SET)) {
            return -1;
        }
        for (j = 0; j < height; j++) {
            uint8_t *tlp = tline;
            if (fread(tline, 1, linebytes, in) != linebytes) {
                return -1;
            }
            for (i = 0; i < (width / 2); i++) {
                *u++ = *tlp++;
                *y++ = *tlp++;
                *v++ = *tlp++;
                *y++ = *tlp++;
            }
        }
        dsv_free(tline);

        return 0;
    }

    switch (subsamp) {
        case DSV_SUBSAMP_444:
            offset = fno * npix * 3;
            chrsz = npix;
            break;
        case DSV_SUBSAMP_422:
            offset = fno * npix * 2;
            chrsz = (width / 2) * height;
            break;
        case DSV_SUBSAMP_420:
        case DSV_SUBSAMP_411:
            offset = fno * npix * 3 / 2;
            chrsz = npix / 4;
            break;
        case DSV_SUBSAMP_410:
            offset = fno * npix * 9 / 8;
            chrsz = npix / 16;
            break;
        default:
            DSV_ERROR(("unsupported format"));
            DSV_ASSERT(0);
            break;
    }

    if (fseek(in, offset, SEEK_SET)) {
        long int pos = ftell(in);
        if (pos < 0) {
            return -1;
        }
        if ((pos % (npix + chrsz + chrsz)) == 0) {
            return -2;
        }
        return -1;
    }

    nread = fread(o, 1, npix + chrsz + chrsz, in);
    if (nread != (npix + chrsz + chrsz)) {
        long int pos;
        if (nread == 0) {
            return -2;
        }
        pos = ftell(in);
        if (pos < 0) {
            return -1;
        }
        if ((pos % (npix + chrsz + chrsz)) == 0) {
            return -2;
        }
        return -1;
    }
    return 0;
}

extern int
dsv_yuv_read_seq(FILE *in, uint8_t *o, int width, int height, int subsamp)
{
    size_t npix, chrsz = 0;
    size_t nread;

    if (in == NULL) {
        return -1;
    }
    npix = width * height;
    switch (subsamp) {
        case DSV_SUBSAMP_444:
            chrsz = npix;
            break;
        case DSV_SUBSAMP_422:
            chrsz = (width / 2) * height;
            break;
        case DSV_SUBSAMP_420:
        case DSV_SUBSAMP_411:
            chrsz = npix / 4;
            break;
        case DSV_SUBSAMP_410:
            chrsz = npix / 16;
            break;
        default:
            DSV_ERROR(("unsupported format"));
            DSV_ASSERT(0);
            break;
    }
    nread = fread(o, 1, npix + chrsz + chrsz, in);
    if (nread != (npix + chrsz + chrsz)) {
        long int pos;
        if (nread == 0) {
            return -2;
        }
        pos = ftell(in);
        if (pos < 0) {
            return -1;
        }
        if ((pos % (npix + chrsz + chrsz)) == 0) {
            return -2;
        }
        return -1;
    }
    return 0;
}

extern void
dsv_buf_free(DSV_BUF *buf)
{
    if (buf->data) {
        dsv_free(buf->data);
        buf->data = NULL;
    }
}

extern void
dsv_mk_buf(DSV_BUF *buf, int size)
{
    memset(buf, 0, sizeof(*buf));
    buf->data = dsv_alloc(size);
    buf->len = size;
}

extern void
dsv_get_refmv_coords(DSV_PARAMS *refp, DSV_PARAMS *curp, int x, int y, int *refx, int *refy)
{
    /* this is safe since there are only two valid block sizes in DSV2 */
    if (refp->blk_w != curp->blk_w) {
        if (refp->blk_w < curp->blk_w) {
            x *= 2;
        } else {
            x /= 2;
        }
    }
    if (refp->blk_h != curp->blk_h) {
        if (refp->blk_h < curp->blk_h) {
            y *= 2;
        } else {
            y /= 2;
        }
    }
    *refx = x;
    *refy = y;
}

extern DSV_MV *
dsv_get_refmv(DSV_MV *ref_mvf, DSV_PARAMS *refp, DSV_PARAMS *curp, int x, int y)
{
    int refx, refy;
    if (ref_mvf == NULL) {
        return NULL;
    }
    dsv_get_refmv_coords(refp, curp, x, y, &refx, &refy);

    if ((unsigned) x >= (unsigned) refp->nblocks_h ||
        (unsigned) y >= (unsigned) refp->nblocks_v) {
        return NULL;
    }
    return &ref_mvf[refx + refy * refp->nblocks_h];
}

static int
pred(int left, int top, int topleft)
{
    int dif = left + top - topleft;
    if (abs(dif - left) < abs(dif - top)) {
        return left;
    }
    return top;
}

static int
seg_bits(int v)
{
    int n_bits, len = 0;
    unsigned x;

    if (v < 0) {
        v = -v;
    }
    v++;
    x = v;
    for (n_bits = -1; x; n_bits++) {
        x >>= 1;
    }
    len = n_bits * 2 + 1;

    if (v) {
        return len + 1;
    }
    return len;
}

/* approximate R/D cost of a motion vector */
extern int
dsv_mv_cost(DSV_MV *vecs, DSV_PARAMS *p, int i, int j, int mx, int my, int q)
{
    int px, py, bits;
    int b2sr;

    dsv_movec_pred(vecs, p, i, j, &px, &py);
    px = mx - px;
    py = my - py;
    bits = seg_bits(px) + seg_bits(py);
    if (!px || !py) {
        bits >>= 1;
    }
    b2sr = (q * q) / (p->max_blocks_h * p->max_blocks_v);
    bits += bits * b2sr >> 8;
    return bits;
}

/* B.2.3.4 Motion Data - Motion Vector Prediction */
extern void
dsv_movec_pred(DSV_MV *vecs, DSV_PARAMS *p, int x, int y, int *px, int *py)
{
    DSV_MV *mv;
    int vx[3] = { 0, 0, 0 };
    int vy[3] = { 0, 0, 0 };

    if (x > 0) { /* left */
        mv = (vecs + y * p->nblocks_h + (x - 1));
        vx[0] = mv->u.mv.x;
        vy[0] = mv->u.mv.y;
    }
    if (y > 0) { /* top */
        mv = (vecs + (y - 1) * p->nblocks_h + x);
        vx[1] = mv->u.mv.x;
        vy[1] = mv->u.mv.y;

    }
    if (x > 0 && y > 0) { /* top-left */
        mv = (vecs + (y - 1) * p->nblocks_h + (x - 1));
        vx[2] = mv->u.mv.x;
        vy[2] = mv->u.mv.y;
    }

    *px = pred(vx[0], vx[1], vx[2]);
    *py = pred(vy[0], vy[1], vy[2]);
}

/* how similar a motion vector is to its top / left neighbors */
extern void
dsv_neighbordif2(DSV_MV *vecs, DSV_PARAMS *p, int x, int y, int *dx, int *dy)
{
    DSV_MV *mv;
    DSV_MV *cmv;
    int cmx, cmy;
    int vx[2], vy[2];

    cmv = &vecs[x + y * p->nblocks_h];
    cmx = cmv->u.mv.x;
    cmy = cmv->u.mv.y;
    if (abs(cmx) < 2 && abs(cmy) < 2) {
        *dx = *dy = 0;
        return;
    }
    vx[0] = vx[1] = cmx;
    vy[0] = vy[1] = cmy;
    if (x > 0) { /* left */
        mv = (vecs + y * p->nblocks_h + (x - 1));
        if (mv->u.all && !DSV_MV_IS_SKIP(mv)) {
            vx[0] = mv->u.mv.x;
            vy[0] = mv->u.mv.y;
        }
    }
    if (y > 0) { /* top */
        mv = (vecs + (y - 1) * p->nblocks_h + x);
        if (mv->u.all && !DSV_MV_IS_SKIP(mv)) {
            vx[1] = mv->u.mv.x;
            vy[1] = mv->u.mv.y;
        }
    }
    /* magnitude of current motion vector subtracted from its left neighbor */
    *dx = abs(vx[0] - cmx) + abs(vy[0] - cmy);
    /* magnitude of current motion vector subtracted from its top neighbor */
    *dy = abs(vx[1] - cmx) + abs(vy[1] - cmy);
}

/* how similar a motion vector is to its top / left neighbors */
extern int
dsv_neighbordif(DSV_MV *vecs, DSV_PARAMS *p, int x, int y)
{
    int d0, d1;
    dsv_neighbordif2(vecs, p, x, y, &d0, &d1);
    return (d0 + d1 + 2) / 4;
}

extern int
dsv_lb2(unsigned n)
{
    unsigned log2 = 0;

    n -= (n != 0);
    while (n > 0) {
        log2++;
        n >>= 1;
    }
    return log2;
}

/* fixed point log base 2.
 * 1 = 256
 */
extern int
dsv_flb2(unsigned n)
{
    uint32_t t, frac, whole = 0;
    if (n == 0) {
        return 0;
    }
    t = n / 2;
    while (t > 0) {
        t >>= 1;
        whole++;
    }

    if (whole > 7) {
        frac = n >> (whole - 7);
    } else {
        frac = n << (7 - whole);
    }

    return (whole << 8) + ((frac & 0x7f) << 1);
}
