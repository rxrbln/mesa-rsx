#ifndef __NV30_FORMAT_H__
#define __NV30_FORMAT_H__

#define NV40_3D_TEX_FORMAT_FORMAT_R32F 0x00001c00
#define NV40_3D_TEX_FORMAT_FORMAT_RG16F 0x00001f00

#define NV30_3D_RT_FORMAT_COLOR_G8B8 0xa
/* X8R8G8B8 with zeroed padding (GCM X8R8G8B8_Z8R8G8B8); 0x5 pads with ones */
#define NV30_3D_RT_FORMAT_COLOR_X8R8G8B8_Z8 0x4

struct nv30_format_info {
   unsigned bindings;
};

struct nv30_format {
   unsigned hw;
};

struct nv30_vtxfmt {
   unsigned hw;
};

struct nv30_texfmt {
   unsigned nv30;
   unsigned nv30_rect;
   unsigned nv40;
   struct {
      unsigned src;
      unsigned cmp;
   } swz[6];
   unsigned swizzle;
   unsigned filter;
   unsigned wrap;
};

extern const struct nv30_format_info nv30_format_info_table[];
static inline const struct nv30_format_info *
nv30_format_info(struct pipe_screen *pscreen, enum pipe_format format)
{
   return &nv30_format_info_table[format];
}

extern const struct nv30_format nv30_format_table[];
static inline const struct nv30_format *
nv30_format(struct pipe_screen *pscreen, enum pipe_format format)
{
   return &nv30_format_table[format];
}

unsigned nv30_rt_color_format(struct pipe_screen *pscreen, enum pipe_format format);

extern const struct nv30_vtxfmt nv30_vtxfmt_table[];
bool nv30_vtxfmt_be_native(enum pipe_format format);
static inline const struct nv30_vtxfmt *
nv30_vtxfmt(struct pipe_screen *pscreen, enum pipe_format format)
{
   return &nv30_vtxfmt_table[format];
}

extern const struct nv30_texfmt nv30_texfmt_table[];
static inline const struct nv30_texfmt *
nv30_texfmt(struct pipe_screen *pscreen, enum pipe_format format)
{
   return &nv30_texfmt_table[format];
}

#endif
