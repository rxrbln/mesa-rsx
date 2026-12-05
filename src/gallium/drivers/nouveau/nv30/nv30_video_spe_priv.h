/*
 * PS3 RSX: video decoding on the Cell SPEs, the decoders' shared surfaces
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NV30_VIDEO_SPE_PRIV_H
#define NV30_VIDEO_SPE_PRIV_H

#include <stdbool.h>
#include <stdint.h>

#include "pipe/p_video_codec.h"

struct spe_sync;

/* a decode surface: the picture in XDR, where the SPEs decode it and read
 * it as a reference, and the RSX's copy in its local memory (the VA-API
 * view: export, images, display), written by an SPE after the decode; kept
 * until the last of the VA surface and libavcodec's references is dropped */
struct spe_surface {
   struct pipe_video_buffer *vl;
   void (*vl_destroy)(struct pipe_video_buffer *);
   uint8_t *xdr;
   uint8_t *map[3];                     /* in XDR */
   int pitch[3];
   unsigned rows[3];
   uint8_t *vram[3];                    /* CPU (SPE) view of the RSX copy */
   int vram_pitch[3];
   unsigned width;
   int refs;
   struct spe_sync *sync;
   bool vram_only;                      /* the picture only in the RSX copy */
   /* AV1: the frame decoded into it last (gen counts the decodes) */
   struct {
      unsigned gen;
      uint8_t order_hint;
      int32_t gm[7][6];
   } av1;
};

static inline struct spe_surface *
spe_surface(struct pipe_video_buffer *buf)
{
   return buf ? buf->associated_data : NULL;
}

void spe_surface_unref(struct spe_surface *s);

bool nv30_spe_av1_available(void);
struct pipe_video_codec *nv30_spe_av1_create_decoder(struct pipe_context *pipe,
                                                     const struct pipe_video_codec *templ);

#endif
