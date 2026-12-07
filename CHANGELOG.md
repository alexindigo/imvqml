# Changelog

## [0.1.10] - 2026-12-07

### Fix

Idle image items no longer hold files open, so large icon catalogs leave
descriptors available for other work, such as installing plugins. If a file
is replaced before decoding starts, the item rechecks the source instead of
decoding the new bytes under the old identity.

- Stop holding idle image source descriptors (`343b0d0`, merged in `c430f57`).

## [0.1.9] - 2026-12-06

### Fix

Large bursts of icons no longer fail just because the image queue is full.
Matching display requests share work before taking a queue slot; distinct
display requests wait in Loading until admitted or until their deadline expires.
Scheduling favors visible work without starving older requests, and explicit
image jobs still return Busy synchronously at capacity.

- Coalesce display requests before admission (`b0b6c96`, merged in `1cbbbc0`).

## [0.1.8] - 2026-12-04

### Fix

Qt Quick's software renderer now honors `ImvImage.smooth` when switching
between sharp, nearest-neighbor scaling and smooth, linear scaling. Images
can still share a texture without changing each other's filtering.

- Fix per-image filtering on the software renderer and test shared textures
  (`9d3f2cb`, merged in `b52997c`).

## [0.1.7] - 2026-12-02

### Fix

`ImvImage.Cover` now keeps the crop centered without rounding it to whole
pixels. This keeps the image centered when the viewport has fractional sizes
or changes size.

- Keep Cover crops centered exactly (`1b8d0bb`).

### Feature

Use `ImvImage.Tile` to repeat a pattern from the top-left corner at its
original size. This works with both GPU and software rendering without
creating an item for each tile.

- Add a tile fill mode to ImvImage (`86e3da0`).

## [0.1.6] - 2026-11-26

### Fix

Image jobs now return an immediate negative result and readable last error
when they can refuse a request at call time. A missing or unreadable local
file no longer appears to be loading in `ImvImage`, and consumers can reject
it before showing a pending job. Accepted requests still decode asynchronously.

- Refuse image sources synchronously (`3025c42`, merged in `e630e72`).

## [0.1.5] - 2026-11-26

### Feature

Applications can retain temporary images without reading them on the GUI
thread or re-encoding them. `ImvImageJob.retainOriginal` owns the file
descriptor at call time, so unlinking or replacing the source path does not
change the bytes it saves. The cancellable job publishes without overwriting
and returns the path, byte count, SHA-256, and detected format.

- Retain original encoded images (`f82f47f`, merged in `5046320`).

## [0.1.4] - 2026-11-26

### Fix

The isolated decoder limits glibc malloc arenas independently of CPU count
and budgets more virtual address space for native decoding and full-size
pixel buffers. This prevents the reproduced allocation failure during sparse
H.264 video capture. Failed video jobs include the native call or event, peak
virtual address space, and recent libmpv warnings when available; successful
results remain unchanged.

- Bound decoder allocator reservations (`96c0ff1`, merged in `91a3b32`).

## [0.1.3] - 2026-11-26

### Fix

The isolated decoder restores compatibility with BMP, Netpbm, ICO, ICNS,
JPEG 2000, OpenEXR, Radiance HDR, DDS, and TGA without using ImageMagick.
Local videos above 256 MiB can supply thumbnails without copying the file;
image size limits and video capture limits still apply. Cache clear and
invalidation now return tickets and report what was removed, kept under a
live lease, or could not be removed.

- Restore media coverage and report cache eviction (`00af407`, merged in `3b7e97d`).

## [0.1.2] - 2026-11-26

### Fix

`ImvImageJob` captures transient provider pixels and owns file or data inputs
without waiting for helper capacity. Explicit jobs return a cancellable
ticket and use the shared admission queue; only a full queue returns `-2`
without capturing the input. Thumbnail exports open the source at call time
and never publish against a replaced file.

- Queue explicit image jobs and capture inputs at call time (`a6b7727`, merged in `bc711eb`).

## [0.1.1] - 2026-11-26

### Fix

`ImvImage` stays loading during bursts instead of failing with `busy`.
The pipeline prioritizes visible items, drops superseded requests, and
reports `deadline` when queued work times out or cannot fit. Thumbnail export
also queues for writer capacity. Explicit `ImvImageJob` calls still return
`-2` when busy.

- Queue image display and thumbnail admission (`ba1dd65`).

## [0.1.0] - 2026-11-26

### Fix

Image providers can discard a transient image immediately after giving its URL
to an item or job. imvqml takes ownership of the pixels at assignment or when
an async response arrives, so resizing does not depend on the provider keeping
the original pixels around. Circle and rounded masks blend at the edges on
both default and software Qt Quick renderers. Sealed source and output bounds,
deadline and ownership checks, and descriptor-based export carry those
same guarantees through the helper, cache, presentation and publication.
An incompatible video backend is reported separately from corrupt media.

- Snapshot Qt image provider pixels at the source boundary (`2099424`).
- Rasterize image masks into antialiased alpha (`d2fc450`).

- Own borrowed pixels before retiring Qt provider textures (`b8630a4`).
- Bound the shared output descriptor before helper handoff (`0f4e6c9`).
- Preserve invalidation through cache directory lock contention (`a966592`).
- Decode only the first frame for static previews (`dc5ebe4`).
- Prepare unmasked tint textures at decoded-frame size (`d248067`).
- Report invalid positions and exhausted tickets separately (`18406b5`).
- Bind classification, decode and cache identity to the same sealed source (`1762644`).
- Bound source preparation and end-to-end work, including stalled helpers (`a7357c3`).
- Track texture update outcomes and limit retained frame backing (`6a2c554`).
- Publish exported images from the staged inode without clobbering (`3849a5b`).
- Require a usable video SDK and distinguish backend availability from media errors (`0680c5f`).

### Feature

The first release adds a Qt 6/QML image pipeline for Linux. It runs media
decoding out of process and exposes image display, headless jobs, animation,
and optional video-frame capture. A private pixel store and freedesktop
thumbnail export let callers reuse results without decoding again. Display
tint recolors symbolic icons without changing the source alpha or decoding again.

- Scaffold the QML module and decoder transport (`25c7319`).
- Bound decoder jobs and retire failed helpers (`960a730`).
- Decode sealed pixels and expose headless image jobs (`03eb3fe`).
- Display images with shared scene-graph textures (`4bcaa3e`).
- Play animations with bounded frame buffering (`1543f63`).
- Persist decoded frames and export freedesktop thumbnails (`db3fe44`).
- Capture optional video frames in the helper (`4737424`).
- Tint image textures without changing source pixels (`611c493`).

### Packaging and documentation

The install layout keeps the QML plugin, backing library, and helper together.
Installed-consumer tests verify that the library still finds its helper after
the prefix moves or an archive is extracted. The probe now checks
installed tint coverage and rejects direct ELF links to the optional video
runtime. The README shows how to build and use the module.

- Verify relocated installs and local packages (`f3e7b6f`).
- Document installation and QML usage (`ea6dfc8`).
- Run relocated consumers against extracted packages and check installed tint (`337e298`).
