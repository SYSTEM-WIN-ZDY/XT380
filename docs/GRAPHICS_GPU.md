# GPU backends and phase-three integration

This work implements real device protocols behind the managed 2D API. The complete
phase-three target remains VMware SVGA3D, VirtIO GPU/VirGL, and Intel Haswell plus
Skylake, with desktop fill/copy/composite, persistent resources, native batches,
and native display output. A protocol probe passing does not establish that the
desktop uses that backend.

For the opt-in fullscreen/window diagnostics and Intel timing boundaries, see
[graphics performance diagnostics](GRAPHICS_PERFORMANCE.md).
For Intel renderer registration when firmware display takeover is unsupported,
partial firmware output and the latest 6300U evidence, see
[Intel rendering and display output](GRAPHICS_INTEL_RENDER_OUTPUT.md).

## Native Paint and desktop output

Normal XAPI Paint transactions batch rectangle fills, RGB/RGBA bitmap copies
and PNG blending without changing the application ABI. A commit publishes a
new immutable device image only after its fence completes. A warm Paint uses
the previous device image for unchanged client pixels; a partial commit clips
each recorded operation to the requested damage. Scene snapshots hold their
own references, so later Paint, resize and window close cannot change their
pixels. Resize keeps the overlapping client pixels and clips the retained
image without downloading it. Legacy drawing, text and controls can still use
CPU pixels. Explicit reads and screenshots recover completed pixels on demand.
A lost device image that cannot be read back does not become a successful
commit from the stale CPU backing.

A resident desktop scene passes damage to the display owner, including when
the serial overlay is visible. The display copy must synchronize the chosen
scanout slot with all damage it has missed. A new source or invalid slot
requires a complete refresh. Render completion, display-command acceptance
and physical panel refresh are separate events.

The host Paint and Intel device-model tests cover command order, exact alpha,
partial publication, resize, memory retirement and device failure.
`tests/run_paint_gpu_qemu.py` and `tests/run_paint_gpu_vmware.py` compare
displayed CPU and device frames from ordinary login, drag, resize and drawing.
They require five resident Paint commits, zero CPU drawing commands on the
accelerated path, and exact application readback. Use the QEMU runner's
`--require-overlay-scanout` option to check damage with the serial overlay
visible. These runs validate the two virtual devices. The i5-6300U physical run
also verified resident Paint, mixed GPU batches, resize pixel preservation,
and native 1920×1080 output on Skylake. Haswell still requires a physical run.
See [the 6300U acceptance record](GRAPHICS_INTEL_RENDER_OUTPUT.md#i5-6300u-实机验收2026-11-30).

## Current implementation boundary

The core implements ABI 3 persistent device resources and ordered frame submission
alongside ABI 2. The CPU renderer and borrowed-view entry points retain their
existing behavior. Native batch execution, version invalidation, cancellation,
readback failure, quarantine and cache limits have deterministic host tests.

`OpenXJ380/kernel/gpu_platform.cpp` supplies the shared PCI, uncached MMIO, coherent
DMA and time boundary. In `kmod/gpu/virtio/`, `split_queue.*`, `virtio_transport.*`
and `virtio_gpu.*` implement modern VirtIO PCI queues, GPU resources, fenced
transfers, context/capset negotiation, opaque VirGL submission and scanout. The
shared `gpu.sys` module contains those drivers, and the optional hardware probe
exercises them. In the same directory, `virgl_backend.*` implements
the product G2D registration adapter, native fill/copy/composite batches and
private double-buffered scanout copies. `virgl_pixel.*` provides fixed integer
pixel shaders for every existing blend/copy mode. The product now has a permanent
worker-owned startup/display service and managed desktop snapshot producer.
VirtIO/VirGL has passed the normal CPU/GPU desktop differential run, including
login, window drag/resize, native capture, fifteen file-manager launches and
the full-screen control center. The 2026-11-19 one- and two-GiB runs used the
current kernel, graphics module and EFI hashes recorded below; every comparison
frame and all three window-crop hashes matched. One earlier one-GiB retry
crashed in the host Mesa/VirGL stack before driver initialization, but the
current one- and two-GiB full-desktop reruns passed. The ordinary Workstation
desktop CPU/GPU comparison also passed with absolute mouse input, native
composition and matching drag/resize captures. Device-fault recovery remains
in progress.

The following still require implementation and acceptance:

- Additional end-to-end acceptance for peek policy, fullscreen fbdev pages and
  display recovery.
- VMware device-loss reset/reinitialization and fault recovery. The modern
  DX/MOB managed adapter, exact shaders, native batches, private scanout and
  ordinary desktop composition have passed real Workstation acceptance.
- Intel Haswell EU blending, plane flips/modesetting and hardware acceptance;
  Skylake rendering-context/Execlists support, exact blending, native display
  output and hardware acceptance. Haswell already has a PCI/forcewake owner,
  private GGTT allocations, fenced BCS submission, an ABI 3 fill/copy adapter
  and a validated firmware-mode BLT display path selected by the desktop
  runtime. Skylake now has a separate first-generation BCS owner and fill/copy
  adapter for PCI ID 8086:1916; it rejects Execlists and PPGTT state and now
  validates the existing linear firmware primary plane before using a fenced
  BCS copy directly into that scanout. It never modesets or reclaims firmware
  mappings. The Intel
  paths have host device-model evidence, not Intel hardware acceptance.
- Cursor API, desktop/fbdev integration and display recovery. The initial shared
  presentation extension consumes resident render objects into driver-owned
  buffers; it does not yet provide hotplug, modesetting or vertical-blank events.
- Fault/reset acceptance of the separate CPU-rendered display recovery path.
- Device capability/failure matrices, final complete-system build, desktop differential
  checks, VMware tests and Intel hardware acceptance.

## Core resource and submission contract

The graphics worker initializes fbdev backing pages and reads the optional
`/config/graphics/backend.conf` once. Missing/`auto` selects a supported single
primary adapter; `cpu`, empty, oversized and unknown values retain GOP. Multiple
display-class PCI devices are left with firmware output until routing exists.
Native takeover allocates a boot-lived RAM target and managed presentation Surface
before resetting a device, waits for the boot owner's explicit final-GOP-write
release, redirects fbdev's output copies and the serial overlay
to it, then initializes and registers the renderer/display. Application fbdev
write/pan operations only copy pixels and mark a generation; they never submit
GPU work or own a GPU callback. Existing nonatomic framebuffer write semantics
are retained. The permanent worker consumes changed output at bounded intervals.

The sheet compositor captures its existing private snapshots before recording
managed work. `ManagedCompositor` retains a packed output and a bounded reusable
source pool, prefers empty slots before evicting another cached layout, groups
capacity in 64-pixel buckets while clipping to each logical input, compares
source content before advancing versions, uses BLIT for
fully opaque legacy-sheet input, and batches other exact blend modes. Peek masks
remain UI policy and masked runs retain LEGACY_PEEK endpoint behavior. GPU
completion copies damage into the existing CPU canvas for capture/fbdev; a failed
managed frame replays the same private snapshot through the legacy CPU path.
Highlight is applied once to private inputs before either attempt. Application
forced refreshes retain the synchronous path; only the permanent worker queues
the managed compositor. That worker uses a resumable `begin_async` scope: a
pending submit/finish returns to the single input consumer, with one active
composition and its immutable private snapshots retained until completion.
Command/pool limits and capability boundaries resume without replaying an
accepted prefix. The bounded damage list stays separate instead of becoming a
large readback union, and the existing canvas is published only after all ready
regions finish. No GPU allocation, submission or wait holds a sheet lock.
Partial-capability backends also enter this producer. It splits contiguous
operation groups at advertised capability boundaries, retires each group in
order, and keeps exact per-mode/format admission in the unified layer. Thus
Haswell can batch fills/opaque copies on BCS around CPU alpha groups. Fully
capable backends retain whole native batches. This adds CPU/GPU transfer and
checkpoint cost until the backend implements all required alpha modes.

### 原生 Peek 合成

NVIDIA Open、Intel Gen9.5 和 Vega10 在显示注册成功且设备支持 Peek 遮罩时，使用
合成表面的透明度字节记录遮罩。非固定图层的半透明像素标记遮罩，完全不透明的像素将其清除。
固定图层的半透明像素沿用原来的遮罩。合成末尾以一个设备命令处理本次损伤区，
混入 Peek 图像并恢复正常透明度，随后提交显示。首帧和后续局部刷新都直接使用
显存中的窗口像素，无需读回计算遮罩。设备拒绝命令时沿用现有的重绘和显示恢复流程。

`graphics-current.log` 中的 `native Peek mask presented` 记录首次完成这条显示路径及其
损伤区尺寸。宿主回归比较了完整帧和同一显存表面上的局部更新，包含固定图层、
覆盖后的遮罩清除、透明度端点和设备拒绝后的 CPU 重绘。

### 窗口刷新与读像素

普通窗口的 `RefreshWindow` 和 `RefreshPartWindow` 保留已发布的显存图层。
确实要重画 CPU 控件时，刷新会先准备该控件所用的 CPU 像素。
`ReadBuffer` 和 `ReadBufferA` 只读回请求与显存图层相交的区域，图层外从 CPU 底图取样。
读回使用快照，等待设备期间可以移动、重画或关闭窗口。读回成功后，下一次绘制仍可沿用
已经发布的显存图层。旧内核若只能整面读取，读操作仍保留已发布的图层。

NVIDIA Open、Intel Gen9.5 和 Vega10 在注册显示输出后，普通窗口可以通过全客户区填充或
位图复制建立显存图层。首次覆盖只初始化客户区，标题栏和边框继续取自 CPU 底图。已有
显存图层时，矩形描边、`WriteBuffer`、`WriteBufferA` 和 PNG/BMP 混色可以复用图层。
描边的四条边与显存复制在同一批提交，位图和混色只上传新的源像素。设备完成后才发布
新图层，旧图层仍可完成在途合成。绘制线程在设备等待期间释放窗口锁，回来后核对窗口
身份和缓冲区版本。CPU 控件等需要软件像素时，仍通过现有的显存物化路径。

如果批次首先用不依赖旧像素的操作覆盖较大的矩形，GPU 只复制该矩形外的条带，再在
同一次提交内完成覆盖和后面的绘制。先混色或只改很小一块时，完整复制前一张图层。
GFXPERF 的 `G` 用例先用普通窗口接口绘制和读回校验，然后再运行三帧显式 Paint
与移动验证。新版验收工具将两次像素报告与同一进程、同一会话的设备提交和显示记录配对。

Native rendering/presentation errors first unregister and acknowledge quiesce.
Only then may a new standard VirtIO 2D owner or VMware primary-FIFO owner consume
the retained RAM image with CPU rendering. Failed quiesce keeps every old object
and DMA allocation owned. A stopped parser or elapsed timeout does not authorize
new ownership. Hardware reset/reinitialization after an unacknowledged device
fault remains incomplete, and is not established by an orderly recovery test.

ABI 3 is declared in `include/graphics/accel2d_driver3.h`. Its outer descriptor and
operations header use ABI 3; its nested `single` table retains ABI 2. Registration
copies the tables. Successful unregistration remains the module-unload boundary.
Only one backend is active. No callback runs under the queue metadata lock.

Each persistent cache entry retains the managed surface, a private device object,
its uploaded CPU content version, a usage count and its last-use serial. The
cache has both a 128 MiB CPU-layout budget and a 256-surface limit. These limits
bound the managed cache, rather than the device's total allocation overhead.
Native resources can require additional backing, alignment and scratch storage;
the backend must also enforce its own allocation limits. Inactive entries are
evicted in least-recently-used order. Active entries cannot be evicted. Exhaustion
falls back through the existing CPU path.

The permanent execution worker also reaps idle entries whose only remaining
Surface reference belongs to the cache. Such a Surface has no client, CPU-map
or fence owner and cannot legally be reused. Reclaiming it releases both its CPU
shadow and native backing without reducing live-client residency or the LRU
budget. Client `g2d_surface_release()` never invokes a GPU callback. Reaping runs
under the executor, outside the metadata lock, only with a healthy enabled
driver and no device owner/quarantine. Pending work and failed quiesce retain
their storage. Completed fences and CPU maps also prevent orphan reclamation
until their independent references are released.

A successful GPU readback updates both the CPU version and the cached device
version. CPU write-map release advances the CPU version; the next device use
uploads the modified content. GPU objects never alias managed CPU pixels.
`g2d_trim_device_cache()` returns `BUSY` while a job owns device resources.
Unregistration and safely recovered device loss discard the cache. The backend
must retain storage itself if its release-time device cleanup cannot establish
DMA safety.

`g2d_submit()` preserves command-boundary cancellation and per-command CPU
checkpoints. `g2d_submit_frame()` provides a separate frame boundary:

1. Commands, native operation storage and references are allocated before queue
   publication. Surface reservations and dependency checks follow existing rules.
2. Cancellation and frame start compete through one atomic gate. Cancellation
   wins before start; after start `g2d_fence_cancel()` returns `BUSY`.
3. Before native acceptance, the core queries every operation, computes clipped
   dirty unions, allocates all readback staging and prepares every resource.
   Unsupported or empty operations cause this frame to use the CPU path.
4. The core normalizes coordinates once. A backend receives immutable ordered
   operations and one unique ticket. Acceptance covers the whole array; rejection
   must perform no writes and retain no references.
5. A native batch supplies its own read-after-write ordering, cache flushes and
   barriers. Signalling its fence means all rendering has completed.
6. After completion, every written surface is downloaded into private staging.
   Only after all downloads succeed are CPU shadows updated. Maps remain blocked
   through the entire publication, so no mapped client observes half a frame.
7. A failed native frame preserves its CPU checkpoint. The core first quiesces
   the device, then replays the full frame on the CPU. A failed quiesce pins the
   job and all device resources and retries; waiter timeout never frees DMA.

CPU fallback executes in order under the same reservations. It retains the CPU
backend's allocation/error behavior; frame submission does not make arbitrary
CPU errors transactional. An error after a CPU command can leave its completed
prefix in the CPU shadow. The all-readbacks-before-publication guarantee concerns
native device execution and recovery from device faults.

Device loss or timeout during pre-submission resource preparation also enters
quiesce/recovery. Rejecting a render batch does not establish that an earlier
upload, attach or resource command has stopped using driver-owned DMA memory.

The checkpointed frame API reads back once per written surface/frame. The
separate `g2d_submit_device_frame()` path keeps the completed version on the
device. It requires native execution and explicit readback before CPU access;
it cannot silently replay a frame whose authoritative input exists only on a
lost device.

## Resident presentation extension

`include/graphics/accel2d_display.h` defines an optional versioned display table
for the active ABI 3 renderer. It does not change ABI 2 or ABI 3 layouts.
`g2d_register_display()` copies the table and validates renderer context identity.
`g2d_driver_capabilities()` is an atomic snapshot that becomes zero immediately
when the renderer is disabled; it does not grant access to the device.

`g2d_submit_present()` enqueues display consumption in the same FIFO as rendering.
It retains the managed source and dependency fences, reserves the source against
CPU access and binds the current renderer generation. It sees the version produced
by earlier work, before later writes in the queue. Failed dependencies and
pre-start cancellation skip presentation. Once its callback starts, cancellation
returns `BUSY`; the display must finish or quiesce. A driver replacement cannot
consume a presentation submitted to the previous generation.

The returned fence has zero rendering commands; private display copies do not
inflate CPU or GPU rendering counters. A device fault keeps the queued job,
source reservation and resident objects alive until successful quiesce, then
completes with the device error. Presentation has no CPU-rendering replay; the
display owner must establish a separate CPU scanout after reset. Callers may drop
all their Surface/fence references immediately after successful submission.

Only the boot-lived G2D worker executes queue callbacks in production.
`g2d_service()` returns `BUSY` on ordinary producer tasks; their fence waits rely
on the worker. A waiting application's termination therefore cannot abandon a
driver callback or the executor gate. Deterministic host adapters can explicitly
mark a test task as the worker. Registration, cache trimming and the older direct
presentation entry point remain task-context control operations intended for
boot-lived driver/display owners.

`g2d_present_surface()` is synchronous and uses the same executor and surface
reservations as rendering. It returns `BUSY` when queued work, another executor
or a CPU lease prevents admission. A boot-lived display owner waits for prior
rendering and retries; concurrent producers should use queued presentation. The core reuses the resident object and uploads only if its CPU
version changed. No device callback runs under the metadata spin lock.

The display callback must consume the source into its own scanout storage and
wait for that copy. It cannot retain the source object after successful return.
This contract permits immediate source eviction, destruction and reuse without
an unbounded display pin on the managed cache. `OK` establishes copy completion
and display-command acceptance; it does not promise vertical blank or physical
panel scan completion. Driver-owned scanout buffers retain their separate
display lifetime.

A device fault or unexpected asynchronous callback return disables rendering
and invokes quiesce. Failed quiesce quarantines all resident objects even if
subsequent jobs finish on the CPU. Cache trimming returns `BUSY`; successful
explicit unregistration/quiesce is required before reclamation. Wait expiry or
the absence of a queued render fence cannot prove DMA safety.

VirGL alternates between two private scanout resources. A fenced GPU
pixel-copy draw consumes the resident source into RGBA scanout storage, followed by fenced
`SET_SCANOUT` and `RESOURCE_FLUSH`. The previous scanout slot is eligible for
replacement only after the new binding is acknowledged. Both buffers remain
alive through display ownership and are released only after acknowledged reset.

Rendering uses context 1 and presentation uses context 2, with independent shader
and view tables. A shared resource records its context attachments and view
handles separately. The render fence completes before the display context samples
the image; display bindings are dropped before returning. Retirement destroys
views and detaches the resource in every attached context before unref. This
keeps render state, display state and cache lifetime independent.

The adapter presents only its configured display dimensions. Initialize from the
device's display hint, or call `configure_display(width, height)` with the boot
framebuffer dimensions before `install_display()`. Other source sizes return
`UNSUPPORTED`; live modesetting is not implemented. The current native acceptance
mode is 1024 by 768. Small 64-by-48 native reconfiguration was unstable on the
tested SDL/D3D12 frontend and is not used for desktop-mode acceptance. The separate
low-level protocol probe still checks its 64-by-48 image.

The private scanout copy forces alpha to 255, matching GOP's opaque RGB output
when the source reserved byte is zero. The managed source retains its exact
original bytes, including zero alpha. Native acceptance checks that case as well
as ordinary opaque input.

## PCI/MMIO/DMA platform

`include/graphics/gpu_platform.h` is a freestanding C module boundary. Display
devices are enumerated from the existing PCI discovery results. It preserves BAR
assignments and exports only a copy plus a kernel-owned PCI cookie. BAR reads and
writes go through the existing per-device PCI access methods.

The graphics MMIO aperture reserves `[ffffc07f00000000, ffffc07f40000000)` for the
boot lifetime. This is a dedicated one-GiB virtual reservation within the already
shared kernel-heap PML4 slot, beginning 508 GiB above the default heap base and
beyond its two-GiB growth limit. The earlier HHDM reservation could collide with
dense firmware mappings and report `NO_MEMORY` without physical RAM exhaustion.
Heap expansion and other virtual allocators must preserve this reservation.
Mapping fails if that region is already mapped; it never splits a
huge mapping or overwrites a leaf. BAR offset/length/address arithmetic is
validated before allocation. Mapping uses supervisor, writable, NX, 4 KiB leaves
and an actual UC entry selected from the current CPU's PAT. It does not change
the firmware's identity map, HHDM mappings, PAT, MTRRs or GOP address.

Intermediate tables are zeroed before atomic publication. Allocation and loser
reclamation occur without spin locks. The permanent heap root is already shared
with existing address spaces; the mapper verifies that the current root shares
it. Tables and MMIO aliases are boot-lived, including partially mapped failed
requests. The aperture bounds failed-request leakage. This is not a general
unmap/reuse API.

`tests/test_gpu_platform.py` runs the production mapper against independent sparse
and fully populated firmware page tables, existing process roots, occupied huge
and small leaves, allocation failure, PAT selection and invalid BAR ranges.
Only the privileged PAT read is replaced by a host register adapter. The dense
firmware case fails at the old address and passes at the new reservation without
changing firmware mappings. This is a page-table regression, not evidence that a
particular Intel laptop's uninstrumented startup failure occurred at that step.
Paging and PAT layouts follow the [Intel SDM](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html).

DMA allocations are page-aligned, zeroed, contiguous physical RAM below 4 GiB.
Normal x86 coherent WB RAM is used for queues and backing, with publication and
completion barriers. MMIO uses UC. No IOMMU mapping or
`VIRTIO_F_ACCESS_PLATFORM` negotiation is provided. Hardware requiring that
feature needs a separate DMA-remapping implementation. Device response, completed
engine fence or acknowledged transport reset must prove safety before release.

## VirtIO transport and resource protocol

The transport accepts modern PCI GPU device `1af4:1050`, negotiates
`VIRTIO_F_VERSION_1`, optionally negotiates `VIRTIO_GPU_F_VIRGL`, and creates both
control and cursor split queues. It validates the bounded capability chain,
cycles, BAR slices, queue sizes and notify offsets. MSI-X vectors remain
unassigned; INTx is disabled. Progress uses preemptible polling rather than an
interrupt handler that might allocate or block.

Each queue request gets private copied DMA request/response storage and a unique
monotonic token. Descriptors are published before `avail.idx` and notification.
Used entries may complete out of order. The queue validates the producer delta,
head ID, live ownership, duplicate completions and response length. A malformed
completion faults the queue and pins its storage. Completed buffers remain
owned until the caller collects the response. Queue indices wrap modulo 16 bits;
the host test crosses the wrap boundary. Reset acknowledgement is required
before discarding outstanding request buffers and rings.

GPU commands also carry protocol fences. Responses must have the expected type,
minimum full payload, fence flag and matching fence ID. A used-ring entry alone
is not treated as completed GPU rendering. A `SUBMIT_3D` request copies the
immutable command stream before returning and has a separate asynchronous GPU
fence. Transient CPU request memory can then be released.

Device surfaces have their own host GPU resource ID and packed guest backing.
Uploads copy CPU rows into that backing and perform fenced transfers.
`TRANSFER_FROM_HOST_3D` completes before downloading a clipped region into private
core staging. Private storage is recorded before it can be attached to the
device, including error paths. A reset failure retains orphaned backing and
request memory. Resource unref/reset must prove safety before backing is freed.

Standard VirtIO 2D provides resources, transfers and scanout, without native
rectangle fill/copy/composite rendering commands. It remains useful as a native
display path with CPU rendering. VirGL is required for the accelerated 2D
backend. A fallback to standard 2D must not increment GPU rendering counters.

`VirtioGpu::start()` resets the transport, which invalidates firmware resources,
then explicitly disables scanout zero before initializing the new renderer.
On a VirtIO VGA device this establishes native display ownership and prevents
legacy VGA refreshes from replacing GL output/state during bring-up. It is not
an offscreen-only initialization API that preserves GOP output. Its caller must
prepare native/CPU display takeover and recovery first. Automatic startup remains
disabled until that product-level handoff is implemented.

The current VirGL adapter advertises fill, all three copy modes and all four
composite modes. It queries both sampler and render-format support from capset 1.
Solid rectangles use a constant texture sample from a private 128-pixel color
palette, uploaded once per native batch, with the same fixed GPU pixel program.
The CPU prepares palette bytes rather than rasterizing destination pixels.
Same-format copies use `RESOURCE_COPY_REGION`; cross-format copies use nearest
sampling through the pixel program. Same-surface copies first copy into a private GPU scratch texture,
then copy into the destination, retaining overlapping-copy semantics. Scratch
textures persist and are bounded to 32 MiB per texture, with two slots per pixel
format for same-surface source/destination snapshots. All command storage and
scratch/palette preparation finish before any operation destination is submitted
for rendering.

Pixel operations use an original fixed TGSI vertex/fragment program. The host
renderer compiles the program; no Mesa compiler is linked into the guest kernel.
The fragment program recovers eight-bit samples and performs integer arithmetic,
including the legacy sheet `/256` endpoint rules, the coverage mode's second
alpha factor, peek's preserved destination alpha, alpha-test thresholds and
RGB-copy's zero reserved byte. It preserves CPU rounding and eight-bit cast
wrapping before converting back to UNORM. Fixed-function alpha blending alone
does not reproduce these semantics.

Before a pixel operation, a GPU copy snapshots the destination into scratch.
Same-surface source operations also snapshot the source independently. This
avoids reading a texture while drawing into the same image. Views are created
lazily after upload and retained until resource retirement. Retirement unbinds
framebuffer/sampler references, destroys views, detaches the resource from its
context and unreferences it before reclaiming guest backing.

Offscreen render resources use flags zero: CPU row zero, transfer/copy row zero
and texture row zero are identical. This also keeps copy-image and framebuffer
copy paths consistent when scratch and source have different heights. Dedicated
scanout resources use `Y_0_TOP`. The TGSI fragment program requests logical
`UPPER_LEFT` coordinates; the host translates that convention for the current
framebuffer. Source texture coordinates and physical raster scissors explicitly
account for resource origin. Mixing raw GL coordinates with TGSI's logical
fragment convention produces flipped copies, damage outside the intended area
or corrupted rendering after a display operation. Both host GL 4.2/D3D12 and
GL 4.5/software paths are included in acceptance checks.

Bring-up runs a private nine-operation pixel self-test before registration. It
uses unequal, non-power-of-two resource sizes and a complete readback comparison
against the existing CPU renderer. Protocol fence success alone is insufficient:
the tested older host renderer can acknowledge submission despite opaque shader
errors. Failed initialization never enables acceleration for client surfaces.
The first configured presentation also reads back its private scanout copy and
checks RGB/opaque alpha against the packed CPU checkpoint. After the first native
display command, it reruns the private render self-test before allowing subsequent
client work. These startup checks detect copy/state interoperability failures that
an acknowledged protocol fence cannot report. Extra bring-up readbacks occur once;
steady-state checkpoint and presentation behavior remains as described above.

The optional native-adapter test registers this actual backend with the real
G2D executor. Two five-command frames include clipped fills, RGBA/BGRA conversion
and an overlapping copy, with exact CPU-reference comparisons. Every command
must count as GPU execution. The second frame must reuse the resident surfaces
without additional core-managed uploads. A further 64-case matrix checks all
65,536 source/destination alpha pairs per full-frame case, every RGBA/BGRA format
pair, all blend modes, six alpha thresholds, zero-alpha copy, padded CPU strides,
clipping, raw copies in both format-conversion directions and legal same-surface reads/writes.
Partial cases copy the entire GPU
destination into a second resource, catching writes outside damage that a clipped
CPU readback would hide. Three further display frames verify rendering after
presentation, reuse of both private buffers, and exact native-window pixels after
the original render objects and CPU Surfaces have been destroyed. This is a separate guest from the
low-level protocol/scanout probe, rather than a second device initialization in
the same guest. Reinitializing after reset produced a host virglrenderer 0.9.1
GL fence-creation failure and remains a reset/recovery acceptance follow-up.

## VMware SVGA II and guest-backed DX

`svga_fifo.*` implements the native MMIO FIFO with bounded header/progress
validation, wraparound, the full/empty sentinel, optional `FIFO_RESERVED`, and
whole-stream publication before `NEXT_CMD`. `BUSY` publishes no prefix. The host
harness covers 70,000 wrap cycles, backpressure, corrupt indices and the minimal
legacy header. FIFO parsing progress and GPU completion are distinct.

`vmware_svga.*` implements assigned SVGA II I/O registers, boot-mode takeover,
legacy resources, primary CPU display/copy and private VRAM transfer staging.
The I/O BAR may have unknown size because PCI bootstrap does not size I/O BARs;
the driver validates the assigned type/base and never probes a live BAR. MMIO
uses the shared UC mapper. `FB_SIZE` describes the primary image; `VRAM_SIZE` and
the PCI BAR bound the addressable staging window. Boot framebuffer dimensions
come from the firmware handoff. Stale VBE-era SVGA registers cannot replace that
handoff, and live modesetting is not accepted.

Modern Workstation reports DX capability but a zero legacy 3D hardware version.
The driver correctly rejects the legacy renderer in this configuration. It uses
the following native implementation instead:

- `svga_command.*`: private DMA command buffers, the device-control queue and DX
  context selection. Completion requires both the native command header and the
  appended GPU fence. Caller streams are copied before publication. Timeouts or
  ambiguous command errors pin all published DMA; a parser acknowledgement alone
  cannot retire a render.
- `svga_memory.*`: private DMA32 backing plus PT0/PT1/PT2 MOB page tables, bounded
  to 32 MiB per object. Host ASan/UBSan tests independently walk the physical page
  graph at every depth boundary and exercise allocation rollback.
- `svga_guest.*`: bounded global object tables, a guest-backed DX context, reusable
  surface/MOB IDs, render/sampler views, upload/readback, native clear/copy, and
  guest-backed screen target output. CPU client pixels never become DMA storage.
  Physical textures are packed RGBA; client BGRA conversion happens at transfers.
  Constant buffers use the explicit-array surface-v2 layout, zero samples and
  256-byte-aligned operation records.
- `svga_dx_pixel.*`, `svga_pixel.hlsl` and `svga_pixel_program.h`: original fixed
  SM4 programs implementing all existing copy/blend rules with integer math.
  Hardware blending is disabled. This preserves legacy `/256` rounding, alpha
  endpoints, coverage's second alpha factor, source-over byte wrap and threshold
  comparison. The checked-in bytecode includes the native SVGA signature trailer.
- `vmware_backend.*`, `svga_selftest.cpp`: the ABI 3 adapter, capability queries,
  private resource callbacks, whole native batches, bounded scratch snapshots,
  same-surface operations, fenced polling and quiesce. A nine-operation actual-GPU
  versus CPU self-test must pass before registration. All commands and scratch
  are prepared before a render is accepted; unsupported work stays with the core.

Two driver-owned guest-backed scanout textures alternate. The pixel program
copies a resident managed image into the next scanout and forces display alpha
to 255 without changing the managed source. A GPU fence retires that read, then
render/sampler/constant bindings are dropped before the screen target update.
Both scanout textures outlive cache entries. Only the configured boot dimensions
are supported. These sources are built into `graphics.sys`; the permanent worker
can select/register this backend and redirect desktop/fbdev composition. The
ordinary Workstation desktop path is separately verified below.

Acknowledged host-object destruction precedes MOB release. Quiesce leaves exposed
CPU wrapper handles alive until their core owner calls `release_surface`; this
avoids dangling cache handles during unregister. Accepted/failed native commands
are not reclaimed after a mere timeout. Device-loss reset/reinitialization and
fault-injected CPU display recovery remain incomplete. Orderly quiesce can start
the separate CPU-rendered primary-FIFO display owner; it does not prove recovery
from an unacknowledged device fault.

Shader regeneration is optional and host-only:

```sh
# Run with native Windows Python on a Windows SDK host with fxc.exe installed.
python tools/gen_svga_shaders.py
```

The generator compiles the original HLSL as VS/PS 4.0, extracts token streams and
appends the documented SVGA signature. Normal OS builds consume the checked-in
header and require neither the Windows SDK nor a shader compiler. No compiler,
Mesa implementation or operating-system driver is linked into the kernel.

`tests/run_vmware_gpu.py` stages a private disk and optional VMX. QEMU uses an
active SDL display: its legacy VGA refresh must apply the mode before primary
rectangle copies. Workstation enables HPET and a disconnected HDA device because
this OS otherwise stalled before GPU initialization. The Workstation runner
opens a password-authenticated, loopback-only RFB observer before rendering and
keeps it active throughout the test. It sends no input or clipboard data. It
checks every native console pixel independently of guest readback. Cleanup stops
only the VMX created by that invocation, even if console cleanup fails. Source
image hashes must remain unchanged.

```sh
python3 tests/run_vmware_gpu.py --image /path/to/input.img \
    --artifact-dir out/vmware-check --hypervisor vmware --backend native
# Optional: orderly unregister with a retained cached surface, then a new owner.
python3 tests/run_vmware_gpu.py --image /path/to/input.img \
    --artifact-dir out/vmware-replacement --hypervisor vmware --backend native --cycles 2
```

Current real-device evidence on 2026-11-18:

- `out/gpu-vmware-gb-20261118d/result.json`: Workstation native DX clear/copy,
  all 983,040 RGBA readback pixels and all 983,040 native console RGB pixels match.
- `out/gpu-vmware-pixel-20261118c/result.json`: the original SM4 fill program plus
  native copies produces the same exact full-screen image.
- `out/gpu-vmware-native-20261118b/result.json`: 96 managed GPU rendering commands,
  zero CPU commands, 64 exact pixel cases/80 operations, all 65,536 alpha pairs
  per full-frame case, padded RGBA/BGRA transfer, clipping and same-surface copies.
  Three queued presentation frames reuse private scanout and preserve the image
  after managed source eviction. All 983,040 native console pixels match, including
  zero-alpha managed pixels. Private setup/display copies are excluded from those
  managed-rendering counters.
- `/tmp/xj380-svga-current-production/result.json`: QEMU legacy FIFO primary copy,
  readback and 983,040 scanout pixels match. QEMU does not implement this DX/MOB
  renderer; this is CPU scanout and device-protocol evidence only.

The first three runs compiled current device sources into an optional probe with
matched kernel/graphics/EFI binaries. They establish real hardware protocol,
shader and display behavior, not desktop acceleration, fault reset or performance.
An earlier DX11 override selected a basic host renderer without 3D and is not
acceleration evidence. The accepted Workstation route uses its default DX12 host
renderer.

## Device-specific implementation requirements

VMware must negotiate actual FIFO/SVGA3D capabilities. Legacy FIFO rectangle
commands are optional; QEMU's VMware VGA emulation does not prove SVGA3D support.
The accelerated path needs device surfaces, surface DMA/copy, textured draws and
exact blend shaders, native batch fences, bounded FIFO reservation, reset and
screen-object/presentation ownership. VMware Workstation with 3D enabled is the
SVGA3D acceptance environment.

Intel Haswell is the primary implementation target, with Skylake maintained as
a separate supported generation. Their GGTT PTE encoding, forcewake,
submission/context state and reset/workaround requirements must have separate
tables. Preserve firmware scanout mappings while allocating a private GGTT
range. BCS BLT supplies fill/copy; render/EU kernels supply exact alpha modes.
The first Skylake implementation is restricted to HD 520 PCI ID 8086:1916 and
the reset-style direct BCS ring mode: it rejects Execlists and PPGTT without
changing those boot-owned bits. It has a separate 64-bit GGTT owner, Gen9 BCS
ring transport, separate GTI/Blit and Render forcewake references, fences, exact
fill/copy adapter and validated firmware-scanout BLT presentation. It does not
create logical contexts or take over display
planes during initialization, although the present path uses the validated
firmware plane as its output target. A PCI ID match alone cannot enable an
unsupported generation. The two user-provided i5-6300U laptops are available for Skylake acceptance, including
external display and the on-screen serial log; Haswell acceptance still needs
matching hardware. No Linux i915 implementation may be linked or copied into
this kernel.

The first Intel implementation pieces are `intel_command.{h,cpp}` and
`intel_memory.{h,cpp}`. The original PRM encoders distinguish Haswell's 32-bit
and Skylake's 48-bit BLT packet addresses, encode RGBA/BGRA fill and independent
copies, and append 64-bit completion writes to aligned GGTT status slots.
Allocation aliases require independent scratch, including Haswell's documented
same-cacheline copy case. These files are built into `graphics.sys`; the Haswell
and Skylake adapters use them only after acquiring and validating their own
generation-specific device owner. Skylake support is separate from the Haswell
PCI table and does not pass through the Haswell owner.

The GGTT arena supports Haswell's packed 32-bit and Skylake's 64-bit PTEs. Its
owner must explicitly select an initially invalid range after stopping previous
engine users. It preserves original invalid PTE values and all mappings outside
that range, reserves a trailing guard per allocation, journals DMA before
publishing a PTE, and acknowledges table readback and owner-provided invalidation
before handing out an allocation. Failed publication/invalidation quarantines
the journal; only acknowledged engine stop allows `close_after_stop()` to retire
it. A timeout is not permission to free DMA. The Haswell owner below supplies
its forcewake and BCS submission; the independent Skylake owner supplies its
Gen9 GGTT invalidation, forcewake and direct-ring submission. RCS/EU, Skylake
contexts and both Intel generations' native display ownership remain separate
implementation work.

`test_intel_generation_specific_blt_wire_and_rejection` independently decodes
800 generated operations and compares their bytes with the CPU reference.
`test_intel_ggtt_page_tables_and_quarantine` walks physical mappings, checks
guards and 600 reuse cycles per generation, preserves firmware mappings, and
injects post-publication invalidation failures. Both run with ASan/UBSan. These
are encoding and ownership tests; Intel GPU execution remains unverified.

`intel_ring.{h,cpp}` adds the Haswell BCS transport over owner-supplied register
access and private GGTT ring/status allocations. It checks ring placement and
translation mode, programs the stopped ring, flushes CPU cache lines before one
tail publication, pads wraps with MI_NOOP, and appends an ordered MI_FLUSH_DW
QWord completion write. Completion requires that write plus parser retirement;
head/tail equality alone is insufficient. A timeout leaves the engine and its
allocations owned until a separate hardware reset proves DMA stopped.
`test_haswell_ring_submission_and_retirement` independently consumes 512 frames
across ring wraps, checks ticket generations and atomic admission, withholds a
GPU completion write, and injects lost-state/time-out cases under ASan/UBSan.
This transport alone does not establish Intel desktop acceleration.

`intel_skylake_ring.{h,cpp}` is a separate Gen9 transport. It rejects GFX_MODE
Execlists (bit 15) and PPGTT (bit 9), accounts for the five-DWord
flush packet and keeps every ring tail QWord aligned. It independently checks
512 fenced frames, wraparound, mode rejection, ambiguous-tail quarantine and
stop behavior. `intel_skylake_device.{h,cpp}` owns only PCI ID 8086:1916, its
64-bit GGTT table, separate GTI/Blit and Render forcewake references, private DMA surfaces and BCS ring. It
never writes display registers and does not admit unknown Gen9 devices.
Its 16 MiB BAR0 has a GGTT alias at 8 MiB; the GGC mirror's [7:6] GGMS field
selects 2/4/8 MiB of 64-bit PTEs. The [15:8] GMS field is stolen-framebuffer
size and must not be used to locate or size the GGTT. The erroneous single-DWord
BCS wake pseudo-command was removed after checking the actual two-DWord
`MI_FORCE_WAKEUP` definition, which targets other render/media engines.
`intel_skylake_display.{h,cpp}` adds a read-only Gen9 primary-plane handoff:
it checks the existing linear scanout, pitch, format, source dimensions, power
well and all visible-plane constraints, snapshots its 64-bit GGTT PTEs, and
revalidates them before and after each present copy. It never writes a display
register. `intel_skylake_backend.{h,cpp}` adds an ABI 3 exact fill/same-format
copy adapter, overlap scratch, per-batch validation and a fenced native display
copy into that firmware scanout. Gen9 PLANE_CTL format is [27:24] with a separate
RGB/BGR order bit [20]; linear pitch is in 64-byte units. The handoff rejects
rotation, per-pixel alpha, keying, tiling, compression, panning, scaling, extra
planes and self-refresh; PG1/PG2 and DC-state checks precede gated MMIO reads.
The independent owner harness executes actual Gen9 BLT streams against a synthetic
GGTT/BCS consumer and compares every output and padding byte with the CPU
reference. These tests do not establish execution on Intel silicon.

`intel_pixel_*.asm` and `intel_pixel_programs.h` provide original exact SIMD8
integer kernels, seven for each generation: four existing blend rules and three
copy rules. `tools/gen_intel_shaders.py` invokes the MIT Intel IGA host assembler;
no IGA/compiler library is linked into XJ380. `test_intel_pixel.py` regenerates the
binaries, decodes the stored native bytes with IGA, and runs the decoded SIMD
instructions and memory messages against the production CPU renderer. All
65,536 source/destination-alpha pairs, both channel orders, independent pitches,
base offsets and partial SIMD tails are checked. This is byte/arithmetic evidence,
not Intel execution. The tested external assembler is IGA 1.1.0 at IGC revision
`03fc46a254f67cf442e8f1832dcdd1d520a64e9d`.

`intel_compute.{h,cpp}` builds the private Gen7.5 RAW buffer states, interface
descriptor, immutable CURBE, kernel bytes, cache transitions and GPGPU walker.
It validates clipped bounds, rejects aliased source/destination allocations and
preserves both caller buffers on rejection. `intel_render_ring.{h,cpp}` adds
the Haswell RCS transport with ordered PIPE_CONTROL QWord completion, one-tail
publication, wraparound, explicit engine stop and fault quarantine. Its host
consumer checks 512 complete GPGPU streams and rejects retirement on parser
idle alone. These pieces are built as driver foundations; they are not yet wired
to the Haswell PCI owner or advertised as a composite capability. That wiring,
per-engine cache/lifetime handoff, full device pixel self-test and Intel hardware
acceptance remain required. See [Intel implementation details](GRAPHICS_INTEL.md).

`intel_device.{h,cpp}` implements the Haswell PCI/forcewake owner. It validates
the explicit desktop/mobile PCI ID table, BAR geometry, PCI identity, memory
decoding, D0 state and GGMS size before starting an already disabled BCS. It
holds its own forcewake reference until acknowledged engine stop. A 128–384 MiB
private GGTT arena must be entirely invalid: valid firmware/scratch mappings
are preserved and cause rejection, rather than being reclaimed. This strict
admission condition still needs verification on actual firmware. Bus-master
changes preserve the PCI command and never echo RW1C status bits. The owner
allocates a private 64 KiB ring, a status page and 64-byte-pitched render surfaces;
uploads/readbacks flush CPU cache lines and preserve host row padding. Accepted
work and mappings remain quarantined if stop cannot prove DMA retirement.

`intel_backend.{h,cpp}` provides an ABI 3 adapter for exact fill and same-format
RGBA/BGRA copy. It runs fenced device pixel tests before registration, validates
the whole batch and allocates overlap scratch before one tail publication, and
inserts BLT barriers between dependent operations. Scratch is reused by format.
No alpha mode or format conversion is advertised. Unsupported commands continue
through the unified layer's CPU path. The automatic desktop runtime selects
this adapter only after the device pixel test and firmware scanout validation
both pass. Rejected admission stops the acquired engine and retains ordinary
GOP output; it does not reset or modeset an incompatible display.

`intel_display.{h,cpp}` implements an initial primary-A firmware-mode handoff.
The boot framebuffer's BAR2 offset must match the read-only live plane address,
RGBA/BGRA format, 64-byte-aligned pitch and pipe source dimensions. Rotated,
tiled, panned, asynchronous, compressed, self-refreshing and additional visible
planes are rejected. Active firmware RCS also prevents admission. Switchable
display registers are read only while their power well is on. The code never
reads PRI_SURF: Haswell documents that this read can revert a command-streamer
flip. It never writes display registers or firmware GGTT entries. Instead it
snapshots existing valid scanout PTEs outside the private arena, revalidates
registers/PTEs before each BCS copy, waits for that copy, and checks again before
releasing the source. Source eviction cannot alter the boot-lived scanout.
Copies may tear; this is not plane flipping, a vblank promise, modesetting or
hotplug support. Only the firmware's existing matching linear primary A is
accepted. Other layouts retain GOP/CPU output. This admission path still needs
Intel hardware testing before any supported-machine claim.

Haswell quiesce records whether the original display snapshot remained intact.
After acknowledged BCS stop, the runtime may copy its retained RAM image through
the original CPU aperture. An altered display snapshot or failed engine stop
does not authorize that recovery. No hardware reset/reinitialization is implied.

`test_haswell_device_ownership_and_blt_readback` uses the actual adapter and
unified queue against an independent PCI/MMIO/GGTT/BLT consumer with ASan/UBSan.
It checks the startup pixel test, 16 resident frames of 128 fill/copy commands,
clipping, self-overlap, unchanged-input upload reuse, mixed GPU-fill/CPU-blend
ordering and byte-exact readback including padding. It also checks admission
rejection, allocation rollback, stop/reinitialization and lost-completion DMA
quarantine. It additionally checks 26 rejected display layouts, state/PTE changes
before publication, both pixel layouts, queued native presentations, source
eviction, untouched scanout padding, and 64 desktop-producer frames with three
GPU commands and one CPU-alpha command each. This is host protocol/lifetime
evidence, not execution/display on Intel silicon, EU blending or recovery from
a hardware reset.

Desktop snapshots must be created/pinned outside sheet spin locks, with existing
generation checks preserved. The native display API must distinguish rendering
completion, scanout acceptance and buffer retirement. Scanout/cursor references
must either pin their source or consume it into separately owned storage; the
initial extension chooses the latter. GOP remains the recovery display until
the backend owns a valid native output. Mode changes,
EDID/hotplug and overlay restoration need explicit ownership; rendering success
does not imply successful presentation.

### Hardware feature plan

This table describes the full feature targets. Completed backend/desktop evidence
is listed separately; Intel execution and device-fault recovery remain incomplete.
Every advertised operation must pass the exact CPU-reference suite on that backend.

| Backend | Fill and copies | Exact blending and composition | Memory, submission and display |
| --- | --- | --- | --- |
| VMware SVGA | Negotiate FIFO/3D capabilities; prefer surface clear/copy or textured blit; use legacy rectangle commands only where their memory and overlap contracts match | Prefer a capability-checked modern SVGA3D DX context and fixed integer shaders; legacy shader paths require independent exactness tests | Guest-backed surfaces/MOBs where supported, persistent object tables, batched FIFO commands/fences, screen targets or screen objects, private display buffers |
| VirtIO GPU/VirGL | Palette draws for fill, resource copies and format-converting pixel draws | Fixed TGSI integer pixel program with GPU source/destination snapshots | Private resources/backing, native SUBMIT_3D batches, separate render/display contexts, double-buffered SET_SCANOUT/FLUSH; standard 2D retains CPU rendering |
| Intel Haswell (primary) | Private GGTT mappings and BCS BLT commands for linear fill/copy; overlap direction or scratch as required | Original Gen7.5 render/EU program, ordered RCS work and exact integer pixel modes | Per-engine submission/fences, explicit BCS/RCS cache transitions, preserved firmware display mode followed by validated plane flips |
| Intel Skylake | Implemented initial Gen9 BCS fill/copy on a separate 64-bit GGTT owner; current admission is only 8086:1916 in direct ring mode | Gen9 EU/render state and exact blend modes remain unimplemented; do not reuse Haswell command/state layouts | Private resources, Gen9 wake/fences and validated firmware-plane BCS presentation; logical contexts/Execlists, modesetting and native plane takeover remain unimplemented |

The shared layer selects an engine per operation and format, rather than using
a PCI vendor ID as proof of full support. CPU fallback remains available for any
unsupported mode, size, allocation or engine. Asynchronous batches retain their
CPU checkpoint until complete readback succeeds. Initial correctness comes before
removing checkpoints: a device-resident-only frame would otherwise lose the data
needed to recover a reset without visual corruption.

Desktop integration should retain reusable managed output and source resources,
batch damage/layers in order, and keep snapshots, dock highlight and peek policy
outside spin locks. Native presentation must preserve fbdev writes, page changes,
screen capture and the development overlay. Device initialization can invalidate
firmware VirtIO resources, so automatic discovery must not reset the primary GPU
until a working native/fallback display path is ready. A failed render engine
must still have an explicit CPU-rendered presentation route.

Cursor queues/hardware cursors, display events, dirty uploads and later deferred
readback are follow-on optimizations with separate acceptance gates. In particular,
a hardware cursor's blend rule must match existing pixel semantics before removing
the software cursor layer. Enable power management and additional render engines
only after generation-specific reset and coherency tests pass.

The shared resource/batch/presentation contracts, VirGL pixel correctness and
real display tests, managed desktop/fbdev handoff, VMware SVGA3D and the first
Skylake BCS fill/copy path are implemented. Remaining Intel work is Haswell
BCS/RCS blending, Skylake render/context execution, native display-plane output,
and independent acceptance on both generations. The available i5-6300U laptops
cover Skylake; Haswell still requires a suitable machine.
QEMU `vmware-svga` establishes only emulated legacy-device behavior and cannot
replace a Workstation test with 3D enabled. QEMU without VirGL establishes the
standard CPU-rendered VirtIO display fallback, not GPU composition.

## Verification

### Current validation, 2026-11-19

This is an intermediate implementation, not completion of all three backends.
The accepted VirtIO/VirGL desktop runs used this immutable binary set:

| Artifact | SHA-256 |
| --- | --- |
| `kernel.krl` | `ae97953fe3ebe0a74e3b6d972a904155c8ab5dc562cf265de4f1f05ae98337c3` |
| `graphics.sys` | `d0fbda06eb4d00ae0bc04ec49e82ab15b24e709f6854ca073cd9c3e0cbb14eb6` |
| `BOOTX64.efi` | `2f54efb6171b7ffbe1badd4792dd770a4a6b6212c347fe7ba0255ec8865bf1cc` |

| Check | Current evidence | Limit |
| --- | --- | --- |
| Full build | `./ninja -f build.ninja all -j4`, exit 0; `/tmp/xj380-gpu-20261119/cache-build.log` | Build/link only |
| Host regression | 21 tests passed; `/tmp/xj380-gpu-20261119/final-host-tests.log` | Includes ASan/UBSan queue/cache/Haswell execution models; not Intel hardware |
| Haswell firmware-mode display | 26 incompatible layouts rejected before publication; PTE/register changes rejected; resident queued copies and eviction preserve scanout; 64 partial-capability desktop frames match CPU | Independent PCI/MMIO/GGTT/BLT consumer only; no Intel silicon execution |
| Skylake Gen9 BCS owner/backend | Production pixel startup, queued fill, fence and native BLT present match CPU including padding; 31 incompatible display layouts and eight changes after admission are rejected before a tail; 64-bit PTEs, PG1/PG2 gating, direct-ring mode, QWord fences, wraps and fault quarantine checked under ASan/UBSan | Independent PCI/MMIO/GGTT/BCS model only; the i5-6300U has not yet been boot-tested; no modesetting or EU blend dispatch |
| Intel native pixel programs | `INTEL_IGA=/path/to/iga64 python3 -m unittest discover -s tests -p test_intel_pixel.py`: 14 native programs independently decoded and tested against CPU, including every alpha pair and both byte orders | Native-byte interpreter only; not hardware execution or RCS ownership |
| Haswell compute/RCS foundations | Private state, surface bounds, CURBE, seven native kernels, cache transitions, GPGPU walker, ordered QWord completion and 512 ring frames pass ASan/UBSan | State/transport host models; not connected to automatic device rendering yet |
| GPU host suite | `python3 -m unittest discover -s tests -p test_gpu.py`: 12 tests passed, including Haswell compute/RCS, queue, Haswell BCS, Skylake, SVGA and managed-compositor tests | Protocol, lifecycle and CPU-reference models only |
| Basic VirtIO desktop | `/tmp/xj380-gpu-20261119/desktop-basic-final/result.json`: PASS, CPU/GOP and native CPU-display fallback crops match after drag/resize; capture succeeds | 1 GiB, four-CPU TCG, no VirGL composition |
| VMware SVGA3D | `out/tests/gpu/vmware-native-20261119-final/result.json`: 193 GPU commands, zero CPU commands, zero mismatches, 983,040 native console pixels, two orderly replacement cycles. `out/gpu-vmware-desktop-20261119-final-current/result.json`: ordinary login, absolute-pointer icon launch, window drag/resize, 1280x768 capture; CPU/GPU crop hashes match at initial/moved/resized states; first GPU desktop frame reports eight device commands and zero CPU commands | Real Workstation desktop and protocol/shader/display evidence; fault reset/reinitialization remains pending |
| VirGL CPU control | The `cpu` component in `/tmp/xj380-gpu-20261119/desktop-virgl-final/result.json` verified 15 actual normal windows, a new full-screen control-center window, System/Appearance screenshots and no allocation tripwire | The overall run is FAIL because its later GPU boot crashed |
| Current VirGL accelerated desktop | `/tmp/xj380-gpu-20261119/virgl-latest-1g-full/result.json` and `virgl-latest-2g-full/result.json`: PASS at 1 and 2 GiB with the immutable hashes above; 15 actual windows, new full-screen control center, zero-mismatch frames, CPU/GPU crop-hash matches, first native frame reports eight device and zero CPU commands | Device-fault acceptance remains pending |

An earlier one-GiB run was reproduced under LLDB. The stopped main thread faults in
the Mesa DRI library called by `libvirglrenderer.so.1` and QEMU's VirtIO GL
module. `/tmp/xj380-gpu-20261119/virgl-host-debug-b/lldb.log` retains the full
stack. The default SDL/X11 GL renderer independently reports
`D3D12 (Intel(R) Graphics)`, Mesa 23.2.1, without forced software GL. The file
name `swrast_dri.so` in that stack alone does not identify software rendering:
the installed DRI driver names are hard links to the same shared object.
The exact trigger remains unresolved. The crash did not recur in either current
full-desktop rerun, including the one-GiB pressure test; retain the LLDB trace as
a prior host failure rather than a current driver failure.

An attempted standalone `virtio-gpu-gl-pci` control did not reach the kernel:
this OVMF combination exposes a blit-only GOP with no mapped framebuffer, which
the current boot ABI rejects. `--gpu-interface pci` records this separate
device model; it is usable only with suitable memory-mapped GOP firmware. It
does not establish a fix for the VGA/GL failure.

The desktop verifier now rejects allocator/snapshot failures, verifies 15 actual
normal windows, explicitly observes the new full-screen node (which has no title
in the current ABI), and tests the control center in both CPU and GPU full runs.
The original application-launch cadence remains unchanged; there is no per-window
throttle or product application limit. `--memory-mib` records RAM explicitly and
reference-result reuse checks RAM, interface and immutable artifact hashes.
An earlier 1 GiB run returned a weak PASS despite allocation failures and an
undrawn control center. Its `/tmp/xj380-gpu-20261119/desktop-virgl/review.json`
marks that full-desktop result invalid. Subsequent pre-cache-change runs with
per-window waits are not evidence for the final unchanged-cadence pressure gate.
The orphan-cache change is verified by host lifetime tests, real VMware
retirement, and the current one-GiB unchanged-cadence VirGL desktop run.

The new fixture was created through ordinary signup in an independently staged
FAT image. Test runners clone it, preserve the source image hashes, and snapshot
their binary inputs. None replaces the shared system image or uses login-ready
overrides. Temporary artifact paths are local development records, not published
OS images or durable CI acceptance.

### Repeating validation

Host checks:

```sh
python3 -m unittest discover -s tests -p test_accel2d.py -v
python3 -m unittest discover -s tests -p test_gpu.py -v
```

Real VirtIO device probe, after building a matched kernel/graphics/EFI set:

```sh
./ninja -f build.ninja all -j8
python3 tests/run_graphics_gpu_qemu.py --image /path/to/disposable-input.img \
    --artifact-dir /tmp/xj380-gpu-check --backend all
```

`--binaries` selects an immutable matched directory containing `kernel.krl`,
`graphics.sys` and `BOOTX64.efi`. The runner copies its image and binaries, stages
an optional probe module and starts separate basic/VirGL/native-adapter guests. Existing desktop
and login code remains installed. Basic exercises real resources, DMA upload and
scanout. VirGL executes real clear/copy commands, compares all RGBA pixels after
fenced GPU readback and separately compares the native scanout. Standard 2D uses
QEMU's CPU screendump. GL uses a capture of the PID-owned X11 display window,
because QEMU 6.2's CPU DisplaySurface can remain black while a GL texture is
being scanned out. The comparison requires the complete exact protocol image
or configured native display image (currently 1024 by 768),
not a window title, submission log or approximate color sample.
Results, command lines, GL environment overrides, matched binary hashes, serial
logs and screenshots remain in the artifact
directory. The input image hash must remain unchanged. Passing this probe is
device-protocol evidence. Ordinary desktop acceptance uses a separate runner below.

In the current WSL environment `/dev/dri` is absent. QEMU's EGL-headless backend
therefore cannot find a DRM render node. The tested initialization route is
GTK/X11 and SDL/X11 GL through WSLg, whose host EGL renderer was reported as D3D12
on Intel Graphics. Use `--display-backend sdl` for the verified native-window
capture route. VirGL uses a single primary `virtio-vga-gl` device; pairing a
secondary VirGL device with standard VGA triggered a libepoxy context assertion
on this host. A GTK run also produced incorrect pixel readback and remains a
stability follow-up. The runner fails on incorrect GPU/window pixels or
unavailable GL; it does not silently substitute CPU rendering.

An explicit software-GL control uses `LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe`
with `--backend native`. It checks pixel/state portability on a second GL
implementation and does not establish physical GPU acceleration or performance.

Historical development evidence recorded on 2026-11-18 follows. These locations
are development artifacts and can disappear when temporary/output directories
are cleaned. A previous PASS does not validate later source/binary changes;
repeat the relevant runners with an immutable matched binary set.

| Check | Evidence | Scope |
| --- | --- | --- |
| Full build | `./ninja -f build.ninja all -j8` passed, including the product GPU sources | Build/link only |
| Host execution | ASan/UBSan CPU, compatibility, frame/cache/recovery, presentation quarantine, queued display ordering/cancellation/generation replacement/worker ownership, pre-submission fault recovery and split-ring tests passed | Core lifecycle and protocol ownership |
| VirtIO standard 2D | Resource creation, DMA upload and 3,072 scanout pixels matched | Native display, CPU-rendered pixels |
| VirGL protocol | GPU clear/copy, fenced RGBA readback and 786,432 native-window pixels matched | Real VirGL command execution and scanout |
| VirGL G2D adapter | Two frames, ten GPU commands, zero CPU commands, zero byte differences; only two initial managed uploads | Real core-to-driver execution, clipping, format conversion, overlap and residency |
| VirGL pixel matrix | 64 cases, 80 managed GPU operations, zero CPU operations, zero byte differences; all 65,536 alpha pairs per full-frame case | Exact modes, both format-copy directions, padded strides, clipping and same-surface operations |
| VirGL presentation | Three display frames/six rendering operations; all 786,432 native-window pixels matched after source eviction, including zero source alpha and queued presentation | Configured-mode rendering after presentation, private buffer reuse and independent display lifetime |
| Software GL control | The same 96 managed operations and 1024-by-768 native image matched with explicit software GL | Protocol/pixel portability; not physical GPU acceleration |

Those artifacts were recorded in
`/tmp/xj380-gpu-current-production/result.json`, with matched binaries,
serial logs, invocation records and screenshots in that directory.
The native case executed 96 managed rendering operations on the device with zero
CPU operations. A previous configured-mode run in
`/tmp/xj380-gpu-queued-final/result.json` also matched all 983,040 pixels at 1280 by 768;
current display hints selected 1024 by 768. In both cases,
private display copies and setup are separate from those counters.
These protocol probes do not establish desktop composition, performance,
reset/reinitialization stability or Intel support. VMware has separate real-device
acceptance results above. The following independent run covers the normal VirGL desktop.
The software control result is
`/tmp/xj380-gpu-dual-context-software/result.json`; the first-display
validation path is also exercised in `/tmp/xj380-gpu-display-validation/result.json`.

### Ordinary desktop acceptance

```sh
python3 tests/run_graphics_desktop_gpu_qemu.py --image /path/to/authenticated-g2d-fixture.img \
    --artifact-dir /tmp/xj380-desktop-gpu --full
python3 tests/run_graphics_desktop_vmware.py --image /path/to/authenticated-g2d-fixture.img \
    --artifact-dir /path/on/windows/owned-vmware-desktop
```

These runners copy the input disk, snapshot a matched kernel/graphics/EFI set,
stage a normal XAPI pixel probe as a desktop icon, and keep the real login,
desktop, window manager and applications. The fixture must contain the test
account `g2duser` with password `framepass123`; it is an owned test image, never
an existing user's installation. `cpu` and `auto` select different startup modes
of the same production module. No fake graphics driver or protocol probe is
installed. CPU pixel readback alone cannot pass: screenshots come from the
PID-owned SDL/X11 GL window or authenticated loopback Workstation console.

Window geometry can publish before asynchronous display retirement. The QEMU
runner waits for the probe's independently known opaque rectangle at the final
window position, then compares every byte in the complete 320-by-180 content
crop. It does not compare an intermediate drag image or accept approximate
colors. Initial, moved and resized crops must match the CPU control exactly.
The probe also checks native draw/readback semantics and ordinary screen capture.
`--full` additionally launches fifteen independent file managers and exercises
the control center. `--mode auto --reference-result ...` can reuse a completed CPU
control only if its input-image and all three binary hashes match; the consumed
result's own hash is recorded.

`/tmp/xj380-gpu-desktop-20261118d/result.json` passed on the host's hardware GL
route with no software-GL overrides. It used the hash-matched CPU control from
`/tmp/xj380-gpu-desktop-20261118c/result.json`. All three 57,600-pixel content
crops matched exactly, ordinary 1280-by-768 capture succeeded, and all fifteen
file managers launched. The first managed desktop frame recorded seven device
commands and zero CPU commands; the initial sheet count can vary with startup
ordering. Matched hashes were kernel
`92283a4b906d1c2db9327c671c2119dd79309a134def06af0815757b13c9d768`, graphics
`e15eb03948327f088c4345f1399f73aafdc4ac26ed2cbdc78deec886222dd1a1`, and EFI
`eac0982a0eb474de17fc43f4b76438cdeb2c1919742439152aec1d081b1e9f19`.
The source image remained unchanged. This establishes ordinary VirGL desktop
composition/output correctness for that build, not a performance benchmark,
full fbdev/peek coverage, device-loss recovery or Intel support.

The first early-takeover run failed with a host D3D12 device removal/QEMU crash.
The product now waits for explicit release after the boot owner's final GOP
writes. Subsequent hardware desktop runs reached normal interaction; the full
comparison above passed. This evidence does not establish universal host GL
stability. A separate software-GL control reached the exact initial content but
did not complete its original pointer trajectory; it is not hardware evidence.

The Workstation desktop run completed with the product's VMware absolute-pointer
path. Its first attempt exposed that the graphics worker ignored absolute mouse
records; the worker now dispatches those records through the same ordered focus
and button path as relative input. The input-dispatch harness covers an absolute
click followed by key delivery. The final run used `kernel.krl` SHA-256
`8f988aea03df4775735e181eef455864ff672b03c3beeed9b43c75083fbc79a9`,
`graphics.sys` SHA-256
`4e87ed8cba740c2031ca5808a0e49613c03c151d6861c35fe1c2ee9603b81f68`, and
`BOOTX64.efi` SHA-256
`2f54efb6171b7ffbe1badd4792dd770a4a6b6212c347fe7ba0255ec8865bf1cc`.
RFB observation retains the last complete image across partial updates and
discards coverage on a resize; real-socket tests cover both behaviors.
Credentials are ephemeral and removed from the owned VMX even when VM cleanup
fails. Only the exact VMX created by the invocation may be stopped.

## Protocol sources and provenance

The implementations are original freestanding code. Protocol facts are taken
from [VirtIO 1.2](https://docs.oasis-open.org/virtio/virtio/v1.2/virtio-v1.2.html)
and the [upstream VirGL headers](https://gitlab.freedesktop.org/virgl/virglrenderer/-/tree/main/src),
cross-checked with the BSD-licensed Linux `include/uapi/linux/virtio_gpu.h`.
VMware interface facts additionally use the MIT option of its GPL-2.0 OR MIT
headers, with the FIFO/3D version contract checked against the original
[SVGA programming model](https://github.com/prepare/vmware-svga/blob/master/doc/svga_interface.txt).
Relevant notices are retained in `kmod/gpu/NOTICE`. No GPL driver implementation
is imported or linked. Future imported files need individual license review.

Device references:

- [QEMU VirtIO GPU](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html)
- [Mesa SVGA3D](https://docs.mesa3d.org/drivers/svga3d.html)
- [Intel Haswell PRM index](https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/intel-core-processor-2013.html)
- [Haswell register reference](https://cdrdv2.intel.com/v1/dl/getcontent/690873),
  especially power-well, PRI_CTL/STRIDE/OFFSET and read-only PLANE_SURFLIVE
- [Haswell display reference](https://cdrdv2.intel.com/v1/dl/getcontent/690989),
  especially primary-plane layout and firmware-mode preservation
- [Intel Skylake PRM index](https://www.intel.com/content/www/us/en/docs/graphics-for-linux/developer-reference/1-0/skylake.html)
- [Skylake command reference](https://cdrdv2.intel.com/v1/dl/getcontent/685844), especially the actual MI_FORCE_WAKEUP layout
- [Skylake registers, part 1](https://cdrdv2.intel.com/v1/dl/getcontent/685881), especially GFX_MODE, GTSP1, GTTMMADR and GGC
- [Skylake registers, part 2](https://cdrdv2.intel.com/v1/dl/getcontent/685882), especially PLANE_CTL/STRIDE/SIZE, PG1/PG2 and SRD
- [Skylake MMIO/forcewake domains](https://cdrdv2.intel.com/v1/dl/getcontent/685894)
- [Intel IGA source](https://github.com/intel/intel-graphics-compiler/tree/03fc46a254f67cf442e8f1832dcdd1d520a64e9d/visa/iga), MIT external host tool only
