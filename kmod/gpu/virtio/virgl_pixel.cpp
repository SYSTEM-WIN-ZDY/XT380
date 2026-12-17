#include "virgl_pixel.h"

extern "C" void *malloc(__SIZE_TYPE__);
extern "C" void  free(void *);
extern "C" void *memcpy(void *, const void *, __SIZE_TYPE__);

namespace gpu {
namespace {
// Original TGSI programs. The guest sends fixed shader text without linking a Mesa compiler.
constexpr char kVertex[] = R"tgsi(VERT
DCL SV[0], VERTEXID
DCL OUT[0], POSITION
DCL TEMP[0]
IMM[0] UINT32 {1, 2, 0, 0}
IMM[1] FLT32 {4.0, -1.0, 0.0, 1.0}
AND TEMP[0].x, SV[0].xxxx, IMM[0].xxxx
USHR TEMP[0].y, SV[0].xxxx, IMM[0].xxxx
U2F TEMP[0].xy, TEMP[0]
MAD OUT[0].xy, TEMP[0], IMM[1].xxxx, IMM[1].yyyy
MOV OUT[0].zw, IMM[1].zzzw
END
)tgsi";

constexpr char kFragment[] = R"tgsi(FRAG
PROPERTY FS_COORD_ORIGIN UPPER_LEFT
PROPERTY FS_COORD_PIXEL_CENTER HALF_INTEGER
DCL IN[0], POSITION, LINEAR
DCL OUT[0], COLOR
DCL SAMP[0]
DCL SAMP[1]
DCL SVIEW[0], 2D, FLOAT
DCL SVIEW[1], 2D, FLOAT
DCL CONST[0..2]
DCL TEMP[0..9]
IMM[0] FLT32 {255.0, 0.5, 0.003921568627450980392, 0.0}
IMM[1] UINT32 {0, 1, 2, 3}
IMM[2] UINT32 {255, 127, 8, 1}
IMM[3] UINT32 {4, 5, 128, 254}
F2U TEMP[4], CONST[2]
ADD TEMP[3].xy, IN[0].xyxy, CONST[0].xyxy
MUL TEMP[3].xy, TEMP[3].xyxy, CONST[0].zwzw
USEQ TEMP[5].x, TEMP[4].xxxx, IMM[1].yyyy
UIF TEMP[5].xxxx
  MOV TEMP[3].xy, CONST[0].xyxy
ENDIF
TEX TEMP[0], TEMP[3], SAMP[0], 2D
ADD TEMP[3].xy, IN[0].xyxy, CONST[1].xyxy
MUL TEMP[3].xy, TEMP[3].xyxy, CONST[1].zwzw
TEX TEMP[1], TEMP[3], SAMP[1], 2D
MUL TEMP[0], TEMP[0], IMM[0].xxxx
ADD TEMP[0], TEMP[0], IMM[0].yyyy
F2U TEMP[0], TEMP[0]
MUL TEMP[1], TEMP[1], IMM[0].xxxx
ADD TEMP[1], TEMP[1], IMM[0].yyyy
F2U TEMP[1], TEMP[1]
MOV TEMP[2], TEMP[0]
USEQ TEMP[5].x, TEMP[4].xxxx, IMM[1].zzzz
USEQ TEMP[5].y, TEMP[4].xxxx, IMM[1].yyyy
OR TEMP[5].x, TEMP[5].xxxx, TEMP[5].yyyy
UIF TEMP[5].xxxx
  USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].yyyy
  UIF TEMP[5].xxxx
    USGE TEMP[5].x, TEMP[4].zzzz, TEMP[0].wwww
    UCMP TEMP[2], TEMP[5].xxxx, TEMP[1], TEMP[0]
  ENDIF
  USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].zzzz
  UIF TEMP[5].xxxx
    MOV TEMP[2].w, IMM[1].xxxx
  ENDIF
  USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].wwww
  UIF TEMP[5].xxxx
    MOV TEMP[2].w, IMM[2].xxxx
  ENDIF
ELSE
  USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].yyyy
  USGE TEMP[5].y, TEMP[4].yyyy, IMM[1].wwww
  OR TEMP[5].x, TEMP[5].xxxx, TEMP[5].yyyy
  UIF TEMP[5].xxxx
    INEG TEMP[6].y, TEMP[0].wwww
    UADD TEMP[6].y, TEMP[6].yyyy, IMM[2].xxxx
    UMUL TEMP[7].xyz, TEMP[0], TEMP[0].wwww
    UMUL TEMP[8].xyz, TEMP[1], TEMP[6].yyyy
    UADD TEMP[2].xyz, TEMP[7], TEMP[8]
    USHR TEMP[2].xyz, TEMP[2], IMM[2].zzzz
    MOV TEMP[2].w, TEMP[1].wwww
    USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].yyyy
    USEQ TEMP[5].y, TEMP[4].yyyy, IMM[3].xxxx
    OR TEMP[5].x, TEMP[5].xxxx, TEMP[5].yyyy
    UIF TEMP[5].xxxx
      UIF TEMP[5].yyyy
        USGE TEMP[5].z, TEMP[1].wwww, IMM[3].zzzz
        UCMP TEMP[2].w, TEMP[5].zzzz, IMM[3].wwww, IMM[1].yyyy
      ENDIF
      USEQ TEMP[5].x, TEMP[0].wwww, IMM[1].xxxx
      UCMP TEMP[2], TEMP[5].xxxx, TEMP[1], TEMP[2]
      USEQ TEMP[5].x, TEMP[0].wwww, IMM[2].xxxx
      UCMP TEMP[2], TEMP[5].xxxx, TEMP[0], TEMP[2]
    ENDIF
    USEQ TEMP[5].x, TEMP[4].yyyy, IMM[3].yyyy
    UIF TEMP[5].xxxx
      USEQ TEMP[5].y, TEMP[1].wwww, IMM[1].yyyy
      USEQ TEMP[5].z, TEMP[1].wwww, IMM[3].wwww
      OR TEMP[5].y, TEMP[5].yyyy, TEMP[5].zzzz
      XOR TEMP[2].w, TEMP[1].wwww, IMM[1].yyyy
      UCMP TEMP[2], TEMP[5].yyyy, TEMP[2], TEMP[1]
    ENDIF
  ELSE
    MOV TEMP[6].x, TEMP[0].wwww
    USEQ TEMP[5].x, TEMP[4].yyyy, IMM[1].zzzz
    UIF TEMP[5].xxxx
      UMUL TEMP[6].x, TEMP[6].xxxx, TEMP[6].xxxx
      UADD TEMP[6].x, TEMP[6].xxxx, IMM[2].yyyy
      UDIV TEMP[6].x, TEMP[6].xxxx, IMM[2].xxxx
    ENDIF
    INEG TEMP[6].y, TEMP[6].xxxx
    UADD TEMP[6].y, TEMP[6].yyyy, IMM[2].xxxx
    UMUL TEMP[6].z, TEMP[1].wwww, TEMP[6].yyyy
    UADD TEMP[6].z, TEMP[6].zzzz, IMM[2].yyyy
    UDIV TEMP[6].z, TEMP[6].zzzz, IMM[2].xxxx
    UADD TEMP[6].z, TEMP[6].zzzz, TEMP[6].xxxx
    USHR TEMP[6].w, TEMP[6].zzzz, IMM[1].yyyy
    UMUL TEMP[7].xyz, TEMP[1], TEMP[1].wwww
    UMUL TEMP[7].xyz, TEMP[7], TEMP[6].yyyy
    UDIV TEMP[7].xyz, TEMP[7], IMM[2].xxxx
    UMUL TEMP[8].xyz, TEMP[0], TEMP[6].xxxx
    UADD TEMP[7].xyz, TEMP[7], TEMP[8]
    UADD TEMP[7].xyz, TEMP[7], TEMP[6].wwww
    UMAX TEMP[8].w, TEMP[6].zzzz, IMM[1].yyyy
    UDIV TEMP[2].xyz, TEMP[7], TEMP[8].wwww
    MOV TEMP[2].w, TEMP[6].zzzz
    USEQ TEMP[5].x, TEMP[6].xxxx, IMM[1].xxxx
    UCMP TEMP[2], TEMP[5].xxxx, TEMP[1], TEMP[2]
    USEQ TEMP[5].x, TEMP[6].xxxx, IMM[2].xxxx
    UCMP TEMP[2], TEMP[5].xxxx, TEMP[0], TEMP[2]
  ENDIF
ENDIF
AND TEMP[2], TEMP[2], IMM[2].xxxx
UIF TEMP[4].wwww
  MOV TEMP[2].w, IMM[2].xxxx
ENDIF
U2F TEMP[2], TEMP[2]
MUL OUT[0], TEMP[2], IMM[0].zzzz
END
)tgsi";

uint32_t bits(float value)
{
    uint32_t result;
    memcpy(&result, &value, 4);
    return result;
}

constexpr uint32_t kInitDwords = 8192;
// Numeric instruction labels expand the fixed text; also reserve room for both shader
// headers and state objects. Keep initialization storage bounded when editing the programs.
static_assert(4ULL * (sizeof(kVertex) + sizeof(kFragment)) + 1024 <= kInitDwords * 4ULL,
              "pixel pipeline initialization storage is too small");

void packet(uint32_t *&out, uint32_t command, uint32_t object, const uint32_t *payload, uint32_t count)
{
    *out++ = command | (object << 8) | (count << 16);
    for (uint32_t i = 0; i < count; ++i)
        *out++ = payload[i];
}

void shader(uint32_t *&out, uint32_t handle, uint32_t stage, const char *text, uint32_t bytes)
{
    uint32_t *header      = out;
    auto     *destination = reinterpret_cast<uint8_t *>(out + 6);
    uint32_t  used = 0, instruction = 0, line = 0;
    for (uint32_t start = 0; start + 1 < bytes; ++line)
    {
        uint32_t end = start;
        while (end + 1 < bytes && text[end] != '\n')
            ++end;
        uint32_t first = start;
        while (first < end && text[first] == ' ')
            ++first;
        bool declaration = line == 0 || (end - first >= 4 && text[first] == 'D' && text[first + 1] == 'C') ||
                           (end - first >= 4 && text[first] == 'I' && text[first + 1] == 'M') ||
                           (end - first >= 8 && text[first] == 'P' && text[first + 1] == 'R');
        // Wire TGSI text requires numeric labels before every instruction.
        if (!declaration && first < end)
        {
            char     digits[10];
            uint32_t count = 0, value = instruction++;
            do
            {
                digits[count++]  = char('0' + value % 10);
                value           /= 10;
            } while (value);
            while (count)
                destination[used++] = uint8_t(digits[--count]);
            destination[used++] = ':';
            destination[used++] = ' ';
        }
        for (uint32_t i = first; i < end; ++i)
            destination[used++] = uint8_t(text[i]);
        destination[used++] = '\n';
        start               = end + 1;
    }
    destination[used++] = 0;
    uint32_t words      = (used + 3) / 4;
    for (uint32_t i = used; i < words * 4; ++i)
        destination[i] = 0;
    header[0] = 1 | (4 << 8) | ((5 + words) << 16);
    header[1] = handle;
    header[2] = stage;
    header[3] = used;
    header[4] = 4096; // Bound the host's TGSI token allocation.
    header[5] = 0;
    out       = header + 6 + words;
}
} // namespace

G2DStatus VirglPixelPipeline::initialize(VirtioGpu &device)
{
    if (ready_) return G2D_OK;
    if (!device.current_context() || device.current_context() > 2) return G2D_UNSUPPORTED;
    context_index_ = device.current_context() - 1;
    uint32_t level = 0;
    // Capset 1: four 512-bit format masks, a 32-bit boolean set, then the GLSL level.
    if (device.capset_bytes() < 268) return G2D_UNSUPPORTED;
    memcpy(&level, device.capset() + 264, 4);
    if (level < 130) return G2D_UNSUPPORTED;
    auto *storage = static_cast<uint32_t *>(malloc(kInitDwords * 4));
    if (!storage) return G2D_NO_MEMORY;
    uint32_t      *out        = storage;
    const uint32_t blend[]    = {1, 0, 0, 0x78000000, 0, 0, 0, 0, 0, 0, 0};
    const uint32_t depth[]    = {2, 0, 0, 0, 0};
    const uint32_t raster[]   = {3, (1U << 1) | (1U << 14) | (1U << 29), bits(1), 0, 0, bits(1), 0, 0, 0};
    const uint32_t sampler[]  = {6, 2 | (2 << 3) | (2 << 6) | (2 << 11), 0, 0, 0, 0, 0, 0, 0};
    const uint32_t elements[] = {7};
    packet(out, 1, 1, blend, sizeof(blend) / 4);
    packet(out, 1, 3, depth, sizeof(depth) / 4);
    packet(out, 1, 2, raster, sizeof(raster) / 4);
    packet(out, 1, 7, sampler, sizeof(sampler) / 4);
    packet(out, 1, 5, elements, 1);
    shader(out, 4, 0, kVertex, sizeof(kVertex));
    shader(out, 5, 1, kFragment, sizeof(kFragment));
    G2DStatus status = device.execute_3d(storage, uint32_t(out - storage));
    free(storage);
    ready_ = status == G2D_OK;
    return status;
}

G2DStatus VirglPixelPipeline::create_views(VirtioGpu &device, VirtioResource &resource)
{
    if (!ready_) return G2D_UNSUPPORTED;
    if (device.current_context() != context_index_ + 1) return G2D_INVALID;
    G2DStatus attached = device.attach_context(&resource);
    if (attached != G2D_OK) return attached;
    if (resource.render_view[context_index_] && resource.sampler_view[context_index_]) return G2D_OK;
    if (next_object_ > 0xfffffffdU) return G2D_DEVICE_LOST;
    uint32_t       surface = next_object_++, sampler = next_object_++;
    uint32_t       wire_format       = resource.desc.format == G2D_BGRA8888 ? 1 : 67;
    const uint32_t surface_payload[] = {surface, resource.id, wire_format, 0, 0};
    const uint32_t view_payload[]    = {sampler, resource.id, wire_format | (2U << 24),
                                        0,       0,           0 | (1 << 3) | (2 << 6) | (3 << 9)};
    uint32_t       storage[13], *out = storage;
    packet(out, 1, 8, surface_payload, 5);
    packet(out, 1, 6, view_payload, 6);
    G2DStatus status = device.execute_3d(storage, uint32_t(out - storage));
    if (status == G2D_OK)
    {
        resource.render_view[context_index_]  = surface;
        resource.sampler_view[context_index_] = sampler;
    }
    return status;
}

uint32_t *VirglPixelPipeline::draw(uint32_t *words, const G2DDriverOperation &op, VirtioResource &dst,
                                   VirtioResource &src, VirtioResource &background, uint32_t sx, uint32_t sy,
                                   uint32_t dx, uint32_t dy, uint32_t width, uint32_t height, bool opaque_output) const
{
    const uint32_t blend[] = {1}, raster[] = {3}, depth[] = {2}, elements[] = {7};
    packet(words, 2, 1, blend, 1);
    packet(words, 2, 2, raster, 1);
    packet(words, 2, 3, depth, 1);
    packet(words, 2, 5, elements, 1);
    const uint32_t vertex[] = {4, 0}, fragment[] = {5, 1};
    packet(words, 31, 0, vertex, 2);
    packet(words, 31, 0, fragment, 2);
    const uint32_t framebuffer[] = {1, 0, dst.render_view[context_index_]};
    packet(words, 5, 0, framebuffer, 3);
    const uint32_t viewport[] = {0,          bits(dst.desc.width * 0.5f), bits(dst.desc.height * 0.5f),
                                 bits(0.5f), bits(dst.desc.width * 0.5f), bits(dst.desc.height * 0.5f),
                                 bits(0.5f)};
    packet(words, 4, 0, viewport, 7);
    uint32_t       minimum_y = dst.top_origin ? dst.desc.height - dy - height : dy;
    uint32_t       maximum_y = minimum_y + height;
    const uint32_t scissor[] = {0, dx | (minimum_y << 16), (dx + width) | (maximum_y << 16)};
    packet(words, 15, 0, scissor, 3);
    const uint32_t sample_mask[] = {0xffffffffU};
    packet(words, 24, 0, sample_mask, 1);
    const uint32_t views[]    = {1, 0, src.sampler_view[context_index_], background.sampler_view[context_index_]};
    const uint32_t samplers[] = {1, 0, 6, 6};
    packet(words, 10, 0, views, 4);
    packet(words, 18, 0, samplers, 4);
    // TGSI UPPER_LEFT follows the logical framebuffer origin. Render resources keep CPU,
    // transfer and texture row zero identical; only display storage uses Y_0_TOP. Sampling
    // and raster scissors explicitly account for that independently owned display layout.
    const uint32_t constants[] = {
        1,
        0,
        bits(op.type == G2D_OP_FILL ? (float(sx) + 0.5f) / src.desc.width : float(int32_t(sx) - int32_t(dx))),
        bits(op.type == G2D_OP_FILL
                 ? (float(sy) + 0.5f) / src.desc.height
                 : float(int32_t(sy) - int32_t(dy) - (src.top_origin ? int32_t(src.desc.height) : 0))),
        bits(1.0f / src.desc.width),
        bits((src.top_origin ? -1.0f : 1.0f) / src.desc.height),
        bits(-float(dx)),
        bits(-float(dy) - (background.top_origin ? float(background.desc.height) : 0.0f)),
        bits(1.0f / background.desc.width),
        bits((background.top_origin ? -1.0f : 1.0f) / background.desc.height),
        bits(float(op.type)),
        bits(float(op.type == G2D_OP_FILL ? 0 : op.mode)),
        bits(float(op.alpha_threshold)),
        bits(opaque_output ? 1.0f : 0.0f)};
    packet(words, 12, 0, constants, sizeof(constants) / 4);
    const uint32_t draw[] = {0, 3, 4, 0, 1, 0, 0, 0, 0, 0, 2, 0};
    packet(words, 8, 0, draw, sizeof(draw) / 4);
    return words;
}
} // namespace gpu
