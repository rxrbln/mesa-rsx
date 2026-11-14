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

#include "draw/draw_context.h"
#include "tgsi/tgsi_parse.h"
#include "nir/nir_to_tgsi.h"

#include "nv_object.xml.h"
#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_format.h"
#include "nv30/nv30_winsys.h"
#include "nv30/nvfx_shader.h"

static void
nv30_fragprog_upload(struct nv30_context *nv30)
{
   struct nouveau_context *nv = &nv30->base;
   struct nv30_fragprog *fp = nv30->fragprog.program;
   struct pipe_context *pipe = &nv30->base.pipe;

   if (unlikely(!fp->buffer))
      fp->buffer = pipe_buffer_create(pipe->screen, 0, 0, fp->insn_len * 4);

#if !UTIL_ARCH_BIG_ENDIAN
   pipe_buffer_write(pipe, fp->buffer, 0, fp->insn_len * 4, fp->insn);
#else
   {
      struct pipe_transfer *transfer;
      uint32_t *map;
      int i;

      map = pipe_buffer_map(pipe, fp->buffer,
                            PIPE_MAP_WRITE | PIPE_MAP_DISCARD_WHOLE_RESOURCE,
                            &transfer);
      for (i = 0; i < fp->insn_len; i++)
         *map++ = nv30_fragprog_word(fp->insn[i]);
      pipe_buffer_unmap(pipe, transfer);
   }
#endif

   if (nv04_resource(fp->buffer)->domain != NOUVEAU_BO_VRAM)
      nouveau_buffer_migrate(nv, nv04_resource(fp->buffer), NOUVEAU_BO_VRAM);
}

/* store the current code as a variant, make the one of @key current */
static void
nv30_fragprog_select_variant(struct nv30_fragprog *fp, const struct nv30_fragprog_key *key)
{
   struct nv30_fragprog_variant cur = {
      fp->key, {
         fp->translated, fp->insn, fp->insn_len, { 0 }, fp->consts, fp->nr_consts,
         fp->buffer, fp->vp_or, fp->fp_control, fp->point_sprite_control,
         fp->coord_conventions, fp->texcoords, fp->rt_enable,
      },
   };
   struct nv30_fragprog_code want = { 0 };
   bool found = false;

   memcpy(cur.code.texcoord, fp->texcoord, sizeof(cur.code.texcoord));
   util_dynarray_foreach(&fp->variants, struct nv30_fragprog_variant, v) {
      if (!memcmp(&v->key, key, sizeof(*key))) {
         want = v->code;
         *v = cur;
         found = true;
         break;
      }
   }
   if (!found)
      util_dynarray_append(&fp->variants, cur);

   fp->translated = want.translated;
   fp->insn = want.insn;
   fp->insn_len = want.insn_len;
   memcpy(fp->texcoord, want.texcoord, sizeof(fp->texcoord));
   fp->consts = want.consts;
   fp->nr_consts = want.nr_consts;
   fp->buffer = want.buffer;
   fp->vp_or = want.vp_or;
   fp->fp_control = want.fp_control;
   fp->point_sprite_control = want.point_sprite_control;
   fp->coord_conventions = want.coord_conventions;
   fp->texcoords = want.texcoords;
   fp->rt_enable = want.rt_enable;
   fp->key = *key;
}

/* B8 and G8B8 surfaces (R8, R8G8) store the shader's blue (and green) */
enum nv30_rt_remap
nv30_rt_remap(struct nv30_context *nv30)
{
   const struct pipe_framebuffer_state *fb = &nv30->framebuffer;

   if (!fb->nr_cbufs || !fb->cbufs[0].texture)
      return NV30_RT_REMAP_NONE;
   switch (fb->cbufs[0].format) {
   case PIPE_FORMAT_R8_UNORM:
      return NV30_RT_REMAP_B8;
   case PIPE_FORMAT_R8G8_UNORM:
      return NV30_RT_REMAP_G8B8;
   default:
      return NV30_RT_REMAP_NONE;
   }
}

/* an RSX FP32 color surface */
static bool
nv30_rt_fp32(struct nv30_context *nv30)
{
   const struct pipe_framebuffer_state *fb = &nv30->framebuffer;
   unsigned hw;

   if (!nv30->screen->base.drm->rsx || !fb->nr_cbufs || !fb->cbufs[0].texture)
      return false;
   hw = nv30_format(&nv30->screen->base.base, fb->cbufs[0].format)->hw;
   return hw == NV30_3D_RT_FORMAT_COLOR_A32B32G32R32_FLOAT ||
          hw == NV30_3D_RT_FORMAT_COLOR_R32_FLOAT;
}

/* the RSX has no alpha test on FP32 color surfaces */
bool
nv30_alpha_test_in_fp(struct nv30_context *nv30)
{
   return nv30->zsa && nv30->zsa->pipe.alpha_enabled && nv30_rt_fp32(nv30);
}

/* the hardware generates point coordinates from the upper left only */
static void
nv30_fragprog_key(struct nv30_context *nv30, const struct nv30_fragprog *fp,
                  struct nv30_fragprog_key *key)
{
   const struct pipe_rasterizer_state *rast = nv30->rast ? &nv30->rast->pipe : NULL;
   unsigned unit;

   memset(key, 0, sizeof(*key));
   key->rt_remap = nv30_rt_remap(nv30);
   /* FP16 color exports lose FP32 precision and range */
   key->fp32_out = nv30_rt_fp32(nv30);
   key->pcoord_flip = rast && rast->point_quad_rasterization &&
                      rast->sprite_coord_mode == PIPE_SPRITE_COORD_LOWER_LEFT;
   if (key->pcoord_flip) {
      for (unit = 0; unit < fp->info.num_inputs; unit++) {
         const unsigned index = fp->info.input_semantic_index[unit];

         if (fp->info.input_semantic_name[unit] == TGSI_SEMANTIC_TEXCOORD && index < 8)
            key->pcoord_flip_tc |= rast->sprite_coord_enable & (1u << index);
      }
   }
   /* the RSX with GCM's render target modes only: several targets are MRT,
    * color 0 is copied (NV40 broadcasts without the MRT bit)
    */
   key->color_broadcast = nv30->screen->base.drm->rsx && nv30->framebuffer.nr_cbufs > 1 &&
                          fp->info.properties[TGSI_PROPERTY_FS_COLOR0_WRITES_ALL_CBUFS];
   if (nv30_alpha_test_in_fp(nv30)) {
      key->alpha_func = nv30->zsa->pipe.alpha_func + 1;
      key->alpha_ref = nv30->zsa->pipe.alpha_ref_value;
   }

   for (unit = 0; unit < nv30->fragprog.num_textures; unit++) {
      const struct nv30_sampler_view *sv = (void *)nv30->fragprog.textures[unit];

      if (unit < nv30->fragprog.num_samplers &&
          nv30_fragtex_depth_read(sv, nv30->fragprog.samplers[unit])) {
         key->depth_read |= 1u << unit;
         key->depth_z16 |= sv->depth_z16 << unit;
         key->depth_filtered |= (!sv->depth_z16 &&
                                 nv30_sampler_filtered(nv30->fragprog.samplers[unit])) << unit;
         key->depth_swz[unit] = sv->pipe.swizzle_r | sv->pipe.swizzle_g << 3 |
                                sv->pipe.swizzle_b << 6 | sv->pipe.swizzle_a << 9;
      } else if (sv && sv->fp_remap) {
         key->fp_remap |= 1u << unit;
         key->fp_swz[unit] = sv->fp_swz;
      }
   }
}

void
nv30_fragprog_validate(struct nv30_context *nv30)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nouveau_object *eng3d = nv30->screen->eng3d;
   struct nv30_fragprog *fp = nv30->fragprog.program;
   struct nv30_fragprog_key key;
   bool upload = false;
   int i;

   /* also runs for framebuffer changes, possibly before a program is bound */
   if (!fp)
      return;

   nv30_fragprog_key(nv30, fp, &key);
   if (memcmp(&fp->key, &key, sizeof(key))) {
      nv30_fragprog_select_variant(fp, &key);
      nv30->state.fragprog = NULL;
   }

   if (!fp->translated) {
      _nvfx_fragprog_translate(eng3d->oclass, fp, &nv30->base.debug);
      if (!fp->translated)
         return;

      upload = true;
   }

   /* update constants, also needs to be done on every fp switch as we
    * have no idea whether the constbuf changed in the meantime
    */
   if (nv30->fragprog.constbuf) {
      struct pipe_resource *constbuf = nv30->fragprog.constbuf;
      uint32_t *cbuf = (uint32_t *)nv04_resource(constbuf)->data;

      for (i = 0; i < fp->nr_consts; i++) {
         unsigned off = fp->consts[i].offset;
         unsigned idx = fp->consts[i].index * 4;

         if (!memcmp(&fp->insn[off], &cbuf[idx], 4 * 4))
            continue;
         memcpy(&fp->insn[off], &cbuf[idx], 4 * 4);
         upload = true;
      }
   }

   if (upload)
      nv30_fragprog_upload(nv30);

   /* FP_ACTIVE_PROGRAM needs to be done again even if only the consts
    * were updated.  TEX_CACHE_CTL magic is not enough to convince the
    * GPU that it should re-read the fragprog from VRAM... sigh.
    */
   if (nv30->state.fragprog != fp || upload) {
      struct nv04_resource *r = nv04_resource(fp->buffer);

      if (!PUSH_SPACE(push, 8))
         return;
      PUSH_RESET(push, BUFCTX_FRAGPROG);

      BEGIN_NV04(push, NV30_3D(FP_ACTIVE_PROGRAM), 1);
      PUSH_RESRC(push, NV30_3D(FP_ACTIVE_PROGRAM), BUFCTX_FRAGPROG, r, 0,
                       NOUVEAU_BO_LOW | NOUVEAU_BO_RD | NOUVEAU_BO_OR,
                       NV30_3D_FP_ACTIVE_PROGRAM_DMA0,
                       NV30_3D_FP_ACTIVE_PROGRAM_DMA1);
      BEGIN_NV04(push, NV30_3D(FP_CONTROL), 1);
      PUSH_DATA (push, fp->fp_control);
      if (eng3d->oclass < NV40_3D_CLASS) {
         BEGIN_NV04(push, NV30_3D(FP_REG_CONTROL), 1);
         PUSH_DATA (push, 0x00010004);
         BEGIN_NV04(push, NV30_3D(TEX_UNITS_ENABLE), 1);
         PUSH_DATA (push, fp->texcoords);
      } else {
         BEGIN_NV04(push, SUBC_3D(0x0b40), 1);
         PUSH_DATA (push, 0x00000000);
      }

      nv30->state.fragprog = fp;
   }
}

static void *
nv30_fp_state_create(struct pipe_context *pipe,
                     const struct pipe_shader_state *cso)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nv30_fragprog *fp = CALLOC_STRUCT(nv30_fragprog);
   if (!fp)
      return NULL;
   fp->rsx = nv30->screen->base.drm->rsx;

   if (cso->type == PIPE_SHADER_IR_NIR) {
      fp->pipe.tokens = nir_to_tgsi(cso->ir.nir, pipe->screen);
   } else {
      assert(cso->type == PIPE_SHADER_IR_TGSI);
      /* we need to keep a local copy of the tokens */
      fp->pipe.tokens = tgsi_dup_tokens(cso->tokens);
   }

   tgsi_scan_shader(fp->pipe.tokens, &fp->info);
   util_dynarray_init(&fp->variants, NULL);

   // unfortunetly currently nv30 is switching between using hwtcl/swtcl during rendering
   // this is hack for being able to use shader-db with drm-shim
   if (debug_get_bool_option("NVFX_SHADER_STATS", false))
      _nvfx_fragprog_translate(nv30->screen->eng3d->oclass, fp, &nv30->base.debug);

   return fp;
}

static void
nv30_fp_state_delete(struct pipe_context *pipe, void *hwcso)
{
   struct nv30_fragprog *fp = hwcso;

   pipe_resource_reference(&fp->buffer, NULL);
   util_dynarray_foreach(&fp->variants, struct nv30_fragprog_variant, v) {
      pipe_resource_reference(&v->code.buffer, NULL);
      FREE(v->code.insn);
      FREE(v->code.consts);
   }
   util_dynarray_fini(&fp->variants);

   if (fp->draw)
      draw_delete_fragment_shader(nv30_context(pipe)->draw, fp->draw);

   FREE((void *)fp->pipe.tokens);
   FREE(fp->insn);
   FREE(fp->consts);
   FREE(fp);
}

static void
nv30_fp_state_bind(struct pipe_context *pipe, void *hwcso)
{
   struct nv30_context *nv30 = nv30_context(pipe);
   struct nv30_fragprog *fp = hwcso;

   /* reset the bucftx so that we don't keep a dangling reference to the fp
    * code
    */
   if (fp != nv30->state.fragprog)
      nouveau_bufctx_reset(nv30->bufctx, BUFCTX_FRAGPROG);

   nv30->fragprog.program = fp;
   /* the state object itself until nv30_draw_bind_fs sees the binds */
   if (!nv30->draw_bind_fs)
      nv30->fragprog.cso = fp;
   nv30->dirty |= NV30_NEW_FRAGPROG;
}

void
nv30_fragprog_init(struct pipe_context *pipe)
{
   pipe->create_fs_state = nv30_fp_state_create;
   pipe->bind_fs_state = nv30_fp_state_bind;
   pipe->delete_fs_state = nv30_fp_state_delete;
}
