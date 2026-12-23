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

/* B. Bitstream */

extern void
dsv_bs_init(DSV_BS *bs, uint8_t *buffer)
{
    bs->start = buffer;
    bs->pos = 0;
    bs->end = 0;
}

extern void
dsv_bs_align(DSV_BS *bs)
{
    if (dsv_bs_aligned(bs)) {
        return; /* already aligned */
    }
    bs->pos = ((bs->pos + (unsigned) 7) & (~(unsigned) 7)); /* byte align */
}

extern void
dsv_bs_concat(DSV_BS *bs, uint8_t *data, int len)
{
    if (!dsv_bs_aligned(bs)) {
        DSV_ERROR(("concat to unaligned bs"));
    }
    if (len == 0) {
        return;
    }
    memcpy(bs->start + dsv_bs_ptr(bs), data, len);
    bs->pos += len * 8;
}

/* static versions to possibly make the compiler more likely to inline */
static void
local_put_bit(DSV_BS *bs, int v)
{
    if (v) {
        bs->start[dsv_bs_ptr(bs)] |= 1 << (7 - (bs->pos & 7));
    }
    bs->pos++;
}

static void
local_put_one(DSV_BS *bs)
{
    bs->start[dsv_bs_ptr(bs)] |= 1 << (7 - (bs->pos & 7));
    bs->pos++;
}

/* byte at current pos; all ones after the end, so every code stops there */
static unsigned
local_get_byte(DSV_BS *bs)
{
    return dsv_bs_ptr(bs) < bs->end ? bs->start[dsv_bs_ptr(bs)] : 0xff;
}

static unsigned
local_get_bit(DSV_BS *bs)
{
    unsigned out;

    out = local_get_byte(bs) >> (7 - (bs->pos & 7));
    bs->pos++;

    return out & 1;
}

/* number of zero bits above the highest set bit, v must not be zero */
static int
local_lead_zeros(uint32_t v)
{
    int n = 31;

    while (v >>= 1) {
        n--;
    }
    return n;
}

/* gather every 2nd bit, others must be zero */
static uint32_t
local_squash(uint32_t v)
{
    v = (v | v >> 1) & 0x33333333u;
    v = (v | v >> 2) & 0x0f0f0f0fu;
    v = (v | v >> 4) & 0x00ff00ffu;
    return (v | v >> 8) & 0x0000ffffu;
}

/* put a zero above every bit */
static uint32_t
local_spread(uint32_t v)
{
    v = (v | v << 8) & 0x00ff00ffu;
    v = (v | v << 4) & 0x0f0f0f0fu;
    v = (v | v << 2) & 0x33333333u;
    return (v | v << 1) & 0x55555555u;
}

#define BS_CODE_BITS 25 /* always fit in 32 bits, whatever the bit position */
#define BS_CAN_PEEK(bs) (dsv_bs_ptr(bs) + 4 <= (bs)->end)

/* next bits, first one is the highest */
static uint32_t
local_peek(DSV_BS *bs)
{
    uint8_t *p = bs->start + dsv_bs_ptr(bs);

    return ((uint32_t) p[0] << 24 | (uint32_t) p[1] << 16 | (uint32_t) p[2] << 8 | p[3]) << (bs->pos & 7);
}

/* write up to BS_CODE_BITS bits, everything after current pos must be clear */
static void
local_append(DSV_BS *bs, uint32_t v, int n)
{
    uint8_t *p = bs->start + dsv_bs_ptr(bs);

    v <<= 32 - (bs->pos & 7) - n;
    if (BS_CAN_PEEK(bs)) {
        p[0] |= v >> 24;
        p[1] = v >> 16;
        p[2] = v >> 8;
        p[3] = v;
    } else {
        for (; v; v <<= 8) {
            *p++ |= v >> 24;
        }
    }
    bs->pos += n;
}

static void
local_put_bits(DSV_BS *bs, unsigned n, unsigned v)
{
    unsigned rem, bit;
    uint8_t data;

    while (n > 0) {
        rem = 8 - (bs->pos & 7);
        rem = MIN(n, rem);
        bit = (8 - (bs->pos & 7)) - rem;
        data = (v >> (n - rem)) & ((1 << rem) - 1);
        bs->start[dsv_bs_ptr(bs)] |= data << bit;
        n -= rem;
        bs->pos += rem;
    }
}

extern void
dsv_bs_put_bit(DSV_BS *bs, int v)
{
    local_put_bit(bs, v);
}

extern unsigned
dsv_bs_get_bit(DSV_BS *bs)
{
    return local_get_bit(bs);
}

extern void
dsv_bs_put_bits(DSV_BS *bs, unsigned n, unsigned v)
{
    local_put_bits(bs, n, v);
}

extern unsigned
dsv_bs_get_bits(DSV_BS *bs, unsigned n)
{
    unsigned rem, bit, out = 0;

    while (n > 0) {
        rem = 8 - (bs->pos & 7);
        rem = MIN(n, rem);
        bit = (8 - (bs->pos & 7)) - rem;
        out <<= rem;
        out |= (local_get_byte(bs) & (((1 << rem) - 1) << bit)) >> bit;
        n -= rem;
        bs->pos += rem;
    }
    return out;
}

/* B. Encoding Type: unsigned interleaved exp-Golomb code (UEG) */
extern void
dsv_bs_put_ueg(DSV_BS *bs, unsigned v)
{
    int i, n_bits;
    unsigned x;

    v++;
    if (v - 1 < (1u << (BS_CODE_BITS / 2)) - 1) {
        n_bits = 31 - local_lead_zeros(v);
        local_append(bs, local_spread(v ^ (1u << n_bits)) << 1 | 1, 2 * n_bits + 1);
        return;
    }
    x = v;
    for (n_bits = -1; x; n_bits++) {
        x >>= 1;
    }
    for (i = 0; i < n_bits; i++) {
        bs->pos++; /* equivalent to putting a zero, assuming buffer was clear */
        local_put_bit(bs, v & (1 << (n_bits - 1 - i)));
    }
    local_put_one(bs);
}

/* B. Encoding Type: unsigned interleaved exp-Golomb code (UEG) */
extern unsigned
dsv_bs_get_ueg(DSV_BS *bs)
{
    unsigned v = 1;

    if (BS_CAN_PEEK(bs)) {
        uint32_t w = local_peek(bs);

        if (w >> 31) {
            bs->pos++;
            return 0;
        }
        if (w & 0xaaaaaaaau) {
            int n = local_lead_zeros(w & 0xaaaaaaaau); /* bits before the stop bit */

            bs->pos += n + 1;
            return ((1u << (n >> 1)) | local_squash((w >> 1) >> (31 - n))) - 1;
        }
    }
    while (!local_get_bit(bs)) {
        v = (v << 1) | local_get_bit(bs);
    }
    return v - 1;
}

static unsigned
s2u(int v)
{
    return DSV_S2U(v);
}

static int
u2s(unsigned uv)
{
    return DSV_U2S(uv);
}

/* B. Encoding Type: signed interleaved exp-Golomb code (SEG) */
extern void
dsv_bs_put_seg(DSV_BS *bs, int v)
{
    int s;

    if (v < 0) {
        s = 1;
        v = -v;
    } else {
        s = 0;
    }
    dsv_bs_put_ueg(bs, v);
    if (v) {
        local_put_bit(bs, s);
    }
}

/* B. Encoding Type: signed interleaved exp-Golomb code (SEG) */
extern int
dsv_bs_get_seg(DSV_BS *bs)
{
    int v;

    v = dsv_bs_get_ueg(bs);
    if (v && local_get_bit(bs)) {
        return -v;
    }
    return v;
}

/* B. Encoding Type: non-zero interleaved exp-Golomb code (NEG) */
extern void
dsv_bs_put_neg(DSV_BS *bs, int v)
{
    int s;

    if (v < 0) {
        s = 1;
        v = -v;
    } else {
        s = 0;
    }
    dsv_bs_put_ueg(bs, v - 1);
    if (v) {
        local_put_bit(bs, s);
    }
}

/* B. Encoding Type: non-zero interleaved exp-Golomb code (NEG) */
extern int
dsv_bs_get_neg(DSV_BS *bs)
{
    int v, s;

    v = dsv_bs_get_ueg(bs) + 1;
    s = -(int) local_get_bit(bs);
    return (v ^ s) - s;
}

static unsigned
local_update_rice_k(unsigned avg)
{
    return 31 - local_lead_zeros((avg >> 3) | 1);
}

static unsigned
local_update_rice_state(unsigned ravg, unsigned v)
{
    return ravg - (ravg >> 3) + v;
}

/* B. Encoding Type: adaptive Rice code (URC) */
extern void
dsv_bs_put_rice(DSV_BS *bs, unsigned v, unsigned *rk, unsigned *avg)
{
    unsigned k, q;

    k = (*rk);
    q = v >> k;
    bs->pos += q; /* equivalent to putting 'q' zeroes, assuming buffer was clear */
    if (k < BS_CODE_BITS) {
        local_append(bs, (uint32_t) 1 << k | (v & ((1u << k) - 1)), k + 1);
    } else {
        local_put_one(bs);
        local_put_bits(bs, k, v);
    }

    *avg = local_update_rice_state(*avg, v);
    *rk = local_update_rice_k(*avg);
}

/* B. Encoding Type: adaptive Rice code (URC) */
extern unsigned
dsv_bs_get_rice(DSV_BS *bs, unsigned *rk, unsigned *avg)
{
    int k = (*rk);
    unsigned q = BS_CODE_BITS, v;
    uint32_t w = 0;

    if (BS_CAN_PEEK(bs)) {
        w = local_peek(bs);
        q = local_lead_zeros(w);
    }
    if (q + k < BS_CODE_BITS) {
        v = (q << k) | (((w << q) << 1) >> 1) >> (31 - k);
        bs->pos += q + 1 + k;
    } else {
        q = 0;
        while (!local_get_bit(bs)) {
            q++;
        }
        v = (q << k) | dsv_bs_get_bits(bs, k);
    }

    *avg = local_update_rice_state(*avg, v);
    *rk = local_update_rice_k(*avg);
    return v;
}

/* B. Encoding Type: non-zero adaptive Rice code (NRC) */
extern void
dsv_bs_put_nrice(DSV_BS *bs, int v, unsigned *rk, unsigned *avg)
{
    dsv_bs_put_rice(bs, s2u(v) - 1, rk, avg);
}

/* B. Encoding Type: non-zero adaptive Rice code (NRC) */
extern int
dsv_bs_get_nrice(DSV_BS *bs, unsigned *rk, unsigned *avg)
{
    return u2s(dsv_bs_get_rice(bs, rk, avg) + 1);
}

/* B. Encoding Format: Zero Bit Run-Length Encoding (ZBRLE) */
extern void
dsv_bs_init_rle(DSV_ZBRLE *rle, uint8_t *buf)
{
    memset(rle, 0, sizeof(*rle));
    dsv_bs_init(&rle->bs, buf);
}

/* B. Encoding Format: Zero Bit Run-Length Encoding (ZBRLE) */
extern int
dsv_bs_end_rle(DSV_ZBRLE *rle, int read)
{
    if (read) {
        if (rle->nz > 1) { /* early termination */
            DSV_ERROR(("%d remaining in run", rle->nz));
        }
        return 0;
    }
    dsv_bs_put_ueg(&rle->bs, rle->nz);
    rle->nz = 0;
    dsv_bs_align(&rle->bs);
    return dsv_bs_ptr(&rle->bs);
}

/* B. Encoding Format: Zero Bit Run-Length Encoding (ZBRLE) */
extern void
dsv_bs_put_rle(DSV_ZBRLE *rle, int b)
{
    if (b) {
        dsv_bs_put_ueg(&rle->bs, rle->nz);
        rle->nz = 0;
        return;
    }
    rle->nz++;
}

/* B. Encoding Format: Zero Bit Run-Length Encoding (ZBRLE) */
extern int
dsv_bs_get_rle(DSV_ZBRLE *rle)
{
    if (rle->nz == 0) {
        rle->nz = dsv_bs_get_ueg(&rle->bs);
        return (rle->nz == 0);
    }
    rle->nz--;
    return (rle->nz == 0);
}
