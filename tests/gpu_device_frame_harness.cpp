// SPDX-License-Identifier: Apache-2.0
// Exercise the production queue/compositor with distinct device/CPU storage.
#include <graphics/accel2d_device_frame.h>
#include <graphics/accel2d_image.h>
#include <graphics/managed_compositor.h>
#define main existing_queue_main
#include "accel2d_queue_harness.cpp"
#undef main

namespace {
template<class Function> G2DStatus task_call(Function function)
{
    std::atomic<bool> done{false};
    G2DStatus result = G2D_PENDING;
    std::thread caller([&] {
        worker_context = false;
        result = function();
        done.store(true, std::memory_order_release);
    });
    while (!done.load(std::memory_order_acquire))
    {
        g2d_service();
        std::this_thread::yield();
    }
    caller.join();
    return result;
}

G2DFence *device_frame(const G2DCommand *commands, uint32_t count = 1, G2DFence *dependency = nullptr)
{
    G2DFence *fence = nullptr;
    assert(g2d_submit_device_frame(commands, count, dependency ? &dependency : nullptr, dependency ? 1 : 0,
                                   &fence) == G2D_OK && fence);
    return fence;
}

void install_display(FakeDevice &device)
{
    device.install_native();
    const G2DDisplayOps ops{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), FakeDevice::present,
                            FakeDevice::present_damage};
    assert(g2d_register_display(&device, &ops) == G2D_OK);
}

struct ContiguousDevice : FakeDevice
{
    static constexpr uint64_t page = 4096;
    static constexpr uint64_t capacity = 8 * page;

    struct Block
    {
        void *object;
        uint64_t offset, bytes;
    };
    std::vector<Block> blocks;
    unsigned failed_allocations = 0;

    static G2DStatus allocate(void *context, const G2DSurfaceDesc *desc, void **object)
    {
        auto &self = static_cast<ContiguousDevice &>(get(context));
        const uint64_t bytes = (desc->stride_bytes * desc->height + page - 1) & ~(page - 1);
        uint64_t offset = 0;
        auto slot = self.blocks.begin();
        for (; slot != self.blocks.end() && bytes > slot->offset - offset; ++slot)
            offset = slot->offset + slot->bytes;
        if (bytes > capacity - offset)
        {
            *object = nullptr;
            ++self.failed_allocations;
            return G2D_NO_MEMORY;
        }
        const auto status = FakeDevice::create(context, desc, object);
        if (status == G2D_OK) self.blocks.insert(slot, {*object, offset, bytes});
        return status;
    }

    static void deallocate(void *context, void *object)
    {
        auto &self = static_cast<ContiguousDevice &>(get(context));
        auto block = self.blocks.begin();
        for (; block != self.blocks.end() && block->object != object; ++block) {}
        assert(block != self.blocks.end());
        self.blocks.erase(block);
        FakeDevice::release(context, object);
    }

    void install()
    {
        G2DDriverDesc desc{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverDesc), "contiguous-test-device",
                           G2D_CAP_FILL | G2D_CAP_BLIT | G2D_CAP_COMPOSITE};
        auto operations = ops();
        operations.create_surface = allocate;
        operations.release_surface = deallocate;
        const G2DDriverOps3 native{G2D_DRIVER_ABI_VERSION_3, sizeof(G2DDriverOps3), operations, enqueue_batch,
                                   nullptr, nullptr};
        const G2DDisplayOps display{G2D_DISPLAY_ABI_VERSION, sizeof(G2DDisplayOps), present, present_damage};
        auto *context = static_cast<FakeDevice *>(this);
        assert(g2d_register_driver3(&desc, &native, context) == G2D_OK);
        assert(g2d_register_display(context, &display) == G2D_OK);
    }
};

void device_frames_survive_fragmented_resident_storage()
{
    ContiguousDevice device;
    device.install();
    const auto make = [](uint32_t pages, bool device_only = false) {
        const G2DSurfaceDesc desc{16, 64 * pages, 64, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
        G2DSurface *result = nullptr;
        const auto status = device_only ? g2d_surface_create_device_target(&desc, &result)
                                        : g2d_surface_create(&desc, &result);
        assert(status == G2D_OK && result);
        return result;
    };
    const auto produce = [](G2DSurface *target, G2DColor color, bool device_only = false) {
        const auto command = fill(target, color);
        auto *fence = device_only ? device_frame(&command) : frame(&command, 1);
        pump(fence);
        assert(info(fence).device_commands == 1);
        g2d_fence_release(fence);
    };

    // Place four live allocations around two two-page holes. The least
    // recent CPU-backed surface owns the visible frame; the next safe victim
    // separates one hole from a freeable page.
    auto *shown = make(1), *first_gap = make(2), *gpu_only = make(1, true);
    auto *cache = make(1), *second_gap = make(2), *bitmap = make(1);
    const G2DColor alpha{219, 66, 145, 129};
    produce(shown, {12, 49, 87, 255});
    assert(g2d_present_surface(shown) == G2D_OK);
    const auto last_screen = device.scanout;
    produce(first_gap, {0, 0, 0, 0});
    produce(gpu_only, alpha, true);
    produce(cache, {35, 82, 177, 240});
    produce(second_gap, {0, 0, 0, 0});
    produce(bitmap, {103, 154, 27, 237});
    produce(cache, {37, 88, 163, 255}); // The needed bitmap is older than this victim.
    const auto cached_pixels = pixels(cache);
    assert(device.blocks.size() == 6);
    g2d_surface_release(first_gap);
    g2d_surface_release(second_gap);
    assert(g2d_service() == G2D_OK && device.blocks.size() == 4);
    assert(device.blocks[0].offset == 0 &&
           device.blocks[1].offset == 3 * ContiguousDevice::page &&
           device.blocks[2].offset == 4 * ContiguousDevice::page &&
           device.blocks[3].offset == 7 * ContiguousDevice::page);

    auto *target = make(3, true), *reference = make(3), *reference_alpha = make(1);
    cpu_fill(reference_alpha, alpha);
    G2DCommand commands[] = {fill(target, {23, 51, 119, 255}), copy(target, bitmap), copy(target, gpu_only, true)};
    commands[2].dst_y = 64;
    for (const auto &command : commands)
    {
        const auto *source = command.src == gpu_only ? reference_alpha : command.src;
        const G2DOperation op{command.type, command.mode, &reference->view, source ? &source->view : nullptr,
                              command.rect, command.dst_x, command.dst_y, command.color, command.alpha_threshold};
        assert(g2d_execute(&op) == G2D_OK);
    }
    G2DDeviceStats before{}, after{};
    assert(g2d_device_stats(&before) == G2D_OK && before.resident_bytes == 4 * ContiguousDevice::page);
    const unsigned submitted = device.native_submits, uploads = device.uploads, downloads = device.downloads;
    auto *fence = device_frame(commands, 3);
    for (unsigned step = 0; step < 1000 && g2d_fence_poll(fence) == G2D_PENDING; ++step)
        assert(g2d_service() != G2D_BAD_CONTEXT);
    const auto recovered = info(fence);
    fprintf(stderr, "Fragmented device frame status=%d device=%u cpu=%u batches=%u allocation_failures=%u\n",
            recovered.status, recovered.device_commands, recovered.cpu_commands,
            device.native_submits - submitted, device.failed_allocations);
    assert(recovered.status == G2D_OK && recovered.device_commands == 3 && recovered.cpu_commands == 0);
    assert(device.native_submits == submitted + 1 && device.failed_allocations == 1);
    assert(g2d_device_stats(&after) == G2D_OK && after.cache_evictions == before.cache_evictions + 1);
    assert(device.blocks[2].offset == 4 * ContiguousDevice::page &&
           device.blocks[2].bytes == 3 * ContiguousDevice::page);
    assert(device.uploads == uploads && device.downloads == downloads && device.scanout == last_screen);
    assert(pixels(cache) == cached_pixels);
    g2d_fence_release(fence);

    // No other resident object can be reclaimed for this frame. A clean
    // refusal keeps both the rendered image and the visible output intact.
    auto *second = make(3, true);
    for (auto &command : commands) command.dst = second;
    fence = device_frame(commands, 3);
    pump(fence, G2D_NO_MEMORY);
    assert(info(fence).completed_commands == 0 && device.native_submits == submitted + 1 &&
           device.failed_allocations == 2);
    assert(g2d_device_stats(&after) == G2D_OK && after.cache_evictions == before.cache_evictions + 1);
    assert(device.scanout == last_screen && g2d_present_surface(target) == G2D_OK && device.scanout == pixels(reference));
    assert(device.uploads == uploads && device.downloads == downloads);
    g2d_fence_release(fence);
    for (auto *image : {shown, gpu_only, cache, bitmap, target, reference, reference_alpha, second})
        g2d_surface_release(image);
    device.remove();
    assert(device.blocks.empty() && live_allocations == 0);
    puts("PASS fragmented device storage: cold victim reclaims one contiguous range, no downloads or CPU drawing");
}

void device_frame_skips_clipped_commands()
{
    FakeDevice device;
    install_display(device);
    auto *target = surface(), *reference = surface(), *bitmap = surface(), *ignored = surface();
    cpu_fill(bitmap, {123, 241, 72, 117});
    cpu_fill(ignored, {53, 141, 228, 224});
    const auto unchanged = pixels(ignored);
    G2DCommand commands[] = {
        fill(ignored), copy(target, ignored), fill(target, {56, 28, 171, 255}),
        copy(target, bitmap), copy(target, bitmap, true), fill(ignored)
    };
    commands[0].rect = {12, 0, 1, 1};
    commands[1].dst_x = -9;
    commands[3].rect = {1, 1, 6, 4};
    commands[3].dst_x = -2;
    commands[3].dst_y = 2;
    commands[4].rect = {2, 2, 5, 5};
    commands[4].dst_x = 1;
    commands[4].dst_y = 4;
    commands[5].rect.width = 0;
    constexpr uint32_t count = sizeof(commands) / sizeof(commands[0]);
    for (const auto &command : commands)
    {
        G2DSurface *dst = command.dst == target ? reference : command.dst;
        const G2DOperation operation{command.type, command.mode, &dst->view,
                                     command.src ? &command.src->view : nullptr, command.rect,
                                     command.dst_x, command.dst_y, command.color, command.alpha_threshold};
        assert(g2d_execute(&operation) == G2D_OK);
    }
    const uint64_t old_version = g2d_surface_content_version(ignored);
    auto *fence = device_frame(commands, count);
    for (unsigned step = 0; step < 1000 && g2d_fence_poll(fence) == G2D_PENDING; ++step)
        assert(g2d_service() != G2D_BAD_CONTEXT);
    const auto mixed = info(fence);
    fprintf(stderr, "Clipped device frame status=%d commands=%u completed=%u device=%u cpu=%u batches=%u\n",
            mixed.status, mixed.command_count, mixed.completed_commands, mixed.device_commands, mixed.cpu_commands,
            device.native_submits);
    assert(mixed.status == G2D_OK && mixed.command_count == count && mixed.completed_commands == count);
    assert(mixed.device_commands == 3 && mixed.cpu_commands == 0);
    assert(device.native_submits == 1 && device.queries == 3 && device.uploads == 2 && !device.downloads);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == pixels(reference));

    // An ignored surface can have a live CPU writer. It need not join the GPU
    // lease set, and a fully clipped frame still observes its FIFO dependency.
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(ignored, G2D_ACCESS_WRITE, &map) == G2D_OK);
    const G2DCommand clipped[] = {commands[0], commands[1], commands[5]};
    G2DFence *no_op = nullptr;
    assert(g2d_submit_device_frame_timed(clipped, 3, &fence, 1, &no_op) == G2D_OK && no_op);
    pump(no_op);
    const auto empty = info(no_op);
    assert(empty.command_count == 3 && empty.completed_commands == 3);
    assert(empty.device_commands == 0 && empty.cpu_commands == 0 && device.native_submits == 1 && device.queries == 3);
    const G2DRect no_damage{};
    assert(g2d_cpu_end(&map, &no_damage) == G2D_OK);
    assert(g2d_surface_content_version(ignored) == old_version && pixels(ignored) == unchanged);
    G2DDeviceFrameTiming timing{};
    assert(g2d_device_frame_timing(no_op, &timing) == G2D_UNSUPPORTED);
    g2d_fence_release(no_op);
    g2d_fence_release(fence);

    fence = device_frame(&commands[2]);
    auto *depends = device_frame(clipped, 3, fence);
    assert(g2d_fence_cancel(fence) == G2D_OK);
    pump(depends, G2D_DEPENDENCY_FAILED);
    assert(info(depends).completed_commands == 0 && device.native_submits == 1);
    g2d_fence_release(depends);
    g2d_fence_release(fence);
    for (auto *image : {target, reference, bitmap, ignored})
        g2d_surface_release(image);
    device.remove();
    assert(live_allocations == 0);
    puts("PASS clipped device frames preserve rendered pixels, leases, dependencies and GPU counters");
}

void device_target_coverage()
{
    FakeDevice device;
    install_display(device);
    const G2DSurfaceDesc desc{13, 7, 52, G2D_RGBA8888, G2D_ALPHA_STRAIGHT};
    G2DSurface *target = nullptr, *source = nullptr, *reference = nullptr;
    assert(g2d_surface_create_device_target(&desc, &target) == G2D_OK);
    assert(g2d_surface_create(&desc, &source) == G2D_OK);
    assert(g2d_surface_create(&desc, &reference) == G2D_OK);
    cpu_fill(source, {17, 13, 79, 100});
    constexpr uint32_t strips = 6;
    G2DCommand commands[strips + 1]{};
    for (uint32_t i = 0; i < strips; ++i)
    {
        auto &command = commands[i];
        command = fill(target, {uint8_t(30 + i * 29), 97, 159, 191});
        command.rect = {int32_t(i * 2), 0, 3, desc.height};
    }
    const auto last_fill = commands[strips - 1];
    const auto blend = copy(target, source, true);
    const auto rejected = [&](uint32_t count) {
        auto *fence = device_frame(commands, count);
        pump(fence, G2D_DEVICE_LOST);
        assert(!info(fence).device_commands && !info(fence).cpu_commands);
        assert(!device.native_submits && !device.uploads && !device.downloads);
        g2d_fence_release(fence);
    };
    // The five overlapping writes have more pixels in total than the
    // target, but leave two columns uninitialized.
    rejected(strips - 1);
    commands[strips - 1] = blend;
    commands[strips] = last_fill;
    rejected(strips + 1);
    auto conditional = copy(target, source);
    conditional.mode = G2D_COPY_ALPHA_TEST;
    conditional.alpha_threshold = 127;
    commands[strips - 1] = conditional;
    rejected(strips);

    commands[strips - 1] = last_fill;
    commands[strips] = blend;
    auto *fence = device_frame(commands, strips + 1);
    pump(fence);
    assert(info(fence).device_commands == strips + 1 && !info(fence).cpu_commands);
    g2d_fence_release(fence);
    for (uint32_t i = 0; i < strips; ++i)
        assert(g2d_fill_rect(&reference->view, &commands[i].rect, commands[i].color) == G2D_OK);
    assert(g2d_composite(&reference->view, 0, 0, &source->view, &blend.rect, blend.mode) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == pixels(reference));
    assert(device.native_submits == 1 && device.uploads == 1 && !device.downloads);
    for (auto *image : {target, source, reference})
        g2d_surface_release(image);
    device.remove();
    assert(!live_allocations);
    puts("PASS device-only initialization rejects coverage holes and early reads; six strips and blend scan out");
}

void overwrite_uploads(uint32_t format, unsigned scenario)
{
    FakeDevice device;
    install_display(device);
    const bool padded = scenario == 9;
    const uint32_t source_format = format == G2D_RGBA8888 ? G2D_BGRA8888 : G2D_RGBA8888;
    const auto make = [&](uint32_t pixel_format, uint32_t width, bool padding = false) {
        G2DSurfaceDesc desc{width, 7, uint64_t(width) * 4 + (padding ? 12 : 0), pixel_format, G2D_ALPHA_STRAIGHT};
        G2DSurface *result = nullptr;
        assert(g2d_surface_create(&desc, &result) == G2D_OK);
        return result;
    };
    auto *target = make(format, 9, padded), *reference = make(format, 9, padded);
    auto *source = make(source_format, scenario == 8 ? 7 : 9);
    auto *other = make(format, 9), *other_reference = make(format, 9);
    cpu_fill(target, {31, 73, 127, 211});
    cpu_fill(reference, {31, 73, 127, 211});
    cpu_fill(source, {173, 113, 53, 139});
    const auto original_target = pixels(target), original_source = pixels(source);
    G2DCommand commands[2] = {fill(target, {191, 67, 23, 149}), {}};
    uint32_t count = 1;
    if (scenario == 1)
        commands[0].rect = {-2, -1, 13, 9}; // Clipping still overwrites every target pixel.
    else if (scenario == 2 || scenario == 3 || scenario == 8 || scenario == 12)
    {
        commands[0] = copy(target, source);
        if (scenario == 3) commands[0].mode = G2D_COPY_RGB_ZERO_ALPHA;
        if (scenario == 12) commands[0].mode = G2D_COPY_RGB_OPAQUE;
    }
    else if (scenario == 4)
        commands[0].rect = {1, 2, 3, 2};
    else if (scenario == 5)
        commands[0] = copy(target, source, true);
    else if (scenario == 6)
        commands[0] = copy(target, target);
    else if (scenario == 7)
    {
        commands[1] = commands[0];
        commands[0] = copy(other, target); // This read must see the old pixels before the overwrite.
        count = 2;
    }

    // Evaluate the same ordered commands against independent CPU references.
    // The source image remains immutable, including during cross-format copies.
    for (uint32_t i = 0; i < count; ++i)
    {
        const auto &command = commands[i];
        G2DSurface *dst = command.dst == target ? reference : other_reference;
        G2DSurface *src = command.src == target ? reference : command.src;
        G2DOperation operation{command.type, command.mode, &dst->view, src ? &src->view : nullptr,
                                command.rect, command.dst_x, command.dst_y, command.color, command.alpha_threshold};
        assert(g2d_execute(&operation) == G2D_OK);
    }
    device.reject = scenario == 10;
    auto *fence = scenario == 11 ? frame(commands, count) : device_frame(commands, count);
    pump(fence, scenario == 10 ? G2D_BUSY : G2D_OK);
    const auto completion = info(fence);
    assert(!completion.cpu_commands);
    assert(completion.device_commands == (scenario == 10 ? 0 : count));
    g2d_fence_release(fence);
    const unsigned expected_uploads[] = {0, 0, 1, 1, 1, 2, 1, 1, 2, 1, 0, 1, 1};
    if (device.uploads != expected_uploads[scenario])
        fprintf(stderr, "redundant or missing frame upload: format=%u scenario=%u actual=%u expected=%u\n",
                format, scenario, device.uploads, expected_uploads[scenario]);
    assert(device.uploads == expected_uploads[scenario]);
    assert(device.downloads == (scenario == 11 ? 1 : 0));
    if (scenario == 10)
    {
        assert(target->cpu_valid && pixels(target) == original_target);
        device.reject = false;
        // A rejected overwrite must not label an uninitialized allocation as
        // containing the old CPU version. Present has to upload that version.
        assert(g2d_present_surface(target) == G2D_OK && device.uploads == 1);
        assert(device.scanout == original_target);
        cpu_fill(reference, {31, 73, 127, 211});
    }
    else
    {
        assert(g2d_present_surface(target) == G2D_OK && device.scanout == pixels(reference));
        if (scenario == 7)
            assert(g2d_present_surface(other) == G2D_OK && device.scanout == pixels(other_reference));
    }
    assert(pixels(source) == original_source);

    // Reusing the finished canvas for partial GPU work must preserve all old
    // pixels without a CPU checkpoint, even after rejected-overwrite recovery.
    const auto uploads = device.uploads, downloads = device.downloads;
    auto update = fill(target, {17, 43, 101, 223});
    update.rect = {2, 1, 3, 4};
    fence = device_frame(&update);
    pump(fence);
    g2d_fence_release(fence);
    assert(g2d_fill_rect(&reference->view, &update.rect, update.color) == G2D_OK);
    assert(g2d_present_surface(target) == G2D_OK && device.scanout == pixels(reference));
    assert(device.uploads == uploads && device.downloads == downloads);
    for (auto *item : {target, reference, source, other, other_reference})
        g2d_surface_release(item);
    device.remove();
    assert(!live_allocations);
    printf("PASS frame overwrite uploads format=%u scenario=%u: exact pixels, ordered reads and resident reuse\n",
           format, scenario);
}

void resident_composition_and_display()
{
    FakeDevice device;
    install_display(device);
    G2DSurface *source = surface(), *target = surface(), *reference = surface();
    const auto source_command = fill(source, {37, 79, 173, 255});
    G2DFence *producer = device_frame(&source_command);
    const G2DCommand commands[] = {fill(target, {19, 23, 47, 255}), copy(target, source, true)};
    G2DFence *consumer = device_frame(commands, 2, producer);
    G2DFence *presentation = nullptr;
    assert(g2d_submit_present(target, &consumer, 1, &presentation) == G2D_OK);
    g2d_fence_release(producer); // Queue dependencies retain both fences.
    g2d_fence_release(consumer);
    pump(presentation);
    g2d_fence_release(presentation);
    assert(device.downloads == 0 && device.presents == 1 && !source->cpu_valid && !target->cpu_valid);
    assert(g2d_trim_device_cache() == G2D_BUSY);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    cpu_fill(reference, source_command.color);
    const auto expected = pixels(reference);
    assert(device.scanout == expected);

    // A second partial GPU frame preserves every pixel outside its damage,
    // with no readback or CPU-shadow upload between the two versions.
    auto update = fill(target, {201, 51, 93, 255});
    update.rect = {2, 3, 3, 2};
    const auto uploads = device.uploads;
    auto *fence = device_frame(&update);
    pump(fence);
    g2d_fence_release(fence);
    assert(device.downloads == 0 && device.uploads == uploads);
    assert(task_call([&] { return g2d_readback_image(target); }) == G2D_OK);
    assert(device.downloads == 1 && target->cpu_valid);
    assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &update.rect, update.color) == G2D_OK);
    assert(g2d_cpu_end(&map, &update.rect) == G2D_OK);
    assert(pixels(target) == pixels(reference));

    // Legacy partial frames must materialize the entire previous GPU version
    // before checkpoint/replay, not publish its old zero CPU shadow as content.
    fence = device_frame(&update);
    pump(fence);
    g2d_fence_release(fence);
    const auto before_legacy = device.downloads;
    auto legacy = fill(target, {9, 13, 71, 255});
    legacy.rect = {1, 1, 2, 2};
    fence = frame(&legacy, 1);
    pump(fence);
    g2d_fence_release(fence);
    assert(device.downloads == before_legacy + 2 && target->cpu_valid);
    assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &legacy.rect, legacy.color) == G2D_OK);
    assert(g2d_cpu_end(&map, &legacy.rect) == G2D_OK);
    assert(pixels(target) == pixels(reference));

    // Unsupported native operations use the explicit legacy CPU path only
    // after its source and destination have both been restored from GPU.
    fence = device_frame(&update);
    pump(fence);
    g2d_fence_release(fence);
    device.reject_legacy = true;
    auto blended = copy(target, source, true);
    blended.rect = {0, 0, 2, 2};
    const auto before_fallback = device.downloads;
    fence = frame(&blended, 1);
    pump(fence);
    assert(info(fence).cpu_commands == 1 && device.downloads == before_fallback + 2);
    g2d_fence_release(fence);
    g2d_surface_release(source);
    g2d_surface_release(target);
    g2d_surface_release(reference);
    device.remove();
}

void cancellation_rejection_and_generation()
{
    FakeDevice device;
    device.install_native();
    auto *target = surface();
    const auto command = fill(target);
    const auto initial = pixels(target);
    auto *fence = device_frame(&command);
    assert(g2d_fence_cancel(fence) == G2D_OK);
    pump(fence, G2D_CANCELLED);
    assert(!device.native_submits && pixels(target) == initial);
    auto *dependent = device_frame(&command, 1, fence);
    pump(dependent, G2D_DEPENDENCY_FAILED);
    g2d_fence_release(dependent);
    g2d_fence_release(fence);

    device.reject = true;
    fence = device_frame(&command);
    pump(fence, G2D_BUSY);
    assert(info(fence).cpu_commands == 0 && pixels(target) == initial);
    g2d_fence_release(fence);
    device.reject = false;

    // A generation switch while queued cannot redirect accepted work to the
    // replacement device, even though that new device supports the same ops.
    fence = device_frame(&command);
    device.remove();
    device.install_native();
    const auto submitted = device.native_submits;
    pump(fence, G2D_DEVICE_LOST);
    assert(device.native_submits == submitted && pixels(target) == initial);
    g2d_fence_release(fence);
    device.remove();

    device.install(); // ABI 1 lacks native batch execution.
    fence = nullptr;
    assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_UNSUPPORTED && !fence);
    device.remove();
    for (int allocation = 0; allocation < 4; ++allocation)
    {
        device.install_native();
        fail_after = allocation;
        assert(g2d_submit_device_frame(&command, 1, nullptr, 0, &fence) == G2D_NO_MEMORY && !fence);
        fail_after = -1;
        assert(pixels(target) == initial);
        device.remove();
    }
    g2d_surface_release(target);
}

void lost_device_never_replays_stale_pixels(bool timeout)
{
    FakeDevice device;
    install_display(device);
    auto *target = surface();
    const auto command = fill(target, {97, 113, 131, 255});
    device.mutate_early = device.fail_quiesce = true;
    device.hang = timeout;
    device.fail_poll = !timeout;
    auto *fence = device_frame(&command);
    G2DFence *presentation = nullptr;
    assert(g2d_submit_present(target, &fence, 1, &presentation) == G2D_OK);
    g2d_service(); // Device accepts and can now have changed a prefix.
    assert(!target->cpu_valid && g2d_fence_cancel(fence) == G2D_BUSY);
    clock_ns += G2D_DEVICE_TIMEOUT_NS + 1;
    for (unsigned i = 0; i < 4; ++i)
    {
        g2d_service();
        clock_ns += 10000000;
    }
    assert(g2d_fence_poll(fence) == G2D_PENDING && device.live && device.active && !device.presents);
    assert(info(fence).cpu_commands == 0 && device.downloads == 0);
    device.fail_quiesce = false;
    pump(fence, timeout ? G2D_TIMED_OUT : G2D_DEVICE_LOST);
    pump(presentation, G2D_DEPENDENCY_FAILED);
    assert(info(fence).completed_commands == 0 && !device.live && !device.presents);
    g2d_fence_release(fence);
    g2d_fence_release(presentation);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(target, G2D_ACCESS_READ, &map) == G2D_BUSY);
    assert(task_call([&] { return g2d_readback_image(target); }) == G2D_DEVICE_LOST);
    const auto legacy = fill(target);
    fence = frame(&legacy, 1);
    pump(fence, G2D_DEVICE_LOST);
    assert(!info(fence).cpu_commands);
    g2d_fence_release(fence);
    g2d_surface_release(target);
    device.remove();
}

void stale_surface_preserves_replacement(uint32_t format, unsigned operation, bool same_context)
{
    FakeDevice original, replacement;
    install_display(original);
    auto *stale = surface(format);
    auto command = fill(stale, {71, 113, 197, 255});
    auto *fence = device_frame(&command);
    pump(fence);
    g2d_fence_release(fence);
    assert(!stale->cpu_valid);
    original.remove();

    auto &device = same_context ? original : replacement;
    install_display(device);
    auto *fresh = surface(format);
    auto *reference = surface(format);
    command = fill(fresh, {19, 43, 89, 255});
    fence = device_frame(&command);
    pump(fence);
    g2d_fence_release(fence);
    cpu_fill(reference, command.color);
    assert(g2d_present_surface(fresh) == G2D_OK && device.scanout == pixels(reference));
    const auto previous_scanout = device.scanout;
    const auto capabilities = g2d_driver_capabilities();
    const auto quiesces = device.quiesces, presents = device.presents, downloads = device.downloads;
    G2DDeviceStats before{}, after{};
    G2DQueueStats queue_before{}, queue_after{};
    assert(g2d_device_stats(&before) == G2D_OK && g2d_queue_stats(&queue_before) == G2D_OK);

    // A caller may still hold an old image after the owner has restarted.
    // Reject its missing pixels without resetting the healthy replacement,
    // downloading its current canvas, or replaying its stale CPU allocation.
    if (operation == 0)
        assert(g2d_present_surface(stale) == G2D_DEVICE_LOST);
    else
    {
        fence = nullptr;
        if (operation == 1)
            assert(g2d_submit_present(stale, nullptr, 0, &fence) == G2D_OK);
        else
        {
            command = copy(fresh, stale, true);
            if (operation == 2)
                fence = device_frame(&command);
            else if (operation == 3)
                fence = frame(&command, 1);
            else
                assert(g2d_submit(&command, 1, nullptr, 0, &fence) == G2D_OK);
        }
        pump(fence, G2D_DEVICE_LOST);
        const auto completed = info(fence);
        assert(!completed.completed_commands && !completed.device_commands && !completed.cpu_commands);
        g2d_fence_release(fence);
    }
    if (g2d_driver_capabilities() != capabilities)
        fprintf(stderr, "stale GPU image disabled healthy replacement: format=%u operation=%u same_context=%u\n",
                format, operation, unsigned(same_context));
    assert(g2d_driver_capabilities() == capabilities);
    assert(device.quiesces == quiesces && device.presents == presents && device.downloads == downloads);
    assert(device.scanout == previous_scanout && !fresh->cpu_valid && !stale->cpu_valid);
    assert(g2d_device_stats(&after) == G2D_OK && g2d_queue_stats(&queue_after) == G2D_OK);
    assert(after.resident_surfaces == before.resident_surfaces && after.resident_bytes == before.resident_bytes);
    assert(queue_after.device_faults == queue_before.device_faults);

    // The same resident GPU canvas must accept another partial frame, retain
    // untouched pixels and reach scanout without a CPU checkpoint/reupload.
    const auto uploads = device.uploads;
    command = fill(fresh, {173, 61, 29, 255});
    command.rect = {2, 1, 3, 4};
    fence = device_frame(&command);
    pump(fence);
    g2d_fence_release(fence);
    G2DSurfaceMap map{};
    assert(g2d_cpu_begin(reference, G2D_ACCESS_READ_WRITE, &map) == G2D_OK);
    assert(g2d_fill_rect(&map.view, &command.rect, command.color) == G2D_OK);
    assert(g2d_cpu_end(&map, &command.rect) == G2D_OK);
    assert(g2d_present_surface(fresh) == G2D_OK && device.scanout == pixels(reference));
    assert(device.downloads == downloads && device.uploads == uploads);
    g2d_surface_release(stale);
    g2d_surface_release(fresh);
    g2d_surface_release(reference);
    device.remove();
    assert(!live_allocations);
    printf("PASS stale image isolation format=%u operation=%u same_context=%u: replacement stays GPU resident\n",
           format, operation, unsigned(same_context));
}

void compositor_gpu_handoff()
{
    FakeDevice device;
    install_display(device);
    device.fail_download = true; // This whole flow must succeed without calling download.
    gpu::ManagedCompositor compositor;
    G2DSurface *output = nullptr;
    assert(compositor.finish_gpu(nullptr) == G2D_INVALID);
    assert(compositor.finish_gpu(&output) == G2D_INVALID && !output);
    assert(compositor.begin_gpu_async(21, 17, 0) == G2D_UNSUPPORTED);
    std::vector<std::vector<uint8_t>> visible;
    std::vector<G2DSurface *> retained;
    for (unsigned turn = 0; turn < 4; ++turn)
    {
        // Same-size format switches and later resizing must both produce a
        // fresh output without changing an already handed-off device image.
        const uint32_t width = 21 + turn / 2, height = 17 + turn / 2;
        const uint32_t format = turn & 1 ? G2D_BGRA8888 : G2D_RGBA8888;
        auto *source = surface(G2D_RGBA8888, width, height);
        const auto color = G2DColor{uint8_t(19 + turn * 37), 137, 213, 255};
        auto command = fill(source, color);
        auto *fence = device_frame(&command);
        pump(fence);
        g2d_fence_release(fence);
        assert(!source->cpu_valid);
        const G2DColor background{0, 0, 0, 255};
        const bool device_target = turn >= 2;
        // The cold canvas can allocate its descriptor even when a second heap allocation would fail.
        if (device_target) fail_after = 1;
        const auto began = compositor.begin_gpu_async(width, height, format, device_target ? &background : nullptr);
        fail_after = -1;
        assert(began == G2D_OK);
        assert(compositor.begin_gpu_async(width, height) == G2D_BUSY);
        const G2DRect area{0, 0, width, height};
        if (!device_target) assert(compositor.fill(area, background) == G2D_OK);
        assert(compositor.composite_surface(-int32_t(width), 0, source, area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        assert(compositor.composite_surface(0, 0, source, area, G2D_BLEND_SOURCE_OVER) == G2D_OK);
        g2d_surface_release(source); // The compositor/queue must retain the input.
        // Cross a real command-pool boundary with the output still unpublished.
        for (unsigned i = 0; i < G2D_MAX_COMMANDS + 1; ++i)
        {
            G2DStatus status;
            do
            {
                status = compositor.fill({0, 0, 1, 1}, color);
                if (status == G2D_PENDING) g2d_service();
            } while (status == G2D_PENDING);
            assert(status == G2D_OK);
        }
        G2DSurfaceView unused{};
        assert(compositor.finish(unused, area) == G2D_INVALID);
        G2DStatus status;
        do
        {
            status = compositor.finish_gpu(&output);
            if (status == G2D_PENDING)
            {
                assert(!output);
                g2d_service();
            }
        } while (status == G2D_PENDING);
        assert(status == G2D_OK && output && !output->cpu_valid);
        assert((output->view.pixels == nullptr) == device_target);
        G2DSurfaceDesc desc{};
        assert(g2d_surface_describe(output, &desc) == G2D_OK && desc.format == format);
        retained.push_back(output);
        assert(g2d_submit_present(output, nullptr, 0, &fence) == G2D_OK);
        pump(fence);
        g2d_fence_release(fence);
        visible.push_back(device.scanout);
        assert(device.downloads == 0);
    }
    assert(compositor.stats().frames == 4 && !compositor.stats().cpu_commands && !compositor.stats().uploads);
    // Later begin/resize/close cannot mutate outputs retained by the consumer.
    assert(compositor.close() == G2D_OK);
    for (unsigned i = 0; i < retained.size(); ++i)
    {
        auto *output = retained[i];
        assert(g2d_present_surface(output) == G2D_OK && device.scanout == visible[i]);
        g2d_surface_release(output);
    }
    device.remove();
}

void compositor_alias_pitches(uint32_t source_format, uint32_t output_format, uint32_t mode)
{
    FakeDevice device;
    install_display(device);
    device.fail_download = true;
    constexpr uint32_t width = 37, height = 19, source_width = 11, source_height = 7;
    const uint64_t pitches[] = {source_width * 4, source_width * 4 + 16, source_width * 4 + 40};
    std::vector<uint8_t> source(pitches[2] * source_height + 16);
    for (size_t i = 0; i < source.size(); ++i) source[i] = uint8_t(i * 37 + 13);
    // The tight view is opaque. The two padded views share its address, but
    // select different rows and alpha bytes from the same immutable storage.
    for (uint32_t y = 0; y < source_height; ++y)
        for (uint32_t x = 0; x < source_width; ++x)
            source[y * pitches[0] + x * 4 + 3] = 255;
    const auto frozen_source = source;
    G2DSurfaceView views[3]{};
    for (uint32_t i = 0; i < 3; ++i)
    {
        const G2DSurfaceDesc desc{source_width, source_height, pitches[i], source_format, G2D_ALPHA_STRAIGHT};
        assert(g2d_surface_wrap(&views[i], &desc, source.data(), source.size(), G2D_ACCESS_READ) == G2D_OK);
    }
    std::vector<uint8_t> expected(width * height * 4);
    G2DSurfaceView reference{};
    assert(g2d_view_init_packed(&reference, expected.data(), width, height, output_format,
                                G2D_ACCESS_READ_WRITE) == G2D_OK);
    const G2DRect full{0, 0, width, height}, area{0, 0, source_width, source_height};
    const G2DColor background{17, 43, 89, 255};
    gpu::ManagedCompositor compositor;
    G2DSurface *retained = nullptr;
    std::vector<uint8_t> first_frame;
    // Repeated aliases in one frame test the lookup key; the reverse order
    // next frame also exercises reuse of persistent managed source storage.
    const uint32_t order[][6] = {{0, 1, 0, 2, 1, 2}, {2, 1, 2, 0, 1, 0}};
    for (uint32_t turn = 0; turn < 2; ++turn)
    {
        assert(g2d_fill_rect(&reference, &full, background) == G2D_OK);
        assert(compositor.begin_gpu_async(width, height, output_format) == G2D_OK);
        assert(compositor.fill(full, background) == G2D_OK);
        for (uint32_t i = 0; i < 6; ++i)
        {
            const int32_t x = int32_t(i * 5) - 2, y = int32_t(i % 3) * 3 - 1;
            const auto &view = views[order[turn][i]];
            assert(compositor.composite(x, y, view, area, mode) == G2D_OK);
            assert(g2d_composite(&reference, x, y, &view, &area, mode) == G2D_OK);
        }
        G2DSurface *output = nullptr;
        G2DStatus status;
        uint32_t turns = 0;
        do
        {
            status = compositor.finish_gpu(&output);
            if (status == G2D_PENDING)
            {
                assert(!output);
                g2d_service();
                clock_ns += 1000000;
            }
            assert(++turns < 1000);
        } while (status == G2D_PENDING);
        assert(status == G2D_OK && output && !output->cpu_valid);
        assert(g2d_present_surface(output) == G2D_OK);
        if (device.scanout != expected)
            fprintf(stderr, "shared-address bitmap pitch mismatch: source=%u output=%u mode=%u frame=%u\n",
                    source_format, output_format, mode, turn);
        assert(device.scanout == expected && source == frozen_source);
        assert(!device.downloads && !compositor.stats().cpu_commands);
        assert(compositor.stats().uploads == 3);
        assert(compositor.stats().unchanged_sources == (turn ? 3U : 0U));
        if (!turn)
        {
            retained = output;
            first_frame = expected;
        }
        else
            g2d_surface_release(output);
    }
    assert(g2d_present_surface(retained) == G2D_OK && device.scanout == first_frame);
    g2d_surface_release(retained);
    assert(compositor.close() == G2D_OK);
    device.remove();
    assert(live_allocations == 0);
    printf("PASS shared-address bitmap pitches source=%u output=%u mode=%u: exact GPU frames, zero downloads\n",
           source_format, output_format, mode);
}
} // namespace

int main()
{
    assert(existing_queue_main() == 0);
    device_frames_survive_fragmented_resident_storage();
    device_frame_skips_clipped_commands();
    device_target_coverage();
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
        for (unsigned scenario = 0; scenario < 13; ++scenario)
            overwrite_uploads(format, scenario);
    resident_composition_and_display();
    cancellation_rejection_and_generation();
    lost_device_never_replays_stale_pixels(false);
    lost_device_never_replays_stale_pixels(true);
    for (uint32_t format : {G2D_RGBA8888, G2D_BGRA8888})
        for (unsigned operation = 0; operation < 5; ++operation)
            for (bool same_context : {false, true})
                stale_surface_preserves_replacement(format, operation, same_context);
    compositor_gpu_handoff();
    for (uint32_t source_format : {G2D_RGBA8888, G2D_BGRA8888})
        for (uint32_t output_format : {G2D_RGBA8888, G2D_BGRA8888})
            for (uint32_t mode : {G2D_BLEND_SOURCE_OVER, G2D_BLEND_LEGACY_SHEET,
                                  G2D_BLEND_LEGACY_COVERAGE, G2D_BLEND_LEGACY_PEEK})
                compositor_alias_pitches(source_format, output_format, mode);
    assert(live_allocations == 0);
    puts("Device frames: GPU resident composition/present without download, lazy CPU fallback, FIFO, generation, "
         "cancellation, failure quarantine and isolated compositor outputs PASS");
}
