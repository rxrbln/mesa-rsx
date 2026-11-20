/*
 * PS3 RSX: video decoding on the Cell SPEs for the Gallium video API
 * (VA-API, VDPAU)
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 *
 * The SPU decoders live in the PS3 build of libavcodec (decoder option
 * "spe"), loaded at run time. The VA-API state of a picture (SPS and PPS
 * fields, the slice NAL units) is turned back into an H.264 access unit
 * that libavcodec decodes directly into the target surface's planes in XDR
 * (plain memory: the SPEs read references there fast); an SPE then copies
 * the picture into the surface's linear planes in the RSX's local memory,
 * which VA-API exports and the RSX textures from. No GART, no PPU copy.
 */

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pipe/p_video_codec.h"
#include "util/u_inlines.h"
#include "util/u_memory.h"
#include "util/u_video.h"
#include "util/format/u_format.h"
#include "vl/vl_video_buffer.h"

#include "nouveau_screen.h"
#include "nouveau_context.h"
#include "nv30/nv30_screen.h"
#include "nv30/nv30_resource.h"
#include "nv30/nv30_video_spe.h"

#if __has_include(<libavcodec/avcodec.h>)
#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavfilter/version_major.h>
#define HAVE_AVCODEC 1
#else
#define HAVE_AVCODEC 0
#endif

/* decode surfaces: three R8 planes */
static const enum pipe_format spe_plane_formats[VL_NUM_COMPONENTS] = {
   PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R8_UNORM
};

/* the decoder last decoding into surfaces: H.264 pictures complete on the
 * SPEs after end_frame, a processor reading them waits; NULL when gone */
struct spe_sync {
   int refs;
   void *avctx;
};

static void
spe_sync_unref(struct spe_sync **p)
{
   if (*p && !--(*p)->refs)
      FREE(*p);
   *p = NULL;
}

/* a decode surface: the picture in XDR, where the SPEs decode it and read
 * it as a reference, and the RSX's copy in its local memory (the VA-API
 * view: export, images, display), written by an SPE after the decode; kept
 * until the last of the VA surface and libavcodec's references is dropped */
struct spe_surface {
   struct pipe_video_buffer *vl;
   void (*vl_destroy)(struct pipe_video_buffer *);
   uint8_t *xdr;
   uint8_t *map[3];                     /* in XDR */
   int pitch[3];
   unsigned rows[3];
   uint8_t *vram[3];                    /* CPU (SPE) view of the RSX copy */
   int vram_pitch[3];
   unsigned width;
   int refs;
   struct spe_sync *sync;
};

static struct spe_surface *
spe_surface(struct pipe_video_buffer *buf)
{
   return buf ? buf->associated_data : NULL;
}

static void
spe_surface_unref(struct spe_surface *s)
{
   if (--s->refs)
      return;
   s->vl->associated_data = NULL;
   s->vl_destroy(s->vl);
   spe_sync_unref(&s->sync);
   free(s->xdr);
   FREE(s);
}

static void
spe_video_buffer_destroy(struct pipe_video_buffer *buf)
{
   spe_surface_unref(spe_surface(buf));
}

struct pipe_video_buffer *
nv30_spe_video_buffer_create(struct pipe_context *pipe, const struct pipe_video_buffer *templat)
{
   struct nouveau_context *nv = nouveau_context(pipe);
   struct pipe_resource *res[VL_NUM_COMPONENTS] = { NULL };
   struct pipe_video_buffer tmpl = *templat;
   struct pipe_video_buffer *vl;
   struct spe_surface *s;
   size_t size = 0;
   unsigned i;

   if (tmpl.buffer_format != PIPE_FORMAT_IYUV && tmpl.buffer_format != PIPE_FORMAT_YV12)
      tmpl.buffer_format = PIPE_FORMAT_IYUV;
   tmpl.interlaced = false;
   tmpl.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_LINEAR | PIPE_BIND_SHARED;

   s = CALLOC_STRUCT(spe_surface);
   if (!s)
      return NULL;
   /* H.264 pictures are coded in MB pairs */
   s->width = align(tmpl.width, 32);
   for (i = 0; i < 3; i++) {
      s->pitch[i] = align(s->width >> (i ? 1 : 0), 64);
      s->rows[i] = align(tmpl.height, 32) >> (i ? 1 : 0);
      size += (size_t)s->pitch[i] * s->rows[i];
   }
   if (posix_memalign((void **)&s->xdr, 128, size))
      goto fail;
   for (i = 0, size = 0; i < 3; i++) {
      s->map[i] = s->xdr + size;
      size += (size_t)s->pitch[i] * s->rows[i];
   }

   for (i = 0; i < 3; i++) {
      struct pipe_resource rt;
      struct nv30_miptree *mt;

      vl_video_buffer_template(&rt, &tmpl, spe_plane_formats[i], 1, 1, PIPE_USAGE_DEFAULT, i,
                               PIPE_VIDEO_CHROMA_FORMAT_420);
      rt.width0 = s->width >> (i ? 1 : 0);
      rt.height0 = s->rows[i];
      rt.bind = tmpl.bind;
      res[i] = pipe->screen->resource_create(pipe->screen, &rt);
      if (!res[i])
         goto fail;
      mt = nv30_miptree(res[i]);
      if (nouveau_bo_map(mt->base.bo, NOUVEAU_BO_WR, nv->client))
         goto fail;
      s->vram[i] = (uint8_t *)mt->base.bo->map + mt->level[0].offset;
      s->vram_pitch[i] = mt->level[0].pitch;
   }
   /* takes the resource references */
   vl = vl_video_buffer_create_ex2(pipe, &tmpl, res);
   if (!vl) {
      free(s->xdr);
      FREE(s);
      return NULL;
   }
   s->vl = vl;
   s->vl_destroy = vl->destroy;
   s->refs = 1;
   vl->associated_data = s;
   vl->destroy = spe_video_buffer_destroy;
   return vl;

fail:
   for (i = 0; i < 3; i++)
      pipe_resource_reference(&res[i], NULL);
   free(s->xdr);
   FREE(s);
   return NULL;
}

#if HAVE_AVCODEC

/* the public libavcodec and libavutil API, plus the SPE picture wait */
static struct {
   bool tried, ok;
   const AVCodec *(*find_decoder)(enum AVCodecID);
   AVCodecContext *(*alloc_context3)(const AVCodec *);
   int (*open2)(AVCodecContext *, const AVCodec *, AVDictionary **);
   void (*free_context)(AVCodecContext **);
   int (*send_packet)(AVCodecContext *, const AVPacket *);
   int (*receive_frame)(AVCodecContext *, AVFrame *);
   AVPacket *(*packet_alloc)(void);
   void (*packet_free)(AVPacket **);
   int (*default_get_buffer2)(AVCodecContext *, AVFrame *, int);
   int (*wait_data)(AVCodecContext *, const uint8_t *);
   void *(*copy_start)(AVCodecContext *, uint8_t *const *, const int *, uint8_t *const *,
                       const int *, int, int);
   int (*copy_finish)(AVCodecContext *, void *, unsigned *);
   int (*m2_copy)(AVCodecContext *, uint8_t *const *, const int *, uint8_t *const *,
                  const int *, int, int);
   /* libavfilter: bwdif on the SPEs */
   bool bw_tried, bw_ok;
   void *(*bw_alloc)(int);
   void (*bw_free)(void *);
   int (*bw_yuv420)(void *, uint8_t *const *, const int *, const uint8_t *const *,
                    const uint8_t *const *, const uint8_t *const *, const int *,
                    int, int, int, int, int);
   AVFrame *(*frame_alloc)(void);
   void (*frame_free)(AVFrame **);
   void (*frame_unref)(AVFrame *);
   AVBufferRef *(*buffer_create)(uint8_t *, size_t, void (*)(void *, uint8_t *), void *, int);
   AVBufferRef *(*buffer_alloc)(size_t);
   int (*dict_set)(AVDictionary **, const char *, const char *, int);
   void (*dict_free)(AVDictionary **);
} av;

#define STR2(x) #x
#define STR(x) STR2(x)

static bool
spe_load_avcodec(void)
{
   void *lc, *lu;
   const char *path = getenv("PS3RSX_AVCODEC");

   if (av.tried)
      return av.ok;
   av.tried = true;
   lc = dlopen(path ? path : "libavcodec.so." STR(LIBAVCODEC_VERSION_MAJOR), RTLD_NOW | RTLD_LOCAL);
   lu = dlopen("libavutil.so." STR(LIBAVUTIL_VERSION_MAJOR), RTLD_NOW | RTLD_LOCAL);
   if (!lc || !lu)
      return false;
#define SYM(lib, field, name) if (!(*(void **)&av.field = dlsym(lib, name))) return false
   SYM(lc, find_decoder, "avcodec_find_decoder");
   SYM(lc, alloc_context3, "avcodec_alloc_context3");
   SYM(lc, open2, "avcodec_open2");
   SYM(lc, free_context, "avcodec_free_context");
   SYM(lc, send_packet, "avcodec_send_packet");
   SYM(lc, receive_frame, "avcodec_receive_frame");
   SYM(lc, packet_alloc, "av_packet_alloc");
   SYM(lc, packet_free, "av_packet_free");
   SYM(lc, default_get_buffer2, "avcodec_default_get_buffer2");
   /* only the PS3 build: the SPE decoders */
   SYM(lc, wait_data, "avpriv_h264_spe_wait_data");
   SYM(lc, copy_start, "avpriv_h264_spe_copy_start");
   SYM(lc, copy_finish, "avpriv_h264_spe_copy_finish");
   SYM(lc, m2_copy, "avpriv_mpeg2_spe_copy_frame");
   SYM(lu, frame_alloc, "av_frame_alloc");
   SYM(lu, frame_free, "av_frame_free");
   SYM(lu, frame_unref, "av_frame_unref");
   SYM(lu, buffer_create, "av_buffer_create");
   SYM(lu, buffer_alloc, "av_buffer_alloc");
   SYM(lu, dict_set, "av_dict_set");
   SYM(lu, dict_free, "av_dict_free");
   av.ok = true;
   return true;
}

static bool
spe_load_avfilter(void)
{
   void *lf;

   if (av.bw_tried)
      return av.bw_ok;
   av.bw_tried = true;
   if (!spe_load_avcodec() ||
       !(lf = dlopen("libavfilter.so." STR(LIBAVFILTER_VERSION_MAJOR), RTLD_NOW | RTLD_LOCAL)))
      return false;
   SYM(lf, bw_alloc, "avpriv_bwdif_spe_alloc");
   SYM(lf, bw_free, "avpriv_bwdif_spe_free");
   SYM(lf, bw_yuv420, "avpriv_bwdif_spe_yuv420");
#undef SYM
   av.bw_ok = true;
   return true;
}

/* RBSP writer for the parameter sets */
struct bitw {
   uint8_t *buf;
   unsigned size, bits;
};

static void
put_bits(struct bitw *w, unsigned n, uint32_t v)
{
   while (n--) {
      unsigned byte = w->bits >> 3;

      if (byte >= w->size)
         return;
      if (!(w->bits & 7))
         w->buf[byte] = 0;
      if ((v >> n) & 1)
         w->buf[byte] |= 0x80 >> (w->bits & 7);
      w->bits++;
   }
}

static void
put_ue(struct bitw *w, uint32_t v)
{
   unsigned n = util_last_bit(v + 1);

   put_bits(w, n - 1, 0);
   put_bits(w, n, v + 1);
}

static void
put_se(struct bitw *w, int32_t v)
{
   put_ue(w, v > 0 ? 2 * v - 1 : -2 * v);
}

/* the RBSP as a NAL unit with start code and emulation prevention */
static unsigned
put_nal(uint8_t *dst, unsigned type, struct bitw *w)
{
   unsigned i, n = 0, zeros = 0, len;

   put_bits(w, 1, 1);
   while (w->bits & 7)
      put_bits(w, 1, 0);
   len = w->bits >> 3;
   dst[n++] = 0; dst[n++] = 0; dst[n++] = 1;
   dst[n++] = 0x60 | type;
   for (i = 0; i < len; i++) {
      if (zeros >= 2 && w->buf[i] <= 3) {
         dst[n++] = 3;
         zeros = 0;
      }
      dst[n++] = w->buf[i];
      zeros = w->buf[i] ? 0 : zeros + 1;
   }
   return n;
}

static const uint8_t zigzag4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const uint8_t zigzag8[64] = {
   0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5,
   12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6, 7, 14, 21, 28,
   35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
   58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};

/* a scaling list given in raster order (VA-API) as coded */
static void
put_scaling_list(struct bitw *w, const uint8_t *raster, const uint8_t *scan, unsigned n)
{
   int last = 8, i;

   put_bits(w, 1, 1);
   for (i = 0; i < (int)n; i++) {
      int v = raster[scan[i]];

      put_se(w, ((v - last + 128) & 255) - 128);
      last = v;
   }
}

/* VA-API leaves level_idc, max_num_ref_frames and the PPS default
 * reference counts out: the level is not enforced by the decoder, the
 * reference counts come from the picture and its slices (the active counts
 * are the defaults where a slice does not override them); the offsets of
 * POC type 1 are not passed at all (Blu-ray and broadcast use type 0) */
static unsigned
build_sps(uint8_t *dst, const struct pipe_h264_picture_desc *desc)
{
   const struct pipe_h264_sps *sps = desc->pps->sps;
   const unsigned refs = MAX2(sps->max_num_ref_frames, desc->num_ref_frames);
   uint8_t rbsp[2048];
   struct bitw w = { rbsp, sizeof(rbsp), 0 };
   unsigned h = sps->pic_height_in_mbs_minus1 + 1, i;

   put_bits(&w, 8, 100);             /* High: all fields coded */
   put_bits(&w, 8, 0);
   put_bits(&w, 8, sps->level_idc ? sps->level_idc : 51);
   put_ue(&w, 0);
   put_ue(&w, sps->chroma_format_idc);
   if (sps->chroma_format_idc == 3)
      put_bits(&w, 1, sps->separate_colour_plane_flag);
   put_ue(&w, sps->bit_depth_luma_minus8);
   put_ue(&w, sps->bit_depth_chroma_minus8);
   put_bits(&w, 1, 0);
   put_bits(&w, 1, 0);               /* the scaling lists in the PPS */
   put_ue(&w, sps->log2_max_frame_num_minus4);
   put_ue(&w, sps->pic_order_cnt_type);
   if (sps->pic_order_cnt_type == 0) {
      put_ue(&w, sps->log2_max_pic_order_cnt_lsb_minus4);
   } else if (sps->pic_order_cnt_type == 1) {
      put_bits(&w, 1, sps->delta_pic_order_always_zero_flag);
      put_se(&w, sps->offset_for_non_ref_pic);
      put_se(&w, sps->offset_for_top_to_bottom_field);
      put_ue(&w, sps->num_ref_frames_in_pic_order_cnt_cycle);
      for (i = 0; i < sps->num_ref_frames_in_pic_order_cnt_cycle; i++)
         put_se(&w, sps->offset_for_ref_frame[i]);
   }
   put_ue(&w, refs);
   put_bits(&w, 1, sps->gaps_in_frame_num_value_allowed_flag);
   put_ue(&w, sps->pic_width_in_mbs_minus1);
   /* VA-API gives the frame height, the SPS map units */
   put_ue(&w, (sps->frame_mbs_only_flag ? h : h / 2) - 1);
   put_bits(&w, 1, sps->frame_mbs_only_flag);
   if (!sps->frame_mbs_only_flag)
      put_bits(&w, 1, sps->mb_adaptive_frame_field_flag);
   put_bits(&w, 1, sps->direct_8x8_inference_flag);
   put_bits(&w, 1, 0);
   /* VUI with the reorder depth (not in VA-API): at most the DPB, so the
    * decoder outputs pictures decoded before and never waits for the SPEs
    * on the one just dispatched */
   put_bits(&w, 1, 1);
   put_bits(&w, 8, 0);                 /* no aspect, overscan, signal, chroma loc, timing, HRD, pic_struct */
   put_bits(&w, 1, 1);                 /* bitstream_restriction_flag */
   put_bits(&w, 1, 1);
   put_ue(&w, 0);
   put_ue(&w, 0);
   put_ue(&w, 16);
   put_ue(&w, 16);
   put_ue(&w, MAX2(refs, 1));          /* max_num_reorder_frames */
   put_ue(&w, MAX2(refs, 1));          /* max_dec_frame_buffering */
   return put_nal(dst, 7, &w);
}

static unsigned
build_pps(uint8_t *dst, const struct pipe_h264_picture_desc *desc, unsigned pps_id)
{
   const struct pipe_h264_pps *pps = desc->pps;
   uint8_t rbsp[2048];
   struct bitw w = { rbsp, sizeof(rbsp), 0 };
   unsigned i, n8 = pps->transform_8x8_mode_flag ? (pps->sps->chroma_format_idc == 3 ? 6 : 2) : 0;

   put_ue(&w, pps_id);
   put_ue(&w, 0);
   put_bits(&w, 1, pps->entropy_coding_mode_flag);
   put_bits(&w, 1, pps->bottom_field_pic_order_in_frame_present_flag);
   put_ue(&w, 0);                    /* FMO is not in the profiles offered */
   put_ue(&w, desc->num_ref_idx_l0_active_minus1);
   put_ue(&w, desc->num_ref_idx_l1_active_minus1);
   put_bits(&w, 1, pps->weighted_pred_flag);
   put_bits(&w, 2, pps->weighted_bipred_idc);
   put_se(&w, pps->pic_init_qp_minus26);
   put_se(&w, pps->pic_init_qs_minus26);
   put_se(&w, pps->chroma_qp_index_offset);
   put_bits(&w, 1, pps->deblocking_filter_control_present_flag);
   put_bits(&w, 1, pps->constrained_intra_pred_flag);
   put_bits(&w, 1, pps->redundant_pic_cnt_present_flag);
   put_bits(&w, 1, pps->transform_8x8_mode_flag);
   /* VA-API passes the resulting matrices: all coded explicitly */
   put_bits(&w, 1, 1);
   for (i = 0; i < 6; i++)
      put_scaling_list(&w, pps->ScalingList4x4[i], zigzag4, 16);
   for (i = 0; i < n8; i++)
      put_scaling_list(&w, pps->ScalingList8x8[i < 2 ? i : (i & 1)], zigzag8, 64);
   put_se(&w, pps->second_chroma_qp_index_offset);
   return put_nal(dst, 8, &w);
}

/* MPEG-2: the headers VA-API passes as fields rebuilt in front of the
 * slices (temporal_reference, progressive_frame and the display fields are
 * not passed and do not change the decoding) */
static const uint8_t mpeg2_default_intra[64] = {
    8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37,
   19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
   22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
   26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83,
};

static void
put_start_code(struct bitw *w, uint8_t code)
{
   while (w->bits & 7)
      put_bits(w, 1, 0);
   put_bits(w, 24, 1);
   put_bits(w, 8, code);
}

static unsigned
build_mpeg2_sequence(uint8_t *dst, unsigned size, unsigned width, unsigned height)
{
   struct bitw w = { dst, size, 0 };

   put_start_code(&w, 0xb3);
   put_bits(&w, 12, width & 0xfff);
   put_bits(&w, 12, height & 0xfff);
   put_bits(&w, 4, 1);               /* aspect, frame rate: display only */
   put_bits(&w, 4, 4);
   put_bits(&w, 18, 0x3ffff);
   put_bits(&w, 1, 1);
   put_bits(&w, 10, 0x3ff);
   put_bits(&w, 3, 0);               /* matrices: per picture */
   put_start_code(&w, 0xb5);
   put_bits(&w, 4, 1);
   put_bits(&w, 8, width > 720 || height > 576 ? 0x44 : 0x48);
   put_bits(&w, 1, 0);               /* frame and field pictures */
   put_bits(&w, 2, 1);               /* 4:2:0 */
   put_bits(&w, 2, width >> 12);
   put_bits(&w, 2, height >> 12);
   put_bits(&w, 12, 0);
   put_bits(&w, 1, 1);
   put_bits(&w, 8, 0);
   put_bits(&w, 1, 0);
   put_bits(&w, 7, 0);
   return w.bits >> 3;
}

/* Gallium's MPEG-2 matrices are column major (the VA frontend's transposed
 * inverse scan), the fallback row major; coded in zigzag order */
static void
put_matrix(struct bitw *w, const uint8_t *transposed, const uint8_t *fallback, uint8_t flat)
{
   unsigned i;

   put_bits(w, 1, 1);
   for (i = 0; i < 64; i++) {
      const unsigned r = zigzag8[i];

      put_bits(w, 8, transposed ? transposed[(r & 7) * 8 + (r >> 3)] : fallback ? fallback[r] : flat);
   }
}

static unsigned
build_mpeg2_picture(uint8_t *dst, unsigned size, const struct pipe_mpeg12_picture_desc *d,
                    unsigned temporal_reference)
{
   struct bitw w = { dst, size, 0 };
   const unsigned type = d->picture_coding_type;

   put_start_code(&w, 0x00);
   put_bits(&w, 10, temporal_reference & 0x3ff);
   put_bits(&w, 3, type);
   put_bits(&w, 16, 0xffff);
   if (type == 2 || type == 3)
      put_bits(&w, 4, 7);            /* MPEG-2: the f_codes in the extension */
   if (type == 3)
      put_bits(&w, 4, 7);
   put_bits(&w, 1, 0);
   put_start_code(&w, 0xb5);
   put_bits(&w, 4, 8);
   /* Gallium keeps the f_codes minus 1 */
   put_bits(&w, 4, d->f_code[0][0] + 1);
   put_bits(&w, 4, d->f_code[0][1] + 1);
   put_bits(&w, 4, d->f_code[1][0] + 1);
   put_bits(&w, 4, d->f_code[1][1] + 1);
   put_bits(&w, 2, d->intra_dc_precision);
   put_bits(&w, 2, d->picture_structure);
   put_bits(&w, 1, d->top_field_first);
   put_bits(&w, 1, d->frame_pred_frame_dct);
   put_bits(&w, 1, d->concealment_motion_vectors);
   put_bits(&w, 1, d->q_scale_type);
   put_bits(&w, 1, d->intra_vlc_format);
   put_bits(&w, 1, d->alternate_scan);
   put_bits(&w, 1, 0);
   put_bits(&w, 1, d->picture_structure == 3 && d->frame_pred_frame_dct);
   put_bits(&w, 1, d->picture_structure == 3 && d->frame_pred_frame_dct);
   put_bits(&w, 1, 0);
   /* the matrices of the picture (NULL: the defaults) */
   put_start_code(&w, 0xb5);
   put_bits(&w, 4, 3);
   put_matrix(&w, d->intra_matrix, mpeg2_default_intra, 16);
   put_matrix(&w, d->non_intra_matrix, NULL, 16);
   put_bits(&w, 2, 0);
   while (w.bits & 7)
      put_bits(&w, 1, 0);
   return w.bits >> 3;
}

/* Exp-Golomb reader over a NAL payload, skipping emulation prevention */
struct bitr {
   const uint8_t *p, *end;
   unsigned zeros, cur, left;
};

static int
get_bit(struct bitr *r)
{
   if (!r->left) {
      if (r->p >= r->end)
         return 0;
      if (r->zeros >= 2 && *r->p == 3) {
         r->p++;
         r->zeros = 0;
         if (r->p >= r->end)
            return 0;
      }
      r->cur = *r->p++;
      r->zeros = r->cur ? 0 : r->zeros + 1;
      r->left = 8;
   }
   return (r->cur >> --r->left) & 1;
}

static unsigned
get_ue(struct bitr *r)
{
   unsigned n = 0, i, v = 0;

   while (!get_bit(r) && n < 31)
      n++;
   for (i = 0; i < n; i++)
      v = (v << 1) | get_bit(r);
   return (1u << n) - 1 + v;
}


struct nv30_spe_decoder;

/* a decoded picture: its copy for the RSX, queued on an SPE */
struct spe_fence {
   struct spe_surface *surf;
   void *copy;
   struct nv30_spe_decoder *dec;
};

static void
spe_fence_finish(AVCodecContext *avctx, struct spe_fence *f)
{
   if (!f->copy)
      return;
   if (av.copy_finish(avctx, f->copy, NULL) < 0)
      fprintf(stderr, "ps3rsx: SPE copy of a decoded picture failed\n");
   f->copy = NULL;
}

struct nv30_spe_decoder {
   struct pipe_video_codec base;
   AVCodecContext *avctx;
   AVPacket *pkt;
   AVFrame *frame;
   struct spe_surface *target;          /* of the picture being decoded */
   bool target_used;
   uint8_t *au;                         /* the access unit */
   unsigned au_size, au_alloc;
   uint8_t sps_nal[4096], pps_nal[4096];
   unsigned sps_len, pps_len;
   struct spe_fence *last;              /* of the picture decoded last */
   enum pipe_video_format format;
   struct spe_sync *sync;
   unsigned seq_width, seq_height;      /* MPEG-2: of the sequence header sent */
   unsigned temporal_reference;
   struct spe_surface *field_target;    /* of a first field (picture) decoded */
   bool field_bottom;
};

/* a field picture completing the frame of the field decoded before keeps
 * the frame libavcodec allocated then: what it allocates now (a gray frame
 * standing in for a missing reference) must not take the target */
static void
spe_second_field(struct nv30_spe_decoder *dec, bool field, bool bottom)
{
   if (field && dec->field_target == dec->target && dec->field_bottom != bottom) {
      dec->target_used = true;
      dec->field_target = NULL;
   } else {
      dec->field_target = field ? dec->target : NULL;
      dec->field_bottom = bottom;
   }
}

static bool
au_append(struct nv30_spe_decoder *dec, const void *data, unsigned size)
{
   if (dec->au_size + size + AV_INPUT_BUFFER_PADDING_SIZE > dec->au_alloc) {
      unsigned n = MAX2(dec->au_alloc * 2, dec->au_size + size + AV_INPUT_BUFFER_PADDING_SIZE);
      uint8_t *p = realloc(dec->au, n);

      if (!p)
         return false;
      dec->au = p;
      dec->au_alloc = n;
   }
   memcpy(dec->au + dec->au_size, data, size);
   dec->au_size += size;
   return true;
}

static void
spe_frame_free(void *opaque, uint8_t *data)
{
   spe_surface_unref(opaque);
}

/* a frame outside the surfaces (a gray frame standing in for a missing
 * reference, H.264 frame num gaps): the surfaces' geometry, the decoders
 * require one stride */
static int
spe_private_buffer(AVFrame *frame)
{
   const unsigned w = align(frame->width, 32), h = align(frame->height, 32);
   const int pitch[3] = { align(w, 64), align(w >> 1, 64), align(w >> 1, 64) };
   const unsigned rows[3] = { h, h >> 1, h >> 1 };
   size_t size = 0;
   unsigned i;

   for (i = 0; i < 3; i++)
      size += (size_t)pitch[i] * rows[i];
   frame->buf[0] = av.buffer_alloc(size);
   if (!frame->buf[0])
      return AVERROR(ENOMEM);
   for (i = 0, size = 0; i < 3; i++) {
      frame->data[i] = frame->buf[0]->data + size;
      frame->linesize[i] = pitch[i];
      size += (size_t)pitch[i] * rows[i];
   }
   return 0;
}

/* the picture into the VA target surface, other frames into own buffers */
static int
spe_get_buffer2(AVCodecContext *avctx, AVFrame *frame, int flags)
{
   struct nv30_spe_decoder *dec = avctx->opaque;
   struct spe_surface *s = dec->target;
   unsigned i;

   if (frame->format != AV_PIX_FMT_YUV420P)
      return av.default_get_buffer2(avctx, frame, flags);
   if (!s || dec->target_used ||
       (unsigned)frame->width > s->width || (unsigned)frame->height > s->rows[0])
      return spe_private_buffer(frame);

   for (i = 0; i < 3; i++) {
      frame->data[i] = s->map[i];
      frame->linesize[i] = s->pitch[i];
   }
   if (dec->target->vl->buffer_format == PIPE_FORMAT_YV12) {
      frame->data[1] = s->map[2];
      frame->data[2] = s->map[1];
   }
   frame->buf[0] = av.buffer_create(s->xdr, s->pitch[0] * s->rows[0], spe_frame_free, s, 0);
   if (!frame->buf[0])
      return AVERROR(ENOMEM);
   s->refs++;
   if (s->sync != dec->sync) {
      spe_sync_unref(&s->sync);
      s->sync = dec->sync;
      s->sync->refs++;
   }
   dec->target_used = true;
   return 0;
}

static void
spe_decoder_destroy(struct pipe_video_codec *codec)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;

   dec->sync->avctx = NULL;
   spe_sync_unref(&dec->sync);
   av.free_context(&dec->avctx);
   av.packet_free(&dec->pkt);
   av.frame_free(&dec->frame);
   free(dec->au);
   FREE(dec);
}

static void
spe_begin_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                struct pipe_picture_desc *picture)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;

   dec->target = spe_surface(target);
   dec->target_used = false;
   dec->au_size = 0;
}

static void
spe_decode_bitstream(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                     struct pipe_picture_desc *picture, unsigned num_buffers,
                     const void *const *buffers, const unsigned *sizes)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;
   unsigned i;

   for (i = 0; i < num_buffers; i++)
      au_append(dec, buffers[i], sizes[i]);
}

/* the pic_parameter_set_id of the first slice NAL unit of the access unit */
static int
first_slice_pps_id(const uint8_t *p, unsigned size)
{
   unsigned i;

   for (i = 0; i + 4 < size; i++) {
      if (p[i] || p[i + 1] || p[i + 2] != 1)
         continue;
      if ((p[i + 3] & 0x1f) == 1 || (p[i + 3] & 0x1f) == 5) {
         struct bitr r = { p + i + 4, p + size, 0, 0, 0 };

         get_ue(&r);                    /* first_mb_in_slice */
         get_ue(&r);                    /* slice_type */
         return get_ue(&r);
      }
   }
   return -1;
}

/* the access unit to the decoder, its frames (in the application's output
 * order) dropped */
static void
spe_decode_au(struct nv30_spe_decoder *dec)
{
   int ret;

   memset(dec->au + dec->au_size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
   dec->pkt->data = dec->au;
   dec->pkt->size = dec->au_size;
   ret = av.send_packet(dec->avctx, dec->pkt);
   dec->pkt->data = NULL;
   dec->pkt->size = 0;
   while (av.receive_frame(dec->avctx, dec->frame) >= 0)
      av.frame_unref(dec->frame);
   if (ret < 0 && ret != AVERROR(EAGAIN))
      fprintf(stderr, "ps3rsx: SPE decode failed: %d\n", ret);
}

/* MPEG-2: the SPEs decode the picture (or field) synchronously, then copy
 * it for the RSX */
static int
spe_end_frame_mpeg2(struct nv30_spe_decoder *dec, struct pipe_picture_desc *picture)
{
   const struct pipe_mpeg12_picture_desc *desc = (const struct pipe_mpeg12_picture_desc *)picture;
   const unsigned w = dec->base.width, h = dec->base.height;
   uint8_t head[512];
   unsigned n = 0, slices = dec->au_size;
   struct spe_surface *t = dec->target;

   if (w != dec->seq_width || h != dec->seq_height) {
      n = build_mpeg2_sequence(head, sizeof(head), w, h);
      dec->seq_width = w;
      dec->seq_height = h;
   }
   if (desc->picture_coding_type == 1 || desc->picture_coding_type == 2)
      dec->temporal_reference++;
   n += build_mpeg2_picture(head + n, sizeof(head) - n, desc, dec->temporal_reference);
   if (!au_append(dec, head, n))
      return -1;
   memmove(dec->au + n, dec->au, slices);
   memcpy(dec->au, head, n);
   spe_second_field(dec, desc->picture_structure != 3, desc->picture_structure == 2);
   spe_decode_au(dec);

   if (t && av.m2_copy(dec->avctx, t->map, t->pitch, t->vram, t->vram_pitch, t->width, t->rows[0]) < 0)
      fprintf(stderr, "ps3rsx: SPE copy of a decoded picture failed\n");
   if (picture->out_fence)
      *picture->out_fence = NULL;
   dec->target = NULL;
   return 0;
}

static int
spe_end_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
              struct pipe_picture_desc *picture)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;
   struct pipe_h264_picture_desc *desc = (struct pipe_h264_picture_desc *)picture;
   uint8_t sps[4096], pps[4096];
   unsigned sps_len, pps_len, head = 0;
   int pps_id;

   if (!dec->au_size)
      return 0;
   if (dec->format == PIPE_VIDEO_FORMAT_MPEG12)
      return spe_end_frame_mpeg2(dec, picture);
   pps_id = first_slice_pps_id(dec->au, dec->au_size);
   if (pps_id < 0)
      return 0;

   /* the parameter sets when they change, ahead of the slices */
   sps_len = build_sps(sps, desc);
   pps_len = build_pps(pps, desc, pps_id);
   if (sps_len != dec->sps_len || memcmp(sps, dec->sps_nal, sps_len)) {
      memcpy(dec->sps_nal, sps, sps_len);
      dec->sps_len = sps_len;
      dec->pps_len = 0;
      head += sps_len;
   }
   if (pps_len != dec->pps_len || memcmp(pps, dec->pps_nal, pps_len)) {
      memcpy(dec->pps_nal, pps, pps_len);
      dec->pps_len = pps_len;
      head += pps_len;
   }
   if (head) {
      unsigned n = dec->au_size;

      if (!au_append(dec, dec->au, 0) || !au_append(dec, sps, head))
         return -1;
      memmove(dec->au + head, dec->au, n);
      if (head > pps_len) {
         memcpy(dec->au, sps, sps_len);
         memcpy(dec->au + sps_len, pps, pps_len);
      } else {
         memcpy(dec->au, pps, pps_len);
      }
      dec->au_size = n + head;
   }
   spe_second_field(dec, desc->field_pic_flag, desc->bottom_field_flag);
   spe_decode_au(dec);

   /* the picture before complete for the RSX: an application displaying
    * surfaces without syncing them (implicit sync) only ever shows the
    * newest picture early, and with B frames reordered not even that */
   if (dec->last) {
      spe_fence_finish(dec->avctx, dec->last);
      dec->last = NULL;
   }

   if (picture->out_fence && dec->target) {
      struct spe_fence *f = CALLOC_STRUCT(spe_fence);

      if (f) {
         struct spe_surface *t = dec->target;

         f->surf = t;
         f->dec = dec;
         t->refs++;
         dec->last = f;
         /* after the picture's loop filter on the same SPE */
         f->copy = av.copy_start(dec->avctx, t->map, t->pitch, t->vram, t->vram_pitch, t->width, t->rows[0]);
         if (!f->copy)
            fprintf(stderr, "ps3rsx: no SPE copy of a decoded picture\n");
      }
      *picture->out_fence = (struct pipe_fence_handle *)f;
   }
   dec->target = NULL;
   return 0;
}

static void
spe_flush(struct pipe_video_codec *codec)
{
}

static int
spe_fence_wait(struct pipe_video_codec *codec, struct pipe_fence_handle *fence, uint64_t timeout)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;
   struct spe_fence *f = (struct spe_fence *)fence;

   /* the picture's copy for the RSX done: the picture complete */
   if (f && f->copy) {
      spe_fence_finish(dec->avctx, f);
      av.wait_data(dec->avctx, f->surf->map[0]);
   }
   return 1;
}

static void
spe_destroy_fence(struct pipe_video_codec *codec, struct pipe_fence_handle *fence)
{
   struct nv30_spe_decoder *dec = (struct nv30_spe_decoder *)codec;
   struct spe_fence *f = (struct spe_fence *)fence;

   if (!f)
      return;
   spe_fence_finish(dec->avctx, f);
   if (dec->last == f)
      dec->last = NULL;
   spe_surface_unref(f->surf);
   FREE(f);
}

/* deinterlacing on the SPEs (FFmpeg's bwdif): from the surfaces' planes in
 * XDR into the target's copy for the RSX; everything else, and frames not
 * fitting, falls back to the GPU compositor (vl_proc) */
struct nv30_spe_proc {
   struct pipe_video_codec base;
   void *bwdif;
   struct spe_surface *target;
};

/* a picture decoded into the surface complete (H.264 on the SPEs) */
static void
spe_surface_sync(struct spe_surface *s)
{
   if (s->sync && s->sync->avctx)
      av.wait_data(s->sync->avctx, s->map[0]);
}

static void
spe_proc_destroy(struct pipe_video_codec *codec)
{
   struct nv30_spe_proc *proc = (struct nv30_spe_proc *)codec;

   if (proc->bwdif)
      av.bw_free(proc->bwdif);
   FREE(proc);
}

static void
spe_proc_begin_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                     struct pipe_picture_desc *picture)
{
   ((struct nv30_spe_proc *)codec)->target = spe_surface(target);
}

static bool
spe_same_frame(const struct spe_surface *a, const struct spe_surface *b)
{
   return a && b && a->vl->buffer_format == b->vl->buffer_format &&
          a->vl->width == b->vl->width && a->vl->height == b->vl->height;
}

static int
spe_proc_process_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *source,
                       const struct pipe_vpp_desc *vpp)
{
   struct nv30_spe_proc *proc = (struct nv30_spe_proc *)codec;
   struct spe_surface *cur = spe_surface(source), *t = proc->target, *prev, *next;
   const struct u_rect *src = &vpp->src_region, *dst = &vpp->dst_region;
   const uint8_t *p[3], *c[3], *n[3];
   unsigned i;

   /* a whole frame of the same size and format, else the compositor */
   if (!vpp->deint.valid || !spe_same_frame(cur, t) || memcmp(src, dst, sizeof(*src)) ||
       src->x0 || src->y0 || src->x1 != (int)cur->vl->width || src->y1 != (int)cur->vl->height ||
       vpp->orientation)
      return -1;
   prev = spe_surface(vpp->deint.prev);
   next = spe_surface(vpp->deint.next);
   if (!spe_same_frame(prev, cur))
      prev = cur;
   if (!spe_same_frame(next, cur))
      next = cur;
   if (!proc->bwdif) {
      const char *e = getenv("PS3RSX_DEINT_SPES");

      proc->bwdif = av.bw_alloc(e ? atoi(e) : 2);
      if (!proc->bwdif)
         return -1;
   }
   spe_surface_sync(prev);
   spe_surface_sync(cur);
   spe_surface_sync(next);
   for (i = 0; i < 3; i++) {
      p[i] = prev->map[i];
      c[i] = cur->map[i];
      n[i] = next->map[i];
   }
   /* the field kept: interpolated are the other rows */
   return av.bw_yuv420(proc->bwdif, t->vram, t->vram_pitch, p, c, n, cur->pitch,
                       cur->vl->width, cur->vl->height, vpp->deint.bottom_field,
                       !vpp->deint.bottom_field_first, vpp->deint.spatial_only) < 0 ? -1 : 0;
}

static int
spe_proc_end_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                   struct pipe_picture_desc *picture)
{
   /* done when process_frame returns */
   if (picture->out_fence)
      *picture->out_fence = NULL;
   return 0;
}

static struct pipe_video_codec *
nv30_spe_create_processor(struct pipe_context *pipe, const struct pipe_video_codec *templ)
{
   struct nv30_spe_proc *proc;

   if (!spe_load_avfilter() || !(proc = CALLOC_STRUCT(nv30_spe_proc)))
      return NULL;
   proc->base = *templ;
   proc->base.context = pipe;
   proc->base.destroy = spe_proc_destroy;
   proc->base.begin_frame = spe_proc_begin_frame;
   proc->base.process_frame = spe_proc_process_frame;
   proc->base.end_frame = spe_proc_end_frame;
   return &proc->base;
}

/* slice SPEs: H.264 5 plus its loop filter SPE; MPEG-2 4, leaving 2 for
 * deinterlacing */
static int
spe_count(enum pipe_video_format format)
{
   const char *e = getenv("PS3RSX_VIDEO_SPES");

   return e ? atoi(e) : format == PIPE_VIDEO_FORMAT_MPEG12 ? 4 : 5;
}

static struct pipe_video_codec *
nv30_spe_create_processor(struct pipe_context *pipe, const struct pipe_video_codec *templ);

struct pipe_video_codec *
nv30_spe_create_decoder(struct pipe_context *pipe, const struct pipe_video_codec *templ)
{
   const enum pipe_video_format format = u_reduce_video_profile(templ->profile);
   struct nv30_spe_decoder *dec;
   const AVCodec *codec;
   AVDictionary *opts = NULL;
   char n[16];

   if (templ->entrypoint == PIPE_VIDEO_ENTRYPOINT_PROCESSING)
      return nv30_spe_create_processor(pipe, templ);
   if ((format != PIPE_VIDEO_FORMAT_MPEG4_AVC && format != PIPE_VIDEO_FORMAT_MPEG12) ||
       templ->entrypoint != PIPE_VIDEO_ENTRYPOINT_BITSTREAM || !spe_load_avcodec())
      return NULL;
   codec = av.find_decoder(format == PIPE_VIDEO_FORMAT_MPEG12 ? AV_CODEC_ID_MPEG2VIDEO : AV_CODEC_ID_H264);
   dec = CALLOC_STRUCT(nv30_spe_decoder);
   if (!codec || !dec || !(dec->sync = CALLOC_STRUCT(spe_sync)))
      goto fail;
   dec->format = format;
   dec->base = *templ;
   dec->base.context = pipe;
   dec->base.destroy = spe_decoder_destroy;
   dec->base.begin_frame = spe_begin_frame;
   dec->base.decode_bitstream = spe_decode_bitstream;
   dec->base.end_frame = spe_end_frame;
   dec->base.flush = spe_flush;
   dec->base.fence_wait = spe_fence_wait;
   dec->base.destroy_fence = spe_destroy_fence;

   dec->avctx = av.alloc_context3(codec);
   dec->pkt = av.packet_alloc();
   dec->frame = av.frame_alloc();
   if (!dec->avctx || !dec->pkt || !dec->frame)
      goto fail;
   dec->avctx->opaque = dec;
   dec->avctx->get_buffer2 = spe_get_buffer2;
   dec->avctx->thread_count = 1;
   /* the application sees every picture, intact or not */
   dec->avctx->flags |= AV_CODEC_FLAG_OUTPUT_CORRUPT;
   snprintf(n, sizeof(n), "%d", spe_count(format));
   av.dict_set(&opts, "spe", n, 0);
   if (av.open2(dec->avctx, codec, &opts) < 0) {
      av.dict_free(&opts);
      goto fail;
   }
   av.dict_free(&opts);
   dec->sync->refs = 1;
   dec->sync->avctx = dec->avctx;
   return &dec->base;

fail:
   if (dec) {
      if (dec->avctx)
         av.free_context(&dec->avctx);
      if (dec->pkt)
         av.packet_free(&dec->pkt);
      if (dec->frame)
         av.frame_free(&dec->frame);
      FREE(dec->sync);
      FREE(dec);
   }
   return NULL;
}

bool
nv30_spe_video_available(void)
{
   return spe_load_avcodec();
}

static bool
nv30_spe_deint_available(void)
{
   return spe_load_avfilter();
}

#else

struct pipe_video_codec *
nv30_spe_create_decoder(struct pipe_context *pipe, const struct pipe_video_codec *templ)
{
   return NULL;
}

bool
nv30_spe_video_available(void)
{
   return false;
}

static bool
nv30_spe_deint_available(void)
{
   return false;
}

#endif

static int
nv30_spe_get_video_param(struct pipe_screen *pscreen, enum pipe_video_profile profile,
                         enum pipe_video_entrypoint entrypoint, enum pipe_video_cap param)
{
   const bool decode = entrypoint == PIPE_VIDEO_ENTRYPOINT_BITSTREAM &&
                       (profile == PIPE_VIDEO_PROFILE_MPEG4_AVC_CONSTRAINED_BASELINE ||
                        profile == PIPE_VIDEO_PROFILE_MPEG4_AVC_MAIN ||
                        profile == PIPE_VIDEO_PROFILE_MPEG4_AVC_HIGH ||
                        profile == PIPE_VIDEO_PROFILE_MPEG2_SIMPLE ||
                        profile == PIPE_VIDEO_PROFILE_MPEG2_MAIN);
   const bool proc = entrypoint == PIPE_VIDEO_ENTRYPOINT_PROCESSING;

   switch (param) {
   case PIPE_VIDEO_CAP_SUPPORTED:
      return (decode && nv30_spe_video_available()) || (proc && nv30_spe_deint_available());
   case PIPE_VIDEO_CAP_MAX_WIDTH:
      return 1920;
   case PIPE_VIDEO_CAP_MAX_HEIGHT:
      return 1088;
   case PIPE_VIDEO_CAP_SUPPORTS_PROGRESSIVE:
      return 1;
   /* the decoder writes every pixel; the surfaces are no render targets */
   case PIPE_VIDEO_CAP_SKIP_CLEAR_SURFACE:
      return 1;
   case PIPE_VIDEO_CAP_VPP_DEINTERLACE:
      return proc && nv30_spe_deint_available();
   /* the compositor (the fallback) limits, the RSX's texture size */
   case PIPE_VIDEO_CAP_VPP_MAX_INPUT_WIDTH:
   case PIPE_VIDEO_CAP_VPP_MAX_INPUT_HEIGHT:
   case PIPE_VIDEO_CAP_VPP_MAX_OUTPUT_WIDTH:
   case PIPE_VIDEO_CAP_VPP_MAX_OUTPUT_HEIGHT:
      return proc ? 4096 : 0;
   case PIPE_VIDEO_CAP_VPP_MIN_INPUT_WIDTH:
   case PIPE_VIDEO_CAP_VPP_MIN_INPUT_HEIGHT:
   case PIPE_VIDEO_CAP_VPP_MIN_OUTPUT_WIDTH:
   case PIPE_VIDEO_CAP_VPP_MIN_OUTPUT_HEIGHT:
      return proc ? 16 : 0;
   default:
      return 0;
   }
}

static bool
nv30_spe_is_video_format_supported(struct pipe_screen *pscreen, enum pipe_format format,
                                   enum pipe_video_profile profile,
                                   enum pipe_video_entrypoint entrypoint)
{
   if (profile == PIPE_VIDEO_PROFILE_UNKNOWN)
      return vl_video_buffer_is_format_supported(pscreen, format, profile, entrypoint);
   return format == PIPE_FORMAT_IYUV || format == PIPE_FORMAT_YV12;
}

void
nv30_spe_screen_init_video(struct pipe_screen *pscreen)
{
   pscreen->get_video_param = nv30_spe_get_video_param;
   pscreen->is_video_format_supported = nv30_spe_is_video_format_supported;
}

void
nv30_spe_context_init_video(struct pipe_context *pipe)
{
   pipe->create_video_codec = nv30_spe_create_decoder;
   pipe->create_video_buffer = nv30_spe_video_buffer_create;
}
