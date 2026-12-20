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

#ifndef _DSV_ENCODER_H_
#define _DSV_ENCODER_H_

#ifdef __cplusplus
extern "C" {
#endif

#include "dsv_internal.h"

#define DSV_ENCODER_VERSION 15

#define DSV_GOP_INTRA 0
#define DSV_GOP_INF   INT_MAX

#define DSV_ENC_NUM_BUFS  0x03 /* mask */
#define DSV_ENC_FINISHED  0x04

#define DSV_MIN_EFFORT 0
#define DSV_MAX_EFFORT 10

#define DSV_RATE_CONTROL_CRF  0 /* constant rate factor */
#define DSV_RATE_CONTROL_ABR  1 /* one pass average bitrate */
#define DSV_RATE_CONTROL_CQP  2 /* constant quantization parameter */

#define DSV_MAX_PYRAMID_LEVELS 5

#define DSV_RC_QUAL_SCALE 4
#define DSV_RC_QUAL_MAX ((DSV_MAX_QUALITY * DSV_RC_QUAL_SCALE))
#define DSV_USER_QUAL_TO_RC_QUAL(user) ((user) * DSV_RC_QUAL_SCALE)
#define DSV_MAX_QUALITY (100)
#define DSV_QUALITY_PERCENT(pct) (pct)

typedef struct _DSV_ENCDATA {
    int refcount;

    DSV_FNUM fnum;
    DSV_FRAME *padded_frame;
    DSV_FRAME *pyramid[DSV_MAX_PYRAMID_LEVELS];
    DSV_FRAME *residual;
    DSV_FRAME *prediction;
    DSV_FRAME *recon_frame;

    DSV_PARAMS params;

    int quant;

    struct _DSV_ENCDATA *refdata;

    DSV_MV *final_mvs;
} DSV_ENCDATA;

typedef struct {
    int scene_change_blocks;
    int avg_err;
    int var_err;
    int tot_ivar;
    int tot_var;
    int tot_active_var;
    int intra_pct;
} DSV_ME_STATS;

typedef struct {
    int quality;

    int effort; /* encoder effort. DSV_MIN_EFFORT...DSV_MAX_EFFORT */

    int gop; /* GOP (Group of Pictures) length */

    int do_adaptive_obmc; /* use adaptive overlapped block motion compensation */
    int do_chroma_me; /* use chroma information in motion estimation */
    int do_scd; /* scene change detection */
    int do_temporal_aq; /* toggle temporal adaptive quantization for I frames */
#define DSV_PSY_ADAPTIVE_QUANT      (1 << 0)
#define DSV_PSY_CONTENT_ANALYSIS    (1 << 1)
#define DSV_PSY_I_VISUAL_MASKING    (1 << 2)
#define DSV_PSY_P_VISUAL_MASKING    (1 << 3)
#define DSV_PSY_ADAPTIVE_RINGING    (1 << 4)

#define DSV_PSY_ALL 0xff
    int do_psy; /* BITFIELD enable psychovisual optimizations */
    int do_dark_boost; /* boost quality in dark intra frames */
    int do_intra_filter; /* deringing filter on intra frames */
    int do_inter_filter; /* cleanup filter on inter frames */

    /* threshold for skip block determination. -1 = disable
    Larger value = more likely to mark it as skipped */
    int skip_block_thresh;

    int block_size_override_x;
    int block_size_override_y;

    int variable_i_interval; /* intra frame insertions reset GOP counter */
    int no_i_frame_near_end; /* if we are near the explicitly specified end of the video, don't add an I frame */
    /* rate control */
    int rc_mode; /* rate control mode */

    /* approximate average bitrate desired */
    unsigned bitrate;
    /* for ABR */
    int rc_pergop; /* update rate control per GOP instead of per frame */
    int min_q_step;
    int max_q_step;
    int min_quality;
    int max_quality;
    int min_I_frame_quality;
    int max_I_frame_quality;
    int prev_I_frame_quality;

    int intra_pct_thresh; /* 0-100% */
    int scene_change_pct;
    unsigned stable_refresh; /* # frames after which stability accum resets */
    int pyramid_levels;
    unsigned total_fnum; /* total number of frames to encode, leave at 0 if unknown */

    struct DSV_STATS {
        unsigned inum; /* num I frames */
        unsigned pnum; /* num P frames */
        unsigned iqualquan[2]; /* total I frame quality+quant */
        unsigned pqualquan[2]; /* total P frame quality+quant */
        unsigned iminqq[2]; /* min I frame quality+quant */
        unsigned pminqq[2]; /* min P frame quality+quant */
        unsigned imaxqq[2]; /* max I frame quality+quant */
        unsigned pmaxqq[2]; /* max P frame quality+quant */
        unsigned isize; /* total I frame size (bytes) */
        unsigned psize; /* total P frame size (bytes) */
        unsigned imins; /* min I frame size (bytes) */
        unsigned pmins; /* min P frame size (bytes) */
        unsigned imaxs; /* max I frame size (bytes) */
        unsigned pmaxs; /* max P frame size (bytes) */
        unsigned mb; /* total macroblocks (I + P) */
        unsigned mbI; /* total intra macroblocks */
        unsigned mbP; /* total inter macroblocks */
        unsigned mbdc; /* total macroblocks with DC prediction */
        unsigned mbsub; /* total intra macroblocks that are not all intra */
        unsigned mbsubs[4]; /* subblock intra counts */
        unsigned eprm; /* total macroblocks with EPRM */
        unsigned skip; /* total skipped macroblocks */
        unsigned fpx; /* total full-pel (not subpixel) motion vectors (X dir) */
        unsigned hpx; /* total half-pel motion vectors (X dir) */
        unsigned qpx; /* total quarter-pel motion vectors (X dir) */
        unsigned fpy; /* total full-pel (not subpixel) motion vectors (Y dir) */
        unsigned hpy; /* total half-pel motion vectors (Y dir) */
        unsigned qpy; /* total quarter-pel motion vectors (Y dir) */
        unsigned ifnum; /* number of filtered I frames */
        unsigned pfnum; /* number of filtered P frames */
        unsigned lbnum; /* number of frames with large block size */
        unsigned sbnum; /* number of frames with small block size */
    } stats;

    /* used internally */
    unsigned rc_qual;
    /* bpf = bytes per frame
     * rf = rate factor (the factor being optimized for) */
    unsigned rf_reset_count;
    unsigned rf_total;
    unsigned rf_reset;
    int rf_avg;
    int total_P_frame_q;
    int avg_P_frame_q;
    int prev_complexity;
    int curr_complexity;
    int curr_trackability;
    int curr_active_var;
    int curr_avgmot;
    int curr_settled;
    int curr_settlederr;
    int prev_chaos;
    int prev_static;
    int prev_la; /* previous average frame luma */
    int motion_chaos;
    int motion_static;

    void (*frame_callback)(DSV_META *m, DSV_FRAME *orig, DSV_FRAME *recon);

    DSV_FNUM next_fnum;
    DSV_ENCDATA *ref;
    DSV_META vidmeta;
    int prev_link;
    int force_metadata;

    /***** these are allocated to support block sizes switching within a GOP *****/
    int32_t *stab_map;
    uint8_t *diff_map;
    uint8_t *loss_map;
    unsigned curr_h_scale; /* 0 or 1 bit left shift to go from current resolution to grid resolution */
    unsigned curr_v_scale;
    /********************/

    unsigned refresh_ctr;
    unsigned transform_buf_sz;
    DSV_SBC *transform_buf;
    uint8_t *blockdata;
    uint8_t *sb_facs;
    unsigned total_loss;

    DSV_FNUM prev_gop;
    int prev_quant;
    int total_P_quant;
    int avg_P_quant;
    int pframes_since_iframe;

    DSV_ME_STATS mes;
    DSV_MV global_motion;
} DSV_ENCODER;

extern void dsv_enc_init(DSV_ENCODER *enc);
extern void dsv_enc_free(DSV_ENCODER *enc);
extern void dsv_enc_set_metadata(DSV_ENCODER *enc, DSV_META *md);
extern void dsv_enc_force_metadata(DSV_ENCODER *enc);

extern void dsv_enc_start(DSV_ENCODER *enc);

/* returns number of buffers available in bufs ptr */
extern int dsv_enc(DSV_ENCODER *enc, DSV_FRAME *frame, DSV_BUF *bufs);
extern void dsv_enc_end_of_stream(DSV_ENCODER *enc, DSV_BUF *bufs);

/* used internally */
typedef struct {
    DSV_PARAMS *params;
    DSV_FRAME *src[DSV_MAX_PYRAMID_LEVELS + 1];
    DSV_FRAME *ref[DSV_MAX_PYRAMID_LEVELS + 1]; /* reconstructed reference frame */
    DSV_FRAME *ogr[DSV_MAX_PYRAMID_LEVELS + 1]; /* original reference frame */
    DSV_MV *mvf[DSV_MAX_PYRAMID_LEVELS + 1];
    DSV_MV *ref_mvf;
    DSV_PARAMS *ref_params;
    DSV_MV mv_bank[128];
    int n_mv_bank_used;
#define DSV_MV_CACHE_BITS 10
#define DSV_MV_CACHE_SIZE (1 << DSV_MV_CACHE_BITS)
    struct {
        int x[DSV_MV_CACHE_SIZE];
        int y[DSV_MV_CACHE_SIZE];
        unsigned score[DSV_MV_CACHE_SIZE];
    } mv_cache; /* for scorekeeping */
    DSV_ENCODER *enc;
    int prev_quant;
    int avg_quant;
    DSV_ME_STATS *mes;
    DSV_MV *global_motion;
    DSV_FMETA *fm;
    unsigned rdo_iquant[3][5]; /* NOTE: 5 is log2(DSV_MAX_BLOCK_SIZE). index 0 is for luma, index 1 & 2 are for chroma */
} DSV_HME;

extern void dsv_hme(DSV_HME *hme);

#ifdef __cplusplus
}
#endif

#endif
