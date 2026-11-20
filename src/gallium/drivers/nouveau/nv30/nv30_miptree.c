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

#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_surface.h"

#include "nv_m2mf.xml.h"
#include "nv_object.xml.h"
#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_screen.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_format.h"
#include "nouveau_mm.h"
#include "nv30/nv30_resource.h"
#include "nv30/nv30_transfer.h"
#include "nv30/nv30_winsys.h"

static inline unsigned
layer_offset(struct pipe_resource *pt, unsigned level, unsigned layer)
{
   struct nv30_miptree *mt = nv30_miptree(pt);
   struct nv30_miptree_level *lvl = &mt->level[level];

   if (pt->target == PIPE_TEXTURE_CUBE)
      return (layer * mt->layer_size) + lvl->offset;

   return lvl->offset + (layer * lvl->zslice_size);
}

bool
nv30_miptree_get_handle(struct pipe_screen *pscreen,
                        struct pipe_context *context,
                        struct pipe_resource *pt,
                        struct winsys_handle *handle,
                        unsigned usage)
{
   if (pt->target == PIPE_BUFFER)
      return false;

   struct nv30_miptree *mt = nv30_miptree(pt);
   unsigned stride;

   if (!mt || !mt->base.bo)
      return false;

   stride = mt->level[0].pitch;

   return nouveau_screen_bo_get_handle(pscreen, mt->base.bo, stride, handle);
}

void
nv30_miptree_destroy(struct pipe_screen *pscreen, struct pipe_resource *pt)
{
   struct nv30_miptree *mt = nv30_miptree(pt);

   nv30_zcull_release(nv30_screen(pscreen), mt);
   nv30_tile_release(pscreen, mt);
   nouveau_fence_ref(NULL, &mt->base.fence, nouveau_screen(pscreen));
   nouveau_bo_ref(NULL, &mt->base.bo);
   FREE(mt);
}

struct nv30_transfer {
   struct pipe_transfer base;
   struct nv30_rect img;
   struct nv30_rect tmp;
   struct nouveau_mm_allocation *mm;	/* of tmp.bo, NULL for a whole bo */
   struct pipe_resource *resolved;	/* read copy of a multisampled resource */
   int rx, ry;				/* of the box in resolved */
   unsigned nblocksx;
   unsigned nblocksy;
};

static inline struct nv30_transfer *
nv30_transfer(struct pipe_transfer *ptx)
{
   return (struct nv30_transfer *)ptx;
}

static inline void
define_rect(struct pipe_resource *pt, unsigned level, unsigned z,
            unsigned x, unsigned y, unsigned w, unsigned h,
            struct nv30_rect *rect)
{
   struct nv30_miptree *mt = nv30_miptree(pt);
   struct nv30_miptree_level *lvl = &mt->level[level];

   rect->w = u_minify(pt->width0, level) << mt->ms_x;
   rect->w = util_format_get_nblocksx(pt->format, rect->w);
   rect->h = u_minify(pt->height0, level) << mt->ms_y;
   rect->h = util_format_get_nblocksy(pt->format, rect->h);
   rect->d = 1;
   rect->z = 0;
   if (mt->swizzled) {
      if (pt->target == PIPE_TEXTURE_3D) {
         rect->d = u_minify(pt->depth0, level);
         rect->z = z; z = 0;
      }
      rect->pitch = 0;
   } else {
      rect->pitch = lvl->pitch;
   }

   rect->mt     = mt;
   rect->bo     = mt->base.bo;
   rect->domain = NOUVEAU_BO_VRAM;
   rect->offset = layer_offset(pt, level, z);
   rect->cpp    = util_format_get_blocksize(pt->format);

   rect->x0     = util_format_get_nblocksx(pt->format, x) << mt->ms_x;
   rect->y0     = util_format_get_nblocksy(pt->format, y) << mt->ms_y;
   rect->x1     = rect->x0 + (util_format_get_nblocksx(pt->format, w) << mt->ms_x);
   rect->y1     = rect->y0 + (util_format_get_nblocksy(pt->format, h) << mt->ms_y);

   /* XXX There's some indication that swizzled formats > 4 bytes are treated
    * differently. However that only applies to RGBA16_FLOAT, RGBA32_FLOAT,
    * and the DXT* formats. The former aren't properly supported yet, and the
    * latter avoid swizzled layouts.

   if (mt->swizzled && rect->cpp > 4) {
      unsigned scale = rect->cpp / 4;
      rect->w *= scale;
      rect->x0 *= scale;
      rect->x1 *= scale;
      rect->cpp = 4;
   }
   */
}

void
nv30_resource_copy_region(struct pipe_context *pipe,
                          struct pipe_resource *dstres, unsigned dst_level,
                          unsigned dstx, unsigned dsty, unsigned dstz,
                          struct pipe_resource *srcres, unsigned src_level,
                          const struct pipe_box *src_box)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nv30_rect src, dst;

   nv30_zcull_touch(nv30, dstres);
   if (dstres->target == PIPE_BUFFER && srcres->target == PIPE_BUFFER) {
      nouveau_copy_buffer(&nv30->base,
                          nv04_resource(dstres), dstx,
                          nv04_resource(srcres), src_box->x, src_box->width);
      return;
   }

   define_rect(srcres, src_level, src_box->z, src_box->x, src_box->y,
                       src_box->width, src_box->height, &src);
   define_rect(dstres, dst_level, dstz, dstx, dsty,
                       src_box->width, src_box->height, &dst);

   nv30_transfer_rect(nv30, NEAREST, &src, &dst);
   nv30_tile_fence(nv30, srcres);
   nv30_tile_fence(nv30, dstres);
}

static void
nv30_resource_resolve(struct nv30_context *nv30,
                      const struct pipe_blit_info *info,
                      enum nv30_transfer_filter filter)
{
   struct nv30_miptree *src_mt = nv30_miptree(info->src.resource);
   struct nv30_rect src, dst;
   unsigned x, x0, x1, y, y1, w, h;

   define_rect(info->src.resource, 0, info->src.box.z, info->src.box.x,
      info->src.box.y, info->src.box.width, info->src.box.height, &src);
   define_rect(info->dst.resource, 0, info->dst.box.z, info->dst.box.x,
      info->dst.box.y, info->dst.box.width, info->dst.box.height, &dst);

   const unsigned y0 = src.y0, dx0 = dst.x0, dy0 = dst.y0, dbase = dst.offset;

   x0 = src.x0;
   x1 = src.x1;
   y1 = src.y1;

   /* On nv3x we must use sifm which is restricted to 1024x1024 tiles; the
    * destination at its own position (map resolves start at 0, 0)
    */
   for (y = y0; y < y1; y += h) {
      const unsigned ty = dy0 + ((y - y0) >> src_mt->ms_y);

      h = y1 - y;
      if (h > 1024)
         h = 1024;

      src.y0 = 0;
      src.y1 = h;
      src.h = h;

      for (x = x0; x < x1; x += w) {
         const unsigned tx = dx0 + ((x - x0) >> src_mt->ms_x);

         w = x1 - x;
         if (w > 1024)
            w = 1024;

         src.offset = y * src.pitch + x * src.cpp;
         src.x0 = 0;
         src.x1 = w;
         src.w = w;

         if (dst.pitch) {
            dst.offset = dbase + ty * dst.pitch + tx * dst.cpp;
            dst.x0 = dst.y0 = 0;
            dst.w = dst.x1 = w >> src_mt->ms_x;
            dst.h = dst.y1 = h >> src_mt->ms_y;
         } else {
            dst.x0 = tx;
            dst.y0 = ty;
            dst.x1 = tx + (w >> src_mt->ms_x);
            dst.y1 = ty + (h >> src_mt->ms_y);
         }

         nv30_transfer_rect(nv30, filter, &src, &dst);
      }
   }
   nv30_tile_fence(nv30, info->src.resource);
   nv30_tile_fence(nv30, info->dst.resource);
}

/* a single sampled copy of @box of the multisampled @pt, resolved; at least
 * 2x2 for SIFM, @box starts at @ox, @oy in it
 */
static struct pipe_resource *
nv30_resolve_copy(struct nv30_context *nv30, struct pipe_resource *pt,
                  const struct pipe_box *box, bool resolve, int *ox, int *oy)
{
   const bool one = util_format_is_depth_or_stencil(pt->format) ||
                    util_format_is_pure_integer(pt->format);
   struct pipe_screen *pscreen = nv30->base.pipe.screen;
   struct pipe_resource tmpl = *pt, *res;
   struct pipe_blit_info bi;
   struct pipe_box rbox = *box;

   if (rbox.width < 2) {
      rbox.width = 2;
      rbox.x = MIN2(rbox.x, (int)pt->width0 - 2);
   }
   if (rbox.height < 2) {
      rbox.height = 2;
      rbox.y = MIN2(rbox.y, (int)pt->height0 - 2);
   }
   *ox = box->x - rbox.x;
   *oy = box->y - rbox.y;

   tmpl.target = PIPE_TEXTURE_2D;
   tmpl.width0 = rbox.width;
   tmpl.height0 = rbox.height;
   tmpl.depth0 = 1;
   tmpl.array_size = 1;
   tmpl.last_level = 0;
   tmpl.nr_samples = tmpl.nr_storage_samples = 0;
   tmpl.bind &= PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW;
   res = pscreen->resource_create(pscreen, &tmpl);
   if (!res || !resolve)
      return res;

   memset(&bi, 0, sizeof(bi));
   bi.src.resource = pt;
   bi.src.format = pt->format;
   bi.src.box = rbox;
   bi.dst.resource = res;
   bi.dst.format = pt->format;
   u_box_2d(0, 0, rbox.width, rbox.height, &bi.dst.box);
   bi.mask = util_format_get_mask(pt->format);
   nv30_resource_resolve(nv30, &bi, one ? NEAREST : BILINEAR);
   /* a following copy may run on the other copy engine */
   if (nv30->base.wait_copy_engines)
      nv30->base.wait_copy_engines(&nv30->base);
   return res;
}

/* no stencil export on NV30/NV40: the stencil part of a blit on the CPU,
 * nearest, flips (a negative source extent) and the scissor included
 */
static void
nv30_blit_stencil(struct pipe_context *pipe, const struct pipe_blit_info *info)
{
   const struct pipe_box *sb = &info->src.box, *db = &info->dst.box;
   struct pipe_box sbox = *sb, dbox;
   struct pipe_transfer *stx = NULL, *dtx = NULL;
   const uint8_t *smap = NULL;
   uint8_t *dmap = NULL, *srow, *drow;
   int x0 = db->x, x1 = db->x + db->width, y0 = db->y, y1 = db->y + db->height;
   int x, y;

   if (info->scissor_enable) {
      x0 = MAX2(x0, (int)info->scissor.minx);
      x1 = MIN2(x1, (int)info->scissor.maxx);
      y0 = MAX2(y0, (int)info->scissor.miny);
      y1 = MIN2(y1, (int)info->scissor.maxy);
   }
   if (x0 >= x1 || y0 >= y1 || !sb->width || !sb->height || !db->width || !db->height)
      return;
   if (sbox.width < 0) {
      sbox.x += sbox.width;
      sbox.width = -sbox.width;
   }
   if (sbox.height < 0) {
      sbox.y += sbox.height;
      sbox.height = -sbox.height;
   }
   sbox.depth = 1;
   u_box_2d_zslice(x0, y0, db->z, x1 - x0, y1 - y0, &dbox);

   srow = malloc(sbox.width);
   drow = malloc(x1 - x0);
   if (srow && drow) {
      smap = pipe->texture_map(pipe, info->src.resource, info->src.level,
                               PIPE_MAP_READ, &sbox, &stx);
      dmap = pipe->texture_map(pipe, info->dst.resource, info->dst.level,
                               PIPE_MAP_READ | PIPE_MAP_WRITE, &dbox, &dtx);
   }
   for (y = y0; smap && dmap && y < y1; y++) {
      int sy = sb->y + (int)floorf((y - db->y + 0.5f) * sb->height / db->height) - sbox.y;

      util_format_unpack_s_8uint(info->src.resource->format, srow,
                                 smap + CLAMP(sy, 0, sbox.height - 1) * stx->stride,
                                 sbox.width);
      for (x = x0; x < x1; x++) {
         int sx = sb->x + (int)floorf((x - db->x + 0.5f) * sb->width / db->width) - sbox.x;

         drow[x - x0] = srow[CLAMP(sx, 0, sbox.width - 1)];
      }
      util_format_pack_s_8uint(info->dst.resource->format,
                               dmap + (y - y0) * dtx->stride, drow, x1 - x0);
   }
   if (dmap)
      pipe->texture_unmap(pipe, dtx);
   if (smap)
      pipe->texture_unmap(pipe, stx);
   free(drow);
   free(srow);
}

void
nv30_blit(struct pipe_context *pipe,
          const struct pipe_blit_info *blit_info)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct pipe_blit_info info = *blit_info;
   struct pipe_resource *tmp = NULL;

   nv30_zcull_touch(nv30, info.dst.resource);
   if (info.src.resource->nr_samples > 1 &&
       info.dst.resource->nr_samples <= 1) {
      const enum pipe_format format = info.src.resource->format;
      const bool one = util_format_is_depth_or_stencil(format) ||
                       util_format_is_pure_integer(format);
      struct pipe_box box = info.src.box;
      int ox, oy;

      if (info.render_condition_enable && !nv30_render_condition_passes(nv30))
         return;
      info.render_condition_enable = false;

      /* SIFM resolves 1:1 without conversion into a destination of 2x2 or
       * more from 64 byte aligned offsets
       */
      if (info.src.format == format && info.dst.format == format &&
          info.dst.resource->format == format &&
          info.mask == util_format_get_mask(format) &&
          info.src.box.width == info.dst.box.width &&
          info.src.box.height == info.dst.box.height &&
          info.src.box.width > 0 && info.src.box.height > 0 &&
          !info.dst.level && !info.dst.box.x && !info.dst.box.y && !info.dst.box.z &&
          (info.dst.resource->target == PIPE_TEXTURE_2D ||
           info.dst.resource->target == PIPE_TEXTURE_RECT) &&
          info.dst.resource->width0 >= 2 && info.dst.resource->height0 >= 2) {
         nv30_resource_resolve(nv30, &info, one ? NEAREST : BILINEAR);
         return;
      }

      /* otherwise resolve to a temporary, the blit continues from there */
      if (box.width < 0) {
         box.x += box.width;
         box.width = -box.width;
      }
      if (box.height < 0) {
         box.y += box.height;
         box.height = -box.height;
      }
      tmp = nv30_resolve_copy(nv30, info.src.resource, &box, true, &ox, &oy);
      if (!tmp)
         return;
      info.src.resource = tmp;
      info.src.level = 0;
      info.src.box.x = ox + (info.src.box.width < 0 ? box.width : 0);
      info.src.box.y = oy + (info.src.box.height < 0 ? box.height : 0);
      info.src.box.z = 0;
   }

   if (util_try_blit_via_copy_region(pipe, &info, nv30->render_cond_query != NULL)) {
      goto out; /* done */
   }

   if (info.mask & PIPE_MASK_S) {
      if (!info.render_condition_enable || nv30_render_condition_passes(nv30))
         nv30_blit_stencil(pipe, &info);
      info.mask &= ~PIPE_MASK_S;
      if (!info.mask)
         goto out;
   }

   if (!util_blitter_is_blit_supported(nv30->blitter, &info)) {
      debug_printf("nv30: blit unsupported %s -> %s\n",
                   util_format_short_name(info.src.resource->format),
                   util_format_short_name(info.dst.resource->format));
      goto out;
   }

   /* XXX turn off occlusion queries */

   nv30_blitter_save(nv30);
   /* a blit within the render condition keeps the hardware condition on */
   if (info.render_condition_enable)
      util_blitter_save_render_condition(nv30->blitter, NULL, false, 0);
   util_blitter_blit(nv30->blitter, &info, NULL);
out:
   pipe_resource_reference(&tmp, NULL);
}

/* the state the util_blitter operations restore */
void
nv30_blitter_save(struct nv30_context *nv30)
{
   struct pipe_constant_buffer cb = {
      .buffer = nv30->fragprog.constbuf,
      .buffer_size = nv30->fragprog.constbuf_nr * 4 * sizeof(float),
   };

   util_blitter_save_vertex_buffers(nv30->blitter, nv30->vtxbuf, nv30->num_vtxbufs);
   util_blitter_save_vertex_elements(nv30->blitter, nv30->vertex);
   util_blitter_save_vertex_shader(nv30->blitter, nv30->vertprog.program);
   util_blitter_save_rasterizer(nv30->blitter, nv30->rast);
   util_blitter_save_viewport(nv30->blitter, &nv30->viewport);
   util_blitter_save_scissor(nv30->blitter, &nv30->scissor);
   util_blitter_save_fragment_shader(nv30->blitter, nv30->fragprog.cso);
   assert(nv30->blitter->cb_slot == 0);
   util_blitter_save_fragment_constant_buffer_slot(nv30->blitter, &cb);
   util_blitter_save_blend(nv30->blitter, nv30->blend);
   util_blitter_save_depth_stencil_alpha(nv30->blitter,
                                         nv30->zsa);
   util_blitter_save_stencil_ref(nv30->blitter, &nv30->stencil_ref);
   util_blitter_save_sample_mask(nv30->blitter, nv30->sample_mask, 0);
   util_blitter_save_framebuffer(nv30->blitter, &nv30->framebuffer);
   util_blitter_save_fragment_sampler_states(nv30->blitter,
                     nv30->fragprog.num_samplers,
                     (void**)nv30->fragprog.samplers);
   util_blitter_save_fragment_sampler_views(nv30->blitter,
                     nv30->fragprog.num_textures, nv30->fragprog.textures);
   util_blitter_save_render_condition(nv30->blitter, nv30->render_cond_query,
                                      nv30->render_cond_cond, nv30->render_cond_mode);
}

void
nv30_flush_resource(struct pipe_context *pipe,
                    struct pipe_resource *resource)
{
}

void *
nv30_miptree_transfer_map(struct pipe_context *pipe, struct pipe_resource *pt,
                          unsigned level, unsigned usage,
                          const struct pipe_box *box,
                          struct pipe_transfer **ptransfer)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nv30_miptree *mt = nv30_miptree(pt);
   struct nv30_transfer *tx;
   unsigned access = 0;
   uint32_t base;
   int ret;

   tx = CALLOC_STRUCT(nv30_transfer);
   if (!tx)
      return NULL;
   pipe_resource_reference(&tx->base.resource, pt);
   tx->base.level = level;
   tx->base.usage = usage;
   tx->base.box = *box;
   tx->base.stride = align(util_format_get_nblocksx(pt->format, box->width) *
                           util_format_get_blocksize(pt->format), 64);
   tx->base.layer_stride = util_format_get_nblocksy(pt->format, box->height) *
                           tx->base.stride;

   tx->nblocksx = util_format_get_nblocksx(pt->format, box->width);
   tx->nblocksy = util_format_get_nblocksy(pt->format, box->height);

   define_rect(pt, level, box->z, box->x, box->y,
               box->width, box->height, &tx->img);

   /* the samples are a 2x surface: maps go through a resolved copy */
   if (pt->nr_samples > 1) {
      int ox, oy;

      tx->resolved = nv30_resolve_copy(nv30, pt, box, usage & PIPE_MAP_READ, &ox, &oy);
      if (!tx->resolved) {
         pipe_resource_reference(&tx->base.resource, NULL);
         FREE(tx);
         return NULL;
      }
      tx->rx = ox;
      tx->ry = oy;
      define_rect(tx->resolved, 0, 0, ox, oy, box->width, box->height, &tx->img);
   }

   /* staging from the GART sub-allocator: a kernel buffer per transfer cost
    * most of small uploads (glBitmap)
    */
   base = 0;
   if (nv30->base.copy_release)
      tx->tmp.bo = nv30_stage_get(nv30->screen, tx->base.layer_stride * tx->base.box.depth);
   if (!tx->tmp.bo)
      tx->mm = nouveau_mm_allocate(nv30->screen->base.mm_GART,
                                   tx->base.layer_stride * tx->base.box.depth,
                                   &tx->tmp.bo, &base);
   if (!tx->tmp.bo) {
      pipe_resource_reference(&tx->resolved, NULL);
      pipe_resource_reference(&tx->base.resource, NULL);
      FREE(tx);
      return NULL;
   }

   tx->tmp.domain = NOUVEAU_BO_GART;
   tx->tmp.offset = base;
   tx->tmp.pitch  = tx->base.stride;
   tx->tmp.cpp    = tx->img.cpp;
   tx->tmp.w      = tx->nblocksx;
   tx->tmp.h      = tx->nblocksy;
   tx->tmp.d      = 1;
   tx->tmp.x0     = 0;
   tx->tmp.y0     = 0;
   tx->tmp.x1     = tx->tmp.w;
   tx->tmp.y1     = tx->tmp.h;
   tx->tmp.z      = 0;

   if (usage & PIPE_MAP_READ) {
      bool is_3d = mt->base.base.target == PIPE_TEXTURE_3D;
      unsigned offset = tx->img.offset;
      unsigned z = tx->img.z;
      unsigned i;
      for (i = 0; i < box->depth; ++i) {
         nv30_transfer_rect(nv30, NEAREST, &tx->img, &tx->tmp);
         if (is_3d && mt->swizzled)
            tx->img.z++;
         else if (is_3d)
            tx->img.offset += mt->level[level].zslice_size;
         else
            tx->img.offset += mt->layer_size;
         tx->tmp.offset += tx->base.layer_stride;
      }
      tx->img.z = z;
      tx->img.offset = offset;
      tx->tmp.offset = base;
      nv30_tile_fence(nv30, pt);
      if (nv30->base.wait_copy_engines)
         nv30->base.wait_copy_engines(&nv30->base);
   }

   /* the range is new: only reads wait for the copy into it (the whole
    * slab, rare)
    */
   if (tx->tmp.bo->map && !(usage & PIPE_MAP_READ)) {
      *ptransfer = &tx->base;
      return (uint8_t *)tx->tmp.bo->map + base;
   }

   if (usage & PIPE_MAP_READ)
      access |= NOUVEAU_BO_RD;

   ret = BO_MAP(nv30->base.screen, tx->tmp.bo, access, nv30->base.client);
   if (ret) {
      if (tx->mm)
         nouveau_mm_free(tx->mm);
      nouveau_bo_ref(NULL, &tx->tmp.bo);
      pipe_resource_reference(&tx->resolved, NULL);
      pipe_resource_reference(&tx->base.resource, NULL);
      FREE(tx);
      return NULL;
   }

   *ptransfer = &tx->base;
   return (uint8_t *)tx->tmp.bo->map + base;
}

void
nv30_miptree_transfer_unmap(struct pipe_context *pipe,
                            struct pipe_transfer *ptx)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nv30_transfer *tx = nv30_transfer(ptx);
   struct nv30_miptree *mt = nv30_miptree(tx->base.resource);
   unsigned i;

   if (ptx->usage & PIPE_MAP_WRITE) {
      bool is_3d = mt->base.base.target == PIPE_TEXTURE_3D;

      nv30_zcull_touch(nv30, &mt->base.base);
      for (i = 0; i < tx->base.box.depth; ++i) {
         nv30_transfer_rect(nv30, NEAREST, &tx->tmp, &tx->img);
         if (is_3d && mt->swizzled)
            tx->img.z++;
         else if (is_3d)
            tx->img.offset += mt->level[tx->base.level].zslice_size;
         else
            tx->img.offset += mt->layer_size;
         tx->tmp.offset += tx->base.layer_stride;
      }

      /* multisampled: every sample of a pixel takes the written value */
      if (tx->resolved) {
         struct nv30_rect src, dst;

         if (nv30->base.wait_copy_engines)
            nv30->base.wait_copy_engines(&nv30->base);
         define_rect(tx->resolved, 0, 0, tx->rx, tx->ry,
                     tx->base.box.width, tx->base.box.height, &src);
         define_rect(&mt->base.base, tx->base.level, tx->base.box.z, tx->base.box.x,
                     tx->base.box.y, tx->base.box.width, tx->base.box.height, &dst);
         nv30_transfer_rect(nv30, NEAREST, &src, &dst);
      }
      nv30_tile_fence(nv30, &mt->base.base);

      /* Allow the copies above to finish executing before freeing the source */
      if (nv30->base.copy_release) {
         nv30->base.copy_release(&nv30->base, tx->tmp.bo, tx->mm,
                                 tx->base.layer_stride * tx->base.box.depth);
      } else {
         if (tx->mm)
            nouveau_fence_work(nv30->base.fence, nouveau_mm_free_work, tx->mm);
         nouveau_fence_work(nv30->base.fence,
                            nouveau_fence_unref_bo, tx->tmp.bo);
      }
   } else {
      if (tx->mm)
         nouveau_mm_free(tx->mm);
      nouveau_bo_ref(NULL, &tx->tmp.bo);
   }
   pipe_resource_reference(&tx->resolved, NULL);
   pipe_resource_reference(&ptx->resource, NULL);
   FREE(tx);
}

/* NV40 class (G70, RSX) render target formats that must be linear (see
 * nv30_miptree_layout);
 * the state tracker renders into textures without the render target bind
 * too: luminance and intensity uploads as red
 */
static bool
nv30_miptree_linear_rt(struct pipe_screen *pscreen, enum pipe_format format)
{
   const enum pipe_format red =
      util_format_intensity_to_red(util_format_luminance_to_red(util_format_linear(format)));
   unsigned hw;

   if (util_format_is_float(format))
      return true;
   hw = nv30_format(pscreen, format)->hw;
   if (hw != NV30_3D_RT_FORMAT_COLOR_B8 && hw != NV30_3D_RT_FORMAT_COLOR_G8B8)
      hw = nv30_format(pscreen, red)->hw;
   return hw == NV30_3D_RT_FORMAT_COLOR_B8 || hw == NV30_3D_RT_FORMAT_COLOR_G8B8;
}

/* the levels of @mt, linear also when @linear, swizzled where possible:
 * the storage size, the RSX tile pitch in @tile_pitch (0 untiled)
 */
static unsigned
nv30_miptree_layout(struct pipe_screen *pscreen, struct nv30_miptree *mt, bool linear,
                    unsigned *tile_pitch)
{
   struct pipe_resource *pt = &mt->base.base;
   unsigned w = pt->width0 << mt->ms_x;
   unsigned h = pt->height0 << mt->ms_y;
   unsigned d = (pt->target == PIPE_TEXTURE_3D) ? pt->depth0 : 1;
   unsigned blocksz = util_format_get_blocksize(pt->format);
   unsigned size, l;

   mt->uniform_pitch = 0;
   mt->swizzled = false;

   /* the swizzled layout of formats wider than 32 bit (FP16/FP32) is not
    * known, keep them linear; compressed formats are handled below
    */
   /* a swizzled float, B8 or G8B8 render target raises PGRAPH STATE_INVALID
    * on the RSX, a swizzled one 1 pixel wide and taller DATA_ERROR on the RSX
    * and the G70: glamor's 1xN pixmaps, the last levels of tall mipmaps
    * (generated by rendering into them)
    */
   /* a slice of a swizzled 3D texture is no 2D surface: 3D render targets linear */
   if (linear ||
       (pt->bind & PIPE_BIND_LINEAR) ||
       (pt->target == PIPE_TEXTURE_RECT) ||
       (pt->bind & PIPE_BIND_SCANOUT) ||
       (nv30_screen(pscreen)->eng3d->oclass >= NV40_3D_CLASS &&
        nv30_miptree_linear_rt(pscreen, pt->format)) ||
       (nv30_screen(pscreen)->eng3d->oclass >= NV40_3D_CLASS && pt->target == PIPE_TEXTURE_3D &&
        (pt->bind & PIPE_BIND_RENDER_TARGET)) ||
       ((pt->bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) &&
        pt->width0 < pt->height0 &&
        pt->last_level >= util_logbase2(pt->width0)) ||
       (blocksz > 4 && !util_format_is_compressed(pt->format)) ||
       !util_is_power_of_two_or_zero(pt->width0) ||
       !util_is_power_of_two_or_zero(pt->height0) ||
       !util_is_power_of_two_or_zero(pt->depth0) ||
       mt->ms_mode) {
      mt->uniform_pitch = util_format_get_nblocksx(pt->format, w) * blocksz;
      mt->uniform_pitch = align(mt->uniform_pitch, 64);
      /* ps3av scans out with pitch = width * 4 */
      if ((pt->bind & PIPE_BIND_SCANOUT) && !nv30_screen(pscreen)->base.drm->rsx) {
         struct nv30_screen *screen = nv30_screen(pscreen);
         int pitch_align = MAX2(
               screen->eng3d->oclass >= NV40_3D_CLASS ? 1024 : 256,
               /* round_down_pow2(mt->uniform_pitch / 4) */
               1 << (util_last_bit(mt->uniform_pitch / 4) - 1));
         mt->uniform_pitch = align(mt->uniform_pitch, pitch_align);
      }
   }

   /* RSX tiled regions: a hardware tile pitch, 64 KiB size and alignment */
   *tile_pitch = nv30_tile_pitch(pscreen, pt, mt->uniform_pitch);
   if (*tile_pitch)
      mt->uniform_pitch = *tile_pitch;

   if (util_format_is_compressed(pt->format)) {
      // Compressed (DXT) formats are packed tightly. We don't mark them as
      // swizzled, since their layout is largely linear. However we do end up
      // omitting the LINEAR flag when texturing them, as the levels are not
      // uniformly sized (for POT sizes).
   } else if (!mt->uniform_pitch) {
      mt->swizzled = true;
   }

   size = 0;
   for (l = 0; l <= pt->last_level; l++) {
      struct nv30_miptree_level *lvl = &mt->level[l];
      unsigned nbx = util_format_get_nblocksx(pt->format, w);
      unsigned nby = util_format_get_nblocksy(pt->format, h);

      lvl->offset = size;
      lvl->pitch  = mt->uniform_pitch;
      if (!lvl->pitch)
         lvl->pitch = nbx * blocksz;

      lvl->zslice_size = lvl->pitch * nby;
      /* RSX tiles are 256 bytes by 64 lines, rendering touches whole tiles */
      if (*tile_pitch)
         lvl->zslice_size = lvl->pitch * align(nby, 64);
      size += lvl->zslice_size * d;

      w = u_minify(w, 1);
      h = u_minify(h, 1);
      d = u_minify(d, 1);
   }

   mt->layer_size = size;
   if (pt->target == PIPE_TEXTURE_CUBE) {
      if (!mt->uniform_pitch)
         mt->layer_size = align(mt->layer_size, 128);
      size = mt->layer_size * 6;
   }

   if (*tile_pitch)
      size = align(size, 0x10000);
   return size;
}

struct pipe_resource *
nv30_miptree_create(struct pipe_screen *pscreen,
                    const struct pipe_resource *tmpl)
{
   struct nouveau_device *dev = nouveau_screen(pscreen)->device;
   struct nv30_miptree *mt = CALLOC_STRUCT(nv30_miptree);
   struct pipe_resource *pt = &mt->base.base;
   unsigned size, tile_pitch;
   int ret;

   mt->zcull = -1;
   mt->tile = -1;
   switch (tmpl->nr_samples) {
   case 4:
      mt->ms_mode = 0x00004000;
      mt->ms_x = 1;
      mt->ms_y = 1;
      break;
   case 2:
      mt->ms_mode = 0x00003000;
      mt->ms_x = 1;
      mt->ms_y = 0;
      break;
   default:
      mt->ms_mode = 0x00000000;
      mt->ms_x = 0;
      mt->ms_y = 0;
      break;
   }

   *pt = *tmpl;
   pipe_reference_init(&pt->reference, 1);
   pt->screen = pscreen;

   size = nv30_miptree_layout(pscreen, mt, false, &tile_pitch);
   ret = nouveau_bo_new(dev, NOUVEAU_BO_VRAM, tile_pitch ? 0x10000 : 256, size, NULL, &mt->base.bo);
   if (ret) {
      FREE(mt);
      return NULL;
   }

   mt->base.domain = NOUVEAU_BO_VRAM;
   if (tile_pitch)
      nv30_tile_bind(pscreen, mt);
   return &mt->base.base;
}

/* RSX: a swizzled depth buffer drawn with a linear color buffer (the depth
 * buffer of a window of power of two size) gets linear storage, the
 * contents copied; single level 2D ones only, false otherwise
 */
bool
nv30_miptree_relayout_linear(struct nv30_context *nv30, struct pipe_resource *pt)
{
   struct pipe_screen *pscreen = pt->screen;
   struct nv30_miptree *mt = nv30_miptree(pt);
   struct nv30_miptree old = *mt;
   struct nv30_rect src, dst;
   unsigned size, tile_pitch;

   if (!mt->swizzled || pt->target != PIPE_TEXTURE_2D || pt->last_level || pt->array_size > 1)
      return false;

   size = nv30_miptree_layout(pscreen, mt, true, &tile_pitch);
   mt->base.bo = NULL;
   if (nouveau_bo_new(nouveau_screen(pscreen)->device, NOUVEAU_BO_VRAM,
                      tile_pitch ? 0x10000 : 256, size, NULL, &mt->base.bo)) {
      *mt = old;
      return false;
   }

   define_rect(&old.base.base, 0, 0, 0, 0, pt->width0, pt->height0, &src);
   define_rect(pt, 0, 0, 0, 0, pt->width0, pt->height0, &dst);
   nv30_transfer_rect(nv30, NEAREST, &src, &dst);

   /* the old storage lives until the copy ran, ZCULL binds again */
   nouveau_fence_work(nv30->base.fence, nouveau_fence_unref_bo, old.base.bo);
   nv30_zcull_release(nv30->screen, mt);
   mt->zcull = -1;
   if (tile_pitch)
      nv30_tile_bind(pscreen, mt);
   nv30_tile_fence(nv30, pt);
   nv30_miptree_written(pt);
   return true;
}

struct pipe_resource *
nv30_miptree_from_handle(struct pipe_screen *pscreen,
                         const struct pipe_resource *tmpl,
                         struct winsys_handle *handle)
{
   struct nv30_miptree *mt;
   unsigned stride;

   /* only supports 2D, non-mipmapped textures for the moment */
   if ((tmpl->target != PIPE_TEXTURE_2D &&
        tmpl->target != PIPE_TEXTURE_RECT) ||
       tmpl->last_level != 0 ||
       tmpl->depth0 != 1 ||
       tmpl->array_size > 1)
      return NULL;

   mt = CALLOC_STRUCT(nv30_miptree);
   if (!mt)
      return NULL;
   mt->zcull = -1;
   mt->tile = -1;

   mt->base.bo = nouveau_screen_bo_from_handle(pscreen, handle, &stride);
   if (mt->base.bo == NULL) {
      FREE(mt);
      return NULL;
   }

   mt->base.base = *tmpl;
   pipe_reference_init(&mt->base.base.reference, 1);
   mt->base.base.screen = pscreen;
   mt->uniform_pitch = stride;
   mt->level[0].pitch = mt->uniform_pitch;
   mt->level[0].offset = 0;
   /* where the imported buffer lives */
   mt->base.domain = (mt->base.bo->flags & NOUVEAU_BO_GART) ? NOUVEAU_BO_GART : NOUVEAU_BO_VRAM;

   /* no need to adjust bo reference count */
   return &mt->base.base;
}

/* the hardware view of @tmpl's level and layers of @pt, without a reference */
void
nv30_surface_init(struct nv30_surface *ns, struct pipe_resource *pt,
                  const struct pipe_surface *tmpl)
{
   struct nv30_miptree *mt = nv30_miptree(pt); /* guaranteed */
   struct pipe_surface *ps = &ns->base;
   struct nv30_miptree_level *lvl = &mt->level[tmpl->level];

   ps->texture = pt;
   ps->format = tmpl->format;
   ps->level = tmpl->level;
   ps->first_layer = tmpl->first_layer;
   ps->last_layer = tmpl->last_layer;

   ns->width = u_minify(pt->width0, ps->level);
   ns->height = u_minify(pt->height0, ps->level);
   ns->depth = ps->last_layer - ps->first_layer + 1;
   ns->offset = layer_offset(pt, ps->level, ps->first_layer);
   if (mt->swizzled)
      ns->pitch = 4096; /* random, just something the hw won't reject.. */
   else
      ns->pitch = lvl->pitch;
}

static struct pipe_surface *
nv30_miptree_surface_new(struct pipe_context *pipe,
                         struct pipe_resource *pt,
                         const struct pipe_surface *tmpl)
{
   struct nv30_surface *ns = CALLOC_STRUCT(nv30_surface);

   if (!ns)
      return NULL;
   nv30_surface_init(ns, pt, tmpl);
   ns->base.texture = NULL;
   pipe_resource_reference(&ns->base.texture, pt);
   return &ns->base;
}

static void
nv30_miptree_surface_del(struct pipe_context *pipe, struct pipe_surface *ps)
{
   nv30_tile_fence(nv30_context(pipe), ps->texture);
   pipe_resource_reference(&ps->texture, NULL);
   FREE(ps);
}

void
nv30_framebuffer_init(struct pipe_context *pctx,
                      const struct pipe_framebuffer_state *fb,
                      struct pipe_surface **cbufs,
                      struct pipe_surface **zsbuf)
{
   return nv_framebuffer_init(pctx, fb, cbufs, zsbuf,
                              nv30_miptree_surface_new,
                              nv30_miptree_surface_del);
}

/* a draw or clear writes the bound surfaces */
void
nv30_framebuffer_written(struct nv30_context *nv30)
{
   struct pipe_framebuffer_state *fb = &nv30->framebuffer;
   unsigned i;

   for (i = 0; i < fb->nr_cbufs; i++) {
      nv30_miptree_written(fb->cbufs[i].texture);
      nv30_resource_used_3d(nv30, fb->cbufs[i].texture);
   }
   nv30_miptree_written(fb->zsbuf.texture);
   nv30_resource_used_3d(nv30, fb->zsbuf.texture);
   for (i = 0; i < nv30->fragprog.num_textures; i++)
      if (nv30->fragprog.textures[i])
         nv30_resource_used_3d(nv30, nv30->fragprog.textures[i]->texture);
   for (i = 0; i < nv30->vertprog.num_textures; i++) {
      struct nv30_sampler_view *sv = (void *)nv30->vertprog.textures[i];

      if (sv) {
         nv30_resource_used_3d(nv30, sv->pipe.texture);
         if (sv->vtx_view)
            nv30_resource_used_3d(nv30, sv->vtx_view->texture);
      }
   }
}
