#ifndef __NV30_STATE_H__
#define __NV30_STATE_H__

#include "pipe/p_state.h"
#include "tgsi/tgsi_scan.h"
#include "util/u_dynarray.h"

#define NV30_QUERY_ZCULL_0 (PIPE_QUERY_TYPES + 0)
#define NV30_QUERY_ZCULL_1 (PIPE_QUERY_TYPES + 1)
#define NV30_QUERY_ZCULL_2 (PIPE_QUERY_TYPES + 2)
#define NV30_QUERY_ZCULL_3 (PIPE_QUERY_TYPES + 3)

#define SB_DATA(so, u)        (so)->data[(so)->size++] = (u)
#define SB_MTHD30(so, mthd, size)                                          \
   SB_DATA((so), ((size) << 18) | (7 << 13) | NV30_3D_##mthd)
#define SB_MTHD35(so, mthd, size)                                          \
   SB_DATA((so), ((size) << 18) | (7 << 13) | NV35_3D_##mthd)
#define SB_MTHD40(so, mthd, size)                                          \
   SB_DATA((so), ((size) << 18) | (7 << 13) | NV40_3D_##mthd)

struct nv30_blend_stateobj {
   struct pipe_blend_state pipe;
   unsigned data[16];
   unsigned size;
};

struct nv30_rasterizer_stateobj {
   struct pipe_rasterizer_state pipe;
   unsigned data[32];
   unsigned size;
};

struct nv30_zsa_stateobj {
   struct pipe_depth_stencil_alpha_state pipe;
   unsigned data[36];
   unsigned size;
};

struct nv30_sampler_state {
   struct pipe_sampler_state pipe;
   unsigned fmt;
   unsigned wrap;
   unsigned en;
   unsigned filt;
   unsigned bcol;
   /* 4.8 */
   unsigned min_lod;
   unsigned max_lod;
};

struct nv30_sampler_view {
   struct pipe_sampler_view pipe;
   unsigned fmt;
   unsigned swz;
   unsigned filt;
   unsigned filt_mask;
   unsigned wrap;
   unsigned wrap_mask;
   unsigned npot_size0;
   unsigned npot_size1;
   /* 4.8 */
   unsigned base_lod;
   unsigned high_lod;
   /* the RSX reads no depth value from a depth format without comparison:
    * Z16 as X16, Z24 as A8R8G8B8 bytes the fragment program combines
    */
   unsigned depth_fmt;
   unsigned depth_swz;
   bool depth_z16;
   /* the RSX faults (STATE_INVALID) on 16 bit and float formats unless the
    * remap inputs are the identity: the fragment program applies the
    * swizzle, 3 bits per channel (texel x, y, z, w, 4 zero, 5 one)
    */
   bool fp_remap;
   uint16_t fp_swz;
   /* RSX: GL border channel of each A-R-G-B component, 3 bits each (> 3 none);
    * 0 keeps the sampler's border color
    */
   uint16_t bcol_src;
   /* RGBA32F copy for the vertex texture units, which fetch nothing else */
   struct pipe_sampler_view *vtx_view;
   unsigned vtx_serial;
};

/* a depth view sampled for its values, not compared */
static inline bool
nv30_fragtex_depth_read(const struct nv30_sampler_view *sv, const struct nv30_sampler_state *ss)
{
   return sv && ss && sv->depth_fmt && ss->pipe.compare_mode != PIPE_TEX_COMPARE_R_TO_TEXTURE;
}

/* a sampler blending texels or levels */
static inline bool
nv30_sampler_filtered(const struct nv30_sampler_state *ss)
{
   return ss->pipe.min_img_filter != PIPE_TEX_FILTER_NEAREST ||
          ss->pipe.mag_img_filter != PIPE_TEX_FILTER_NEAREST ||
          ss->pipe.min_mip_filter == PIPE_TEX_MIPFILTER_LINEAR ||
          ss->pipe.max_anisotropy > 1;
}

struct nv30_shader_reloc {
   unsigned location;
   int target;
};

struct nv30_vertprog_exec {
   uint32_t data[4];
};

struct nv30_vertprog_data {
   int index; /* immediates == -1 */
   float value[4];
};

struct nv30_vertprog {
   struct pipe_shader_state pipe;
   struct tgsi_shader_info info;

   struct draw_vertex_shader *draw;
   bool translated;
   unsigned enabled_ucps;
   uint16_t texcoord[10];

   struct util_dynarray branch_relocs;
   struct nv30_vertprog_exec *insns;
   unsigned nr_insns;

   struct util_dynarray const_relocs;
   struct nv30_vertprog_data *consts;
   unsigned nr_consts;
   /* constant holding the instance id, set for each draw, -1 if unused */
   int instance_id;

   struct nouveau_heap *exec;
   struct nouveau_heap *data;
   uint32_t ir;
   uint32_t or;
   void *nvfx;
};

struct nv30_fragprog_data {
   unsigned offset;
   unsigned index;
};

/* color output remap for B8 (blue = red) and G8B8 (green = red, blue = green) */
enum nv30_rt_remap {
   NV30_RT_REMAP_NONE,
   NV30_RT_REMAP_B8,
   NV30_RT_REMAP_G8B8,
};

/* what a fragment program variant is translated for */
struct nv30_fragprog_key {
   unsigned rt_remap;		/* B8/G8B8 render targets (nv30_rt_remap) */
   bool pcoord_flip;		/* point coordinates from the lower left */
   uint32_t pcoord_flip_tc;	/* of them TEXCOORD inputs replaced (sprite_coord_enable) */
   bool color_broadcast;	/* color 0 to all of several render targets */
   uint32_t depth_read;		/* units sampling depth values (Z24 as bytes) */
   uint32_t depth_z16;		/* of them Z16 (as X16) */
   uint32_t depth_filtered;	/* of them Z24 filtered: bytes combined unrounded */
   uint16_t depth_swz[PIPE_MAX_SAMPLERS];	/* their view swizzles */
   uint32_t fp_remap;		/* units swizzled by the program (RSX) */
   uint16_t fp_swz[PIPE_MAX_SAMPLERS];	/* nv30_sampler_view::fp_swz */
   unsigned alpha_func;		/* PIPE_FUNC_* + 1: alpha test by KIL (RSX FP32) */
   bool fp32_out;		/* RSX FP32 color surface: colors from R0, R2-R4 */
   float alpha_ref;
};

/* translated code of a fragment program variant */
struct nv30_fragprog_code {
   bool translated;
   uint32_t *insn;
   unsigned insn_len;
   uint16_t texcoord[10];
   struct nv30_fragprog_data *consts;
   unsigned nr_consts;
   struct pipe_resource *buffer;
   uint32_t vp_or;
   uint32_t fp_control;
   uint32_t point_sprite_control;
   uint32_t coord_conventions;
   uint32_t texcoords;
   uint32_t rt_enable;
};

struct nv30_fragprog {
   struct pipe_shader_state pipe;
   struct tgsi_shader_info info;
   bool rsx;   /* translated for the PS3 RSX */

   struct draw_fragment_shader *draw;
   bool translated;

   uint32_t *insn;
   unsigned insn_len;

   uint16_t texcoord[10];
   struct nv30_fragprog_data *consts;
   unsigned nr_consts;

   struct pipe_resource *buffer;
   uint32_t vp_or; /* appended to VP_RESULT_EN */
   uint32_t fp_control;
   uint32_t point_sprite_control;
   uint32_t coord_conventions;
   uint32_t texcoords;
   uint32_t rt_enable;

   /* the code of the current key lives in the fields above, the
    * other translated variants in the list
    */
   struct nv30_fragprog_key key;
   struct util_dynarray variants;	/* struct nv30_fragprog_variant */
};

struct nv30_fragprog_variant {
   struct nv30_fragprog_key key;
   struct nv30_fragprog_code code;
};

struct nv30_vertex_element {
   unsigned state;
};

struct nv30_vertex_stateobj {
   struct pipe_vertex_element pipe[PIPE_MAX_ATTRIBS];
   struct translate *translate;
   bool need_conversion;
   uint32_t instanced;	/* elements with an instance divisor */
   uint16_t strides[PIPE_MAX_ATTRIBS];
   unsigned num_elements;
   unsigned vtx_size;
   unsigned vtx_per_packet_max;
   struct nv30_vertex_element element[];
};

#endif
