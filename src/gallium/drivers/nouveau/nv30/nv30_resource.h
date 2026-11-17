#ifndef __NV30_RESOURCE_H__
#define __NV30_RESOURCE_H__

#include "nouveau_buffer.h"

void nv30_resource_screen_init(struct pipe_screen *);
void nv30_resource_init(struct pipe_context *);

struct nv30_surface {
   struct pipe_surface base;
   uint32_t offset;
   uint32_t pitch;
   uint32_t width;
   uint16_t height;
   uint16_t depth;
};

void
nv30_surface_init(struct nv30_surface *ns, struct pipe_resource *pt,
                  const struct pipe_surface *tmpl);

static inline struct nv30_surface *
nv30_surface(struct pipe_surface *ps)
{
   return (struct nv30_surface *)ps;
}

struct nv30_miptree_level {
   uint32_t offset;
   uint32_t pitch;
   uint32_t zslice_size;
};

struct nv30_miptree {
   struct nv04_resource base;
   struct nv30_miptree_level level[13];
   uint32_t uniform_pitch;
   uint32_t layer_size;
   bool swizzled;
   unsigned ms_mode;
   unsigned ms_x:1;
   unsigned ms_y:1;
   int zcull;		/* RSX ZCULL region of the depth buffer, -1 none yet, -2 none */
   int tile;		/* RSX tile region, -1 none */
   bool zcull_stale;	/* written other than by rendering */
   unsigned serial;	/* counts writes, for copies of the contents */
   const void *used_ctx;	/* context and submission of the last 3D use */
   unsigned used_kick;
};

/* a small swizzled surface @off bytes after a 64 byte boundary drawn as part
 * of a swizzled 16x2 window from there: its origin in the window
 */
static inline void
nv30_unaligned_origin(unsigned off, unsigned cpp, int *x, int *y)
{
   const unsigned m = off / cpp;

   *x += (m & 1) | (m >> 2) << 1;
   *y += (m >> 1) & 1;
}

static inline void
nv30_miptree_written(struct pipe_resource *pt)
{
   if (pt && pt->target != PIPE_BUFFER)
      ((struct nv30_miptree *)pt)->serial++;
}

unsigned nv30_tile_pitch(struct pipe_screen *pscreen, const struct pipe_resource *pt, unsigned pitch);
void nv30_tile_bind(struct pipe_screen *pscreen, struct nv30_miptree *mt);
void nv30_tile_release(struct pipe_screen *pscreen, struct nv30_miptree *mt);
struct nv30_context;
void nv30_tile_fence(struct nv30_context *nv30, struct pipe_resource *pt);
bool nv30_miptree_relayout_linear(struct nv30_context *nv30, struct pipe_resource *pt);

static inline struct nv30_miptree *
nv30_miptree(struct pipe_resource *pt)
{
   return (struct nv30_miptree *)pt;
}

struct pipe_resource *
nv30_miptree_create(struct pipe_screen *, const struct pipe_resource *);

struct pipe_resource *
nv30_miptree_from_handle(struct pipe_screen *, const struct pipe_resource *,
                         struct winsys_handle *);

void
nv30_framebuffer_init(struct pipe_context *pctx,
                      const struct pipe_framebuffer_state *fb,
                      struct pipe_surface **cbufs,
                      struct pipe_surface **zsbuf);

bool
nv30_miptree_get_handle(struct pipe_screen *pscreen,
                        struct pipe_context *context,
                        struct pipe_resource *pt,
                        struct winsys_handle *handle,
                        unsigned usage);

void
nv30_miptree_destroy(struct pipe_screen *pscreen, struct pipe_resource *pt);

void
nv30_resource_copy_region(struct pipe_context *pipe,
                          struct pipe_resource *dst, unsigned dst_level,
                          unsigned dstx, unsigned dsty, unsigned dstz,
                          struct pipe_resource *src, unsigned src_level,
                          const struct pipe_box *src_box);

void
nv30_blit(struct pipe_context *pipe,
          const struct pipe_blit_info *blit_info);

void
nv30_flush_resource(struct pipe_context *pipe,
                    struct pipe_resource *resource);

void *
nv30_miptree_transfer_map(struct pipe_context *pipe, struct pipe_resource *pt,
                          unsigned level, unsigned usage,
                          const struct pipe_box *box,
                          struct pipe_transfer **ptransfer);

void
nv30_miptree_transfer_unmap(struct pipe_context *pipe,
                            struct pipe_transfer *ptx);

#endif
