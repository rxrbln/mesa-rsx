/*
 * PS3 RSX: video decoding on the Cell SPEs for the Gallium video API
 *
 * Copyright (C) 2026 René Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef NV30_VIDEO_SPE_H
#define NV30_VIDEO_SPE_H

#include <stdbool.h>

struct pipe_context;
struct pipe_screen;
struct pipe_video_buffer;
struct pipe_video_codec;

bool nv30_spe_video_available(void);
struct pipe_video_buffer *nv30_spe_video_buffer_create(struct pipe_context *pipe,
                                                       const struct pipe_video_buffer *templat);
struct pipe_video_codec *nv30_spe_create_decoder(struct pipe_context *pipe,
                                                 const struct pipe_video_codec *templ);
void nv30_spe_screen_init_video(struct pipe_screen *pscreen);
void nv30_spe_context_init_video(struct pipe_context *pipe);

#endif
