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

#include "util/u_inlines.h"
#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_format.h"
#include "nv30/nv30_resource.h"
#include "nv30/nv30_winsys.h"

/* vertex texture unit registers from VTXTEX_OFFSET: offset, format,
 * address, control0, control3 (pitch), filter, image rect, border color;
 * like the fragment units without the swizzle register
 */

/* the vertex units fetch FP32 RGBA, linear, unswizzled: any other view
 * samples a copy, converted and swizzled by a blit when the texture changed
 */
static bool
nv40_verttex_direct(const struct nv30_sampler_view *sv)
{
   return sv->pipe.format == PIPE_FORMAT_R32G32B32A32_FLOAT &&
          !nv30_miptree(sv->pipe.texture)->swizzled &&
          sv->pipe.swizzle_r == PIPE_SWIZZLE_X && sv->pipe.swizzle_g == PIPE_SWIZZLE_Y &&
          sv->pipe.swizzle_b == PIPE_SWIZZLE_Z && sv->pipe.swizzle_a == PIPE_SWIZZLE_W;
}

static struct pipe_sampler_view *
nv40_verttex_copy_create(struct nv30_context *nv30, struct nv30_sampler_view *sv)
{
   struct pipe_context *pipe = &nv30->base.pipe;
   struct pipe_resource *pt = sv->pipe.texture, tmpl = {0}, *copy;
   struct pipe_sampler_view vtmpl = sv->pipe, *view;

   tmpl.target = pt->target;
   tmpl.format = PIPE_FORMAT_R32G32B32A32_FLOAT;
   tmpl.width0 = pt->width0;
   tmpl.height0 = pt->height0;
   tmpl.depth0 = pt->depth0;
   tmpl.array_size = pt->array_size;
   tmpl.last_level = pt->last_level;
   tmpl.bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET;
   copy = pipe->screen->resource_create(pipe->screen, &tmpl);
   if (!copy)
      return NULL;

   vtmpl.format = tmpl.format;
   vtmpl.swizzle_r = PIPE_SWIZZLE_X;
   vtmpl.swizzle_g = PIPE_SWIZZLE_Y;
   vtmpl.swizzle_b = PIPE_SWIZZLE_Z;
   vtmpl.swizzle_a = PIPE_SWIZZLE_W;
   view = pipe->create_sampler_view(pipe, copy, &vtmpl);
   pipe_resource_reference(&copy, NULL);
   return view;
}

void
nv40_verttex_update_copies(struct nv30_context *nv30)
{
   struct pipe_context *pipe = &nv30->base.pipe;
   unsigned unit, l;

   /* a blitter draw (an upload blit) samples no vertex textures: copy at the next draw */
   if (nv30->vertprog.copying || (nv30->blitter && nv30->blitter->running))
      return;
   nv30->vertprog.copying = true;

   for (unit = 0; unit < nv30->vertprog.num_textures; unit++) {
      struct nv30_sampler_view *sv = (void *)nv30->vertprog.textures[unit];
      struct pipe_resource *pt;

      if (!sv || sv->pipe.format == PIPE_FORMAT_NONE || nv40_verttex_direct(sv))
         continue;
      pt = sv->pipe.texture;
      if (!sv->vtx_view) {
         sv->vtx_view = nv40_verttex_copy_create(nv30, sv);
         if (!sv->vtx_view)
            continue;
         sv->vtx_serial = nv30_miptree(pt)->serial - 1;
         nv30->vertprog.dirty_samplers |= 1 << unit;
         nv30->dirty |= NV30_NEW_VERTTEX;
      }
      if (sv->vtx_serial == nv30_miptree(pt)->serial)
         continue;
      sv->vtx_serial = nv30_miptree(pt)->serial;

      for (l = sv->pipe.u.tex.first_level; l <= sv->pipe.u.tex.last_level; l++) {
         struct pipe_blit_info info = {0};

         info.src.resource = pt;
         info.src.level = l;
         info.src.format = sv->pipe.format;
         info.src.box.width = u_minify(pt->width0, l);
         info.src.box.height = pt->target == PIPE_TEXTURE_1D ? 1 : u_minify(pt->height0, l);
         info.src.box.depth = pt->target == PIPE_TEXTURE_3D ? u_minify(pt->depth0, l) :
                                                              pt->array_size;
         info.dst = info.src;
         info.dst.resource = sv->vtx_view->texture;
         info.dst.format = sv->vtx_view->format;
         info.mask = PIPE_MASK_RGBA;
         info.filter = PIPE_TEX_FILTER_NEAREST;
         info.swizzle_enable = true;
         info.swizzle[0] = sv->pipe.swizzle_r;
         info.swizzle[1] = sv->pipe.swizzle_g;
         info.swizzle[2] = sv->pipe.swizzle_b;
         info.swizzle[3] = sv->pipe.swizzle_a;
         pipe->blit(pipe, &info);
      }
   }

   nv30->vertprog.copying = false;
}

void
nv40_verttex_validate(struct nv30_context *nv30)
{
   struct pipe_screen *pscreen = &nv30->screen->base.base;
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   unsigned dirty = nv30->vertprog.dirty_samplers;

   while (dirty) {
      unsigned unit = ffs(dirty) - 1;
      struct nv30_sampler_view *sv = (void *)nv30->vertprog.textures[unit];
      struct nv30_sampler_state *ss = nv30->vertprog.samplers[unit];

      PUSH_RESET(push, BUFCTX_VERTTEX(unit));

      if (sv && sv->pipe.format != PIPE_FORMAT_NONE && !nv40_verttex_direct(sv))
         sv = (struct nv30_sampler_view *)sv->vtx_view;
      if (ss && sv && sv->pipe.format != PIPE_FORMAT_NONE) {
         const struct nv30_texfmt *fmt = nv30_texfmt(pscreen, sv->pipe.format);
         struct nv30_miptree *mt = nv30_miptree(sv->pipe.texture);
         unsigned min_lod, max_lod;
         /* the vertex units have no border bit, wrap only S and T, no
          * anisotropy and no filtering: their filter register is the lod bias */
         u32 format = (sv->fmt & ~NV30_3D_TEX_FORMAT_NO_BORDER) | ss->fmt | fmt->nv40;
         u32 wrap = (sv->wrap | (ss->wrap & sv->wrap_mask)) & 0x00000f0f;
         u32 enable = 0;

         if (ss->pipe.min_mip_filter == PIPE_TEX_MIPFILTER_NONE) {
            max_lod = sv->base_lod;
            min_lod = sv->base_lod;
         } else {
            max_lod = MIN2(ss->max_lod + sv->base_lod, sv->high_lod);
            min_lod = MIN2(ss->min_lod + sv->base_lod, max_lod);
         }
         enable |= (min_lod << 19) | (max_lod << 7) | NV40_3D_TEX_ENABLE_ENABLE;

         BEGIN_NV04(push, NV40_3D(VTXTEX_OFFSET(unit)), 8);
         PUSH_MTHDl(push, NV40_3D(VTXTEX_OFFSET(unit)), BUFCTX_VERTTEX(unit),
                          mt->base.bo, 0, NOUVEAU_BO_VRAM | NOUVEAU_BO_RD);
         PUSH_MTHDs(push, NV40_3D(VTXTEX_FORMAT(unit)), BUFCTX_VERTTEX(unit),
                          mt->base.bo, format, NOUVEAU_BO_VRAM | NOUVEAU_BO_RD,
                          NV30_3D_TEX_FORMAT_DMA0, NV30_3D_TEX_FORMAT_DMA1);
         PUSH_DATA (push, wrap);
         PUSH_DATA (push, enable);
         PUSH_DATA (push, sv->pipe.texture->target == PIPE_TEXTURE_3D ?
                          sv->npot_size1 : mt->uniform_pitch);
         PUSH_DATA (push, ss->filt & 0x1fff);
         PUSH_DATA (push, sv->npot_size0);
         PUSH_DATA (push, ss->bcol);
      } else {
         BEGIN_NV04(push, NV40_3D(VTXTEX_ENABLE(unit)), 1);
         PUSH_DATA (push, 0);
      }
      dirty &= ~(1 << unit);
   }

   nv30->vertprog.dirty_samplers = 0;
}

void
nv40_verttex_sampler_states_bind(struct pipe_context *pipe,
                                 unsigned nr, void **hwcso)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   unsigned i;

   for (i = 0; i < nr; i++) {
      nv30->vertprog.samplers[i] = hwcso[i];
      nv30->vertprog.dirty_samplers |= (1 << i);
   }

   for (; i < nv30->vertprog.num_samplers; i++) {
      nv30->vertprog.samplers[i] = NULL;
      nv30->vertprog.dirty_samplers |= (1 << i);
   }

   nv30->vertprog.num_samplers = nr;
   nv30->dirty |= NV30_NEW_VERTTEX;
}


void
nv40_verttex_set_sampler_views(struct pipe_context *pipe, unsigned nr,
                               struct pipe_sampler_view **views)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   unsigned i;

   for (i = 0; i < nr; i++) {
      nouveau_bufctx_reset(nv30->bufctx, BUFCTX_VERTTEX(i));
      pipe_sampler_view_reference(&nv30->vertprog.textures[i], views[i]);
      nv30->vertprog.dirty_samplers |= (1 << i);
   }

   for (; i < nv30->vertprog.num_textures; i++) {
      nouveau_bufctx_reset(nv30->bufctx, BUFCTX_VERTTEX(i));
      pipe_sampler_view_reference(&nv30->vertprog.textures[i], NULL);
      nv30->vertprog.dirty_samplers |= (1 << i);
   }

   nv30->vertprog.num_textures = nr;
   nv30->dirty |= NV30_NEW_VERTTEX;
}

void
nv40_verttex_init(struct pipe_context *pipe)
{
   /* nothing */
}
