/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * ZCULL on the PS3 RSX: the ps3rsx kernel driver binds one of the 8
 * hardware regions to a depth buffer in local memory (LV1, as GameOS'
 * cellGcmBindZcull). Culling follows libgcm's rules: the region culls for
 * the LESS direction it is bound with, it is invalidated when it is enabled
 * again, the depth buffer changes or is written other than by rendering,
 * and cleared with the depth buffer.
 */

#include <xf86drm.h>

#include "util/u_debug.h"
#include "util/format/u_format.h"

#include "nv30/nv30-40_3d.xml.h"
#include "nv30/nv30_context.h"
#include "nv30/nv30_winsys.h"

/* kernel uapi drm/ps3rsx_drm.h */
#define DRM_PS3RSX_ZCULL_BIND    0x52
#define DRM_PS3RSX_ZCULL_UNBIND  0x53
#define PS3RSX_ZCULL_Z16         1
#define PS3RSX_ZCULL_Z24S8       2
#define PS3RSX_ZCULL_LONES       (1 << 1)

struct drm_ps3rsx_zcull_bind {
   uint32_t handle, offset, width, height, format, aa, flags, index;
};

struct drm_ps3rsx_zcull_unbind {
   uint32_t index, pad;
};

/* NV4097 methods (libgcm names) */
#define NV40_3D_INVALIDATE_ZCULL      0x0234
#define NV40_3D_CLEAR_ZCULL_SURFACE   0x1438
#define NV40_3D_SET_ZCULL_EN          0x1d84

DEBUG_GET_ONCE_BOOL_OPTION(nv30_zcull, "NV30_ZCULL", true)

static bool
nv30_zcull_supported(struct nv30_context *nv30)
{
   return nv30->screen->base.drm->rsx && debug_get_option_nv30_zcull();
}

/* a region for the depth buffer @mt, -1 when none is possible */
static int
nv30_zcull_bind(struct nv30_context *nv30, struct nv30_miptree *mt, enum pipe_format format)
{
   struct drm_ps3rsx_zcull_bind req = {
      .handle = mt->base.bo->handle,
      .width = mt->base.base.width0,
      .height = mt->base.base.height0,
      .format = util_format_get_blocksize(format) == 2 ? PS3RSX_ZCULL_Z16 : PS3RSX_ZCULL_Z24S8,
      .aa = mt->ms_mode >> 12,
      /* the cull format of the SET_ZCULL_CONTROL0 default (0x10) */
      .flags = PS3RSX_ZCULL_LONES,
   };

   if (!(mt->base.domain & NOUVEAU_BO_VRAM) ||
       drmCommandWriteRead(nv30->screen->base.drm->fd, DRM_PS3RSX_ZCULL_BIND, &req, sizeof(req)))
      return -1;
   return req.index;
}

void
nv30_zcull_release(struct nv30_screen *screen, struct nv30_miptree *mt)
{
   struct drm_ps3rsx_zcull_unbind req = { .index = mt->zcull };

   if (mt->zcull >= 0)
      drmCommandWrite(screen->base.drm->fd, DRM_PS3RSX_ZCULL_UNBIND, &req, sizeof(req));
   mt->zcull = -1;
}

/* the depth buffer was written other than by rendering */
void
nv30_zcull_touch(struct nv30_context *nv30, struct pipe_resource *pt)
{
   struct nv30_miptree *mt = nv30_miptree(pt);

   nv30_miptree_written(pt);
   if (pt->target != PIPE_BUFFER && util_format_is_depth_or_stencil(pt->format) && mt->zcull >= 0) {
      mt->zcull_stale = true;
      nv30->dirty |= NV30_NEW_ZSA;
   }
}

void
nv30_zcull_validate(struct nv30_context *nv30)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct pipe_framebuffer_state *fb = &nv30->framebuffer;
   struct nv30_miptree *mt = NULL;
   bool enable = false;

   if (!nv30_zcull_supported(nv30))
      return;

   /* level 0 of a 2D depth buffer only, the region covers it from its start */
   if (fb->zsbuf.texture && fb->zsbuf.texture->target != PIPE_BUFFER &&
       nv30_surface(nv30->fb_zsbuf)->offset == 0) {
      mt = nv30_miptree(fb->zsbuf.texture);
      if (mt->zcull == -1)
         mt->zcull = nv30_zcull_bind(nv30, mt, fb->zsbuf.format);
      if (mt->zcull < 0)
         mt = NULL;
   }

   /* the region culls for depth tests in its LESS direction */
   if (mt && nv30->zsa && nv30->zsa->pipe.depth_enabled &&
       (nv30->zsa->pipe.depth_func == PIPE_FUNC_LESS || nv30->zsa->pipe.depth_func == PIPE_FUNC_LEQUAL))
      enable = true;

   if (!PUSH_SPACE(push, 4))
      return;
   if (enable && (nv30->state.zcull_en != 1 || nv30->state.zcull_mt != mt || mt->zcull_stale)) {
      BEGIN_NV04(push, SUBC_3D(NV40_3D_INVALIDATE_ZCULL), 1);
      PUSH_DATA (push, 0);
      mt->zcull_stale = false;
   }
   if (enable != nv30->state.zcull_en) {
      BEGIN_NV04(push, SUBC_3D(NV40_3D_SET_ZCULL_EN), 1);
      PUSH_DATA (push, enable);
   }
   nv30->state.zcull_en = enable;
   nv30->state.zcull_mt = enable ? mt : NULL;
}

/* after a clear of the depth buffer @depth, @stencil */
void
nv30_zcull_clear(struct nv30_context *nv30, bool depth, bool stencil)
{
   struct nouveau_pushbuf *push = nv30->base.pushbuf;
   struct pipe_framebuffer_state *fb = &nv30->framebuffer;

   if (!fb->zsbuf.texture || nv30_miptree(fb->zsbuf.texture)->zcull < 0 || !PUSH_SPACE(push, 2))
      return;
   BEGIN_NV04(push, SUBC_3D(NV40_3D_CLEAR_ZCULL_SURFACE), 1);
   PUSH_DATA (push, depth | stencil << 1);
}
