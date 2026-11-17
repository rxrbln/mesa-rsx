/*
 * Copyright 2012 Red Hat Inc.
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Ben Skeggs
 *
 */

#include "pipe/p_defines.h"
#include "util/format/u_format.h"
#include "util/u_blitter.h"
#include "util/u_pack_color.h"

#include "nouveau_gldefs.h"
#include "nv_object.xml.h"
#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_winsys.h"
#include "nv30/nv30_format.h"

/* clear value in the A8R8G8B8 layout of CLEAR_COLOR_VALUE */
static inline uint32_t
pack_rgba(enum pipe_format format, const float *rgba)
{
   union util_color uc;

   switch (format) {
   /* B8 clears from blue, G8B8 from green and blue (nv30_rt_remap) */
   case PIPE_FORMAT_R8_UNORM:
      return float_to_ubyte(rgba[0]);
   case PIPE_FORMAT_R8G8_UNORM:
      return float_to_ubyte(rgba[0]) << 8 | float_to_ubyte(rgba[1]);
   default:
      break;
   }
   util_pack_color(rgba, format, &uc);
   /* the union member of the format size, not its first bytes on big-endian */
   switch (util_format_get_blocksize(format)) {
   case 1:
      return uc.ub;
   case 2:
      return uc.us;
   default:
      return uc.ui[0];
   }
}

static inline uint32_t
pack_zeta(enum pipe_format format, double depth, unsigned stencil, bool nv40)
{
   uint32_t zuint = (uint32_t)(depth * 4294967295.0);

   /* NV40 class (G70, RSX) rasterizes Z24 as depth * 2^24, clamped: clears
    * must match for EQUAL
    */
   if (nv40 && format != PIPE_FORMAT_Z16_UNORM)
      zuint = MIN2((uint32_t)(depth * 16777216.0), 0xffffff) << 8;
   if (format != PIPE_FORMAT_Z16_UNORM)
      return (zuint & 0xffffff00) | (stencil & 0xff);
   return zuint >> 16;
}

/* CLEAR_SURFACE ignores the hardware render condition (SET_RENDER_ENABLE):
 * evaluate it here, as softpipe does; no result yet without waiting renders
 */
bool
nv30_render_condition_passes(struct nv30_context *nv30)
{
   struct pipe_context *pipe = &nv30->base.pipe;
   union pipe_query_result result = { 0 };
   bool wait;

   if (!nv30->render_cond_query)
      return true;
   wait = nv30->render_cond_mode == PIPE_RENDER_COND_WAIT ||
          nv30->render_cond_mode == PIPE_RENDER_COND_BY_REGION_WAIT;
   if (!pipe->get_query_result(pipe, nv30->render_cond_query, wait, &result))
      return true;
   /* u64 covers the boolean results too, on either byte order */
   return (result.u64 == 0) == nv30->render_cond_cond;
}

static void
nv30_clear(struct pipe_context *pipe, unsigned buffers,
           uint32_t color_clear_mask, uint8_t stencil_clear_mask,
           const struct pipe_scissor_state *scissor_state,
           const union pipe_color_union *color, double depth, unsigned stencil)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct pipe_framebuffer_state *fb = &nv30->framebuffer;
   uint32_t colr = 0, zeta = 0, mode = 0;
   unsigned i;

   if (!nv30_render_condition_passes(nv30))
      return;

   /* CLEAR_SURFACE takes no float color: the RSX raises STATE_INVALID, the
    * G70 writes zero or garbage; draw (float targets are NV40 class only)
    */
   for (i = 0; (buffers & PIPE_CLEAR_COLOR) && i < fb->nr_cbufs; i++) {
      if (fb->cbufs[i].texture && util_format_is_float(fb->cbufs[i].format))
         break;
   }
   if ((buffers & PIPE_CLEAR_COLOR) && i < fb->nr_cbufs) {
      unsigned minx = 0, miny = 0, maxx = fb->width, maxy = fb->height;

      if (scissor_state) {
         minx = scissor_state->minx;
         miny = scissor_state->miny;
         maxx = MIN2(maxx, scissor_state->maxx);
         maxy = MIN2(maxy, scissor_state->maxy);
      }
      for (i = 0; i < fb->nr_cbufs && minx < maxx && miny < maxy; i++) {
         if (!fb->cbufs[i].texture)
            continue;
         nv30_blitter_save(nv30);
         util_blitter_clear_render_target(nv30->blitter, &fb->cbufs[i], color,
                                          minx, miny, maxx - minx, maxy - miny);
      }
      buffers &= ~PIPE_CLEAR_COLOR;
      if (!buffers)
         return;
   }

   if (!nv30_state_validate(nv30, NV30_NEW_FRAMEBUFFER, true))
      return;
   nv30_framebuffer_written(nv30);

   if (scissor_state) {
      uint32_t minx = scissor_state->minx;
      uint32_t maxx = MIN2(fb->width, scissor_state->maxx);
      uint32_t miny = scissor_state->miny;
      uint32_t maxy = MIN2(fb->height, scissor_state->maxy);

      BEGIN_NV04(push, NV30_3D(SCISSOR_HORIZ), 2);
      PUSH_DATA (push, minx | (maxx - minx) << 16);
      PUSH_DATA (push, miny | (maxy - miny) << 16);
   }
   else {
      BEGIN_NV04(push, NV30_3D(SCISSOR_HORIZ), 2);
      PUSH_DATA (push, 0x10000000);
      PUSH_DATA (push, 0x10000000);
   }

   if (buffers & PIPE_CLEAR_COLOR && fb->nr_cbufs) {
      colr  = pack_rgba(fb->cbufs[0].format, color->f);
      mode |= NV30_3D_CLEAR_BUFFERS_COLOR_R |
              NV30_3D_CLEAR_BUFFERS_COLOR_G |
              NV30_3D_CLEAR_BUFFERS_COLOR_B |
              NV30_3D_CLEAR_BUFFERS_COLOR_A;
   }

   if (fb->zsbuf.texture) {
      zeta = pack_zeta(fb->zsbuf.format, depth, stencil, nv30->screen->eng3d->oclass >= NV40_3D_CLASS);
      if (buffers & PIPE_CLEAR_DEPTH)
         mode |= NV30_3D_CLEAR_BUFFERS_DEPTH;
      if (buffers & PIPE_CLEAR_STENCIL) {
         mode |= NV30_3D_CLEAR_BUFFERS_STENCIL;
         BEGIN_NV04(push, NV30_3D(STENCIL_ENABLE(0)), 2);
         PUSH_DATA (push, 0);
         PUSH_DATA (push, 0x000000ff);
         nv30->dirty |= NV30_NEW_ZSA;
      }
   }

   /*XXX: wtf? fixes clears sometimes not clearing on nv3x... */
   if (nv30->screen->eng3d->oclass < NV40_3D_CLASS) {
      BEGIN_NV04(push, NV30_3D(CLEAR_DEPTH_VALUE), 3);
      PUSH_DATA (push, zeta);
      PUSH_DATA (push, colr);
      PUSH_DATA (push, mode);
   }

   BEGIN_NV04(push, NV30_3D(CLEAR_DEPTH_VALUE), 3);
   PUSH_DATA (push, zeta);
   PUSH_DATA (push, colr);
   PUSH_DATA (push, mode);

   if (buffers & (PIPE_CLEAR_DEPTH | PIPE_CLEAR_STENCIL))
      nv30_zcull_clear(nv30, buffers & PIPE_CLEAR_DEPTH, buffers & PIPE_CLEAR_STENCIL);

   nv30_state_release(nv30);

   /* If we are clearing texture currently bound for sampling we need to invalidate the cache. */
   if (buffers & PIPE_CLEAR_COLOR) {
       for (unsigned i = 0; i < fb->nr_cbufs; i++) {
           struct pipe_resource *cbuf_tex = fb->cbufs[i].texture;
           if (!cbuf_tex)
               continue;
           for (unsigned s = 0; s < nv30->fragprog.num_textures; s++) {
               struct pipe_sampler_view *view = nv30->fragprog.textures[s];
               if (view && view->texture == cbuf_tex) {
                   nv30->fragprog.dirty_samplers |= (1 << s);
                   nv30->dirty |= NV30_NEW_FRAGTEX;
                   break;
               }
           }
       }
   }

   /* Make sure regular draw commands will get their scissor state set */
   nv30->dirty |= NV30_NEW_SCISSOR;
   nv30->state.scissor_off = 0;
}

static void
nv30_clear_render_target(struct pipe_context *pipe, struct pipe_surface *ps,
                         const union pipe_color_union *color,
                         unsigned x, unsigned y, unsigned w, unsigned h,
                         bool render_condition_enabled)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   /* callers pass plain surfaces (util_clear_texture), derive the hardware view */
   struct nv30_surface sfs = { 0 }, *sf = &sfs;
   struct nv30_miptree *mt = nv30_miptree(ps->texture);
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nouveau_object *eng3d = nv30->screen->eng3d;
   uint32_t rt_format;

   if (render_condition_enabled && !nv30_render_condition_passes(nv30))
      return;

   if (util_format_is_float(ps->format)) {
      nv30_blitter_save(nv30);
      util_blitter_clear_render_target(nv30->blitter, ps, color, x, y, w, h);
      return;
   }

   nv30_surface_init(sf, ps->texture, ps);
   nv30_miptree_written(ps->texture);

   rt_format = nv30_rt_color_format(pipe->screen, ps->format);
   if (util_format_get_blocksize(ps->format) == 4)
      rt_format |= NV30_3D_RT_FORMAT_ZETA_Z24S8;
   else
      rt_format |= NV30_3D_RT_FORMAT_ZETA_Z16;

   if (nv30_miptree(ps->texture)->swizzled) {
      rt_format |= NV30_3D_RT_FORMAT_TYPE_SWIZZLED;
      rt_format |= util_logbase2(sf->width) << 16;
      rt_format |= util_logbase2(sf->height) << 24;
   } else {
      rt_format |= NV30_3D_RT_FORMAT_TYPE_LINEAR;
   }

   if (!PUSH_SPACE_EX(push, 32, 1, 0) ||
       PUSH_REF1(push, mt->base.bo, NOUVEAU_BO_VRAM | NOUVEAU_BO_WR))
      return;

   BEGIN_NV04(push, NV30_3D(RT_ENABLE), 1);
   PUSH_DATA (push, NV30_3D_RT_ENABLE_COLOR0);
   BEGIN_NV04(push, NV30_3D(RT_HORIZ), 3);
   PUSH_DATA (push, sf->width << 16);
   PUSH_DATA (push, sf->height << 16);
   PUSH_DATA (push, rt_format);
   BEGIN_NV04(push, NV30_3D(COLOR0_PITCH), 2);
   if (eng3d->oclass < NV40_3D_CLASS)
      PUSH_DATA (push, (sf->pitch << 16) | sf->pitch);
   else
      PUSH_DATA (push, sf->pitch);
   PUSH_RELOC(push, mt->base.bo, sf->offset, NOUVEAU_BO_LOW, 0, 0);
   BEGIN_NV04(push, NV30_3D(SCISSOR_HORIZ), 2);
   PUSH_DATA (push, (w << 16) | x);
   PUSH_DATA (push, (h << 16) | y);

   BEGIN_NV04(push, NV30_3D(CLEAR_COLOR_VALUE), 2);
   PUSH_DATA (push, pack_rgba(ps->format, color->f));
   PUSH_DATA (push, NV30_3D_CLEAR_BUFFERS_COLOR_R |
                    NV30_3D_CLEAR_BUFFERS_COLOR_G |
                    NV30_3D_CLEAR_BUFFERS_COLOR_B |
                    NV30_3D_CLEAR_BUFFERS_COLOR_A);
   nv30_tile_fence(nv30, ps->texture);
   nv30_resource_used_3d(nv30, ps->texture);

   nv30->dirty |= NV30_NEW_FRAMEBUFFER | NV30_NEW_SCISSOR;
   nv30->state.scissor_off = 0;
}

static void
nv30_clear_depth_stencil(struct pipe_context *pipe, struct pipe_surface *ps,
                         unsigned buffers, double depth, unsigned stencil,
                         unsigned x, unsigned y, unsigned w, unsigned h,
                         bool render_condition_enabled)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   /* callers pass plain surfaces (util_clear_texture), derive the hardware view */
   struct nv30_surface sfs = { 0 }, *sf = &sfs;
   struct nv30_miptree *mt = nv30_miptree(ps->texture);
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nouveau_object *eng3d = nv30->screen->eng3d;
   uint32_t rt_format, mode = 0;

   if (render_condition_enabled && !nv30_render_condition_passes(nv30))
      return;

   nv30_surface_init(sf, ps->texture, ps);
   nv30_miptree_written(ps->texture);

   rt_format = nv30_format(pipe->screen, ps->format)->hw;
   if (util_format_get_blocksize(ps->format) == 4)
      rt_format |= NV30_3D_RT_FORMAT_COLOR_A8R8G8B8;
   else
      rt_format |= NV30_3D_RT_FORMAT_COLOR_R5G6B5;

   if (nv30_miptree(ps->texture)->swizzled) {
      rt_format |= NV30_3D_RT_FORMAT_TYPE_SWIZZLED;
      rt_format |= util_logbase2(sf->width) << 16;
      rt_format |= util_logbase2(sf->height) << 24;
   } else {
      rt_format |= NV30_3D_RT_FORMAT_TYPE_LINEAR;
   }

   if (buffers & PIPE_CLEAR_DEPTH)
      mode |= NV30_3D_CLEAR_BUFFERS_DEPTH;
   if (buffers & PIPE_CLEAR_STENCIL)
      mode |= NV30_3D_CLEAR_BUFFERS_STENCIL;

   if (!PUSH_SPACE_EX(push, 32, 1, 0) ||
       PUSH_REF1(push, mt->base.bo, NOUVEAU_BO_VRAM | NOUVEAU_BO_WR))
      return;

   BEGIN_NV04(push, NV30_3D(RT_ENABLE), 1);
   PUSH_DATA (push, 0);
   BEGIN_NV04(push, NV30_3D(RT_HORIZ), 3);
   PUSH_DATA (push, sf->width << 16);
   PUSH_DATA (push, sf->height << 16);
   PUSH_DATA (push, rt_format);
   if (eng3d->oclass < NV40_3D_CLASS) {
      BEGIN_NV04(push, NV30_3D(COLOR0_PITCH), 1);
      PUSH_DATA (push, (sf->pitch << 16) | sf->pitch);
   } else {
      BEGIN_NV04(push, NV40_3D(ZETA_PITCH), 1);
      PUSH_DATA (push, sf->pitch);
   }
   BEGIN_NV04(push, NV30_3D(ZETA_OFFSET), 1);
   PUSH_RELOC(push, mt->base.bo, sf->offset, NOUVEAU_BO_LOW, 0, 0);
   BEGIN_NV04(push, NV30_3D(SCISSOR_HORIZ), 2);
   PUSH_DATA (push, (w << 16) | x);
   PUSH_DATA (push, (h << 16) | y);

   /* the stencil clear takes the stencil write mask, as in nv30_clear */
   if (buffers & PIPE_CLEAR_STENCIL) {
      BEGIN_NV04(push, NV30_3D(STENCIL_ENABLE(0)), 2);
      PUSH_DATA (push, 0);
      PUSH_DATA (push, 0x000000ff);
   }
   BEGIN_NV04(push, NV30_3D(CLEAR_DEPTH_VALUE), 1);
   PUSH_DATA (push, pack_zeta(ps->format, depth, stencil, nv30->screen->eng3d->oclass >= NV40_3D_CLASS));
   BEGIN_NV04(push, NV30_3D(CLEAR_BUFFERS), 1);
   PUSH_DATA (push, mode);
   nv30_tile_fence(nv30, ps->texture);
   nv30_resource_used_3d(nv30, ps->texture);

   nv30->dirty |= NV30_NEW_FRAMEBUFFER | NV30_NEW_SCISSOR | NV30_NEW_ZSA;
   nv30->state.scissor_off = 0;
}

void
nv30_clear_init(struct pipe_context *pipe)
{
   pipe->clear = nv30_clear;
   pipe->clear_render_target = nv30_clear_render_target;
   pipe->clear_depth_stencil = nv30_clear_depth_stencil;
}
