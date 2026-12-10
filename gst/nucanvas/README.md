# nucanvas

GStreamer element that places several video streams into one shared NV12 canvas: one memory, written in place, pushed at
`fps`. It is used to show several live previews (MJPEG and H.264 on the VC8000 decoder) on one display plane.

```
gst-launch-1.0 nucanvas name=c width=1024 height=608 bg=0x203040 \
    sink_0::xpos=0   sink_0::ypos=0 sink_0::width=512 sink_0::height=304 \
    sink_1::xpos=512 sink_1::ypos=0 sink_1::width=512 sink_1::height=304 \
    c. ! waylandsink \
  videotestsrc ! c.sink_0   videotestsrc pattern=ball ! c.sink_1
```

## Properties

Element: `width` (multiple of 8), `height` (even), `bg` (0xRRGGBB, fills the gaps), `fps`, `memory=system|dumb`,
`device` (DRM node for `dumb`, default `/dev/dri/card0`), `dump-file` (debug: whole canvas appended after every frame).

Pad: `xpos`, `ypos` (even), `width` (multiple of 8, >= 16), `height` (even, >= 16); an unset size is the whole canvas.
`on-eos=keep|clear`: what the cell shows after its stream ended.

## Rules

- Cells must lie inside the canvas and must not overlap. gst-launch applies pad properties in no fixed order, so the layout is
  checked at negotiation (error `invalid cell layout`, no data flows). While playing, a change that does not fit is rejected
  (warning, value unchanged).
- Copy mode: input of any raw format and size is converted and scaled by the CPU into the cell. The pad prefers NV12 at the cell size.
- Canvas buffer layout is NV12, pitch = width (`system`) or the DRM pitch (`dumb`); the UV plane starts at `pitch * buffer height`,
  buffer height = height rounded up to 16 (a `GstVideoMeta` carries it).
- Every output buffer wraps the same canvas memory. A consumer that queues buffers (`queue`, `filesink` in buffered mode) sees later
  frames' pixels: use `filesink buffer-mode=unbuffered` when writing files.
- Sources need timestamps (GstVideoAggregator rule), for example from `avidemux` or `qtdemux`.

## Canvas mode (zero copy)

With `memory=dumb` the canvas is a DRM dumb buffer exported as a dmabuf. A decoder that supports it writes its picture straight into
its cell through the VC8000 post-processor, with no CPU copy. This needs the MA35D1 gst patches (shipped with the Buildroot and
Yocto layers) and the Hantro kernel driver with the post-processor:

- `v4l2jpegdec`: gst-plugins-good patch "v4l2videodec: canvas mode".
  `filesrc location=a.avi ! avidemux ! jpegparse ! v4l2jpegdec ! c.sink_0`
- `v4l2slh264dec`: gst-plugins-bad patch "v4l2codecs: h264dec canvas mode".
  `filesrc location=a.mp4 ! qtdemux ! h264parse ! v4l2slh264dec ! c.sink_0`.
  Streams with B-frames or output reordering are refused. The dumb canvas has some slack after the NV12 data (decoder motion vector area).

How it works: the decoder sends the custom query `nucanvas/cell` to the sink pad (canvas size and its cell). nucanvas answers it only
for `memory=dumb`. The decoder then sets S_FMT = canvas, COMPOSE = cell and imports the pad's ALLOCATION pool (buffers that all wrap the
one canvas dmabuf). Anything else in a branch (camera, software decoder, `videotestsrc`, an unpatched decoder, `memory=system`)
is copy mode; both kinds can be mixed in one canvas.

Limits
- A decoder cell cannot be moved or resized while playing (change rejected); restart that stream. Copy-mode cells can.
- No resolution change of a stream in canvas mode.
- Decoders write while the canvas is displayed: a frame can tear inside a cell, and a decoder runs a few frames ahead.
- Scaled cells and 1:1 cells are bit exact. The VPU is serial: about 160-230 fps of 1024x600 in total, split over the streams
  (4 streams: 40-48 fps each). CMA use is about 20 MB (1 stream) to 45 MB (4 H.264 streams).
- At 1080p the display can underflow (open item).

## Display

End the pipeline with `waylandsink` and pick the Weston ivi layer with `GST_WAYLANDSINK_IVI_SURFACE_ID=<id>`
(1000 = primary plane, 2000 = overlay in the shipped `weston-ivi.ini`). The overlay plane keeps the Qt UI on the primary plane.

## Build

Dependencies: gstreamer, gst-plugins-base (video, allocators), libdrm. Meson, installs `libgstnucanvas.so` to `<libdir>/gstreamer-1.0`.

```
meson setup build --cross-file <cross-file> --prefix /usr
ninja -C build
```

Buildroot (`BR2_PACKAGE_GST1_NUCANVAS`) and Yocto (`gstreamer1.0-nucanvas`) packages build it. Check with `gst-inspect-1.0 nucanvas`.
