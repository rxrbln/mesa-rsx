/*
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 * SPDX-License-Identifier: MIT
 *
 * Tiled local memory on the PS3 RSX: render targets and depth buffers the
 * CPU never maps (transfers go through GPU copies) are laid out with a
 * hardware tile pitch on 64 KiB and bound to one of the 15 tile regions by
 * the ps3rsx kernel driver (LV1, as GameOS' cellGcmSetTileInfo).
 */

#include <xf86drm.h>

#include "util/u_debug.h"

#include "nv30/nv30_context.h"
#include "nv30/nv30_resource.h"
#include "nv30/nv30_screen.h"
#include "nv30/nv30_winsys.h"

/* kernel uapi drm/ps3rsx_drm.h */
#define DRM_PS3RSX_TILE_BIND     0x54
#define DRM_PS3RSX_TILE_UNBIND   0x55

struct drm_ps3rsx_tile_bind {
   uint32_t handle, pitch, comp, bank, index, pad;
};

struct drm_ps3rsx_tile_unbind {
   uint32_t index, pad;
};

DEBUG_GET_ONCE_BOOL_OPTION(nv30_tile, "NV30_TILE", true)
/* compression mode (libgcm CELL_GCM_COMPMODE_*), 0 none */
DEBUG_GET_ONCE_NUM_OPTION(nv30_tile_comp, "NV30_TILE_COMP", 0)

/* the pitches of the tiling hardware (cellGcmGetTiledPitchSize) */
static const uint32_t nv30_tile_pitches[] = {
   0x0200, 0x0300, 0x0400, 0x0500, 0x0600, 0x0700, 0x0800, 0x0a00,
   0x0c00, 0x0d00, 0x0e00, 0x1000, 0x1400, 0x1800, 0x1a00, 0x1c00,
   0x2000, 0x2800, 0x3000, 0x3400, 0x3800, 0x4000, 0x5000, 0x6000,
   0x6800, 0x7000, 0x8000, 0xa000, 0xc000, 0xd000, 0xe000, 0x10000,
};

/* the tile pitch for a linear miptree with @pitch, 0 if not tiled */
unsigned
nv30_tile_pitch(struct pipe_screen *pscreen, const struct pipe_resource *pt, unsigned pitch)
{
   unsigned i;

   if (!nv30_screen(pscreen)->base.drm->rsx || !debug_get_option_nv30_tile() || !pitch ||
       (pt->target != PIPE_TEXTURE_2D && pt->target != PIPE_TEXTURE_RECT) ||
       pt->last_level || pt->array_size > 1 ||
       !(pt->bind & (PIPE_BIND_RENDER_TARGET | PIPE_BIND_DEPTH_STENCIL)) ||
       (pt->bind & (PIPE_BIND_SHARED | PIPE_BIND_SCANOUT | PIPE_BIND_LINEAR |
                    PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_CURSOR)))
      return 0;

   for (i = 0; i < ARRAY_SIZE(nv30_tile_pitches); i++)
      if (nv30_tile_pitches[i] >= pitch)
         return nv30_tile_pitches[i];
   return 0;
}

void
nv30_tile_bind(struct pipe_screen *pscreen, struct nv30_miptree *mt)
{
   struct drm_ps3rsx_tile_bind req = {
      .handle = mt->base.bo->handle,
      .pitch = mt->uniform_pitch,
      .comp = debug_get_option_nv30_tile_comp(),
   };

   /* without a region the layout only has a wider pitch */
   mt->tile = drmCommandWriteRead(nv30_screen(pscreen)->base.drm->fd, DRM_PS3RSX_TILE_BIND,
                                  &req, sizeof(req)) ? -1 : (int)req.index;
}

/* the commands queued so far use @pt: its tile region stays until they ran */
void
nv30_tile_fence(struct nv30_context *nv30, struct pipe_resource *pt)
{
   if (nv30->base.fence && pt && pt->target != PIPE_BUFFER && nv30_miptree(pt)->tile >= 0)
      nouveau_fence_ref(nv30->base.fence, &nv30_miptree(pt)->base.fence, &nv30->screen->base);
}

struct nv30_tile_unbind_work {
   int fd;
   struct drm_ps3rsx_tile_unbind req;
};

static void
nv30_tile_unbind_work(void *data)
{
   struct nv30_tile_unbind_work *work = data;

   drmCommandWrite(work->fd, DRM_PS3RSX_TILE_UNBIND, &work->req, sizeof(work->req));
   FREE(work);
}

/* unbound once the commands using it ran: a copy from it still queued
 * reads the raw tiled memory otherwise
 */
void
nv30_tile_release(struct pipe_screen *pscreen, struct nv30_miptree *mt)
{
   struct drm_ps3rsx_tile_unbind req = { .index = mt->tile };
   struct nv30_tile_unbind_work *work;
   const int fd = nv30_screen(pscreen)->base.drm->fd;

   if (mt->tile < 0)
      return;
   mt->tile = -1;

   work = CALLOC_STRUCT(nv30_tile_unbind_work);
   if (!work) {
      drmCommandWrite(fd, DRM_PS3RSX_TILE_UNBIND, &req, sizeof(req));
      return;
   }
   work->fd = fd;
   work->req = req;
   if (!nouveau_fence_work(mt->base.fence, nv30_tile_unbind_work, work))
      nv30_tile_unbind_work(work);
}
