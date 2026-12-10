/*
 * Copyright (C) 2026 Nuvoton Technology Corp.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * nucanvas: canvas memory (NV12, system memory or DRM dumb buffer exported as dmabuf)
 */

#ifndef NUCANVAS_MEM_H
#define NUCANVAS_MEM_H

#include <gst/gst.h>

typedef enum {
  NUCANVAS_MEM_SYSTEM = 0,
  NUCANVAS_MEM_DUMB = 1,
} NuCanvasMemType;

/* NV12 canvas layout: Y plane of bh rows, then UV plane of bh/2 rows, same pitch; bh = height rounded up to 16 */
typedef struct {
  GstMemory *mem;
  guint8 *data;       /* own CPU mapping of the canvas, valid until nucanvas_mem_free; never a GstMapInfo:
                       * a persistent GST_MAP_WRITE would make every consumer map a copy */
  gsize map_size;     /* != 0: data is an mmap of the dmabuf */
  guint pitch;
  guint bh;
  gsize size;
} NuCanvasMem;

gboolean nucanvas_mem_alloc (NuCanvasMem * m, NuCanvasMemType type, const gchar * device,
    guint width, guint height, GError ** err);
void nucanvas_mem_free (NuCanvasMem * m);

#endif
