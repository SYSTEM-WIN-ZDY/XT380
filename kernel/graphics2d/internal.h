#pragma once

#include <graphics/accel2d_damage.h>

static constexpr uint32_t kG2DSurfaceDamageHistory = 16;

struct G2DSurfaceDamageRecord
{
    uint64_t version;
    G2DDamage damage;
};

// Keep the CPU implementation independent of scheduler/VFS/GUI headers for host differential tests.
extern "C" void *malloc(__SIZE_TYPE__ bytes);
extern "C" void  free(void *pointer);
extern "C" void *memcpy(void *destination, const void *source, __SIZE_TYPE__ bytes);
extern "C" void *memset(void *destination, int value, __SIZE_TYPE__ bytes);

G2DStatus g2d_check_layout(const G2DSurfaceDesc *desc, uint64_t *span, uint64_t *allocation);
G2DStatus g2d_check_view(const G2DSurfaceView *view, uint32_t access, bool require_pixels = true);
G2DStatus g2d_query_operation(const G2DOperation *operation, bool managed);
G2DStatus g2d_surface_create_capture(const G2DSurfaceDesc *desc, G2DSurface **surface);

struct G2DSurface
{
    G2DSurfaceView view;
    uint32_t       references;
    uint32_t       access_state; // Bit 31: CPU writer; bit 30: queued ownership; low 30 bits: CPU readers.
    uint32_t       pending_jobs; // Execution metadata lock only. Queue reservations exclude all CPU leases.
    uint64_t       content_version;
    uint64_t       resident_generation; // Execution metadata lock only; zero means no cache reference.
    // Captures and explicit device targets allocate their CPU pixels on readback.
    // Device-authoritative writes can leave existing CPU storage stale.
    uint32_t       image_capture, cpu_valid;
    G2DSurfaceDamageRecord damage_history[kG2DSurfaceDamageHistory];
};

static constexpr uint32_t kG2DWriteLease = 0x80000000U;
static constexpr uint32_t kG2DQueueLease = 0x40000000U;

struct G2DRegion
{
    int64_t sx, sy, dx, dy, width, height;
};

G2DRegion g2d_clip_region(const G2DOperation &operation);
// Both are bounded metadata-only functions, called with the execution state lock held.
bool      g2d_surface_reserve(G2DSurface *surface);
void      g2d_surface_unreserve(G2DSurface *surface);
void      g2d_surface_publish_damage(G2DSurface *surface, const G2DRect *rect);
void      g2d_surface_publish_damage(G2DSurface *surface, const G2DDamage &damage);
bool      g2d_surface_damage_since(const G2DSurface *surface, uint64_t since_version, uint64_t through_version,
                                   G2DRect *damage);
bool      g2d_surface_damage_since(const G2DSurface *surface, uint64_t since_version, uint64_t through_version,
                                   G2DDamage &damage);
// Call with a retired surface that cannot acquire new readers through publication.
bool      g2d_surface_can_recycle(const G2DSurface *surface);

// Platform boundary: host tests supply deterministic time and mutexes; production uses IRQ-saving spin locks.
bool      g2d_platform_can_run();
bool      g2d_platform_is_worker();
void      g2d_state_lock();
void      g2d_state_unlock();
uint64_t  g2d_platform_now();
void      g2d_platform_sleep(uint64_t duration_ns);
bool      g2d_platform_wait_completion(uint32_t *event, uint32_t expected, uint64_t duration_ns);
void      g2d_platform_notify_completion(uint32_t *event);
G2DStatus g2d_platform_start_worker();
void      g2d_platform_notify_worker();
// Drain productive transitions without a timer sleep between queue steps.
G2DStatus g2d_service_step(bool *progress);
