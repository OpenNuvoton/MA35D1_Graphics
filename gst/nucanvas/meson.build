project('gst-nucanvas', 'c',
  version : '1.0.0',
  license : 'LGPL-2.1-or-later',
  meson_version : '>= 0.55',
  default_options : ['warning_level=2', 'c_std=gnu11'])

gst_dep   = dependency('gstreamer-1.0', version : '>= 1.20')
gstbase   = dependency('gstreamer-base-1.0')
gstvideo  = dependency('gstreamer-video-1.0')
gstalloc  = dependency('gstreamer-allocators-1.0')
drm_dep   = dependency('libdrm')

cdata = configuration_data()
cdata.set_quoted('PACKAGE', 'gst-nucanvas')
cdata.set_quoted('VERSION', meson.project_version())
cdata.set_quoted('GST_PACKAGE_NAME', 'nucanvas')
cdata.set_quoted('GST_PACKAGE_ORIGIN', 'Nuvoton MA35D1')
cdata.set_quoted('GST_LICENSE', 'LGPL')
configure_file(output : 'config.h', configuration : cdata)

shared_library('gstnucanvas',
  ['src/gstnucanvas.c', 'src/nucanvas_mem.c'],
  include_directories : include_directories('.'),
  dependencies : [gst_dep, gstbase, gstvideo, gstalloc, drm_dep],
  install : true,
  install_dir : join_paths(get_option('libdir'), 'gstreamer-1.0'))
