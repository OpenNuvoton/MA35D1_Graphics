/*
 * Copyright (C) 2026 Nuvoton Technology Corp.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * nucanvas: place several video streams into one shared NV12 canvas.
 *
 * Each sink pad has a cell (xpos, ypos, width, height). The output is the canvas (one memory, written in place, pushed
 * again at the output frame rate). Copy mode: frames of any raw format are converted/scaled by the CPU into their
 * cell. Gaps between cells keep the `bg` colour.
 */
#ifdef HAVE_CONFIG_H
#include "config.h"
#endif
#include "config.h"

#include <stdio.h>
#include <string.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <gst/video/gstvideoaggregator.h>

#include "nucanvas_mem.h"

GST_DEBUG_CATEGORY_STATIC (nucanvas_debug);
#define GST_CAT_DEFAULT nucanvas_debug

/* ------------------------------------------------------------------------------------------------------------- */
/* pad                                                                                                           */
/* ------------------------------------------------------------------------------------------------------------- */

#define GST_TYPE_NUCANVAS_PAD (gst_nucanvas_pad_get_type ())
G_DECLARE_FINAL_TYPE (GstNuCanvasPad, gst_nucanvas_pad, GST, NUCANVAS_PAD, GstVideoAggregatorPad)

typedef struct { gint x, y, w, h; } Rect;

struct _GstNuCanvasPad {
  GstVideoAggregatorPad parent;

  gint xpos, ypos, width, height;     /* property values; width/height 0 = unset */

  /* aggregate thread only */
  GstVideoConverter *conv;
  GstVideoInfo conv_in;
  Rect conv_cell;
  gboolean canvas_client;             /* a patched decoder writes into the canvas itself (canvas mode) */
  gpointer last_buf;                  /* key of the last converted frame */
  GstClockTime last_pts;
  gboolean have_prev;                 /* prev: where the cell was drawn last (to clear on move/release) */
  Rect prev;
  gint on_eos;                        /* property: ON_EOS_KEEP / ON_EOS_CLEAR */
  gboolean eos_cleared;
};

enum { PAD_PROP_0, PAD_PROP_XPOS, PAD_PROP_YPOS, PAD_PROP_WIDTH, PAD_PROP_HEIGHT, PAD_PROP_ON_EOS };
enum { ON_EOS_KEEP, ON_EOS_CLEAR };

static GType
gst_nucanvas_on_eos_get_type (void)
{
  static GType t = 0;
  static const GEnumValue v[] = {
    { ON_EOS_KEEP, "keep the last picture in the cell", "keep" },
    { ON_EOS_CLEAR, "paint the cell with the background colour", "clear" },
    { 0, NULL, NULL }
  };
  if (!t)
    t = g_enum_register_static ("GstNuCanvasOnEos", v);
  return t;
}

G_DEFINE_TYPE (GstNuCanvasPad, gst_nucanvas_pad, GST_TYPE_VIDEO_AGGREGATOR_PAD);

/* ------------------------------------------------------------------------------------------------------------- */
/* element                                                                                                       */
/* ------------------------------------------------------------------------------------------------------------- */

#define GST_TYPE_NUCANVAS (gst_nucanvas_get_type ())
G_DECLARE_FINAL_TYPE (GstNuCanvas, gst_nucanvas, GST, NUCANVAS, GstVideoAggregator)

#define GST_TYPE_NUCANVAS_MEM (gst_nucanvas_mem_get_type ())
static GType
gst_nucanvas_mem_get_type (void)
{
  static GType t = 0;
  static const GEnumValue v[] = {
    { NUCANVAS_MEM_SYSTEM, "System memory", "system" },
    { NUCANVAS_MEM_DUMB, "DRM dumb buffer exported as dmabuf", "dumb" },
    { 0, NULL, NULL }
  };
  if (!t)
    t = g_enum_register_static ("GstNuCanvasMem", v);
  return t;
}

struct _GstNuCanvas {
  GstVideoAggregator parent;

  gint width, height, fps;
  guint bg;                           /* 0xRRGGBB */
  NuCanvasMemType mem_type;
  gchar *device;
  gchar *dump_file;
  FILE *dump;

  NuCanvasMem canvas;
  gboolean mapped;                    /* canvas allocated and usable */
  guint8 bg_y, bg_u, bg_v;
};

enum { PROP_0, PROP_WIDTH, PROP_HEIGHT, PROP_BG, PROP_FPS, PROP_MEMORY, PROP_DEVICE, PROP_DUMP_FILE };

#define DEFAULT_WIDTH 1024
#define DEFAULT_HEIGHT 600
#define DEFAULT_FPS 30
#define DEFAULT_DEVICE "/dev/dri/card0"

static void gst_nucanvas_child_proxy_init (gpointer g_iface, gpointer iface_data);

G_DEFINE_TYPE_WITH_CODE (GstNuCanvas, gst_nucanvas, GST_TYPE_VIDEO_AGGREGATOR,
    G_IMPLEMENT_INTERFACE (GST_TYPE_CHILD_PROXY, gst_nucanvas_child_proxy_init));
GST_ELEMENT_REGISTER_DEFINE (nucanvas, "nucanvas", GST_RANK_NONE, GST_TYPE_NUCANVAS);

#define RAW_FORMATS "{ NV12, I420, YV12, YUY2, UYVY, NV21, Y444, BGRx, RGBx, xRGB, xBGR, BGRA, RGBA, RGB16, RGB, BGR, GRAY8 }"
#define SINK_CAPS "video/x-raw, format = " RAW_FORMATS ", width = [ 1, 16384 ], height = [ 1, 16384 ], framerate = [ 0/1, 2147483647/1 ]"
#define SRC_CAPS "video/x-raw, format = NV12, width = [ 16, 16384 ], height = [ 16, 16384 ], framerate = [ 0/1, 2147483647/1 ]"

static GstStaticPadTemplate sink_template = GST_STATIC_PAD_TEMPLATE ("sink_%u", GST_PAD_SINK, GST_PAD_REQUEST,
    GST_STATIC_CAPS (SINK_CAPS));
static GstStaticPadTemplate src_template = GST_STATIC_PAD_TEMPLATE ("src", GST_PAD_SRC, GST_PAD_ALWAYS,
    GST_STATIC_CAPS (SRC_CAPS));

/* ---- geometry ---------------------------------------------------------------------------------------------- */

static gboolean
rect_valid (const Rect * r, gint cw, gint ch, const gchar ** why)
{
  if ((r->x | r->y) & 1) { *why = "xpos and ypos must be even"; return FALSE; }
  if (r->w & 7) { *why = "width must be a multiple of 8"; return FALSE; }
  if (r->h & 1) { *why = "height must be even"; return FALSE; }
  if (r->w < 16 || r->h < 16) { *why = "cell must be at least 16x16"; return FALSE; }
  if (r->x < 0 || r->y < 0 || r->x + r->w > cw || r->y + r->h > ch) { *why = "cell outside the canvas"; return FALSE; }
  return TRUE;
}

static gboolean
rect_overlap (const Rect * a, const Rect * b)
{
  return a->x < b->x + b->w && b->x < a->x + a->w && a->y < b->y + b->h && b->y < a->y + a->h;
}

/* cell of a pad, unset size = whole canvas */
static Rect
pad_cell (GstNuCanvasPad * p, GstNuCanvas * self)
{
  Rect r;
  GST_OBJECT_LOCK (p);
  r.x = p->xpos; r.y = p->ypos;
  r.w = p->width ? p->width : self->width;
  r.h = p->height ? p->height : self->height;
  GST_OBJECT_UNLOCK (p);
  return r;
}

/* check @cell of @pad against the canvas and the other pads (only those with a complete cell when @partial) */
static gboolean
check_cell (GstNuCanvas * self, GstNuCanvasPad * pad, const Rect * cell, gboolean partial, const gchar ** why)
{
  GList *l;

  if (!rect_valid (cell, self->width, self->height, why))
    return FALSE;

  GST_OBJECT_LOCK (self);
  for (l = GST_ELEMENT_CAST (self)->sinkpads; l; l = l->next) {
    GstNuCanvasPad *o = l->data;
    Rect r;

    if (o == pad)
      continue;
    GST_OBJECT_LOCK (o);
    r.x = o->xpos; r.y = o->ypos;
    r.w = o->width; r.h = o->height;
    GST_OBJECT_UNLOCK (o);
    if (partial && (!r.w || !r.h))
      continue;
    if (!r.w) r.w = self->width;
    if (!r.h) r.h = self->height;
    if (rect_overlap (cell, &r)) {
      *why = "cell overlaps another cell";
      GST_OBJECT_UNLOCK (self);
      return FALSE;
    }
  }
  GST_OBJECT_UNLOCK (self);
  return TRUE;
}

/* ---- pad class --------------------------------------------------------------------------------------------- */

static void
gst_nucanvas_pad_set_property (GObject * object, guint id, const GValue * value, GParamSpec * pspec)
{
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (object);
  GstNuCanvas *self = (GstNuCanvas *) gst_pad_get_parent_element (GST_PAD (pad));
  gint v = id == PAD_PROP_ON_EOS ? 0 : g_value_get_int (value);
  gint nx = pad->xpos, ny = pad->ypos, nw = pad->width, nh = pad->height;
  const gchar *why = NULL;

  switch (id) {
    case PAD_PROP_XPOS: nx = v; break;
    case PAD_PROP_YPOS: ny = v; break;
    case PAD_PROP_WIDTH: nw = v; break;
    case PAD_PROP_HEIGHT: nh = v; break;
    case PAD_PROP_ON_EOS: g_atomic_int_set (&pad->on_eos, g_value_get_enum (value)); goto out;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec); goto out;
  }

  /* a decoder that writes into the canvas has its cell fixed in its CAPTURE setup (S_FMT/COMPOSE): it cannot follow */
  if (g_atomic_int_get (&pad->canvas_client)) {
    g_warning ("%s: rejected %s=%d: the cell of a decoder writing into the canvas cannot change while it runs",
        GST_OBJECT_NAME (pad), pspec->name, v);
    goto out;
  }

  /* gst-launch applies the pad properties in no fixed order, so a half-set cell is not checked before the pipeline
   * runs: the whole layout is validated at negotiation (error before any data flows). While running, a complete
   * cell is checked at once and the change is rejected if it does not fit. */
  if (self && self->mapped && nw && nh) {
    Rect c = { nx, ny, nw, nh };
    if (!check_cell (self, pad, &c, TRUE, &why)) {
      g_warning ("%s: rejected %s=%d: %s (cell %d,%d %dx%d, canvas %dx%d)", GST_OBJECT_NAME (pad), pspec->name, v, why,
          nx, ny, nw, nh, self->width, self->height);
      goto out;
    }
  }
  GST_OBJECT_LOCK (pad);
  pad->xpos = nx; pad->ypos = ny; pad->width = nw; pad->height = nh;
  GST_OBJECT_UNLOCK (pad);
out:
  if (self)
    gst_object_unref (self);
}

static void
gst_nucanvas_pad_get_property (GObject * object, guint id, GValue * value, GParamSpec * pspec)
{
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (object);

  GST_OBJECT_LOCK (pad);
  switch (id) {
    case PAD_PROP_XPOS: g_value_set_int (value, pad->xpos); break;
    case PAD_PROP_YPOS: g_value_set_int (value, pad->ypos); break;
    case PAD_PROP_WIDTH: g_value_set_int (value, pad->width); break;
    case PAD_PROP_HEIGHT: g_value_set_int (value, pad->height); break;
    case PAD_PROP_ON_EOS: g_value_set_enum (value, g_atomic_int_get (&pad->on_eos)); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec); break;
  }
  GST_OBJECT_UNLOCK (pad);
}

static void
gst_nucanvas_pad_finalize (GObject * object)
{
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (object);

  if (pad->conv)
    gst_video_converter_free (pad->conv);
  G_OBJECT_CLASS (gst_nucanvas_pad_parent_class)->finalize (object);
}

/* canvas mode: the picture is already in the canvas, there is nothing to map or convert */
static gboolean
gst_nucanvas_pad_prepare_frame (GstVideoAggregatorPad * vpad, GstVideoAggregator * vagg, GstBuffer * buffer,
    GstVideoFrame * prepared_frame)
{
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (vpad);

  if (g_atomic_int_get (&pad->canvas_client))
    return TRUE;
  return GST_VIDEO_AGGREGATOR_PAD_CLASS (gst_nucanvas_pad_parent_class)->prepare_frame (vpad, vagg, buffer, prepared_frame);
}

static void
gst_nucanvas_pad_class_init (GstNuCanvasPadClass * klass)
{
  GObjectClass *go = G_OBJECT_CLASS (klass);
  GstVideoAggregatorPadClass *vpc = GST_VIDEO_AGGREGATOR_PAD_CLASS (klass);

  vpc->prepare_frame = gst_nucanvas_pad_prepare_frame;
  const GParamFlags f = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING | GST_PARAM_CONTROLLABLE;

  go->set_property = gst_nucanvas_pad_set_property;
  go->get_property = gst_nucanvas_pad_get_property;
  go->finalize = gst_nucanvas_pad_finalize;

  g_object_class_install_property (go, PAD_PROP_XPOS,
      g_param_spec_int ("xpos", "X position", "Left edge of the cell in the canvas (even)", 0, G_MAXINT16, 0, f));
  g_object_class_install_property (go, PAD_PROP_YPOS,
      g_param_spec_int ("ypos", "Y position", "Top edge of the cell in the canvas (even)", 0, G_MAXINT16, 0, f));
  g_object_class_install_property (go, PAD_PROP_WIDTH,
      g_param_spec_int ("width", "Width", "Cell width, multiple of 8 (0 = whole canvas)", 0, G_MAXINT16, 0, f));
  g_object_class_install_property (go, PAD_PROP_HEIGHT,
      g_param_spec_int ("height", "Height", "Cell height, even (0 = whole canvas)", 0, G_MAXINT16, 0, f));
  g_object_class_install_property (go, PAD_PROP_ON_EOS,
      g_param_spec_enum ("on-eos", "On EOS", "What the cell shows after its stream ended", gst_nucanvas_on_eos_get_type (), ON_EOS_KEEP,
          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_PLAYING));
}

static void
gst_nucanvas_pad_init (GstNuCanvasPad * pad)
{
  pad->xpos = pad->ypos = pad->width = pad->height = 0;
}

/* ---- canvas drawing ---------------------------------------------------------------------------------------- */

static void
fill_rect (GstNuCanvas * self, const Rect * r)
{
  guint8 *y = self->canvas.data;
  guint8 *uv = y + (gsize) self->canvas.pitch * self->canvas.bh;
  gint row, col;

  for (row = 0; row < r->h; row++)
    memset (y + (gsize) (r->y + row) * self->canvas.pitch + r->x, self->bg_y, r->w);
  for (row = 0; row < r->h / 2; row++) {
    guint8 *p = uv + (gsize) (r->y / 2 + row) * self->canvas.pitch + r->x;
    for (col = 0; col < r->w; col += 2) {
      p[col] = self->bg_u;
      p[col + 1] = self->bg_v;
    }
  }
}

static void
update_bg (GstNuCanvas * self)
{
  gint r = (self->bg >> 16) & 0xff, g = (self->bg >> 8) & 0xff, b = self->bg & 0xff;

  /* BT.601 limited range, as the VPU/PP and the other NV12 users of this stack */
  self->bg_y = CLAMP (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16, 16, 235);
  self->bg_u = CLAMP (((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128, 16, 240);
  self->bg_v = CLAMP (((112 * r - 94 * g - 18 * b + 128) >> 8) + 128, 16, 240);
}

static void
draw_pad (GstNuCanvas * self, GstNuCanvasPad * pad)
{
  GstVideoAggregatorPad *vpad = GST_VIDEO_AGGREGATOR_PAD (pad);
  GstVideoFrame *in = gst_video_aggregator_pad_get_prepared_frame (vpad);
  Rect cell = pad_cell (pad, self);
  GstBuffer *cur = gst_video_aggregator_pad_get_current_buffer (vpad);
  gboolean moved = pad->have_prev && memcmp (&pad->prev, &cell, sizeof (Rect));
  GstVideoFrame dst;
  GstVideoInfo out;
  guint8 *base = self->canvas.data;
  gsize ysz = (gsize) self->canvas.pitch * self->canvas.bh;

  if (gst_aggregator_pad_is_eos (GST_AGGREGATOR_PAD (pad)) && g_atomic_int_get (&pad->on_eos) == ON_EOS_CLEAR) {
    /* the stream is over: show the background once, then leave the cell alone */
    if (!pad->eos_cleared) {
      fill_rect (self, &cell);
      pad->eos_cleared = TRUE;
      pad->last_buf = NULL;
    }
    pad->prev = cell;
    pad->have_prev = TRUE;
    return;
  }
  pad->eos_cleared = FALSE;

  if (moved) {
    fill_rect (self, &pad->prev);
    pad->last_buf = NULL;
  }
  pad->prev = cell;
  pad->have_prev = TRUE;

  if (g_atomic_int_get (&pad->canvas_client))
    return;
  if (!in || !cur)
    return;
  if (!moved && pad->last_buf == cur && pad->last_pts == GST_BUFFER_PTS (cur))
    return;

  /* converter from the input to a NV12 cell of the canvas */
  if (!pad->conv || memcmp (&cell, &pad->conv_cell, sizeof (Rect)) || !gst_video_info_is_equal (&pad->conv_in, &in->info)) {
    if (pad->conv)
      gst_video_converter_free (pad->conv);
    gst_video_info_set_format (&out, GST_VIDEO_FORMAT_NV12, cell.w, cell.h);
    /* gst >= 1.22.10 asserts that both sides have the same frame rate */
    out.fps_n = in->info.fps_n;
    out.fps_d = in->info.fps_d;
    pad->conv = gst_video_converter_new (&in->info, &out,
        gst_structure_new ("config", GST_VIDEO_CONVERTER_OPT_DITHER_METHOD, GST_TYPE_VIDEO_DITHER_METHOD, GST_VIDEO_DITHER_NONE, NULL));
    pad->conv_in = in->info;
    pad->conv_cell = cell;
  }

  /* destination frame = window of the canvas (same pitch) */
  gst_video_info_set_format (&out, GST_VIDEO_FORMAT_NV12, cell.w, cell.h);
  out.stride[0] = out.stride[1] = self->canvas.pitch;
  memset (&dst, 0, sizeof (dst));
  dst.info = out;
  dst.data[0] = base + (gsize) cell.y * self->canvas.pitch + cell.x;
  dst.data[1] = base + ysz + (gsize) (cell.y / 2) * self->canvas.pitch + cell.x;
  gst_video_converter_frame (pad->conv, in, &dst);

  pad->last_buf = cur;
  pad->last_pts = GST_BUFFER_PTS (cur);
}

/* ---- buffer pool of a canvas-mode pad ---------------------------------------------------------------------- */

/* Every buffer wraps the one canvas memory and carries a video meta of the pad's cell (offsets point at the cell,
 * stride = canvas pitch), the way a decoder with a crop/compose rectangle describes its buffers. The patched decoder
 * imports it as DMABUF CAPTURE buffer (many V4L2 indices, one dmabuf). */
#define GST_TYPE_NUCANVAS_POOL (gst_nucanvas_pool_get_type ())
G_DECLARE_FINAL_TYPE (GstNuCanvasPool, gst_nucanvas_pool, GST, NUCANVAS_POOL, GstBufferPool)

struct _GstNuCanvasPool {
  GstBufferPool parent;
  GstMemory *mem;
  guint pitch, bh;
  gsize size;
  Rect cell;
};

G_DEFINE_TYPE (GstNuCanvasPool, gst_nucanvas_pool, GST_TYPE_BUFFER_POOL);

static const gchar **
gst_nucanvas_pool_get_options (GstBufferPool * bpool)
{
  (void) bpool;
  static const gchar *options[] = { GST_BUFFER_POOL_OPTION_VIDEO_META, NULL };
  return options;
}

static gboolean
gst_nucanvas_pool_set_config (GstBufferPool * bpool, GstStructure * config)
{
  GstNuCanvasPool *pool = (GstNuCanvasPool *) bpool;
  GstCaps *caps;
  guint size, min, max;

  if (!gst_buffer_pool_config_get_params (config, &caps, &size, &min, &max))
    return FALSE;
  if (size > pool->size) {
    GST_WARNING_OBJECT (pool, "requested size %u is larger than the canvas (%" G_GSIZE_FORMAT ")", size, pool->size);
    return FALSE;
  }
  /* the buffer is always the whole canvas */
  gst_buffer_pool_config_set_params (config, caps, pool->size, min, max);
  return GST_BUFFER_POOL_CLASS (gst_nucanvas_pool_parent_class)->set_config (bpool, config);
}

static GstFlowReturn
gst_nucanvas_pool_alloc_buffer (GstBufferPool * bpool, GstBuffer ** buffer, GstBufferPoolAcquireParams * params)
{
  GstNuCanvasPool *pool = (GstNuCanvasPool *) bpool;
  (void) params;
  gsize offs[GST_VIDEO_MAX_PLANES] = {
    (gsize) pool->cell.y * pool->pitch + pool->cell.x,
    (gsize) pool->pitch * pool->bh + (gsize) (pool->cell.y / 2) * pool->pitch + pool->cell.x
  };
  gint strides[GST_VIDEO_MAX_PLANES] = { pool->pitch, pool->pitch };
  GstBuffer *b = gst_buffer_new ();

  gst_buffer_append_memory (b, gst_memory_ref (pool->mem));
  gst_buffer_add_video_meta_full (b, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12, pool->cell.w, pool->cell.h, 2,
      offs, strides);
  *buffer = b;
  return GST_FLOW_OK;
}

static void
gst_nucanvas_pool_finalize (GObject * object)
{
  GstNuCanvasPool *pool = (GstNuCanvasPool *) object;

  gst_memory_unref (pool->mem);
  G_OBJECT_CLASS (gst_nucanvas_pool_parent_class)->finalize (object);
}

static void
gst_nucanvas_pool_class_init (GstNuCanvasPoolClass * klass)
{
  GstBufferPoolClass *pc = GST_BUFFER_POOL_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = gst_nucanvas_pool_finalize;
  pc->get_options = gst_nucanvas_pool_get_options;
  pc->set_config = gst_nucanvas_pool_set_config;
  pc->alloc_buffer = gst_nucanvas_pool_alloc_buffer;
}

static void
gst_nucanvas_pool_init (GstNuCanvasPool * pool)
{
  (void) pool;
}

/* ---- element class ----------------------------------------------------------------------------------------- */

static GstCaps *
gst_nucanvas_update_caps (GstVideoAggregator * vagg, GstCaps * caps)
{
  GstNuCanvas *self = (GstNuCanvas *) vagg;
  GstCaps *ret;
  GList *l;
  const gchar *why = NULL;

  /* full cell validation now that all pads are configured */
  GST_OBJECT_LOCK (self);
  for (l = GST_ELEMENT_CAST (self)->sinkpads; l; l = l->next) {
    GstNuCanvasPad *p = l->data;
    GList *m;
    Rect a = pad_cell (p, self);

    if (!rect_valid (&a, self->width, self->height, &why))
      goto bad;
    for (m = l->next; m; m = m->next) {
      Rect b = pad_cell (m->data, self);
      if (rect_overlap (&a, &b)) {
        why = "cell overlaps another cell";
        goto bad;
      }
    }
  }
  GST_OBJECT_UNLOCK (self);

  (void) caps;
  ret = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "NV12", "width", G_TYPE_INT, self->width,
      "height", G_TYPE_INT, self->height, "framerate", GST_TYPE_FRACTION, self->fps, 1,
      "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, "colorimetry", G_TYPE_STRING, "bt601",
      "chroma-site", G_TYPE_STRING, "mpeg2", "interlace-mode", G_TYPE_STRING, "progressive", NULL);
  GST_DEBUG_OBJECT (self, "output caps %" GST_PTR_FORMAT, ret);
  return ret;

bad:
  GST_OBJECT_UNLOCK (self);
  GST_ELEMENT_ERROR (self, STREAM, FORMAT, ("invalid cell layout"), ("%s", why));
  return gst_caps_new_empty ();
}

static GstFlowReturn
gst_nucanvas_create_output_buffer (GstVideoAggregator * vagg, GstBuffer ** outbuf)
{
  GstNuCanvas *self = (GstNuCanvas *) vagg;
  GstBuffer *b;
  gsize offs[GST_VIDEO_MAX_PLANES] = { 0, (gsize) self->canvas.pitch * self->canvas.bh };
  gint strides[GST_VIDEO_MAX_PLANES] = { self->canvas.pitch, self->canvas.pitch };

  /* one new buffer (own timestamps) around the one canvas memory, every frame */
  b = gst_buffer_new ();
  /* downstream sees the NV12 part only; the slack of a dumb canvas (decoder motion vector area) stays hidden */
  {
    gsize nv12 = (gsize) self->canvas.pitch * self->canvas.bh * 3 / 2;
    gst_buffer_append_memory (b, nv12 < self->canvas.size ?
        gst_memory_share (self->canvas.mem, 0, nv12) : gst_memory_ref (self->canvas.mem));
  }
  gst_buffer_add_video_meta_full (b, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12, self->width, self->height, 2,
      offs, strides);
  *outbuf = b;
  return GST_FLOW_OK;
}

static GstFlowReturn
gst_nucanvas_aggregate_frames (GstVideoAggregator * vagg, GstBuffer * outbuf)
{
  GstNuCanvas *self = (GstNuCanvas *) vagg;
  GList *l;

  (void) outbuf;
  GST_OBJECT_LOCK (vagg);
  for (l = GST_ELEMENT_CAST (vagg)->sinkpads; l; l = l->next)
    draw_pad (self, l->data);
  GST_OBJECT_UNLOCK (vagg);
  if (self->dump)
    fwrite (self->canvas.data, 1, self->canvas.pitch * (gsize) self->canvas.bh * 3 / 2, self->dump);
  return GST_FLOW_OK;
}

static gboolean
gst_nucanvas_sink_query (GstAggregator * agg, GstAggregatorPad * bpad, GstQuery * query)
{
  GstNuCanvas *self = (GstNuCanvas *) agg;
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (bpad);

  switch (GST_QUERY_TYPE (query)) {
    case GST_QUERY_CUSTOM:
    {
      /* "nucanvas/cell": a decoder asks where it may write. Only a dmabuf (dumb) canvas can be imported. */
      GstStructure *st = gst_query_writable_structure (query);
      Rect c;
      const gchar *why = NULL;

      if (!st || !gst_structure_has_name (st, "nucanvas/cell"))
        return GST_AGGREGATOR_CLASS (gst_nucanvas_parent_class)->sink_query (agg, bpad, query);
      if (!self->mapped || self->mem_type != NUCANVAS_MEM_DUMB) {
        GST_INFO_OBJECT (pad, "cell query: canvas is not a dmabuf (memory=dumb needed), copy mode");
        return FALSE;
      }
      c = pad_cell (pad, self);
      if (!rect_valid (&c, self->width, self->height, &why)) {
        GST_WARNING_OBJECT (pad, "cell query: %s", why);
        return FALSE;
      }
      /* canvas-h is the buffer height (multiple of 16): the VPU post-processor of the decoder misplaces a scaled cell in
       * a CAPTURE format whose height is not a multiple of 16 (1080), the rows below the canvas are not displayed */
      gst_structure_set (st, "canvas-w", G_TYPE_INT, self->width, "canvas-h", G_TYPE_INT, (gint) self->canvas.bh,
          "x", G_TYPE_INT, c.x, "y", G_TYPE_INT, c.y, "w", G_TYPE_INT, c.w, "h", G_TYPE_INT, c.h, NULL);
      g_atomic_int_set (&pad->canvas_client, TRUE);
      GST_INFO_OBJECT (pad, "canvas mode: cell %d,%d %dx%d in %dx%d", c.x, c.y, c.w, c.h, self->width, self->height);
      return TRUE;
    }
    case GST_QUERY_CAPS:
    {
      GstCaps *filter, *tmpl, *res, *pref = NULL;
      Rect c = pad_cell (pad, self);
      gboolean set;

      GST_OBJECT_LOCK (pad);
      set = pad->width && pad->height;
      GST_OBJECT_UNLOCK (pad);

      gst_query_parse_caps (query, &filter);
      tmpl = gst_pad_get_pad_template_caps (GST_PAD (pad));
      /* preferred: NV12 at the cell size (a decoder scaler or a patched decoder can deliver exactly that),
       * then anything the converter understands (scaled by the CPU) */
      if (set)
        pref = gst_caps_new_simple ("video/x-raw", "format", G_TYPE_STRING, "NV12", "width", G_TYPE_INT, c.w, "height",
            G_TYPE_INT, c.h, NULL);
      res = pref ? gst_caps_merge (pref, gst_caps_ref (tmpl)) : gst_caps_ref (tmpl);
      gst_caps_unref (tmpl);
      if (filter) {
        GstCaps *tmp = gst_caps_intersect_full (filter, res, GST_CAPS_INTERSECT_FIRST);
        gst_caps_unref (res);
        res = tmp;
      }
      gst_query_set_caps_result (query, res);
      gst_caps_unref (res);
      return TRUE;
    }
    case GST_QUERY_ACCEPT_CAPS:
    {
      GstCaps *caps, *tmpl;
      gboolean ok;

      gst_query_parse_accept_caps (query, &caps);
      tmpl = gst_pad_get_pad_template_caps (GST_PAD (pad));
      ok = gst_caps_can_intersect (caps, tmpl);
      gst_caps_unref (tmpl);
      gst_query_set_accept_caps_result (query, ok);
      return TRUE;
    }
    default:
      return GST_AGGREGATOR_CLASS (gst_nucanvas_parent_class)->sink_query (agg, bpad, query);
  }
}

/* canvas mode: offer the pool that hands the decoder buffers wrapping the canvas; every other upstream (copy mode)
 * must not get it, it would draw into the canvas */
static gboolean
gst_nucanvas_propose_allocation (GstAggregator * agg, GstAggregatorPad * bpad, GstQuery * decide_query, GstQuery * query)
{
  GstNuCanvas *self = (GstNuCanvas *) agg;
  GstNuCanvasPad *pad = GST_NUCANVAS_PAD (bpad);
  gboolean ret = GST_AGGREGATOR_CLASS (gst_nucanvas_parent_class)->propose_allocation (agg, bpad, decide_query, query);

  if (g_atomic_int_get (&pad->canvas_client) && self->mapped) {
    GstNuCanvasPool *pool = g_object_new (GST_TYPE_NUCANVAS_POOL, NULL);
    GstStructure *config;
    GstCaps *caps;

    pool->mem = gst_memory_ref (self->canvas.mem);
    pool->pitch = self->canvas.pitch;
    pool->bh = self->canvas.bh;
    pool->size = self->canvas.size;
    pool->cell = pad_cell (pad, self);

    gst_query_parse_allocation (query, &caps, NULL);
    config = gst_buffer_pool_get_config (GST_BUFFER_POOL (pool));
    gst_buffer_pool_config_set_params (config, caps, pool->size, 2, 0);
    gst_buffer_pool_config_add_option (config, GST_BUFFER_POOL_OPTION_VIDEO_META);
    if (!gst_buffer_pool_set_config (GST_BUFFER_POOL (pool), config)) {
      gst_object_unref (pool);
      return ret;
    }
    gst_query_add_allocation_pool (query, GST_BUFFER_POOL (pool), pool->size, 2, 0);
    gst_object_unref (pool);
    ret = TRUE;
  }
  return ret;
}

static gboolean
gst_nucanvas_start (GstAggregator * agg)
{
  GstNuCanvas *self = (GstNuCanvas *) agg;
  GError *err = NULL;
  Rect all = { 0, 0, self->width, self->height };

  if ((self->width & 7) || (self->height & 1) || self->width < 16 || self->height < 16) {
    GST_ELEMENT_ERROR (self, RESOURCE, SETTINGS, ("invalid canvas size %dx%d", self->width, self->height),
        ("width must be a multiple of 8, height even, both >= 16"));
    return FALSE;
  }
  if (!nucanvas_mem_alloc (&self->canvas, self->mem_type, self->device, self->width, self->height, &err)) {
    GST_ELEMENT_ERROR (self, RESOURCE, FAILED, ("cannot allocate the canvas"), ("%s", err->message));
    g_clear_error (&err);
    return FALSE;
  }
  self->mapped = TRUE;
  if (self->dump_file && *self->dump_file)
    self->dump = fopen (self->dump_file, "wb");
  update_bg (self);
  memset (self->canvas.data, self->bg_y, (gsize) self->canvas.pitch * self->canvas.bh);
  fill_rect (self, &all);
  GST_INFO_OBJECT (self, "canvas %dx%d NV12 pitch %u buffer height %u size %" G_GSIZE_FORMAT " (%s)", self->width, self->height,
      self->canvas.pitch, self->canvas.bh, self->canvas.size, self->mem_type == NUCANVAS_MEM_DUMB ? "dumb/dmabuf" : "system");
  return GST_AGGREGATOR_CLASS (gst_nucanvas_parent_class)->start (agg);
}

static gboolean
gst_nucanvas_stop (GstAggregator * agg)
{
  GstNuCanvas *self = (GstNuCanvas *) agg;

  if (self->dump) {
    fclose (self->dump);
    self->dump = NULL;
  }
  self->mapped = FALSE;
  nucanvas_mem_free (&self->canvas);
  return GST_AGGREGATOR_CLASS (gst_nucanvas_parent_class)->stop (agg);
}

static GstPad *
gst_nucanvas_request_new_pad (GstElement * element, GstPadTemplate * templ, const gchar * name, const GstCaps * caps)
{
  GstPad *pad = GST_ELEMENT_CLASS (gst_nucanvas_parent_class)->request_new_pad (element, templ, name, caps);

  /* lets gst-launch set sink_N::xpos=... (pad properties) */
  if (pad)
    gst_child_proxy_child_added (GST_CHILD_PROXY (element), G_OBJECT (pad), GST_OBJECT_NAME (pad));
  return pad;
}

static void
gst_nucanvas_release_pad (GstElement * element, GstPad * pad)
{
  GstNuCanvas *self = (GstNuCanvas *) element;
  GstNuCanvasPad *p = GST_NUCANVAS_PAD (pad);

  gst_child_proxy_child_removed (GST_CHILD_PROXY (element), G_OBJECT (pad), GST_OBJECT_NAME (pad));

  /* give the cell back to the background */
  if (self->mapped && p->have_prev) {
    GST_OBJECT_LOCK (self);
    fill_rect (self, &p->prev);
    GST_OBJECT_UNLOCK (self);
  }
  GST_ELEMENT_CLASS (gst_nucanvas_parent_class)->release_pad (element, pad);
}

static void
gst_nucanvas_set_property (GObject * object, guint id, const GValue * value, GParamSpec * pspec)
{
  GstNuCanvas *self = (GstNuCanvas *) object;

  switch (id) {
    case PROP_WIDTH: self->width = g_value_get_int (value); break;
    case PROP_HEIGHT: self->height = g_value_get_int (value); break;
    case PROP_BG: self->bg = g_value_get_uint (value) & 0xffffff; break;
    case PROP_FPS: self->fps = g_value_get_int (value); break;
    case PROP_MEMORY: self->mem_type = g_value_get_enum (value); break;
    case PROP_DEVICE: g_free (self->device); self->device = g_value_dup_string (value); break;
    case PROP_DUMP_FILE: g_free (self->dump_file); self->dump_file = g_value_dup_string (value); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec); break;
  }
}

static void
gst_nucanvas_get_property (GObject * object, guint id, GValue * value, GParamSpec * pspec)
{
  GstNuCanvas *self = (GstNuCanvas *) object;

  switch (id) {
    case PROP_WIDTH: g_value_set_int (value, self->width); break;
    case PROP_HEIGHT: g_value_set_int (value, self->height); break;
    case PROP_BG: g_value_set_uint (value, self->bg); break;
    case PROP_FPS: g_value_set_int (value, self->fps); break;
    case PROP_MEMORY: g_value_set_enum (value, self->mem_type); break;
    case PROP_DEVICE: g_value_set_string (value, self->device); break;
    case PROP_DUMP_FILE: g_value_set_string (value, self->dump_file); break;
    default: G_OBJECT_WARN_INVALID_PROPERTY_ID (object, id, pspec); break;
  }
}

static void
gst_nucanvas_finalize (GObject * object)
{
  g_free (((GstNuCanvas *) object)->device);
  g_free (((GstNuCanvas *) object)->dump_file);
  G_OBJECT_CLASS (gst_nucanvas_parent_class)->finalize (object);
}

static void
gst_nucanvas_class_init (GstNuCanvasClass * klass)
{
  GObjectClass *go = G_OBJECT_CLASS (klass);
  GstElementClass *ec = GST_ELEMENT_CLASS (klass);
  GstAggregatorClass *ac = GST_AGGREGATOR_CLASS (klass);
  GstVideoAggregatorClass *vc = GST_VIDEO_AGGREGATOR_CLASS (klass);
  const GParamFlags f = G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS | GST_PARAM_MUTABLE_READY;

  go->set_property = gst_nucanvas_set_property;
  go->get_property = gst_nucanvas_get_property;
  go->finalize = gst_nucanvas_finalize;

  g_object_class_install_property (go, PROP_WIDTH,
      g_param_spec_int ("width", "Canvas width", "Canvas width (multiple of 8)", 16, 8192, DEFAULT_WIDTH, f));
  g_object_class_install_property (go, PROP_HEIGHT,
      g_param_spec_int ("height", "Canvas height", "Canvas height (even)", 16, 8192, DEFAULT_HEIGHT, f));
  g_object_class_install_property (go, PROP_BG,
      g_param_spec_uint ("bg", "Background", "Background colour 0xRRGGBB (gaps between cells)", 0, 0xffffff, 0, f));
  g_object_class_install_property (go, PROP_FPS,
      g_param_spec_int ("fps", "Frame rate", "Output (re-commit) rate of the canvas", 1, 240, DEFAULT_FPS, f));
  g_object_class_install_property (go, PROP_MEMORY,
      g_param_spec_enum ("memory", "Memory", "Canvas memory type", GST_TYPE_NUCANVAS_MEM, NUCANVAS_MEM_SYSTEM, f));
  g_object_class_install_property (go, PROP_DEVICE,
      g_param_spec_string ("device", "DRM device", "DRM node used to allocate a dumb canvas", DEFAULT_DEVICE, f));

  g_object_class_install_property (go, PROP_DUMP_FILE,
      g_param_spec_string ("dump-file", "Dump file", "Append the whole canvas buffer (NV12, pitch x buffer height) to this file after every frame (debug)", NULL, f));

  gst_element_class_set_static_metadata (ec, "NuCanvas", "Filter/Editor/Video/Compositor",
      "Put several videos into one shared NV12 canvas", "Nuvoton MA35D1");
  gst_element_class_add_static_pad_template_with_gtype (ec, &sink_template, GST_TYPE_NUCANVAS_PAD);
  gst_element_class_add_static_pad_template_with_gtype (ec, &src_template, GST_TYPE_AGGREGATOR_PAD);
  ec->request_new_pad = gst_nucanvas_request_new_pad;
  ec->release_pad = gst_nucanvas_release_pad;

  ac->start = gst_nucanvas_start;
  ac->stop = gst_nucanvas_stop;
  ac->sink_query = gst_nucanvas_sink_query;
  ac->propose_allocation = gst_nucanvas_propose_allocation;
  vc->update_caps = gst_nucanvas_update_caps;
  vc->create_output_buffer = gst_nucanvas_create_output_buffer;
  vc->aggregate_frames = gst_nucanvas_aggregate_frames;

  GST_DEBUG_CATEGORY_INIT (nucanvas_debug, "nucanvas", 0, "nucanvas");
}

static GObject *
gst_nucanvas_child_proxy_get_child_by_index (GstChildProxy * proxy, guint index)
{
  GObject *obj;

  GST_OBJECT_LOCK (proxy);
  obj = g_list_nth_data (GST_ELEMENT_CAST (proxy)->sinkpads, index);
  if (obj)
    gst_object_ref (obj);
  GST_OBJECT_UNLOCK (proxy);
  return obj;
}

static guint
gst_nucanvas_child_proxy_get_children_count (GstChildProxy * proxy)
{
  guint n;

  GST_OBJECT_LOCK (proxy);
  n = GST_ELEMENT_CAST (proxy)->numsinkpads;
  GST_OBJECT_UNLOCK (proxy);
  return n;
}

static void
gst_nucanvas_child_proxy_init (gpointer g_iface, gpointer iface_data)
{
  GstChildProxyInterface *iface = g_iface;

  (void) iface_data;
  iface->get_child_by_index = gst_nucanvas_child_proxy_get_child_by_index;
  iface->get_children_count = gst_nucanvas_child_proxy_get_children_count;
}

static void
gst_nucanvas_init (GstNuCanvas * self)
{
  self->width = DEFAULT_WIDTH;
  self->height = DEFAULT_HEIGHT;
  self->fps = DEFAULT_FPS;
  self->device = g_strdup (DEFAULT_DEVICE);
}

static gboolean
plugin_init (GstPlugin * plugin)
{
  return GST_ELEMENT_REGISTER (nucanvas, plugin);
}

GST_PLUGIN_DEFINE (GST_VERSION_MAJOR, GST_VERSION_MINOR, nucanvas, "Shared NV12 canvas for several video streams",
    plugin_init, VERSION, GST_LICENSE, GST_PACKAGE_NAME, GST_PACKAGE_ORIGIN)
