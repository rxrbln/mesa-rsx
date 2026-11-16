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
#include "util/u_draw.h"
#include "util/u_inlines.h"
#include "util/u_prim.h"
#include "util/u_upload_mgr.h"
#include "indices/u_primconvert.h"
#include "translate/translate.h"

#include "nouveau_fence.h"
#include "nv_object.xml.h"
#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_format.h"
#include "nv30/nv30_winsys.h"

/* gl_InstanceID of the following draw: the vertex program constant for it */
void
nv30_vertprog_set_instance(struct nv30_context *nv30, unsigned instance)
{
   struct nv30_vertprog *vp = nv30->vertprog.program;
   struct nouveau_pushbuf *push = nv30->base.pushbuf;

   if (!vp || vp->instance_id < 0 || !vp->data)
      return;
   BEGIN_NV04(push, NV30_3D(VP_UPLOAD_CONST_ID), 5);
   PUSH_DATA (push, vp->data->start + vp->instance_id);
   PUSH_DATAf(push, instance);
   PUSH_DATAf(push, instance);
   PUSH_DATAf(push, instance);
   PUSH_DATAf(push, instance);
}

/* a constant attribute: stride 0, or an instanced one at nv30->instance */
static void
nv30_emit_vtxattr(struct nv30_context *nv30, struct pipe_vertex_buffer *vb,
                  struct pipe_vertex_element *ve, unsigned attr)
{
   const unsigned nc = util_format_get_nr_components(ve->src_format);
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nv04_resource *res = nv04_resource(vb->buffer.resource);
   unsigned offset = vb->buffer_offset + ve->src_offset;
   const void *data;
   float v[4];

   if (ve->instance_divisor)
      offset += nv30->instance / ve->instance_divisor * ve->src_stride;
   data = nouveau_resource_map_offset(&nv30->base, res, offset, NOUVEAU_BO_RD);

   util_format_unpack_rgba(ve->src_format, v, data, 1);

   switch (nc) {
   case 4:
      BEGIN_NV04(push, NV30_3D(VTX_ATTR_4F(attr)), 4);
      PUSH_DATAf(push, v[0]);
      PUSH_DATAf(push, v[1]);
      PUSH_DATAf(push, v[2]);
      PUSH_DATAf(push, v[3]);
      break;
   case 3:
      BEGIN_NV04(push, NV30_3D(VTX_ATTR_3F(attr)), 3);
      PUSH_DATAf(push, v[0]);
      PUSH_DATAf(push, v[1]);
      PUSH_DATAf(push, v[2]);
      break;
   case 2:
      BEGIN_NV04(push, NV30_3D(VTX_ATTR_2F(attr)), 2);
      PUSH_DATAf(push, v[0]);
      PUSH_DATAf(push, v[1]);
      break;
   case 1:
      BEGIN_NV04(push, NV30_3D(VTX_ATTR_1F(attr)), 1);
      PUSH_DATAf(push, v[0]);
      break;
   default:
      assert(0);
      break;
   }
}

static inline void
nv30_vbuf_range(struct nv30_context *nv30, int vbi,
                uint32_t *base, uint32_t *size)
{
   assert(nv30->vbo_max_index != ~0);
   *base = nv30->vbo_min_index * nv30->vertex->strides[vbi];
   *size = (nv30->vbo_max_index -
            nv30->vbo_min_index + 1) * nv30->vertex->strides[vbi];
}

static void
nv30_prevalidate_vbufs(struct nv30_context *nv30)
{
   struct pipe_vertex_buffer *vb;
   struct nv04_resource *buf;
   int i;
   uint32_t base, size;

   nv30->vbo_fifo = nv30->vbo_user = 0;

   for (i = 0; i < nv30->num_vtxbufs; i++) {
      vb = &nv30->vtxbuf[i];
      if (!nv30->vertex->strides[i] || !vb->buffer.resource) /* NOTE: user_buffer not implemented */
         continue;
      buf = nv04_resource(vb->buffer.resource);

      /* NOTE: user buffers with temporary storage count as mapped by GPU */
      if (!nouveau_resource_mapped_by_gpu(vb->buffer.resource)) {
         if (nv30->vbo_push_hint) {
            nv30->vbo_fifo = ~0;
            continue;
         } else {
            if (buf->status & NOUVEAU_BUFFER_STATUS_USER_MEMORY) {
               nv30->vbo_user |= 1 << i;
               assert(nv30->vertex->strides[i] > vb->buffer_offset);
               nv30_vbuf_range(nv30, i, &base, &size);
               nouveau_user_buffer_upload(&nv30->base, buf, base, size);
            } else {
               nouveau_buffer_migrate(&nv30->base, buf, NOUVEAU_BO_GART);
            }
            nv30->base.vbo_dirty = true;
         }
      }
   }
}

static void
nv30_update_user_vbufs(struct nv30_context *nv30)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   uint32_t base, offset, size;
   int i;
   uint32_t written = 0;

   for (i = 0; i < nv30->vertex->num_elements; i++) {
      struct pipe_vertex_element *ve = &nv30->vertex->pipe[i];
      const int b = ve->vertex_buffer_index;
      struct pipe_vertex_buffer *vb = &nv30->vtxbuf[b];
      struct nv04_resource *buf = nv04_resource(vb->buffer.resource);

      if (!(nv30->vbo_user & (1 << b)))
         continue;

      if (!nv30->vertex->strides[i] || (nv30->vertex->instanced & (1 << i))) {
         nv30_emit_vtxattr(nv30, vb, ve, i);
         continue;
      }
      nv30_vbuf_range(nv30, b, &base, &size);

      if (!(written & (1 << b))) {
         written |= 1 << b;
         nouveau_user_buffer_upload(&nv30->base, buf, base, size);
      }

      offset = vb->buffer_offset + ve->src_offset;

      BEGIN_NV04(push, NV30_3D(VTXBUF(i)), 1);
      PUSH_RESRC(push, NV30_3D(VTXBUF(i)), BUFCTX_VTXTMP, buf, offset,
                       NOUVEAU_BO_LOW | NOUVEAU_BO_RD,
                       0, NV30_3D_VTXBUF_DMA1);
   }
   nv30->base.vbo_dirty = true;
}

static inline void
nv30_release_user_vbufs(struct nv30_context *nv30)
{
   uint32_t vbo_user = nv30->vbo_user;

   while (vbo_user) {
      int i = ffs(vbo_user) - 1;
      vbo_user &= ~(1 << i);

      nouveau_buffer_release_gpu_storage(nv04_resource(nv30->vtxbuf[i].buffer.resource));
   }

   nouveau_bufctx_reset(nv30->bufctx, BUFCTX_VTXTMP);
}

/* the vertex program input of the zero stride array, re-emitted on change */
static void
nv30_vbo_null_input(struct nv30_context *nv30, uint32_t input)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;

   if (input == nv30->state.null_vtx_input || !nv30->vertprog.program)
      return;
   nv30->state.null_vtx_input = input;
   BEGIN_NV04(push, NV40_3D(VP_ATTRIB_EN), 1);
   PUSH_DATA (push, nv30->vertprog.program->ir | input);
}

/* constant attributes and the zero null array are endian neutral */
static bool
nv30_vbo_be_arrays(struct nv30_vertex_stateobj *vertex)
{
   for (unsigned i = 0; i < vertex->num_elements; i++) {
      const struct pipe_vertex_element *ve = &vertex->pipe[i];
      if (vertex->strides[ve->vertex_buffer_index] && !(vertex->instanced & (1 << i)) &&
          !nv30_vtxfmt_be_native(ve->src_format))
         return true;
   }
   return false;
}

void
nv30_vbo_validate(struct nv30_context *nv30)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nv30_vertex_stateobj *vertex = nv30->vertex;
   struct pipe_vertex_element *ve;
   struct pipe_vertex_buffer *vb;
   unsigned i, redefine;

   nouveau_bufctx_reset(nv30->bufctx, BUFCTX_VTXBUF);
   if (!nv30->vertex || nv30->draw_flags) {
      if (nv30->draw_flags && PUSH_SPACE(push, 2))
         nv30_vbo_null_input(nv30, 0);
      return;
   }

   /* Big-endian NV40 hosts byte swap vertex fetches per 32 bit word and break
    * 8 and 16 bit components, those arrays go through the FIFO; the PS3 RSX
    * reads big-endian arrays natively.
    */
   if (unlikely(vertex->need_conversion) ||
       (UTIL_ARCH_BIG_ENDIAN && !nv30->screen->base.drm->rsx &&
        nv30_vbo_be_arrays(vertex))) {
      nv30->vbo_fifo = ~0;
      nv30->vbo_user = 0;
   } else {
      nv30_prevalidate_vbufs(nv30);
   }

   /* NV40 class generates no vertices without an enabled array and input: a
    * zero stride one after the elements for draws with constant attributes
    */
   unsigned nr_arrays = vertex->num_elements;
   bool null_array = nv30->null_vtxbuf && !nv30->vbo_fifo && nr_arrays < 16;
   for (i = 0; null_array && i < vertex->num_elements; i++) {
      if (vertex->strides[vertex->pipe[i].vertex_buffer_index] && !(vertex->instanced & (1 << i)))
         null_array = false;
   }
   if (null_array)
      nr_arrays++;

   if (!PUSH_SPACE(push, 128))
      return;

   redefine = MAX2(nr_arrays, nv30->state.num_vtxelts);
   if (redefine == 0)
      return;

   BEGIN_NV04(push, NV30_3D(VTXFMT(0)), redefine);

   for (i = 0; i < vertex->num_elements; i++) {
      ve = &vertex->pipe[i];
      vb = &nv30->vtxbuf[ve->vertex_buffer_index];

      /* instanced elements are constant attributes for each instance */
      if (nv30->vbo_fifo ||
          (likely(vertex->strides[ve->vertex_buffer_index]) && !(vertex->instanced & (1 << i))))
         PUSH_DATA (push, (vertex->strides[ve->vertex_buffer_index] << 8) | vertex->element[i].state);
      else
         PUSH_DATA (push, NV30_3D_VTXFMT_TYPE_V32_FLOAT);
   }

   if (null_array) {
      PUSH_DATA (push, (1 << NV30_3D_VTXFMT_SIZE__SHIFT) | NV30_3D_VTXFMT_TYPE_V32_FLOAT);
      i++;
   }

   for (; i < nv30->state.num_vtxelts; i++) {
      PUSH_DATA (push, NV30_3D_VTXFMT_TYPE_V32_FLOAT);
   }

   for (i = 0; i < vertex->num_elements; i++) {
      struct nv04_resource *res;
      unsigned offset;
      bool user;

      ve = &vertex->pipe[i];
      vb = &nv30->vtxbuf[ve->vertex_buffer_index];
      user = (nv30->vbo_user & (1 << ve->vertex_buffer_index));

      res = nv04_resource(vb->buffer.resource);

      if (nv30->vbo_fifo || unlikely(ve->src_stride == 0) || (vertex->instanced & (1 << i))) {
         if (!nv30->vbo_fifo)
            nv30_emit_vtxattr(nv30, vb, ve, i);
         continue;
      }

      offset = ve->src_offset + vb->buffer_offset;

      BEGIN_NV04(push, NV30_3D(VTXBUF(i)), 1);
      PUSH_RESRC(push, NV30_3D(VTXBUF(i)), user ? BUFCTX_VTXTMP : BUFCTX_VTXBUF,
                       res, offset, NOUVEAU_BO_LOW | NOUVEAU_BO_RD,
                       0, NV30_3D_VTXBUF_DMA1);
   }

   if (null_array) {
      i = vertex->num_elements;
      BEGIN_NV04(push, NV30_3D(VTXBUF(i)), 1);
      PUSH_RESRC(push, NV30_3D(VTXBUF(i)), BUFCTX_VTXBUF, nv04_resource(nv30->null_vtxbuf),
                       0, NOUVEAU_BO_LOW | NOUVEAU_BO_RD, 0, NV30_3D_VTXBUF_DMA1);
   }

   nv30->state.num_vtxelts = nr_arrays;
   nv30_vbo_null_input(nv30, null_array ? 1 << vertex->num_elements : 0);
}

static void *
nv30_vertex_state_create(struct pipe_context *pipe, unsigned num_elements,
                         const struct pipe_vertex_element *elements)
{
    struct nv30_vertex_stateobj *so;
    struct translate_key transkey;
    unsigned i;

    so = CALLOC(1, sizeof(*so) + sizeof(*so->element) * num_elements);
    if (!so)
        return NULL;
    memcpy(so->pipe, elements, sizeof(*elements) * num_elements);
    so->num_elements = num_elements;
    so->need_conversion = false;

    transkey.nr_elements = 0;
    transkey.output_stride = 0;

    for (i = 0; i < num_elements; i++) {
        const struct pipe_vertex_element *ve = &elements[i];
        const unsigned vbi = ve->vertex_buffer_index;
        enum pipe_format fmt = ve->src_format;

        so->element[i].state = nv30_vtxfmt(pipe->screen, fmt)->hw;
        if (!so->element[i].state) {
            switch (util_format_get_nr_components(fmt)) {
            case 1: fmt = PIPE_FORMAT_R32_FLOAT; break;
            case 2: fmt = PIPE_FORMAT_R32G32_FLOAT; break;
            case 3: fmt = PIPE_FORMAT_R32G32B32_FLOAT; break;
            case 4: fmt = PIPE_FORMAT_R32G32B32A32_FLOAT; break;
            default:
                assert(0);
                FREE(so);
                return NULL;
            }
            so->element[i].state = nv30_vtxfmt(pipe->screen, fmt)->hw;
            so->need_conversion = true;
        }

        if (1) {
            unsigned j = transkey.nr_elements++;

            transkey.element[j].type = TRANSLATE_ELEMENT_NORMAL;
            transkey.element[j].input_format = ve->src_format;
            transkey.element[j].input_buffer = vbi;
            transkey.element[j].input_offset = ve->src_offset;
            transkey.element[j].instance_divisor = ve->instance_divisor;

            transkey.element[j].output_format = fmt;
            transkey.element[j].output_offset = transkey.output_stride;
            transkey.output_stride += (util_format_get_stride(fmt, 1) + 3) & ~3;
        }
        so->strides[vbi] = ve->src_stride;
        if (ve->instance_divisor)
            so->instanced |= 1 << i;
    }

    so->translate = translate_create(&transkey);
    so->vtx_size = transkey.output_stride / 4;
    so->vtx_per_packet_max = NV04_PFIFO_MAX_PACKET_LEN / MAX2(so->vtx_size, 1);
    return so;
}

static void
nv30_vertex_state_delete(struct pipe_context *pipe, void *hwcso)
{
   struct nv30_vertex_stateobj *so = hwcso;

   if (so->translate)
      so->translate->release(so->translate);
   FREE(hwcso);
}

static void
nv30_vertex_state_bind(struct pipe_context *pipe, void *hwcso)
{
   struct nv30_context *nv30 = nv30_context(pipe);

   nv30->vertex = hwcso;
   nv30->dirty |= NV30_NEW_VERTEX;
}

/*
 * RSX: all GL clients share one channel, so a kick between VERTEX_BEGIN_END
 * and its STOP lets other clients' and the kernel's methods into the open
 * primitive (PGRAPH DMA_WIDTH_B). Reserve the whole primitive before it starts.
 */
static inline void
nv30_prim_space(struct nouveau_pushbuf *push, unsigned data_dwords)
{
   PUSH_SPACE_EX(push, data_dwords + data_dwords / NV04_PFIFO_MAX_PACKET_LEN + 16, 2, 0);
}

/* RSX: client and 8 bit indices into the stream uploader (16 bit), drawn as index array */
static struct pipe_resource *
nv30_upload_indices(struct nv30_context *nv30, const struct pipe_draw_info *info,
                    unsigned start, unsigned count, unsigned *index_size, unsigned *offset)
{
   unsigned size = info->index_size == 1 ? 2 : info->index_size;
   struct pipe_resource *res = NULL;
   const uint8_t *src;
   void *dst;
   unsigned i;

   if (info->has_user_indices)
      src = info->index.user;
   else
      src = nouveau_resource_map_offset(&nv30->base, nv04_resource(info->index.resource),
                                        0, NOUVEAU_BO_RD);
   if (!src)
      return NULL;
   src += start * info->index_size;

   u_upload_alloc_ref(nv30->base.pipe.stream_uploader, 0, count * size, 4, offset, &res, &dst);
   if (res) {
      if (info->index_size == 1) {
         for (i = 0; i < count; i++)
            ((uint16_t *)dst)[i] = src[i];
      } else {
         memcpy(dst, src, count * size);
      }
      u_upload_unmap(nv30->base.pipe.stream_uploader);
      *index_size = size;
   }
   if (!info->has_user_indices)
      nouveau_resource_unmap(nv04_resource(info->index.resource));
   return res;
}

static void
nv30_draw_arrays(struct nv30_context *nv30,
                 unsigned mode, unsigned start, unsigned count,
                 unsigned instance_count)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   unsigned prim;

   prim = nv30_prim_gl(mode);

   nv30_prim_space(push, DIV_ROUND_UP(count, 256));
   BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
   PUSH_DATA (push, prim);
   while (count) {
      const unsigned mpush = 2047 * 256;
      unsigned npush  = (count > mpush) ? mpush : count;
      unsigned wpush  = ((npush + 255) & ~255) >> 8;

      count -= npush;

      BEGIN_NI04(push, NV30_3D(VB_VERTEX_BATCH), wpush);
      while (npush >= 256) {
         PUSH_DATA (push, 0xff000000 | start);
         start += 256;
         npush -= 256;
      }

      if (npush)
         PUSH_DATA (push, ((npush - 1) << 24) | start);
   }
   BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
   PUSH_DATA (push, NV30_3D_VERTEX_BEGIN_END_STOP);
}

static void
nv30_draw_elements_inline_u08(struct nouveau_pushbuf *push, const uint8_t *map,
                              unsigned start, unsigned count)
{
   map += start;

   if (count & 1) {
      BEGIN_NV04(push, NV30_3D(VB_ELEMENT_U32), 1);
      PUSH_DATA (push, *map++);
   }

   count >>= 1;
   while (count) {
      unsigned npush = MIN2(count, NV04_PFIFO_MAX_PACKET_LEN);
      count -= npush;

      BEGIN_NI04(push, NV30_3D(VB_ELEMENT_U16), npush);
      while (npush--) {
         PUSH_DATA (push, (map[1] << 16) | map[0]);
         map += 2;
      }
   }

}

static void
nv30_draw_elements_inline_u16(struct nouveau_pushbuf *push, const uint16_t *map,
                              unsigned start, unsigned count)
{
   map += start;

   if (count & 1) {
      BEGIN_NV04(push, NV30_3D(VB_ELEMENT_U32), 1);
      PUSH_DATA (push, *map++);
   }

   count >>= 1;
   while (count) {
      unsigned npush = MIN2(count, NV04_PFIFO_MAX_PACKET_LEN);
      count -= npush;

      BEGIN_NI04(push, NV30_3D(VB_ELEMENT_U16), npush);
      while (npush--) {
         PUSH_DATA (push, (map[1] << 16) | map[0]);
         map += 2;
      }
   }
}

static void
nv30_draw_elements_inline_u32(struct nouveau_pushbuf *push, const uint32_t *map,
                              unsigned start, unsigned count)
{
   map += start;

   while (count) {
      const unsigned nr = MIN2(count, NV04_PFIFO_MAX_PACKET_LEN);

      BEGIN_NI04(push, NV30_3D(VB_ELEMENT_U32), nr);
      PUSH_DATAp(push, map, nr);

      map += nr;
      count -= nr;
   }
}

static void
nv30_draw_elements_inline_u32_short(struct nouveau_pushbuf *push,
                                    const uint32_t *map,
                                    unsigned start, unsigned count)
{
   map += start;

   if (count & 1) {
      BEGIN_NV04(push, NV30_3D(VB_ELEMENT_U32), 1);
      PUSH_DATA (push, *map++);
   }

   count >>= 1;
   while (count) {
      unsigned npush = MIN2(count, NV04_PFIFO_MAX_PACKET_LEN);
      count -= npush;

      BEGIN_NI04(push, NV30_3D(VB_ELEMENT_U16), npush);
      while (npush--) {
         PUSH_DATA (push, (map[1] << 16) | map[0]);
         map += 2;
      }
   }
}

static void
nv30_draw_elements(struct nv30_context *nv30, bool shorten,
                   const struct pipe_draw_info *info,
                   unsigned mode, unsigned start, unsigned count,
                   unsigned instance_count, int32_t index_bias,
		   unsigned index_size)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct nouveau_object *eng3d = nv30->screen->eng3d;
   unsigned prim = nv30_prim_gl(mode);
   struct pipe_resource *upload = NULL;
   unsigned offset = 0;

   if (nv30->screen->base.drm->rsx && (info->has_user_indices || index_size == 1)) {
      upload = nv30_upload_indices(nv30, info, start, count, &index_size, &offset);
      if (upload)
         start = 0;
   }

   if (eng3d->oclass >= NV40_3D_CLASS && index_bias != nv30->state.index_bias) {
      BEGIN_NV04(push, NV40_3D(VB_ELEMENT_BASE), 1);
      PUSH_DATA (push, index_bias);
      nv30->state.index_bias = index_bias;
   }

   if (eng3d->oclass == NV40_3D_CLASS && index_size > 1 &&
       (upload || !info->has_user_indices)) {
      struct nv04_resource *res = nv04_resource(upload ? upload : info->index.resource);

      assert(nouveau_resource_mapped_by_gpu(&res->base));

      BEGIN_NV04(push, NV30_3D(IDXBUF_OFFSET), 2);
      PUSH_RESRC(push, NV30_3D(IDXBUF_OFFSET), BUFCTX_IDXBUF, res, offset,
                       NOUVEAU_BO_LOW | NOUVEAU_BO_RD, 0, 0);
      PUSH_MTHD (push, NV30_3D(IDXBUF_FORMAT), BUFCTX_IDXBUF, res->bo,
                       (index_size == 2) ? 0x00000010 : 0x00000000,
                       res->domain | NOUVEAU_BO_RD,
                       0, NV30_3D_IDXBUF_FORMAT_DMA1);
      /* after the state validation: reference the index buffer in this
       * submission and emit its relocations, it may have moved */
      if (PUSH_VAL(push)) {
         PUSH_RESET(push, BUFCTX_IDXBUF);
         pipe_resource_reference(&upload, NULL);
         return;
      }
      /* the state validation fenced the buffers before this one: a buffer
       * update right after the draw would overwrite the indices it reads */
      if (res->mm) {
         nouveau_fence_ref(nv30->base.fence, &res->fence, nv30->base.screen);
         res->status |= NOUVEAU_BUFFER_STATUS_GPU_READING;
      }
      nv30_prim_space(push, DIV_ROUND_UP(count, 256));
      BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
      PUSH_DATA (push, prim);
      while (count) {
         const unsigned mpush = 2047 * 256;
         unsigned npush  = (count > mpush) ? mpush : count;
         unsigned wpush  = ((npush + 255) & ~255) >> 8;

         count -= npush;

         BEGIN_NI04(push, NV30_3D(VB_INDEX_BATCH), wpush);
         while (npush >= 256) {
            PUSH_DATA (push, 0xff000000 | start);
            start += 256;
            npush -= 256;
         }

         if (npush)
            PUSH_DATA (push, ((npush - 1) << 24) | start);
      }
      BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
      PUSH_DATA (push, NV30_3D_VERTEX_BEGIN_END_STOP);
      PUSH_RESET(push, BUFCTX_IDXBUF);
      pipe_resource_reference(&upload, NULL);
   } else {
      const void *data;
      if (!info->has_user_indices)
         data = nouveau_resource_map_offset(&nv30->base,
                                            nv04_resource(info->index.resource),
                                            0, NOUVEAU_BO_RD);
      else
         data = info->index.user;
      if (!data)
         return;

      nv30_prim_space(push, count);
      BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
      PUSH_DATA (push, prim);
      switch (index_size) {
      case 1:
         nv30_draw_elements_inline_u08(push, data, start, count);
         break;
      case 2:
         nv30_draw_elements_inline_u16(push, data, start, count);
         break;
      case 4:
         if (shorten)
            nv30_draw_elements_inline_u32_short(push, data, start, count);
         else
            nv30_draw_elements_inline_u32(push, data, start, count);
         break;
      default:
         assert(0);
         return;
      }
      BEGIN_NV04(push, NV30_3D(VERTEX_BEGIN_END), 1);
      PUSH_DATA (push, NV30_3D_VERTEX_BEGIN_END_STOP);
   }
}

/* the RSX base index (VB_ELEMENT_BASE, libgcm's SetVertexDataBase) is
 * unsigned: a negative bias fetches far outside the buffer, DMA_VTX_PROTECTION.
 * Rebase the indices on the CPU (GL keeps index + bias >= 0) into 32 bit
 * user indices and draw those without a bias.
 */
static bool
nv30_draw_negative_bias(struct pipe_context *pipe, const struct pipe_draw_info *info,
                        unsigned drawid_offset, const struct pipe_draw_start_count_bias *draw)
{
   struct pipe_draw_info rebased = *info;
   struct pipe_draw_start_count_bias range = { 0, draw->count, 0 };
   struct pipe_transfer *transfer = NULL;
   const uint8_t *src;
   uint32_t *idx = malloc(draw->count * sizeof(*idx));
   unsigned i;

   if (!idx)
      return false;
   if (info->has_user_indices) {
      src = info->index.user;
   } else {
      src = pipe_buffer_map_range(pipe, info->index.resource, 0,
                                  info->index.resource->width0, PIPE_MAP_READ, &transfer);
      if (!src) {
         free(idx);
         return false;
      }
   }
   src += draw->start * info->index_size;

   for (i = 0; i < draw->count; i++) {
      uint32_t v = info->index_size == 1 ? src[i] :
                   info->index_size == 2 ? ((const uint16_t *)src)[i] : ((const uint32_t *)src)[i];

      idx[i] = info->primitive_restart && v == info->restart_index ? 0xffffffff :
               v + draw->index_bias;
   }
   if (transfer)
      pipe_buffer_unmap(pipe, transfer);

   rebased.index_size = 4;
   rebased.has_user_indices = true;
   rebased.index.user = idx;
   rebased.restart_index = 0xffffffff;
   if (info->index_bounds_valid) {
      rebased.min_index = info->min_index + draw->index_bias;
      rebased.max_index = info->max_index + draw->index_bias;
   }
   pipe->draw_vbo(pipe, &rebased, drawid_offset, NULL, &range, 1);
   free(idx);
   return true;
}

static void
nv30_draw_vbo(struct pipe_context *pipe, const struct pipe_draw_info *info,
              unsigned drawid_offset,
              const struct pipe_draw_indirect_info *indirect,
              const struct pipe_draw_start_count_bias *draws,
              unsigned num_draws)
{
   if (num_draws > 1) {
      util_draw_multi(pipe, info, drawid_offset, indirect, draws, num_draws);
      return;
   }

   if (!indirect && (!draws[0].count || !info->instance_count))
      return;

   struct nv30_context *nv30 = nv30_context(pipe);
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   int i;

   if (!indirect && info->index_size && draws[0].index_bias < 0 && nv30->screen->eng3d->oclass >= NV40_3D_CLASS &&
       nv30_draw_negative_bias(pipe, info, drawid_offset, &draws[0]))
      return;

   /* unfilled polygons through the draw module's unfilled stage: per-vertex
    * edge flags (no such vertex output in the hardware) and polygons without
    * hardware support (the RSX), whose triangulation would draw inner edges
    */
   {
      const struct nv30_vertprog *vp = nv30->vertprog.program;
      bool unfilled = false;

      if (vp && nv30->rast && (nv30->rast->pipe.fill_front != PIPE_POLYGON_MODE_FILL ||
                               nv30->rast->pipe.fill_back != PIPE_POLYGON_MODE_FILL)) {
         for (i = 0; i < vp->info.num_outputs; i++)
            unfilled |= vp->info.output_semantic_name[i] == TGSI_SEMANTIC_EDGEFLAG;
         unfilled |= !(nv30->screen->hw_prim_modes & BITFIELD_BIT(info->mode)) &&
                     u_reduced_prim(info->mode) == MESA_PRIM_TRIANGLES;
      }
      if (unfilled) {
         nv30->draw_flags |= NV30_NEW_UNFILLED;
      } else if (nv30->draw_flags & NV30_NEW_UNFILLED) {
         nv30->draw_flags &= ~NV30_NEW_UNFILLED;
         if (!nv30->draw_flags)
            nv30->dirty |= NV30_NEW_ALL;
      }
   }

   /* smooth points: the aapoint stage of the draw module */
   {
      const struct pipe_rasterizer_state *rast = nv30->rast ? &nv30->rast->pipe : NULL;
      const enum mesa_prim reduced = u_reduced_prim(info->mode);
      const bool aapoint = nv30->draw_aapoint && rast && rast->point_smooth && !rast->multisample &&
                           (reduced == MESA_PRIM_POINTS ||
                            (reduced == MESA_PRIM_TRIANGLES &&
                             (rast->fill_front == PIPE_POLYGON_MODE_POINT ||
                              rast->fill_back == PIPE_POLYGON_MODE_POINT)));

      if (aapoint) {
         nv30->draw_flags |= NV30_NEW_AAPOINT;
      } else if (nv30->draw_flags & NV30_NEW_AAPOINT) {
         nv30->draw_flags &= ~NV30_NEW_AAPOINT;
         if (!nv30->draw_flags)
            nv30->dirty |= NV30_NEW_ALL;
      }
   }

   /* the draw module decomposes unfilled polygons itself */
   if (nv30->primconvert && !(nv30->draw_flags & NV30_NEW_UNFILLED) &&
       !(nv30->screen->hw_prim_modes & BITFIELD_BIT(info->mode))) {
      util_primconvert_save_rasterizer_state(nv30->primconvert, &nv30->rast->pipe);
      util_primconvert_draw_vbo(nv30->primconvert, info, drawid_offset, indirect, draws, 1);
      return;
   }

   /* before any state is emitted: the copies are blits, draws themselves */
   if (nv30->vertprog.num_textures)
      nv40_verttex_update_copies(nv30);

   if (!info->primitive_restart &&
       !u_trim_pipe_prim(info->mode, (unsigned*)&draws[0].count))
      return;

   /* For picking only a few vertices from a large user buffer, push is better,
    * if index count is larger and we expect repeated vertices, suggest upload.
    */
   /* RSX: no vertex data inline between VERTEX_BEGIN_END and STOP, see nv30_prim_space */
   nv30->vbo_push_hint = !nv30->screen->base.drm->rsx && /* the 64 is heuristic */
      !(info->index_size &&
        info->index_bounds_valid &&
        ((info->max_index - info->min_index + 64) < draws[0].count));

   if (info->index_bounds_valid) {
      nv30->vbo_min_index = info->min_index;
      nv30->vbo_max_index = info->max_index;
   } else {
      nv30->vbo_min_index = 0;
      nv30->vbo_max_index = ~0;
   }

   if (nv30->vbo_push_hint != !!nv30->vbo_fifo)
      nv30->dirty |= NV30_NEW_ARRAYS;

   /* instanced attributes start at the first instance of every draw */
   if (nv30->vertex && nv30->vertex->instanced) {
      nv30->instance = info->start_instance;
      nv30->dirty |= NV30_NEW_ARRAYS;
   }

   if (nv30->vbo_user && !(nv30->dirty & (NV30_NEW_VERTEX | NV30_NEW_ARRAYS)))
      nv30_update_user_vbufs(nv30);

   nv30_state_validate(nv30, ~0, true);
   nv30_framebuffer_written(nv30);
   if (nv30->draw_flags) {
      nv30_render_vbo(pipe, info, drawid_offset, &draws[0]);
      return;
   } else
   if (nv30->vbo_fifo) {
      nv30_push_vbo(nv30, info, &draws[0]);
      return;
   }

   for (i = 0; i < nv30->num_vtxbufs && !nv30->base.vbo_dirty; ++i) {
      if (!nv30->vtxbuf[i].buffer.resource)
         continue;
      if (nv30->vtxbuf[i].buffer.resource->flags & PIPE_RESOURCE_FLAG_MAP_COHERENT)
         nv30->base.vbo_dirty = true;
   }

   if (!nv30->base.vbo_dirty && info->index_size && !info->has_user_indices &&
       info->index.resource->flags & PIPE_RESOURCE_FLAG_MAP_COHERENT)
      nv30->base.vbo_dirty = true;

   if (nv30->base.vbo_dirty) {
      BEGIN_NV04(push, NV30_3D(VTX_CACHE_INVALIDATE_1710), 1);
      PUSH_DATA (push, 0);
      nv30->base.vbo_dirty = false;
   }

   bool shorten = info->index_bounds_valid && info->max_index <= 65535;

   if (info->index_size) {
      if (info->primitive_restart != nv30->state.prim_restart) {
         if (info->primitive_restart) {
            BEGIN_NV04(push, NV40_3D(PRIM_RESTART_ENABLE), 2);
            PUSH_DATA (push, 1);
            PUSH_DATA (push, info->restart_index);

            if (info->restart_index > 65535)
               shorten = false;
         } else {
            BEGIN_NV04(push, NV40_3D(PRIM_RESTART_ENABLE), 1);
            PUSH_DATA (push, 0);
         }
         nv30->state.prim_restart = info->primitive_restart;
      } else
      if (info->primitive_restart) {
         BEGIN_NV04(push, NV40_3D(PRIM_RESTART_INDEX), 1);
         PUSH_DATA (push, info->restart_index);

         if (info->restart_index > 65535)
            shorten = false;
      }
   }

   /* no instance id on NV40: one draw per instance, the instanced
    * attributes re-emitted as constants, gl_InstanceID a vertex program constant
    */
   const bool per_instance = nv30->vertex->instanced ||
                             (nv30->vertprog.program && nv30->vertprog.program->instance_id >= 0);

   for (unsigned inst = 0; inst < info->instance_count; inst++) {
      nv30_vertprog_set_instance(nv30, inst);
      if (inst) {
         nv30->instance = info->start_instance + inst;
         for (i = 0; i < nv30->vertex->num_elements; i++) {
            struct pipe_vertex_element *ve = &nv30->vertex->pipe[i];

            if (nv30->vertex->instanced & (1 << i))
               nv30_emit_vtxattr(nv30, &nv30->vtxbuf[ve->vertex_buffer_index], ve, i);
         }
      }

      if (!info->index_size)
         nv30_draw_arrays(nv30, info->mode, draws[0].start, draws[0].count, 1);
      else
         nv30_draw_elements(nv30, shorten, info, info->mode, draws[0].start, draws[0].count,
                            1, draws[0].index_bias, info->index_size);

      if (!per_instance)
         break;
   }

   nv30_state_release(nv30);
   nv30_release_user_vbufs(nv30);
}

void
nv30_vbo_init(struct pipe_context *pipe)
{
   pipe->create_vertex_elements_state = nv30_vertex_state_create;
   pipe->delete_vertex_elements_state = nv30_vertex_state_delete;
   pipe->bind_vertex_elements_state = nv30_vertex_state_bind;
   pipe->draw_vbo = nv30_draw_vbo;
   pipe->draw_vbo_buffers = util_draw_vbo_buffers;
}
