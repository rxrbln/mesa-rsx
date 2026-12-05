/*
 * PS3 RSX: AV1 decoding on the Cell SPEs for the Gallium video API (VA-API)
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 *
 * dav1d decodes on the SPEs (its PS3 build with Dav1dSettings.n_spe, loaded
 * at run time). VA-API hands over the parsed frame header and the tile data,
 * which are coded back into OBUs. VA-API does not tell which reference slots
 * a frame refreshes, the next frame's reference map shows it: the frame
 * headers code no refresh (Dav1dSettings.deferred_refresh), and once the next
 * frame's map is known dav1d_refresh_frame() stores the frame in a slot of
 * dav1d's that no surface of the map occupies. The frames reference dav1d's
 * slots, found by surface and the surface's decode count.
 */

#include <dlfcn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pipe/p_video_codec.h"
#include "pipe/p_video_state.h"
#include "util/u_atomic.h"
#include "util/u_math.h"
#include "util/u_memory.h"
#include "util/u_video.h"
#include "util/format/u_format.h"

#include "nv30/nv30_video_spe_priv.h"

#if __has_include(<dav1d/dav1d.h>)
#include <dav1d/dav1d.h>
#endif

#ifdef DAV1D_HAVE_SPE

enum { AV1_KEY, AV1_INTER, AV1_INTRA_ONLY, AV1_SWITCH };
enum { OBU_SEQ = 1, OBU_TD = 2, OBU_FRAME_HEADER = 3, OBU_TILE_GROUP = 4 };

static const int32_t gm_default[6] = { 0, 0, 1 << 16, 0, 0, 1 << 16 };

#define STR2(x) #x
#define STR(x) STR2(x)

/* libdav1d, the PS3 build (dav1d_refresh_frame) */
static struct {
   bool tried, ok;
   void (*default_settings)(Dav1dSettings *);
   int (*open)(Dav1dContext **, const Dav1dSettings *);
   void (*close)(Dav1dContext **);
   int (*send_data)(Dav1dContext *, Dav1dData *);
   int (*get_picture)(Dav1dContext *, Dav1dPicture *);
   void (*picture_unref)(Dav1dPicture *);
   int (*apply_grain)(Dav1dContext *, Dav1dPicture *, const Dav1dPicture *);
   int (*refresh_frame)(Dav1dContext *, unsigned);
   int (*data_wrap)(Dav1dData *, const uint8_t *, size_t,
                    void (*)(const uint8_t *, void *), void *);
   int (*data_wrap_user_data)(Dav1dData *, const uint8_t *,
                              void (*)(const uint8_t *, void *), void *);
   void (*data_unref)(Dav1dData *);
} d1;

static bool
av1_load(void)
{
   const char *path = getenv("PS3RSX_DAV1D");
   void *lib;

   if (d1.tried)
      return d1.ok;
   d1.tried = true;
   lib = dlopen(path ? path : "libdav1d.so." STR(DAV1D_API_VERSION_MAJOR), RTLD_NOW | RTLD_LOCAL);
   if (!lib)
      return false;
#define SYM(field, name) if (!(*(void **)&d1.field = dlsym(lib, name))) return false
   SYM(default_settings, "dav1d_default_settings");
   SYM(open, "dav1d_open");
   SYM(close, "dav1d_close");
   SYM(send_data, "dav1d_send_data");
   SYM(get_picture, "dav1d_get_picture");
   SYM(picture_unref, "dav1d_picture_unref");
   SYM(apply_grain, "dav1d_apply_grain");
   SYM(refresh_frame, "dav1d_refresh_frame");
   SYM(data_wrap, "dav1d_data_wrap");
   SYM(data_wrap_user_data, "dav1d_data_wrap_user_data");
   SYM(data_unref, "dav1d_data_unref");
#undef SYM
   d1.ok = true;
   return true;
}

/* OBU writer, MSB first */
struct obuw {
   uint8_t *buf;
   size_t size, alloc;
   unsigned acc, nacc;
   bool oom;
};

static void
w_bytes(struct obuw *w, const void *data, size_t n)
{
   if (w->size + n > w->alloc) {
      const size_t a = MAX2(w->alloc * 2, w->size + n + 256);
      uint8_t *p = realloc(w->buf, a);

      if (!p) {
         w->oom = true;
         return;
      }
      w->buf = p;
      w->alloc = a;
   }
   memcpy(w->buf + w->size, data, n);
   w->size += n;
}

static void
w_bits(struct obuw *w, unsigned n, uint32_t v)
{
   while (n--) {
      w->acc = (w->acc << 1) | ((v >> n) & 1);
      if (++w->nacc == 8) {
         const uint8_t b = w->acc;

         w_bytes(w, &b, 1);
         w->acc = w->nacc = 0;
      }
   }
}

static void
w_su(struct obuw *w, unsigned n, int v)
{
   w_bits(w, n, (uint32_t)v & ((1u << n) - 1));
}

static void
w_align(struct obuw *w)
{
   while (w->nacc)
      w_bits(w, 1, 0);
}

static void
w_trailing(struct obuw *w)
{
   w_bits(w, 1, 1);
   w_align(w);
}

static void
w_le(struct obuw *w, unsigned n, uint32_t v)
{
   for (unsigned i = 0; i < n; i++)
      w_bits(w, 8, v >> (8 * i));
}

static void
w_leb128(struct obuw *w, size_t v)
{
   do {
      uint8_t b = v & 0x7f;

      v >>= 7;
      if (v)
         b |= 0x80;
      w_bytes(w, &b, 1);
   } while (v);
}

/* ns(n) */
static void
w_ns(struct obuw *w, uint32_t n, uint32_t v)
{
   const unsigned bits = util_logbase2(n) + 1;
   const uint32_t m = (1u << bits) - n;

   if (v < m) {
      w_bits(w, bits - 1, v);
   } else {
      w_bits(w, bits - 1, (v + m) >> 1);
      w_bits(w, 1, (v + m) & 1);
   }
}

static void
w_subexp(struct obuw *w, unsigned num_syms, unsigned v)
{
   unsigned i = 0, mk = 0;

   for (;;) {
      const unsigned b2 = i ? 3 + i - 1 : 3, a = 1u << b2;

      if (num_syms <= mk + 3 * a) {
         w_ns(w, num_syms - mk, v - mk);
         return;
      }
      if (v < mk + a) {
         w_bits(w, 1, 0);
         w_bits(w, b2, v - mk);
         return;
      }
      w_bits(w, 1, 1);
      i++;
      mk += a;
   }
}

/* the inverse of the spec's inverse_recenter() */
static unsigned
recenter(unsigned r, unsigned x)
{
   if (x > 2 * r)
      return x;
   if (x >= r)
      return (x - r) << 1;
   return ((r - x) << 1) - 1;
}

/* x as decode_signed_subexp_with_ref(low, high, r) reads it */
static void
w_signed_subexp_with_ref(struct obuw *w, int low, int high, int r, int x)
{
   const unsigned n = high - low, rr = r - low, u = x - low;

   if ((rr << 1) <= n)
      w_subexp(w, n, recenter(rr, u));
   else
      w_subexp(w, n, recenter(n - 1 - rr, n - 1 - u));
}

static void
w_obu(struct obuw *out, unsigned type, const struct obuw *payload)
{
   const uint8_t h = type << 3 | 2;     /* obu_has_size_field */

   w_bytes(out, &h, 1);
   w_leb128(out, payload->size);
   w_bytes(out, payload->buf, payload->size);
}

#define PP(d) (&(d)->picture_parameter)

/* sequence header: what VA-API passes, every frame level tool allowed */
static void
av1_seq_header(struct obuw *w, const struct pipe_av1_picture_desc *d, unsigned max_w, unsigned max_h)
{
   const __typeof__(d->picture_parameter.seq_info_fields) *s = &PP(d)->seq_info_fields;
   /* identity is 4:4:4 only */
   const unsigned mc = PP(d)->matrix_coefficients ? PP(d)->matrix_coefficients : 2;

   w_bits(w, 3, 0);                     /* seq_profile: main */
   w_bits(w, 1, 0);                     /* still_picture */
   w_bits(w, 1, 0);                     /* reduced_still_picture_header */
   w_bits(w, 1, 0);                     /* timing_info_present_flag */
   w_bits(w, 1, 0);                     /* initial_display_delay_present_flag */
   w_bits(w, 5, 0);                     /* operating_points_cnt_minus_1 */
   w_bits(w, 12, 0);                    /* operating_point_idc[0] */
   w_bits(w, 5, 31);                    /* seq_level_idx[0]: no limits */
   w_bits(w, 1, 0);                     /* seq_tier[0] */
   w_bits(w, 4, 15);                    /* frame_width_bits_minus_1 */
   w_bits(w, 4, 15);
   w_bits(w, 16, max_w - 1);
   w_bits(w, 16, max_h - 1);
   w_bits(w, 1, 0);                     /* frame_id_numbers_present_flag */
   w_bits(w, 1, s->use_128x128_superblock);
   w_bits(w, 1, s->enable_filter_intra);
   w_bits(w, 1, s->enable_intra_edge_filter);
   w_bits(w, 1, s->enable_interintra_compound);
   w_bits(w, 1, s->enable_masked_compound);
   w_bits(w, 1, 1);                     /* enable_warped_motion */
   w_bits(w, 1, s->enable_dual_filter);
   w_bits(w, 1, s->enable_order_hint);
   if (s->enable_order_hint) {
      w_bits(w, 1, s->enable_jnt_comp);
      w_bits(w, 1, 1);                  /* enable_ref_frame_mvs */
   }
   w_bits(w, 1, 1);                     /* seq_choose_screen_content_tools */
   w_bits(w, 1, 1);                     /* seq_choose_integer_mv */
   if (s->enable_order_hint)
      w_bits(w, 3, PP(d)->order_hint_bits_minus_1);
   w_bits(w, 1, 1);                     /* enable_superres */
   w_bits(w, 1, s->enable_cdef);
   w_bits(w, 1, 1);                     /* enable_restoration */
   w_bits(w, 1, 0);                     /* high_bitdepth */
   w_bits(w, 1, s->mono_chrome);
   w_bits(w, 1, 1);                     /* color_description_present_flag */
   w_bits(w, 8, 2);                     /* color_primaries: unspecified */
   w_bits(w, 8, 2);                     /* transfer_characteristics */
   w_bits(w, 8, mc);
   w_bits(w, 1, 0);                     /* color_range */
   if (!s->mono_chrome) {
      w_bits(w, 2, 0);                  /* chroma_sample_position */
      w_bits(w, 1, 1);                  /* separate_uv_delta_q */
   }
   w_bits(w, 1, s->film_grain_params_present);
   w_trailing(w);
}

/* what the frame header codes beyond the VA-API state: dav1d's slots */
struct av1_hdr {
   const struct pipe_av1_picture_desc *d;
   uint8_t ref_idx[7];                  /* dav1d slots */
   uint8_t ref_hint[7];                 /* their order hints */
   uint8_t slot_hint[8];
   int32_t prev_gm[7][6];               /* of the primary reference frame */
   unsigned refresh;
};

static unsigned
tile_log2(unsigned blk, unsigned target)
{
   unsigned k = 0;

   while ((blk << k) < target)
      k++;
   return k;
}

static int
rel_dist(unsigned bits, int a, int b)
{
   const int m = bits ? 1 << (bits - 1) : 0, diff = a - b;

   return bits ? (diff & (m - 1)) - (diff & m) : 0;
}

static bool
av1_tile_info(struct obuw *w, const struct pipe_av1_picture_desc *d, unsigned frame_w, unsigned frame_h)
{
   const __typeof__(d->picture_parameter) *p = PP(d);
   const unsigned sb_shift = p->seq_info_fields.use_128x128_superblock ? 5 : 4, sb_size = sb_shift + 2;
   const unsigned mi_cols = 2 * ((frame_w + 7) >> 3), mi_rows = 2 * ((frame_h + 7) >> 3);
   const unsigned sb_cols = (mi_cols + (1 << sb_shift) - 1) >> sb_shift;
   const unsigned sb_rows = (mi_rows + (1 << sb_shift) - 1) >> sb_shift;
   const unsigned max_w_sb = 4096 >> sb_size;
   const unsigned min_log2_cols = tile_log2(max_w_sb, sb_cols);
   const unsigned max_log2_cols = tile_log2(1, MIN2(sb_cols, 64));
   const unsigned max_log2_rows = tile_log2(1, MIN2(sb_rows, 64));
   const unsigned min_log2_tiles = MAX2(min_log2_cols,
                                        tile_log2((4096 * 2304) >> (2 * sb_size), sb_rows * sb_cols));
   unsigned cols_log2, rows_log2, i, start;

   w_bits(w, 1, p->pic_info_fields.uniform_tile_spacing_flag);
   if (p->pic_info_fields.uniform_tile_spacing_flag) {
      const unsigned want_c = util_logbase2_ceil(MAX2(p->tile_cols, 1));
      const unsigned want_r = util_logbase2_ceil(MAX2(p->tile_rows, 1));

      for (cols_log2 = min_log2_cols; cols_log2 < max_log2_cols; cols_log2++) {
         w_bits(w, 1, cols_log2 < want_c);
         if (cols_log2 >= want_c)
            break;
      }
      for (rows_log2 = MAX2((int)min_log2_tiles - (int)cols_log2, 0); rows_log2 < max_log2_rows; rows_log2++) {
         w_bits(w, 1, rows_log2 < want_r);
         if (rows_log2 >= want_r)
            break;
      }
   } else {
      unsigned widest = 0, max_area_sb, max_h_sb;

      for (i = 0, start = 0; start < sb_cols; i++) {
         const unsigned size = i < ARRAY_SIZE(p->width_in_sbs) ? p->width_in_sbs[i] : 0;

         if (!size || size > MIN2(sb_cols - start, max_w_sb))
            return false;
         w_ns(w, MIN2(sb_cols - start, max_w_sb), size - 1);
         widest = MAX2(widest, size);
         start += size;
      }
      cols_log2 = tile_log2(1, i);
      max_area_sb = min_log2_tiles ? (sb_rows * sb_cols) >> (min_log2_tiles + 1) : sb_rows * sb_cols;
      max_h_sb = MAX2(max_area_sb / widest, 1);
      for (i = 0, start = 0; start < sb_rows; i++) {
         const unsigned size = i < ARRAY_SIZE(p->height_in_sbs) ? p->height_in_sbs[i] : 0;

         if (!size || size > MIN2(sb_rows - start, max_h_sb))
            return false;
         w_ns(w, MIN2(sb_rows - start, max_h_sb), size - 1);
         start += size;
      }
      rows_log2 = tile_log2(1, i);
   }
   if (cols_log2 || rows_log2) {
      w_bits(w, cols_log2 + rows_log2, p->context_update_tile_id);
      w_bits(w, 2, 3);                  /* tile_size_bytes_minus_1: TileSizeBytes 4 */
   }
   return true;
}

static void
w_delta_q(struct obuw *w, int v)
{
   w_bits(w, 1, v != 0);
   if (v)
      w_su(w, 7, v);
}

/* read_global_param() */
static void
w_gm_param(struct obuw *w, unsigned type, unsigned idx, int32_t val, int32_t prev, bool hp)
{
   unsigned abs_bits = 12, prec_bits = 15;

   if (idx < 2) {
      abs_bits = type == 1 ? 9 - !hp : 12;
      prec_bits = type == 1 ? 3 - !hp : 6;
   }
   const unsigned prec_diff = 16 - prec_bits;
   const int round = idx % 3 == 2 ? 1 << 16 : 0;
   const int sub = idx % 3 == 2 ? 1 << prec_bits : 0;
   const int mx = 1 << abs_bits;

   w_signed_subexp_with_ref(w, -mx, mx + 1, (prev >> prec_diff) - sub, (val - round) >> prec_diff);
}

static bool
av1_frame_header(struct obuw *w, const struct av1_hdr *h)
{
   const struct pipe_av1_picture_desc *d = h->d;
   const __typeof__(d->picture_parameter) *p = PP(d);
   const __typeof__(p->pic_info_fields) *f = &p->pic_info_fields;
   const unsigned type = f->frame_type;
   const bool intra = type == AV1_KEY || type == AV1_INTRA_ONLY;
   const bool implied = type == AV1_SWITCH || (type == AV1_KEY && f->show_frame);
   const bool er = implied || f->error_resilient_mode;
   const unsigned hint_bits = p->seq_info_fields.enable_order_hint ? p->order_hint_bits_minus_1 + 1 : 0;
   const unsigned planes = p->seq_info_fields.mono_chrome ? 1 : 3;
   const bool ss420 = p->seq_info_fields.subsampling_x && p->seq_info_fields.subsampling_y;
   const unsigned primary = intra || er ? 7 : p->primary_ref_frame;
   const bool superres = f->use_superres;
   const unsigned frame_w = superres ? (p->frame_width * 8 + p->superres_scale_denominator / 2) /
                                       p->superres_scale_denominator : p->frame_width;
   const bool force_int_mv = !intra && f->allow_screen_content_tools && f->force_integer_mv;
   const bool hp = !force_int_mv && f->allow_high_precision_mv;
   const __typeof__(p->seg_info) *seg = &p->seg_info;
   bool lossless = true, skip_mode = false;
   unsigned i, j;

   w_bits(w, 1, 0);                     /* show_existing_frame */
   w_bits(w, 2, type);
   w_bits(w, 1, f->show_frame);
   if (!f->show_frame)
      w_bits(w, 1, f->showable_frame);
   if (!implied)
      w_bits(w, 1, f->error_resilient_mode);
   w_bits(w, 1, f->disable_cdf_update);
   w_bits(w, 1, f->allow_screen_content_tools);
   if (f->allow_screen_content_tools)
      w_bits(w, 1, f->force_integer_mv);
   if (type != AV1_SWITCH)
      w_bits(w, 1, 1);                  /* frame_size_override_flag */
   w_bits(w, hint_bits, p->order_hint);
   if (!intra && !er)
      w_bits(w, 3, p->primary_ref_frame);
   if (!implied)
      w_bits(w, 8, h->refresh);
   if ((!intra || (implied ? 0xff : h->refresh) != 0xff) && er && hint_bits) {
      for (i = 0; i < 8; i++)
         w_bits(w, hint_bits, h->slot_hint[i]);
   }
   if (!intra) {
      if (hint_bits)
         w_bits(w, 1, 0);               /* frame_refs_short_signaling */
      for (i = 0; i < 7; i++)
         w_bits(w, 3, h->ref_idx[i]);
      if (!er) {
         for (i = 0; i < 7; i++)
            w_bits(w, 1, 0);            /* found_ref */
      }
   }
   /* frame_size(), render_size() */
   w_bits(w, 16, p->frame_width - 1);
   w_bits(w, 16, p->frame_height - 1);
   w_bits(w, 1, superres);
   if (superres)
      w_bits(w, 3, p->superres_scale_denominator - 9);
   w_bits(w, 1, 0);                     /* render_and_frame_size_different */
   if (intra) {
      if (f->allow_screen_content_tools && !superres)
         w_bits(w, 1, f->allow_intrabc);
   } else {
      if (!force_int_mv)
         w_bits(w, 1, hp);
      w_bits(w, 1, p->interp_filter == 4);
      if (p->interp_filter != 4)
         w_bits(w, 2, p->interp_filter);
      w_bits(w, 1, f->is_motion_mode_switchable);
      if (!er && hint_bits)
         w_bits(w, 1, f->use_ref_frame_mvs);
   }
   if (!f->disable_cdf_update)
      w_bits(w, 1, f->disable_frame_end_update_cdf);
   if (!av1_tile_info(w, d, frame_w, p->frame_height))
      return false;

   /* quantization_params() */
   w_bits(w, 8, p->base_qindex);
   w_delta_q(w, p->y_dc_delta_q);
   if (planes > 1) {
      const bool diff = p->u_dc_delta_q != p->v_dc_delta_q || p->u_ac_delta_q != p->v_ac_delta_q;

      w_bits(w, 1, diff);
      w_delta_q(w, p->u_dc_delta_q);
      w_delta_q(w, p->u_ac_delta_q);
      if (diff) {
         w_delta_q(w, p->v_dc_delta_q);
         w_delta_q(w, p->v_ac_delta_q);
      }
   }
   w_bits(w, 1, p->qmatrix_fields.using_qmatrix);
   if (p->qmatrix_fields.using_qmatrix) {
      w_bits(w, 4, p->qmatrix_fields.qm_y);
      w_bits(w, 4, p->qmatrix_fields.qm_u);
      if (planes > 1)
         w_bits(w, 4, p->qmatrix_fields.qm_v);
   }

   /* segmentation_params(): the features in full */
   w_bits(w, 1, seg->segment_info_fields.enabled);
   if (seg->segment_info_fields.enabled) {
      static const uint8_t bits[8] = { 8, 6, 6, 6, 6, 3, 0, 0 };

      if (primary != 7) {
         w_bits(w, 1, seg->segment_info_fields.update_map);
         if (seg->segment_info_fields.update_map)
            w_bits(w, 1, seg->segment_info_fields.temporal_update);
         w_bits(w, 1, 1);               /* segmentation_update_data */
      }
      for (i = 0; i < 8; i++) {
         for (j = 0; j < 8; j++) {
            const bool on = seg->feature_mask[i] >> j & 1;

            w_bits(w, 1, on);
            if (on && bits[j]) {
               if (j < 5)
                  w_su(w, 1 + bits[j], seg->feature_data[i][j]);
               else
                  w_bits(w, bits[j], seg->feature_data[i][j]);
            }
         }
      }
   }

   /* delta_q_params(), delta_lf_params() */
   if (p->base_qindex)
      w_bits(w, 1, p->mode_control_fields.delta_q_present_flag);
   if (p->base_qindex && p->mode_control_fields.delta_q_present_flag) {
      w_bits(w, 2, p->mode_control_fields.log2_delta_q_res);
      if (!f->allow_intrabc)
         w_bits(w, 1, p->mode_control_fields.delta_lf_present_flag);
      if (!f->allow_intrabc && p->mode_control_fields.delta_lf_present_flag) {
         w_bits(w, 2, p->mode_control_fields.log2_delta_lf_res);
         w_bits(w, 1, p->mode_control_fields.delta_lf_multi);
      }
   }

   for (i = 0; i < 8; i++) {
      int q = p->base_qindex;

      if (seg->segment_info_fields.enabled && (seg->feature_mask[i] & 1))
         q = CLAMP(q + seg->feature_data[i][0], 0, 255);
      if (q || p->y_dc_delta_q || p->u_dc_delta_q || p->u_ac_delta_q ||
          p->v_dc_delta_q || p->v_ac_delta_q)
         lossless = false;
   }

   /* loop_filter_params(): the deltas in full */
   if (!lossless && !f->allow_intrabc) {
      w_bits(w, 6, p->filter_level[0]);
      w_bits(w, 6, p->filter_level[1]);
      if (planes > 1 && (p->filter_level[0] || p->filter_level[1])) {
         w_bits(w, 6, p->filter_level_u);
         w_bits(w, 6, p->filter_level_v);
      }
      w_bits(w, 3, p->loop_filter_info_fields.sharpness_level);
      w_bits(w, 1, p->loop_filter_info_fields.mode_ref_delta_enabled);
      if (p->loop_filter_info_fields.mode_ref_delta_enabled) {
         w_bits(w, 1, 1);               /* loop_filter_delta_update */
         for (i = 0; i < 8; i++) {
            w_bits(w, 1, 1);
            w_su(w, 7, p->ref_deltas[i]);
         }
         for (i = 0; i < 2; i++) {
            w_bits(w, 1, 1);
            w_su(w, 7, p->mode_deltas[i]);
         }
      }
   }

   /* cdef_params() */
   if (!lossless && !f->allow_intrabc && p->seq_info_fields.enable_cdef) {
      w_bits(w, 2, p->cdef_damping_minus_3);
      w_bits(w, 2, p->cdef_bits);
      for (i = 0; i < 1u << p->cdef_bits; i++) {
         w_bits(w, 4, p->cdef_y_strengths[i] >> 2);
         w_bits(w, 2, p->cdef_y_strengths[i] & 3);
         if (planes > 1) {
            w_bits(w, 4, p->cdef_uv_strengths[i] >> 2);
            w_bits(w, 2, p->cdef_uv_strengths[i] & 3);
         }
      }
   }

   /* lr_params(): VA-API has FrameRestorationType, coded is lr_type */
   if (!(lossless && !superres) && !f->allow_intrabc) {
      static const uint8_t lr_type[4] = { 0, 2, 3, 1 };
      const unsigned types[3] = {
         p->loop_restoration_fields.yframe_restoration_type,
         p->loop_restoration_fields.cbframe_restoration_type,
         p->loop_restoration_fields.crframe_restoration_type,
      };
      const unsigned shift = p->loop_restoration_fields.lr_unit_shift;
      bool uses = false, chroma = false;

      for (i = 0; i < planes; i++) {
         w_bits(w, 2, lr_type[types[i]]);
         uses |= types[i] != 0;
         chroma |= i && types[i];
      }
      if (uses) {
         if (p->seq_info_fields.use_128x128_superblock) {
            w_bits(w, 1, shift > 1);
         } else {
            w_bits(w, 1, shift > 0);
            if (shift)
               w_bits(w, 1, shift > 1);
         }
         if (ss420 && chroma)
            w_bits(w, 1, p->loop_restoration_fields.lr_uv_shift);
      }
   }

   if (!lossless)
      w_bits(w, 1, p->mode_control_fields.tx_mode == 2);
   if (!intra)
      w_bits(w, 1, p->mode_control_fields.reference_select);

   /* skip_mode_params(): skipModeAllowed from the references' order hints */
   if (!intra && p->mode_control_fields.reference_select && hint_bits) {
      int fwd = -1, bwd = -1, fwd_hint = 0, bwd_hint = 0, second = -1, second_hint = 0;

      for (i = 0; i < 7; i++) {
         const int r = h->ref_hint[i], dist = rel_dist(hint_bits, r, p->order_hint);

         if (dist < 0) {
            if (fwd < 0 || rel_dist(hint_bits, r, fwd_hint) > 0) {
               fwd = i;
               fwd_hint = r;
            }
         } else if (dist > 0) {
            if (bwd < 0 || rel_dist(hint_bits, r, bwd_hint) < 0) {
               bwd = i;
               bwd_hint = r;
            }
         }
      }
      if (fwd >= 0 && bwd < 0) {
         for (i = 0; i < 7; i++) {
            const int r = h->ref_hint[i];

            if (rel_dist(hint_bits, r, fwd_hint) < 0 &&
                (second < 0 || rel_dist(hint_bits, r, second_hint) > 0)) {
               second = i;
               second_hint = r;
            }
         }
      }
      skip_mode = fwd >= 0 && (bwd >= 0 || second >= 0);
   }
   if (skip_mode)
      w_bits(w, 1, p->mode_control_fields.skip_mode_present);

   if (!intra && !er)
      w_bits(w, 1, f->allow_warped_motion);
   w_bits(w, 1, p->mode_control_fields.reduced_tx_set_used);

   /* global_motion_params(): against the primary reference frame's */
   if (!intra) {
      for (i = 0; i < 7; i++) {
         const unsigned t = p->wm[i].wmtype;
         const int32_t *m = p->wm[i].wmmat;

         w_bits(w, 1, t != 0);
         if (t) {
            w_bits(w, 1, t == 2);
            if (t != 2)
               w_bits(w, 1, t == 1);
         }
         if (t >= 2) {
            w_gm_param(w, t, 2, m[2], h->prev_gm[i][2], hp);
            w_gm_param(w, t, 3, m[3], h->prev_gm[i][3], hp);
            if (t == 3) {
               w_gm_param(w, t, 4, m[4], h->prev_gm[i][4], hp);
               w_gm_param(w, t, 5, m[5], h->prev_gm[i][5], hp);
            }
         }
         if (t >= 1) {
            w_gm_param(w, t, 0, m[0], h->prev_gm[i][0], hp);
            w_gm_param(w, t, 1, m[1], h->prev_gm[i][1], hp);
         }
      }
   }

   /* film_grain_params(): in full */
   if (p->seq_info_fields.film_grain_params_present && (f->show_frame || f->showable_frame)) {
      const __typeof__(p->film_grain_info) *g = &p->film_grain_info;
      const __typeof__(g->film_grain_info_fields) *gf = &g->film_grain_info_fields;

      w_bits(w, 1, gf->apply_grain);
      if (gf->apply_grain) {
         const bool csfl = !p->seq_info_fields.mono_chrome && gf->chroma_scaling_from_luma;
         const bool no_chroma = p->seq_info_fields.mono_chrome || csfl || (ss420 && !g->num_y_points);
         const unsigned ncb = no_chroma ? 0 : g->num_cb_points, ncr = no_chroma ? 0 : g->num_cr_points;
         const unsigned npl = 2 * gf->ar_coeff_lag * (gf->ar_coeff_lag + 1);
         const unsigned npc = g->num_y_points ? npl + 1 : npl;

         w_bits(w, 16, g->grain_seed);
         if (type == AV1_INTER)
            w_bits(w, 1, 1);            /* update_grain */
         w_bits(w, 4, g->num_y_points);
         for (i = 0; i < g->num_y_points; i++) {
            w_bits(w, 8, g->point_y_value[i]);
            w_bits(w, 8, g->point_y_scaling[i]);
         }
         if (!p->seq_info_fields.mono_chrome)
            w_bits(w, 1, csfl);
         if (!no_chroma) {
            w_bits(w, 4, ncb);
            for (i = 0; i < ncb; i++) {
               w_bits(w, 8, g->point_cb_value[i]);
               w_bits(w, 8, g->point_cb_scaling[i]);
            }
            w_bits(w, 4, ncr);
            for (i = 0; i < ncr; i++) {
               w_bits(w, 8, g->point_cr_value[i]);
               w_bits(w, 8, g->point_cr_scaling[i]);
            }
         }
         w_bits(w, 2, gf->grain_scaling_minus_8);
         w_bits(w, 2, gf->ar_coeff_lag);
         if (g->num_y_points) {
            for (i = 0; i < npl; i++)
               w_bits(w, 8, g->ar_coeffs_y[i] + 128);
         }
         if (csfl || ncb) {
            for (i = 0; i < npc; i++)
               w_bits(w, 8, g->ar_coeffs_cb[i] + 128);
         }
         if (csfl || ncr) {
            for (i = 0; i < npc; i++)
               w_bits(w, 8, g->ar_coeffs_cr[i] + 128);
         }
         w_bits(w, 2, gf->ar_coeff_shift_minus_6);
         w_bits(w, 2, gf->grain_scale_shift);
         if (ncb) {
            w_bits(w, 8, g->cb_mult);
            w_bits(w, 8, g->cb_luma_mult);
            w_bits(w, 9, g->cb_offset);
         }
         if (ncr) {
            w_bits(w, 8, g->cr_mult);
            w_bits(w, 8, g->cr_luma_mult);
            w_bits(w, 9, g->cr_offset);
         }
         w_bits(w, 1, gf->overlap_flag);
         w_bits(w, 1, gf->clip_to_restricted_range);
      }
   }
   w_trailing(w);
   return true;
}

/* one tile group: the tiles in raster order, TileSizeBytes 4 */
static bool
av1_tile_group(struct obuw *w, const struct pipe_av1_picture_desc *d, const uint8_t *bs, size_t bs_size)
{
   const unsigned cols = PP(d)->tile_cols, n = cols * PP(d)->tile_rows;
   const __typeof__(d->slice_parameter) *sp = &d->slice_parameter;
   int *idx;
   bool ok = true;
   unsigned i;

   if (!n || !(idx = malloc(n * sizeof(*idx))))
      return false;
   for (i = 0; i < n; i++)
      idx[i] = -1;
   for (i = 0; i < sp->slice_count && i < ARRAY_SIZE(sp->slice_data_size); i++) {
      const unsigned t = sp->slice_data_row[i] * cols + sp->slice_data_col[i];

      if (sp->slice_data_col[i] < cols && t < n)
         idx[t] = i;
   }
   if (n > 1) {
      w_bits(w, 1, 0);                  /* tile_start_and_end_present_flag */
      w_align(w);
   }
   for (i = 0; i < n && ok; i++) {
      const int s = idx[i];

      ok = s >= 0 && sp->slice_data_size[s] &&
           (size_t)sp->slice_data_offset[s] + sp->slice_data_size[s] <= bs_size;
      if (!ok)
         break;
      if (i < n - 1)
         w_le(w, 4, sp->slice_data_size[s] - 1);
      w_bytes(w, bs + sp->slice_data_offset[s], sp->slice_data_size[s]);
   }
   free(idx);
   return ok;
}

/* a submitted frame until output: the surface getting the RSX's copy */
struct av1_rec {
   int refs;
   struct spe_surface *out;
   bool grain, done;
};

static void
av1_rec_unref(struct av1_rec *rec)
{
   if (!p_atomic_dec_zero(&rec->refs))
      return;
   if (rec->out)
      spe_surface_unref(rec->out);
   FREE(rec);
}

static void
av1_rec_free(const uint8_t *data, void *cookie)
{
   av1_rec_unref((struct av1_rec *)data);
}

static void
av1_buf_free(const uint8_t *data, void *cookie)
{
   free((void *)data);
}

/* a dav1d reference slot: the surface (referenced) and its decode count */
struct av1_slot {
   struct spe_surface *s;
   unsigned gen;
   uint8_t hint;
};

struct nv30_spe_av1 {
   struct pipe_video_codec base;
   Dav1dContext *c;
   struct obuw bs;                      /* the frame's tile data */
   struct obuw seq;                     /* the sequence header sent last */
   struct av1_slot slot[8];
   struct av1_slot pend;                /* the frame submitted last */
   unsigned max_w, max_h;
   /* PS3RSX_AV1_DUMP: the OBUs with the refresh flags, one frame late */
   FILE *dump;
   bool dump_pending;
   struct pipe_av1_picture_desc dump_desc;
   struct av1_hdr dump_hdr;
   struct obuw dump_head, dump_tail;    /* TD and sequence header, tile group */
};

static void
av1_slot_set(struct av1_slot *sl, struct spe_surface *s, unsigned gen, uint8_t hint)
{
   if (s)
      p_atomic_inc(&s->refs);
   if (sl->s)
      spe_surface_unref(sl->s);
   sl->s = s;
   sl->gen = gen;
   sl->hint = hint;
}

/* the slot's frame in the reference map of the frame to decode */
static bool
av1_in_map(const struct av1_slot *sl, const struct pipe_av1_picture_desc *d)
{
   for (unsigned v = 0; v < 8 && sl->s; v++) {
      if (spe_surface(d->ref[v]) == sl->s && sl->s->av1.gen == sl->gen)
         return true;
   }
   return false;
}

static int
av1_slot_of(struct nv30_spe_av1 *dec, const struct spe_surface *s)
{
   for (int k = 0; k < 8; k++) {
      if (s && dec->slot[k].s == s && dec->slot[k].gen == s->av1.gen)
         return k;
   }
   fprintf(stderr, "ps3rsx: AV1 reference frame missing\n");
   return 0;
}

static void
av1_dump_flush(struct nv30_spe_av1 *dec, unsigned refresh)
{
   struct obuw fh = { 0 }, out = { 0 };

   if (!dec->dump_pending)
      return;
   dec->dump_pending = false;
   dec->dump_hdr.refresh = refresh;
   dec->dump_hdr.d = &dec->dump_desc;
   av1_frame_header(&fh, &dec->dump_hdr);
   w_bytes(&out, dec->dump_head.buf, dec->dump_head.size);
   w_obu(&out, OBU_FRAME_HEADER, &fh);
   w_bytes(&out, dec->dump_tail.buf, dec->dump_tail.size);
   if (!out.oom && !fh.oom)
      fwrite(out.buf, 1, out.size, dec->dump);
   free(fh.buf);
   free(out.buf);
}

/* a slot to overwrite: its frame not in the map, or in another slot too */
static bool
av1_slot_free(const struct nv30_spe_av1 *dec, int k, const struct pipe_av1_picture_desc *d)
{
   if (!av1_in_map(&dec->slot[k], d))
      return true;
   for (int j = 0; j < 8; j++) {
      if (j != k && dec->slot[j].s == dec->slot[k].s && dec->slot[j].gen == dec->slot[k].gen)
         return true;
   }
   return false;
}

/* the frame decoded before into a free slot, if this frame's map has it */
static void
av1_place_pending(struct nv30_spe_av1 *dec, const struct pipe_av1_picture_desc *d)
{
   unsigned refresh = 0;
   int k;

   if (dec->pend.s && av1_in_map(&dec->pend, d)) {
      for (k = 0; k < 8 && !av1_slot_free(dec, k, d); k++)
         ;
      if (k < 8 && !d1.refresh_frame(dec->c, 1u << k)) {
         av1_slot_set(&dec->slot[k], dec->pend.s, dec->pend.gen, dec->pend.hint);
         refresh = 1u << k;
      } else {
         fprintf(stderr, "ps3rsx: AV1 reference frame not stored\n");
      }
   }
   av1_slot_set(&dec->pend, NULL, 0, 0);
   if (dec->dump)
      av1_dump_flush(dec, refresh);
}

/* the picture for the RSX: PPU copy into the surface's planes in its local
 * memory */
static void
av1_copy(struct spe_surface *s, const Dav1dPicture *pic)
{
   const bool yv12 = s->vl->buffer_format == PIPE_FORMAT_YV12;
   unsigned i, y;

   for (i = 0; i < 3; i++) {
      const unsigned dst = i && yv12 ? 3 - i : i;
      const unsigned w = MIN2(i ? (pic->p.w + 1) >> 1 : (unsigned)pic->p.w, s->width >> (i ? 1 : 0));
      const unsigned h = MIN2(i ? (pic->p.h + 1) >> 1 : (unsigned)pic->p.h, s->rows[i]);
      const ptrdiff_t stride = pic->stride[i ? 1 : 0];

      for (y = 0; y < h; y++) {
         uint8_t *row = s->vram[dst] + (size_t)y * s->vram_pitch[dst];

         if (i && pic->p.layout == DAV1D_PIXEL_LAYOUT_I400)
            memset(row, 128, w);
         else
            memcpy(row, (const uint8_t *)pic->data[i] + y * stride, w);
      }
   }
   s->vram_only = true;
}

static void
av1_output(struct nv30_spe_av1 *dec, Dav1dPicture *pic)
{
   struct av1_rec *rec = (struct av1_rec *)pic->m.user_data.data;

   if (rec && rec->out && pic->p.bpc == 8) {
      Dav1dPicture g = { 0 };

      if (rec->grain && !d1.apply_grain(dec->c, &g, pic)) {
         av1_copy(rec->out, &g);
         d1.picture_unref(&g);
      } else {
         av1_copy(rec->out, pic);
      }
   }
   if (rec) {
      rec->done = true;
      if (rec->out) {
         spe_surface_unref(rec->out);
         rec->out = NULL;
      }
   }
   d1.picture_unref(pic);
}

/* a decoded picture, if any; called again without new data in between it
 * waits for the oldest frame in flight */
static int
av1_get(struct nv30_spe_av1 *dec)
{
   Dav1dPicture pic = { 0 };
   const int r = d1.get_picture(dec->c, &pic);

   if (!r)
      av1_output(dec, &pic);
   return r;
}

static void
av1_destroy(struct pipe_video_codec *codec)
{
   struct nv30_spe_av1 *dec = (struct nv30_spe_av1 *)codec;
   unsigned k;

   if (dec->dump) {
      av1_dump_flush(dec, 0);
      fclose(dec->dump);
   }
   d1.close(&dec->c);
   for (k = 0; k < 8; k++)
      av1_slot_set(&dec->slot[k], NULL, 0, 0);
   av1_slot_set(&dec->pend, NULL, 0, 0);
   free(dec->bs.buf);
   free(dec->seq.buf);
   free(dec->dump_head.buf);
   free(dec->dump_tail.buf);
   FREE(dec);
}

static void
av1_begin_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                struct pipe_picture_desc *picture)
{
   ((struct nv30_spe_av1 *)codec)->bs.size = 0;
}

static void
av1_decode_bitstream(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
                     struct pipe_picture_desc *picture, unsigned num_buffers,
                     const void *const *buffers, const unsigned *sizes)
{
   struct nv30_spe_av1 *dec = (struct nv30_spe_av1 *)codec;

   for (unsigned i = 0; i < num_buffers; i++)
      w_bytes(&dec->bs, buffers[i], sizes[i]);
}

/* the temporal unit to dav1d, the record of the frame riding along */
static void
av1_send(struct nv30_spe_av1 *dec, struct obuw *tu, struct av1_rec *rec)
{
   Dav1dData data = { 0 };
   int r;

   if (d1.data_wrap(&data, tu->buf, tu->size, av1_buf_free, NULL)) {
      free(tu->buf);
      return;
   }
   p_atomic_inc(&rec->refs);
   if (d1.data_wrap_user_data(&data, (const uint8_t *)rec, av1_rec_free, NULL)) {
      av1_rec_unref(rec);
      d1.data_unref(&data);
      return;
   }
   while ((r = d1.send_data(dec->c, &data)) == DAV1D_ERR(EAGAIN))
      av1_get(dec);
   if (r < 0)
      fprintf(stderr, "ps3rsx: AV1 decode failed: %d\n", r);
   if (data.sz)
      d1.data_unref(&data);
   /* a picture done meanwhile, no wait */
   av1_get(dec);
}

static int
av1_end_frame(struct pipe_video_codec *codec, struct pipe_video_buffer *target,
              struct pipe_picture_desc *picture)
{
   struct nv30_spe_av1 *dec = (struct nv30_spe_av1 *)codec;
   const struct pipe_av1_picture_desc *d = (const struct pipe_av1_picture_desc *)picture;
   const __typeof__(d->picture_parameter) *p = PP(d);
   const unsigned type = p->pic_info_fields.frame_type;
   const bool intra = type == AV1_KEY || type == AV1_INTRA_ONLY;
   const bool all = type == AV1_SWITCH || (type == AV1_KEY && p->pic_info_fields.show_frame);
   struct spe_surface *t = spe_surface(target);
   struct obuw seq = { 0 }, fh = { 0 }, tg = { 0 }, tu = { 0 };
   struct av1_hdr h = { .d = d, .refresh = all ? 0xff : 0 };
   struct av1_rec *rec;
   unsigned i, k;

   if (picture->out_fence)
      *picture->out_fence = NULL;
   if (!t || !dec->bs.size)
      return 0;
   if (p->profile || p->bit_depth_idx || p->pic_info_fields.large_scale_tile ||
       (!p->seq_info_fields.mono_chrome &&
        !(p->seq_info_fields.subsampling_x && p->seq_info_fields.subsampling_y))) {
      fprintf(stderr, "ps3rsx: AV1 beyond 8 bit 4:2:0 not supported\n");
      return -1;
   }

   av1_place_pending(dec, d);

   /* the references: dav1d's slots, their order hints, the primary's
    * global motion */
   for (k = 0; k < 8; k++)
      h.slot_hint[k] = dec->slot[k].hint;
   for (i = 0; i < 7; i++) {
      memcpy(h.prev_gm[i], gm_default, sizeof(gm_default));
      if (!intra) {
         const struct spe_surface *r = spe_surface(d->ref[p->ref_frame_idx[i] & 7]);

         h.ref_idx[i] = av1_slot_of(dec, r);
         h.ref_hint[i] = r ? r->av1.order_hint : 0;
      }
   }
   if (!intra && !p->pic_info_fields.error_resilient_mode && p->primary_ref_frame < 7) {
      const struct spe_surface *r = spe_surface(d->ref[p->ref_frame_idx[p->primary_ref_frame] & 7]);

      if (r)
         memcpy(h.prev_gm, r->av1.gm, sizeof(h.prev_gm));
   }

   /* this frame's state: the next frames' references */
   t->av1.gen++;
   t->av1.order_hint = p->order_hint;
   for (i = 0; i < 7; i++) {
      if (intra || !p->wm[i].wmtype)
         memcpy(t->av1.gm[i], gm_default, sizeof(gm_default));
      else
         memcpy(t->av1.gm[i], p->wm[i].wmmat, sizeof(t->av1.gm[i]));
   }

   /* the temporal unit: the sequence header when it changes */
   if (p->frame_width > dec->max_w || p->frame_height > dec->max_h) {
      dec->max_w = MAX2(dec->max_w, p->frame_width);
      dec->max_h = MAX2(dec->max_h, p->frame_height);
   }
   av1_seq_header(&seq, d, dec->max_w, dec->max_h);
   if (!av1_frame_header(&fh, &h) || !av1_tile_group(&tg, d, dec->bs.buf, dec->bs.size) ||
       seq.oom || fh.oom || tg.oom) {
      fprintf(stderr, "ps3rsx: AV1 frame not coded\n");
      free(seq.buf);
      free(fh.buf);
      free(tg.buf);
      return -1;
   }
   w_bytes(&tu, (const uint8_t[]){ OBU_TD << 3 | 2, 0 }, 2);
   if (seq.size != dec->seq.size || memcmp(seq.buf, dec->seq.buf, seq.size)) {
      free(dec->seq.buf);
      dec->seq = seq;
      w_obu(&tu, OBU_SEQ, &seq);
   } else {
      free(seq.buf);
   }
   if (dec->dump) {
      dec->dump_head.size = 0;
      w_bytes(&dec->dump_head, tu.buf, tu.size);
      dec->dump_tail.size = 0;
      w_obu(&dec->dump_tail, OBU_TILE_GROUP, &tg);
      dec->dump_desc = *d;
      dec->dump_hdr = h;
      dec->dump_pending = true;
   }
   w_obu(&tu, OBU_FRAME_HEADER, &fh);
   w_obu(&tu, OBU_TILE_GROUP, &tg);
   free(fh.buf);
   free(tg.buf);
   if (tu.oom) {
      free(tu.buf);
      return -1;
   }

   rec = CALLOC_STRUCT(av1_rec);
   if (!rec) {
      free(tu.buf);
      return -1;
   }
   rec->refs = 1;
   rec->grain = d->film_grain_target && p->film_grain_info.film_grain_info_fields.apply_grain;
   rec->out = rec->grain ? spe_surface(d->film_grain_target) : t;
   if (rec->out)
      p_atomic_inc(&rec->out->refs);
   av1_send(dec, &tu, rec);

   /* where dav1d keeps the frame: every slot, or one found with the next */
   if (all) {
      for (k = 0; k < 8; k++)
         av1_slot_set(&dec->slot[k], t, t->av1.gen, p->order_hint);
   } else {
      av1_slot_set(&dec->pend, t, t->av1.gen, p->order_hint);
   }
   if (picture->out_fence)
      *picture->out_fence = (struct pipe_fence_handle *)rec;
   else
      av1_rec_unref(rec);
   dec->bs.size = 0;
   return 0;
}

static void
av1_flush(struct pipe_video_codec *codec)
{
}

/* the frame's picture copied for the RSX: dav1d drained up to it */
static int
av1_fence_wait(struct pipe_video_codec *codec, struct pipe_fence_handle *fence, uint64_t timeout)
{
   struct nv30_spe_av1 *dec = (struct nv30_spe_av1 *)codec;
   struct av1_rec *rec = (struct av1_rec *)fence;
   unsigned again = 0;

   while (rec && !rec->done && again < 2)
      again = av1_get(dec) == DAV1D_ERR(EAGAIN) ? again + 1 : 0;
   return 1;
}

static void
av1_destroy_fence(struct pipe_video_codec *codec, struct pipe_fence_handle *fence)
{
   if (fence)
      av1_rec_unref((struct av1_rec *)fence);
}

bool
nv30_spe_av1_available(void)
{
   return av1_load();
}

struct pipe_video_codec *
nv30_spe_av1_create_decoder(struct pipe_context *pipe, const struct pipe_video_codec *templ)
{
   struct nv30_spe_av1 *dec;
   const char *e;
   Dav1dSettings s;
   int r;

   if (!av1_load() || !(dec = CALLOC_STRUCT(nv30_spe_av1)))
      return NULL;
   dec->base = *templ;
   dec->base.context = pipe;
   dec->base.destroy = av1_destroy;
   dec->base.begin_frame = av1_begin_frame;
   dec->base.decode_bitstream = av1_decode_bitstream;
   dec->base.end_frame = av1_end_frame;
   dec->base.flush = av1_flush;
   dec->base.fence_wait = av1_fence_wait;
   dec->base.destroy_fence = av1_destroy_fence;
   dec->max_w = MAX2(templ->width, 16);
   dec->max_h = MAX2(templ->height, 16);

   d1.default_settings(&s);
   s.n_threads = 1;
   s.n_spe = (e = getenv("PS3RSX_AV1_SPES")) ? atoi(e) : 6;
   if ((e = getenv("PS3RSX_AV1_DELAY")))
      s.max_frame_delay = atoi(e);
   s.apply_grain = 0;
   s.output_invisible_frames = 1;
   s.deferred_refresh = 1;
   r = d1.open(&dec->c, &s);
   if (r < 0 && s.n_spe) {
      fprintf(stderr, "ps3rsx: dav1d on %d SPEs failed (%d), decoding on the PPU\n", s.n_spe, r);
      s.n_spe = 0;
      r = d1.open(&dec->c, &s);
   }
   if (r < 0) {
      FREE(dec);
      return NULL;
   }
   if ((e = getenv("PS3RSX_AV1_DUMP")) && !(dec->dump = fopen(e, "wb")))
      fprintf(stderr, "ps3rsx: %s not opened\n", e);
   return &dec->base;
}

#else

bool
nv30_spe_av1_available(void)
{
   return false;
}

struct pipe_video_codec *
nv30_spe_av1_create_decoder(struct pipe_context *pipe, const struct pipe_video_codec *templ)
{
   return NULL;
}

#endif
