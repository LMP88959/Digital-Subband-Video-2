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

#ifndef _DSV_INTERNAL_H_
#define _DSV_INTERNAL_H_

#ifdef __cplusplus
extern "C" {
#endif

#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "dsv.h"

/* buffer is not accessed through any other pointer of the function */
#ifndef DSV_RESTRICT
#  if !defined(__cplusplus) && defined(__STDC_VERSION__) && (__STDC_VERSION__ >= 199901L)
#    define DSV_RESTRICT restrict
#  elif defined(__GNUC__) || (defined(_MSC_VER) && (_MSC_VER >= 1400)) || \
        defined(__INTEL_COMPILER) || defined(__TI_COMPILER_VERSION__)
#    define DSV_RESTRICT __restrict
#  else
#    define DSV_RESTRICT
#  endif
#endif

/* subsections of the encoded data */
#define DSV_SUB_MODE 0 /* block modes */
#define DSV_SUB_MV_X 1 /* motion vector x coordinates */
#define DSV_SUB_MV_Y 2 /* motion vector y coordinates */
#define DSV_SUB_SBIM 3 /* sub block intra masks */
#define DSV_SUB_EPRM 4 /* expanded prediction range mode */
#define DSV_SUB_VF_X 5 /* adv motion vector coding x flags */
#define DSV_SUB_VF_Y 6 /* adv motion vector coding y flags */
#define DSV_SUB_NSUB 7

#define DSV_FRAME_BORDER DSV_MAX_BLOCK_SIZE

#define DSV_SUBBAND_LL       0
#define DSV_SUBBAND_LH       1
#define DSV_SUBBAND_HL       2
#define DSV_SUBBAND_HH       3
#define DSV_SUBBAND_MAX      4 /* 0 = LL, 1 = LH, 2 = HL, 3 = HH */

typedef struct {
    DSV_PARAMS *params;
    DSV_MV *mvs;
    DSV_SBC *transform_buf; /* to store subband coefficients temporarily */
    uint8_t *blockdata; /* block bitmasks for adaptive things */
    uint8_t *sb_facs; /* subblock factors for AQ */
    int psyfac[DSV_SUBBAND_MAX]; /* cached psychovisual scaling factor for all subband orientations */
    DSV_FNUM fnum;
    uint8_t cur_plane;
    uint8_t isP; /* is P frame */
} DSV_FMETA; /* frame metadata */

typedef struct {
    uint8_t *start;
    unsigned pos;
    unsigned end; /* length in bytes, always set to read; whole codes are only accessed @ once within */
} DSV_BS;

extern void dsv_bs_init(DSV_BS *bs, uint8_t *buffer);

extern void dsv_bs_align(DSV_BS *bs);

/* macros for really simple operations */
#define dsv_bs_aligned(bs) (((bs)->pos & 7) == 0)
#define dsv_bs_ptr(bs) ((bs)->pos / 8)
#define dsv_bs_set_end(bs, len) ((bs)->end = (len))
#define dsv_bs_set(bs, ptr) ((bs)->pos = (ptr) * 8)
#define dsv_bs_skip(bs, n_bytes) ((bs)->pos += (n_bytes) * 8)

extern void dsv_bs_concat(DSV_BS *bs, uint8_t *data, int len);

extern void dsv_bs_put_bit(DSV_BS *bs, int value);
extern unsigned dsv_bs_get_bit(DSV_BS *bs);

extern void dsv_bs_put_bits(DSV_BS *bs, unsigned n, unsigned value);
extern unsigned dsv_bs_get_bits(DSV_BS *bs, unsigned n);

extern void dsv_bs_put_ueg(DSV_BS *bs, unsigned value);
extern unsigned dsv_bs_get_ueg(DSV_BS *bs);

extern void dsv_bs_put_seg(DSV_BS *bs, int value);
extern int dsv_bs_get_seg(DSV_BS *bs);
extern void dsv_bs_put_neg(DSV_BS *bs, int value);
extern int dsv_bs_get_neg(DSV_BS *bs);

typedef struct {
    DSV_BS bs;
    int nz;
} DSV_ZBRLE;

extern void dsv_bs_init_rle(DSV_ZBRLE *rle, uint8_t *buf);
extern int dsv_bs_end_rle(DSV_ZBRLE *rle, int read);

extern void dsv_bs_put_rle(DSV_ZBRLE *rle, int b);
extern int dsv_bs_get_rle(DSV_ZBRLE *rle);

extern unsigned dsv_bs_get_rice(DSV_BS *bs, unsigned *rk, unsigned *avg);
extern void dsv_bs_put_rice(DSV_BS *bs, unsigned x, unsigned *rk, unsigned *avg);
extern void dsv_bs_put_nrice(DSV_BS *bs, int v, unsigned *rk, unsigned *avg);
extern int dsv_bs_get_nrice(DSV_BS *bs, unsigned *rk, unsigned *avg);

#define DSV_STABLE_BIT   0
#define DSV_MAINTAIN_BIT 1
#define DSV_SKIP_BIT     2
#define DSV_RINGING_BIT  3
#define DSV_INTRA_BIT    4
#define DSV_EPRM_BIT     5
#define DSV_SIMCMPLX_BIT 6

#define DSV_IS_STABLE     (1 << DSV_STABLE_BIT)
#define DSV_IS_MAINTAIN   (1 << DSV_MAINTAIN_BIT)
#define DSV_IS_SKIP       (1 << DSV_SKIP_BIT)
#define DSV_IS_RINGING    (1 << DSV_RINGING_BIT)
#define DSV_IS_INTRA      (1 << DSV_INTRA_BIT)
#define DSV_IS_EPRM       (1 << DSV_EPRM_BIT)
#define DSV_IS_SIMCMPLX   (1 << DSV_SIMCMPLX_BIT)

extern void dsv_fwd_sbt(DSV_PLANE *src, DSV_COEFS *dst, int q, DSV_FMETA *fm);
extern void dsv_inv_sbt(DSV_PLANE *dst, DSV_COEFS *src, int q, DSV_FMETA *fm);

extern void dsv_encode_plane(DSV_BS *bs, DSV_COEFS *src, int q, DSV_FMETA *fm);
extern int dsv_decode_plane(DSV_BS *bs, DSV_COEFS *dst, int q, DSV_FMETA *fm);

extern int dsv_lb2(unsigned n);
extern int dsv_flb2(unsigned n);

extern void dsv_get_refmv_coords(DSV_PARAMS *refp, DSV_PARAMS *curp, int x, int y, int *refx, int *refy);
extern DSV_MV *dsv_get_refmv(DSV_MV *ref_mvf, DSV_PARAMS *refp, DSV_PARAMS *curp, int x, int y);
extern int dsv_mv_cost(DSV_MV *vecs, DSV_PARAMS *p, int i, int j, int mx, int my, int q);
extern void dsv_movec_pred(DSV_MV *vecs, DSV_PARAMS *p, int x, int y, int *px, int *py);
extern void dsv_neighbordif2(DSV_MV *vecs, DSV_PARAMS *p, int x, int y, int *dx, int *dy);
extern int dsv_neighbordif(DSV_MV *vecs, DSV_PARAMS *p, int x, int y);
extern int dsv_spatial_psy_factor(DSV_PARAMS *p, int subband);
extern int dsv_lfquant(DSV_FMETA *fm, int q);
extern int dsv_hfquant(DSV_FMETA *fm, int q, int s, int l);
extern DSV_MV *dsv_intra_analysis(DSV_FRAME *src, DSV_PARAMS *params, uint8_t *sb_facs);

/* D.1 Luma Half-Pixel Filter */
#define DSV_HPF_A(a,b,c,d) ((19*((b)+(c)))-(3*((a)+(d))))
#define DSV_HPF_B(a,b,c,d) ((20*((b)+(c)))-(4*((a)+(d))))
#define DSV_HP_SHF 5                          /* normalization shift */
#define DSV_HP_ADD (1 << (DSV_HP_SHF - 1))    /* rounding addition */

/* half-pixel filter used for motion estimation */
#define DSV_HPF_ME(a,b,c,d) ((19*((b)+(c)))-(3*((a)+(d))))
#define DSV_ME_HP_SHF 5
#define DSV_ME_HP_ADD (1 << (DSV_ME_HP_SHF - 1))

/* C.2 fixed point precision for determining what block a pixel lies in */
#define DSV_BLOCK_INTERP_P      14

#define DSV_MINQP    3
#define DSV_MINQUANT (1 << DSV_MINQP)  /* C.2 MINQUANT */

extern void dsv_sub_pred(DSV_MV *mv, DSV_PARAMS *p, int q, DSV_FRAME *pred, DSV_FRAME *resd, DSV_FRAME *ref);
extern void dsv_add_pred(DSV_MV *mv, DSV_FMETA *fm, int q, DSV_FRAME *resd, DSV_FRAME *out, DSV_FRAME *ref, int do_filter);
extern void dsv_add_res(DSV_MV *mv, DSV_FMETA *fm, int q, DSV_FRAME *resd, DSV_FRAME *pred, int do_filter);
extern void dsv_intra_filter(int q, DSV_PARAMS *p, DSV_FMETA *fm, DSV_PLANE *dp, int do_filter);

#ifdef __cplusplus
}
#endif

#endif
