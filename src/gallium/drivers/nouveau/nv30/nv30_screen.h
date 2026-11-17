#ifndef __NV30_SCREEN_H__
#define __NV30_SCREEN_H__

#include <stdio.h>

#include "util/list.h"
#include "util/simple_mtx.h"

#include "nouveau_debug.h"
#include "nouveau_screen.h"
#include "nouveau_fence.h"
#include "nouveau_heap.h"
#include "nv30/nv30_resource.h"
#include "compiler/nir/nir.h"

struct nv30_context;

/* ps3rsx reports area: the report DMA object starts here */
#define NV30_RSX_REPORTS_REPORT 0x1400

struct nv30_screen {
   struct nouveau_screen base;

   struct nv30_context *cur_ctx;
   uint32_t hw_prim_modes;	/* primitives given to the hardware as they are */

   struct nouveau_bo *notify;

   struct nouveau_object *ntfy;
   simple_mtx_t ntfy_lock;	/* copy engine waits on the ntfy notifier */
   /* staging memory the copy engines read (struct nv30_copy_item): queued
    * (commands submitted), inflight (covered by the NOTIFYs of copy_notify,
    * the subchannels still to complete, the lowest one outstanding)
    */
   struct util_dynarray copy_queued, copy_inflight;
   uint32_t copy_notify;
   uint64_t copy_bytes;	/* released staging not in a NOTIFY round yet */
   /* large staging buffers (beyond the sub-allocator) kept for reuse */
   struct util_dynarray stage_cache;
   uint64_t stage_cache_bytes;
   struct nouveau_object *fence;

   struct nouveau_object *query;
   struct nouveau_heap *query_heap;
   /* GPU offsets of the fence and the query notifier (RSX, else 0) */
   uint32_t fence_offset;
   uint32_t query_offset;
   struct list_head queries;

   struct nouveau_object *null;
   struct nouveau_object *eng3d;
   struct nouveau_object *m2mf;
   struct nouveau_object *surf2d;
   struct nouveau_object *swzsurf;
   struct nouveau_object *sifm;

   /*XXX: nvfx state */
   struct nouveau_heap *vp_exec_heap;
   struct nouveau_heap *vp_data_heap;

   nir_shader_compiler_options fs_compiler_options;

   unsigned max_sample_count;
};

void
nv30_screen_emit_init(struct nv30_screen *screen, struct nouveau_pushbuf *push);

static inline struct nv30_screen *
nv30_screen(struct pipe_screen *pscreen)
{
   return (struct nv30_screen *)pscreen;
}

#endif
