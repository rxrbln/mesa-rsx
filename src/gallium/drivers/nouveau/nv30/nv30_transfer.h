#ifndef __NV30_TRANSFER_H__
#define __NV30_TRANSFER_H__

struct nv30_miptree;

struct nv30_rect {
   struct nv30_miptree *mt;	/* NULL for staging memory */
   struct nouveau_bo *bo;
   unsigned offset;
   unsigned domain;
   unsigned pitch;
   unsigned cpp;
   unsigned w;
   unsigned h;
   unsigned d;
   unsigned z;
   unsigned x0;
   unsigned x1;
   unsigned y0;
   unsigned y1;
};

enum nv30_transfer_filter {
   NEAREST = 0,
   BILINEAR
};

void
nv30_transfer_rect(struct nv30_context *, enum nv30_transfer_filter filter,
                   struct nv30_rect *, struct nv30_rect *);

void
nv30_transfer_push_data(struct nouveau_context *,
                        struct nouveau_bo *, unsigned offset, unsigned domain,
                        unsigned size, void *data);

void
nv30_transfer_copy_data(struct nouveau_context *,
                        struct nouveau_bo *, unsigned dstoff, unsigned dstdom,
                        struct nouveau_bo *, unsigned srcoff, unsigned srcdom,
                        unsigned size);

/* subchannels of SUBC_M2MF and SUBC_SIFM */
enum { NV30_SUBC_M2MF = 2, NV30_SUBC_SIFM = 5 };

void nv30_wait_copy_engines(struct nouveau_context *nv);
void nv30_copy_progress(struct nv30_context *nv30);
void nv30_copy_release(struct nouveau_context *nv, struct nouveau_bo *bo,
                       struct nouveau_mm_allocation *mm, uint32_t size);
void nv30_copy_kicked(struct nv30_context *nv30);
void nv30_copy_free(struct nv30_screen *screen, struct util_dynarray *items);
struct nouveau_bo *nv30_stage_get(struct nv30_screen *screen, uint32_t size);

#endif
