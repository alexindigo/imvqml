# Architecture

The backing library owns application state; the separate QML plugin
registers it with the engine. The decoder is an installed executable,
resolved by anchoring the relative libexec path at the backing library's
mapped file. It is not resolved through the working directory or `PATH`.

The private `Transport` seam separates typed frame ownership from Linux
socket I/O. `AF_UNIX` / `SOCK_SEQPACKET` preserves message boundaries.
Protocol v1 uses a 24-byte little-endian header: four magic bytes, 16-bit
version, 16-bit kind, 64-bit nonzero serial, 32-bit body length, 16-bit
descriptor count and 16 reserved zero bits. Body length is capped at
32 KiB and there are at most two `SCM_RIGHTS` descriptors per frame.
Received descriptors are close-on-exec and have move-only owners even when a
packet is rejected. The helper inherits exactly one protocol endpoint (fd 3)
and exits on EOF. The wire probe echoes opaque binary and descriptors.

The private GUI-affine pool owns two reusable children by default, with at
most 32 completed requests per child. It exposes a factory of injectable
children implementing the same transport and retirement signals. Every local
positive ticket has an independent wire serial and one terminal owner, consumed
before queuing delivery. Nonblocking notifiers are armed only for relevant I/O.
One precise timer per admitted slot tracks the wall-clock budget; a reply
drained after the deadline cannot revive an expired ticket. A monotonic kernel
timer in the helper kills a wedged backend independently of GUI events. Cancel, timeout,
garbage and crash all converge on the same terminal ledger. Capacity remains
occupied through child reaping if a child must stop, and release is delivered
after the terminal callback. Pool destruction closes sockets and requests child
kill, but a detached retirement receiver owns the process until Qt reaps it.

## Decode and publication

Only the decoder helper runs libvips or Qt image readers. At startup it
blocks libvips-marked untrusted operations and all foreign loaders, then
reopens exactly the operations in `vips-decode.cpp`. The same allow-list
selects named Qt readers without auto-detection. Readers receive only a
seekable, sealed snapshot at most 256 MiB long; OpenEXR's path-only interface
uses the helper-generated `/proc/self/fd/N` for that snapshot. No caller
media paths reach image readers. Unknown and non-allow-listed formats converge on
`inspect/unsupported-format`. This is crash containment, not a general OS
sandbox. Body/schema validation remains separate from the loader policy.

Read header dimensions and verify the source's 64 MiPixel limit before
thumbnailing. libvips handles shrink-on-load when the loader supports it,
applies orientation and emits fitted sRGB RGBA8. For pixel requests the client
passes a sparse output descriptor sized to the request's maximum and sealed
against growth. The helper shrinks it to the actual output size and applies
the remaining seals before a successful reply. Inspect has no output descriptor.
A pixel reply is accepted only when its geometry, all seals and the exact
descriptor size agree. A read-only mapping
backs the owned frame value; the caller does not decode a PNG or WebP.
The pool's still deadline is 8 seconds. The helper enforces a 1.5 GiB virtual
address-space ceiling. Before any backend starts, it limits glibc to two
malloc arenas (one main arena and at most one additional arena), independent
of CPU count. An additional arena can reserve 64 MiB per heap on 64-bit glibc,
even when very little of it is resident. Arenas can grow additional heaps;
the address-space ceiling still applies.

The ceiling budgets 640 MiB for runtime mappings, thread stacks and
allocator reservations; 512 MiB for two simultaneous 8192 x 8192 RGBA8
work buffers (e.g. a captured frame and its rotated copy); 256 MiB for
native decoder working buffers; and 128 MiB of headroom. Output memfds
are written directly, not mapped into the helper. These are planning
allowances, not separate allocator quotas or a promise that every
codec/profile can decode up to the pixel cap. Codec reference frames and
allocator growth still have to fit under the ceiling.

`ImvImageJob` maps client IDs to interests in the shared pipeline ledger and
separates inspect, sample, render and original-retention results. One-shot jobs neither coalesce
nor use the display cache. The dispatcher limits active one-shot processing
to two slots, including a live render's worker encoding and publication;
slot pressure never rejects a call. Export stages in a descriptor-held
directory and a single cancellation/publication gate precedes `linkat`
no-clobber commit. Retention inspects the sealed encoded snapshot and holds
that same descriptor through publication, so reported format and retained
bytes cannot come from different source revisions. Source capture checks
the strict byte limit before transferring the local descriptor to the queue.

## Display

`ImvImage` adapts sources and snapshots physical bounds and fill intent. Before
charging a queue slot, the GUI-affine pipeline looks up the captured source
revision (file stat including ctime, or a digest of immutable encoded input),
encoded decode spec and cache epoch. A matching live asset is delivered without
new work; otherwise matching display requests subscribe to one work record.
Presentation, including tint, is not part of this key.

The bounded pipeline queue owns active display and explicit work from source
preparation through helper admission. A distinct display request at capacity
remains Loading with its captured input but stages no snapshot. Capacity release
wakes the dispatcher. Promotion and dispatch favor the current scheduling
round, then visible work, then FIFO. A round includes all work submitted when
it starts, so new visible arrivals cannot starve older hidden work. New work
may use otherwise idle capacity without extending the round. Visibility is
current and a shared request is visible if any listener is visible. Source
preparation reserves room against idle helpers and its worker
materializes encoded inputs off the GUI thread. Promotion never interrupts
preparation or decode already in flight. The eight-second monotonic admission
deadline includes time waiting for a slot and is separate from the helper's
execution timer; animation classification opens a fresh admission window for
pixels. Capacity pressure alone is not a display failure.

Local display sources capture a path and stat identity at assignment. Items,
waiting requests and joined listeners keep no local source descriptor. Only
staging opens the file, once per admitted key; the worker compares its device,
inode, size, mtime and ctime with the captured identity. If it changed, the
item captures again and asks once with the new revision. The worker closes
the original after sealing a snapshot; an over-limit video keeps its original
only through decode. Two source workers bound simultaneous file opens, and up
to four staging reservations against idle helpers bound staged snapshots before
decode. Ordinary still assets do not retain the input; streaming animation
keeps the sealed snapshot for playback.

Explicit image jobs still reserve queue space before capturing a source. Overflow
returns Busy without capturing input or issuing a ticket; argument and capture
refusals likewise issue no ticket. A display listener can withdraw while waiting
or active. The last withdrawal drops the record or cancels its admitted ticket
independently of helper retirement. A generation
guards decode delivery and each presentation revision tracks its texture
outcome separately. A failed update can keep the last valid texture for the
same source; a successful replacement recovers the item. The pipeline's result index
is weak: it owns neither idle mappings nor scene-graph resources.

Explicit jobs still open the file at call time so unlinking or replacing it
cannot change the input. Capture reports a refusal before jobs issue a ticket
or a display item enters Loading. Encoded byte and data URL sources remain
owned by the caller or pipeline. Descriptor materialization and decoding
remain off the GUI thread. Qt image
providers are a separate source boundary: items and image jobs own native-size
CPU pixels on the GUI thread at assignment or call time, or when an async
response arrives. Fitting and rendering never re-request transient provider
pixels. Withdrawal releases queued input and cancels provider response interest.

Each window's scene graph owns a render-thread texture LRU. Scene-graph nodes
hold texture leases. Still-image entries keep and account for reusable decoded
backing once, while textures never keep an entire idle animation batch. One
texture is shared across matching presentations. Masks are antialiased alpha
variants generated at the texture boundary, so they work with software and
GPU renderers without requiring separate decodes or disk entries. The texture
key includes the active mask and tint. Only mask variants bake in the radius,
fill, physical output geometry, and sampling mode. Without a mask, tint is a
decoded-frame-sized RGB pass and the scene graph applies layout and filtering
as for the untinted texture. Tint never changes the raw decoded or persistently
cached pixels. Eviction is
least-recently-used among unleased entries, trimmed at cache pressure and on
release; active leases can temporarily
exceed the 128 MiB target. Scene-graph invalidation drops the cache on the
render thread.

Unmasked tiling presents the cached tile on one drawing node per item, not a
node or raster allocation per repetition. The RHI renderer uses one textured
quad with a repeat sampler; the software renderer uses a shared texture brush
with the scene graph's painter. Tiling requests source-size pixels within the
same decoder limits. Masked tiling uses the existing bounded mask raster.

## Animation

The pipeline classifies timed sources before pixel submission: still decode
uses the 8 s deadline and the animation decode uses 30 s. At most 64 MiB of
packed display-size frames and delays are returned as one sealed mapping.
Frame views share the mapping rather than copying the image stack. If the
budget would be exceeded, the initial result carries only the first frame
and the caller retains the opened input descriptor for playback.

Each active stream has a separate one-slot playback pool. One request reads
one composited source page using libvips' page selection. A two-frame lookahead
ring is consumer-driven. Buffered and in-flight output bytes share a 64 MiB
lookahead budget or, for larger frames, one request-sized reservation. Streamed
frame textures are not retained in the LRU.
The decoder reparses the encoded source as needed; decoded pixels do not
grow with the frame count. Timers own delay, loop and pause state; the item
passes visibility and play intent. Paused streams retire their helper and
lookahead after a grace period; they do not take still-pool capacity.
Lookahead waits for its playback pool's capacity release rather than reporting
Busy.

## Persistent store

One serial store worker owns content hashing, QOI envelope validation,
publication and eviction. Keys pair SHA-256 of the same immutable snapshot
used to classify and decode the request with
decode parameters and the imvqml build version, libvips version and loader
implementation fingerprint. The key also includes the system SDK libvips
file identity so upgrading that library breaks reuse across installs. An
entry may hold a still, first streamed frame, small frame batch, or stable
unsupported-format outcome. A cache epoch separates policy changes and
explicit invalidation from in-flight work. Files are atomically replaced
under a short directory lock. Both LRU eviction and explicit invalidation
skip live asset leases. The worker owns explicit eviction requests through
lock retry, enumeration and deletion, then posts one result per ticket.

Freedesktop thumbnails are explicit first-frame jobs. The store worker
encodes trusted output to a PNG in the requested standard bucket, including
thumbnail URI and modification metadata. The private cache and the shared
thumbnail directories have separate ownership and deletion paths. The writer
has a bounded FIFO of explicit exports with its own admission deadline and
weak caller interest. Optional pixel-cache publication cannot consume that
queue; it remains best effort under pressure.

## Optional video

The helper probes a bounded container signature after image recognition
fails, or directly for a file above the image byte cap. Large videos only
need an opened read-only descriptor; they bypass copying and disk caching.
It loads libmpv dynamically and selects a restricted demuxer on
the already-open descriptor. The software decoder requests one codec thread
rather than inheriting libavcodec's CPU-dependent default. The transaction independently correlates the
native command reply and the load or seek event followed by playback restart.
The software renderer sees unrotated input; the helper uses source metadata
to orient pixels before publishing the same sealed RGBA result as stills.
The application does not link libmpv or mpvqml. The helper-pool deadline and
crash boundary also apply to native initialization and teardown. Display video
frames share the same queued admission as still images.

## Installation boundary

The QML module, backing library, CMake target and decoder install together.
Independent probes rebuild against the moved prefix with both original trees
overlaid by empty directories. They verify relocated ELF mappings and pixels
from headless C++ and QML jobs and a Wayland QML item.
