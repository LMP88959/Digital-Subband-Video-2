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

static unsigned
local_get_bit(DSV_BS *bs)
{
    unsigned out;

    out = bs->start[dsv_bs_ptr(bs)] >> (7 - (bs->pos & 7));
    bs->pos++;

    return out & 1;
}

/* position of the highest set bit, v must not be zero */
static int
local_top_bit(uint64_t v)
{
#ifdef __GNUC__
    return 63 - __builtin_clzll(v);
#else
    int n = 0;

    while (v >>= 1) {
        n++;
    }
    return n;
#endif
}

#define BS_CAN_PEEK(bs) (dsv_bs_ptr(bs) + 8 <= (bs)->end)
#define BS_PEEK_BITS 57 /* always valid; no matter bit position */

/* big endian; explicit; compilers do not reliably merge single bytes */
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
static uint64_t
local_load(uint8_t *p)
{
    uint64_t v;

    memcpy(&v, p, sizeof(v));
    return __builtin_bswap64(v);
}

static void
local_store(uint8_t *p, uint64_t v)
{
    v = __builtin_bswap64(v);
    memcpy(p, &v, sizeof(v));
}
#else
static uint64_t
local_load(uint8_t *p)
{
    uint64_t v = 0;
    int i;

    for (i = 0; i < 8; i++) {
        v = v << 8 | p[i];
    }
    return v;
}

static void
local_store(uint8_t *p, uint64_t v)
{
    int i;

    for (i = 7; i >= 0; i--) {
        p[i] = v;
        v >>= 8;
    }
}
#endif

/* next bits; 1st one is highest */
static uint64_t
local_peek(DSV_BS *bs)
{
    return local_load(bs->start + dsv_bs_ptr(bs)) << (bs->pos & 7);
}

#define REP32(x) ((uint64_t) (x) << 32 | (x))

/* gather every 2nd bit, others must be zero */
static unsigned
local_squash(uint32_t v)
{
    v = (v | v >> 1) & 0x33333333u;
    v = (v | v >> 2) & 0x0f0f0f0fu;
    v = (v | v >> 4) & 0x00ff00ffu;
    return (v | v >> 8) & 0x0000ffffu;
}

/* gather in reverse; a zero above every bit */
static uint64_t
local_spread(uint64_t v)
{
    v = (v | v << 16) & REP32(0x0000ffffu);
    v = (v | v << 8) & REP32(0x00ff00ffu);
    v = (v | v << 4) & REP32(0x0f0f0f0fu);
    v = (v | v << 2) & REP32(0x33333333u);
    return (v | v << 1) & REP32(0x55555555u);
}

/* write up to BS_PEEK_BITS bits; everything after current pos must be clear */
static void
local_append(DSV_BS *bs, uint64_t v, int n)
{
    uint8_t *p = bs->start + dsv_bs_ptr(bs);

    v <<= 64 - (bs->pos & 7) - n;
    if (BS_CAN_PEEK(bs)) {
        local_store(p, v | (uint64_t) p[0] << 56);
    } else {
        for (; v; v <<= 8) {
            *p++ |= v >> 56;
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
        out |= (bs->start[dsv_bs_ptr(bs)] & (((1 << rem) - 1) << bit)) >> bit;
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
    if (v && v < (1u << 28)) {
        n_bits = local_top_bit(v);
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
        uint64_t w = local_peek(bs);
        uint32_t stop = (w >> 32) & 0xaaaaaaaau;

        if (stop) {
            int n = 31 - local_top_bit(stop); /* bits before the stop bit */

            bs->pos += n + 1;
            return ((1u << (n >> 1)) | local_squash((uint32_t) (w >> 33) >> (31 - n))) - 1;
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
    return local_top_bit((avg >> 3) | 1);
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
    local_append(bs, (uint64_t) 1 << k | (v & ((1u << k) - 1)), k + 1);

    *avg = local_update_rice_state(*avg, v);
    *rk = local_update_rice_k(*avg);
}

/* B. Encoding Type: adaptive Rice code (URC) */
extern unsigned
dsv_bs_get_rice(DSV_BS *bs, unsigned *rk, unsigned *avg)
{
    int k = (*rk);
    unsigned q = 0, v;
    uint64_t w = BS_CAN_PEEK(bs) ? local_peek(bs) : 0;

    if (w) {
        q = 63 - local_top_bit(w);
    }
    if (w && q + 1 + k <= BS_PEEK_BITS) {
        w <<= q + 1;
        v = (q << k) | (unsigned) ((w >> 1) >> (63 - k));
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
