#include "../user/browser/browser_image_decode.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" void *__real_malloc(std::size_t bytes);
extern "C" void __real_free(void *pointer);

namespace
{

struct Allocation
{
    void *pointer;
};

Allocation allocations[16384] {};
std::size_t largest_allocation = 0;
int live_allocations = 0;
int fail_after = -1;

void require(bool condition, const char *message)
{
    if (condition) return;
    std::fprintf(stderr, "browser images: %s\n", message);
    std::abort();
}

std::string read_file(const char *path)
{
    FILE *file = std::fopen(path, "rb");
    require(file != nullptr, "fixture open failed");
    std::string bytes;
    char block[4096];
    while (const std::size_t size = std::fread(block, 1, sizeof(block), file)) bytes.append(block, size);
    std::fclose(file);
    return bytes;
}

std::string svg(const char *angle)
{
    return std::string("<svg xmlns='http://www.w3.org/2000/svg' width='12' height='12'>") +
           "<defs><linearGradient id='g'><stop offset='0' stop-color='#ff0000'/>" +
           "<stop offset='1' stop-color='#0000ff'/></linearGradient></defs>" +
           "<path d='M 1 1 L 10 1 L 10 10 L 1 10 Z' fill='url(#g)' transform='rotate(" + angle +
           " 6 6)'/></svg>";
}

} // namespace

extern "C" void *__wrap_malloc(std::size_t bytes)
{
    if (bytes > largest_allocation) largest_allocation = bytes;
    if (fail_after == 0) return nullptr;
    if (fail_after > 0) --fail_after;
    void *pointer = __real_malloc(bytes);
    if (pointer != nullptr)
    {
        for (Allocation &allocation : allocations)
        {
            if (allocation.pointer != nullptr) continue;
            allocation.pointer = pointer;
            ++live_allocations;
            return pointer;
        }
        std::abort();
    }
    return nullptr;
}

extern "C" void __wrap_free(void *pointer)
{
    if (pointer != nullptr)
    {
        for (Allocation &allocation : allocations)
        {
            if (allocation.pointer != pointer) continue;
            allocation.pointer = nullptr;
            --live_allocations;
            break;
        }
    }
    __real_free(pointer);
}

int main(int argc, char **argv)
{
    require(argc == 4, "expected normal, oversized and expansion PNG fixtures");
    BrowserDecodedImage image;
    std::string error = "stale error";
    const std::string normal = read_file(argv[1]);
    require(browser_decode_image(normal, "image/png", image, error), "normal PNG failed");
    require(error.empty() && image.width == 2 && image.height == 2, "normal PNG dimensions/error");
    for (const XCOLORA &pixel : image.pixels)
        require(pixel.Red == 255 && pixel.Green == 0 && pixel.Blue == 0 && pixel.Alpha == 255, "PNG pixels changed");
    require(live_allocations == 0, "normal PNG retained codec allocations");

    const std::string oversized = read_file(argv[2]);
    largest_allocation = 0;
    require(!browser_decode_image(oversized, "image/png", image, error), "oversized PNG accepted");
    require(image.empty() && error == "解码后的图片超过限制", "oversized PNG error/state");
    require(largest_allocation < 1024 * 1024, "oversized PNG allocated pixels before checking dimensions");

    const std::string expansion = read_file(argv[3]);
    require(!browser_decode_image(expansion, "image/png", image, error), "PNG expansion accepted");
    require(error == "图片解码临时内存超过限制", "PNG expansion did not hit allocation budget");
    require(live_allocations == 0, "interrupted PNG expansion leaked codec allocations");

    for (const char *angle : {"0", "45", "-45", "1e20", "-1e20"})
    {
        require(browser_decode_image(svg(angle), "image/svg+xml", image, error), "finite-angle SVG failed");
        require(image.width == 12 && image.height == 12 && error.empty(), "SVG dimensions/error");
        if (std::strcmp(angle, "0") == 0)
        {
            const XCOLORA &center = image.pixels[5 * image.width + 5];
            require(center.Alpha != 0 && (center.Red != 0 || center.Blue != 0), "SVG gradient did not rasterize");
        }
        require(live_allocations == 0, "SVG retained codec allocations");
    }
    require(!browser_decode_image(svg("1e40"), "image/svg+xml", image, error), "infinite-angle SVG accepted");
    require(image.empty() && !error.empty() && live_allocations == 0, "infinite SVG state/cleanup");
    require(!browser_decode_image("<svg width='1e40' height='1'/>", "image/svg+xml", image, error),
            "infinite SVG dimensions accepted");

    // Fail each early parser/rasterizer allocation, including calls which the
    // vendored C-style implementation does not unwind itself.
    for (int failure = 0; failure < 40; ++failure)
    {
        fail_after = failure;
        const bool ok = browser_decode_image(svg("45"), "image/svg+xml", image, error);
        fail_after = -1;
        require(ok || (image.empty() && !error.empty()), "allocation failure exposed partial image");
        require(live_allocations == 0, "allocation failure leaked SVG storage");
        require(browser_decode_image(normal, "image/png", image, error), "failed decode poisoned next image");
        require(live_allocations == 0, "retry retained codec allocations");
    }
    std::puts("browser image safety checks passed");
}
