/*
 * Copyright (C) 2026 Nuvoton Technology Corp.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * nucanvas: canvas memory (NV12, system memory or DRM dumb buffer exported as dmabuf)
 */

#include "nucanvas_mem.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <drm.h>
#include <drm_mode.h>
#include <gst/allocators/gstdmabuf.h>

gboolean
nucanvas_mem_alloc (NuCanvasMem * m, NuCanvasMemType type, const gchar * device,
    guint width, guint height, GError ** err)
{
  guint bh = (height + 15) & ~15u;

  memset (m, 0, sizeof (*m));
  m->bh = bh;

  if (type == NUCANVAS_MEM_SYSTEM) {
    m->pitch = width;
    m->size = (gsize) m->pitch * bh * 3 / 2;
    if (posix_memalign ((void **) &m->data, 4096, m->size)) {
      g_set_error (err, GST_CORE_ERROR, GST_CORE_ERROR_FAILED, "cannot allocate %" G_GSIZE_FORMAT " bytes", m->size);
      return FALSE;
    }
    m->mem = gst_memory_new_wrapped (0, m->data, m->size, 0, m->size, m->data, free);
    return TRUE;
  }

  {
    struct drm_mode_create_dumb cd = { 0 };
    struct drm_mode_destroy_dumb dd = { 0 };
    struct drm_prime_handle ph = { 0 };
    GstAllocator *alloc;
    int fd = open (device, O_RDWR | O_CLOEXEC);

    if (fd < 0) {
      g_set_error (err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_OPEN_READ_WRITE, "cannot open %s: %s", device, g_strerror (errno));
      return FALSE;
    }
    /* NV12 as one 8 bpp buffer of bh * 3/2 rows, plus bh/4 + 8 rows of slack: the stateless H.264 decoder asks for
     * a CAPTURE buffer that also holds its motion vector data (w*h/4 + 32 bytes) when the canvas size equals the
     * coded size, even though the post-processor does not use that part. */
    cd.width = width;
    cd.height = bh * 3 / 2 + bh / 4 + 8;
    cd.bpp = 8;
    if (ioctl (fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd)) {
      g_set_error (err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_FAILED, "CREATE_DUMB %ux%u failed: %s", cd.width, cd.height, g_strerror (errno));
      close (fd);
      return FALSE;
    }
    ph.handle = cd.handle;
    ph.flags = DRM_CLOEXEC | DRM_RDWR;
    if (ioctl (fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph)) {
      g_set_error (err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_FAILED, "PRIME_HANDLE_TO_FD failed: %s", g_strerror (errno));
      dd.handle = cd.handle;
      ioctl (fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
      close (fd);
      return FALSE;
    }
    /* the dmabuf keeps the buffer alive; drop the GEM handle */
    dd.handle = cd.handle;
    ioctl (fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
    close (fd);

    m->pitch = cd.pitch;
    m->size = cd.size;
    m->data = mmap (NULL, m->size, PROT_READ | PROT_WRITE, MAP_SHARED, ph.fd, 0);
    if (m->data == MAP_FAILED) {
      g_set_error (err, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_FAILED, "mmap of the canvas dmabuf failed: %s", g_strerror (errno));
      close (ph.fd);
      m->data = NULL;
      return FALSE;
    }
    m->map_size = m->size;
    alloc = gst_dmabuf_allocator_new ();
    m->mem = gst_dmabuf_allocator_alloc (alloc, ph.fd, m->size);
    gst_object_unref (alloc);
    return TRUE;
  }
}

void
nucanvas_mem_free (NuCanvasMem * m)
{
  if (m->map_size)
    munmap (m->data, m->map_size);
  if (m->mem)
    gst_memory_unref (m->mem);
  memset (m, 0, sizeof (*m));
}
