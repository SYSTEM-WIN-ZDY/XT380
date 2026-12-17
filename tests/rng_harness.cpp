// SPDX-License-Identifier: Apache-2.0
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

thread_local unsigned host_lock_depth;
static unsigned maximum_leaf;
static bool has_seed, has_rand, has_tsc, seed_succeeds, rand_succeeds;
static unsigned rand_failure_at;
static bool virtio_available;
static std::atomic<unsigned> virtio_calls;
static std::atomic<unsigned> seed_calls, rand_calls, tsc_calls, wall_calls;
static uint64_t wall_time, monotonic_time, tsc_time;

static bool host_rdseed(uint64_t *value)
{
    assert(maximum_leaf >= 7 && has_seed);
    unsigned call = ++seed_calls;
    *value = 0x1122334455667788ULL + call;
    return seed_succeeds;
}

static bool host_rdrand(uint64_t *value)
{
    assert(maximum_leaf >= 1 && has_rand);
    unsigned call = ++rand_calls;
    *value = 0x8877665544332211ULL + call;
    return rand_succeeds && (!rand_failure_at || call < rand_failure_at);
}

static uint64_t host_tsc()
{
    assert(maximum_leaf >= 1 && has_tsc && !host_lock_depth);
    ++tsc_calls;
    return tsc_time;
}

#include "rng_production.inc"

void virtio_rng_init() {}
void write_serial_fmt(const char *, ...) { assert(!host_lock_depth); }
bool virtio_rng_read(void *out, size_t bytes, bool)
{
    assert(!host_lock_depth);
    ++virtio_calls;
    memset(out, virtio_available ? 0x6c : 0, bytes);
    return virtio_available;
}

void asm_cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    assert(!subleaf && leaf <= maximum_leaf);
    *eax = *ebx = *ecx = *edx = 0;
    if (!leaf) *eax = maximum_leaf;
    if (leaf == 1)
    {
        if (has_rand) *ecx |= 1U << 30;
        if (has_tsc) *edx |= 1U << 4;
    }
    if (leaf == 7 && has_seed) *ebx |= 1U << 18;
}

uint64_t nanoTime() { return monotonic_time; }

uint64_t realtime_ns()
{
    assert(!host_lock_depth);
    ++wall_calls;
    return wall_time;
}

void *get_current_task() { return reinterpret_cast<void *>(0x12340000); }

static void reset_general_rng()
{
    memset(&secure_rng, 0, sizeof(secure_rng));
    memset(&ordinary_rng, 0, sizeof(ordinary_rng));
}

static void reset()
{
    reset_general_rng();
    identifier_sequence = 0;
    maximum_leaf = 7;
    has_seed = has_rand = has_tsc = false;
    seed_succeeds = rand_succeeds = true;
    rand_failure_at = 0;
    virtio_available = false;
    virtio_calls = 0;
    seed_calls = rand_calls = tsc_calls = wall_calls = 0;
    wall_time = 1794500000000000000ULL;
    monotonic_time = 123456789;
    tsc_time = 987654321;
}

static void hardware_cases()
{
    for (unsigned leaf : {0U, 1U, 6U, 7U})
    {
        for (unsigned flags = 0; flags < 4; ++flags)
        {
            reset();
            maximum_leaf = leaf;
            has_seed = flags & 1;
            has_rand = flags & 2;
            uint64_t output = 0;
            bool seed = leaf >= 7 && has_seed;
            bool random = leaf >= 1 && has_rand;
            assert(get_hardware_random_bytes(&output, sizeof(output)) == (seed || random));
            assert(seed_calls == unsigned(seed));
            assert(rand_calls == unsigned(!seed && random));
            if (!seed && !random) assert(!output);
        }
    }
    reset();
    has_seed = has_rand = true;
    seed_succeeds = false;
    uint64_t value = 0;
    assert(get_hardware_random_bytes(&value, sizeof(value)) && seed_calls == 10 && rand_calls == 1);
    reset();
    has_seed = has_rand = true;
    seed_succeeds = rand_succeeds = false;
    assert(!get_hardware_random_bytes(&value, sizeof(value)) && !value);
    assert(seed_calls == 10 && rand_calls == 10);

    reset();
    has_rand = true;
    rand_failure_at = 2;
    unsigned char partial[17];
    memset(partial, 0xcc, sizeof(partial));
    assert(!get_hardware_random_bytes(partial, sizeof(partial)));
    for (auto byte : partial) assert(!byte);
    assert(rand_calls == 11);
}

static void secure_cases()
{
    for (unsigned flags = 0; flags < 8; ++flags)
    {
        reset();
        has_seed = flags & 1;
        virtio_available = flags & 2;
        has_rand = flags & 4;
        unsigned char bytes[97];
        memset(bytes, 0xcc, sizeof(bytes));
        RandomSource source;
        assert(get_secure_random_bytes(bytes + 1, 95, &source) == bool(flags));
        assert(bytes[0] == 0xcc && bytes[96] == 0xcc);
        RandomSource expected = has_seed ? RandomSource::Rdseed : virtio_available ? RandomSource::Virtio :
                                has_rand ? RandomSource::Rdrand : RandomSource::Unavailable;
        assert(source == expected && rng_secure_source() == expected);
        assert(virtio_calls == unsigned(!has_seed));
        assert(!has_seed || !rand_calls);
        if (!flags) for (unsigned i = 1; i < 96; ++i) assert(bytes[i] == 0);
    }
    reset();
    has_seed = has_rand = true;
    seed_succeeds = false;
    virtio_available = true;
    uint8_t bytes[64], previous[64];
    RandomSource source;
    assert(get_secure_random_bytes(bytes, sizeof(bytes), &source) && source == RandomSource::Virtio);
    assert(seed_calls == 10 && !rand_calls && virtio_calls == 1);
    memcpy(previous, bytes, sizeof(bytes));
    // A source outage at a periodic reseed must retain secure state, never
    // downgrade it to the independent clock-seeded compatibility generator.
    virtio_available = false;
    rand_succeeds = false;
    secure_rng.bytes = kReseedBytes;
    assert(get_secure_random_bytes(bytes, sizeof(bytes), &source) && source == RandomSource::Virtio);
    assert(memcmp(bytes, previous, sizeof(bytes)));
    secure_rng.counter = __UINT32_MAX__;
    assert(get_secure_random_bytes(bytes, sizeof(bytes)) && secure_rng.counter == 2);

    reset();
    get_random_bytes(bytes, sizeof(bytes));
    assert(ordinary_rng.initialized && rng_secure_source() == RandomSource::Unavailable);
    memset(bytes, 0xcc, sizeof(bytes));
    assert(!get_secure_random_bytes(bytes, sizeof(bytes)));
    for (auto byte : bytes) assert(byte == 0);
    virtio_available = true;
    assert(get_secure_random_bytes(bytes, sizeof(bytes), &source) && source == RandomSource::Virtio);
    reset();
    virtio_available = true;
    std::vector<uint8_t> large(kReseedBytes + 64);
    assert(get_secure_random_bytes(large.data(), large.size()));
    assert(virtio_calls == 2 && secure_rng.bytes == 64);
    assert(get_secure_random_bytes(nullptr, 0));
    assert(!get_secure_random_bytes(nullptr, 1));
}

static void known_vector()
{
    uint32_t key[8] = {}, nonce[3] = {};
    uint8_t block[64];
    rng_chacha20_block(key, 0, nonce, block);
    const char *expected = "76b8e0ada0f13d90405d6ae55386bd28bdd219b8a08ded1aa836efcc8b770dc7"
                           "da41597c5157488d7724e03fb8d84a376a43b8f41518a11cc387b669b2ee6586";
    for (unsigned i = 0; i < 64; ++i)
    {
        unsigned byte;
        assert(sscanf(expected + 2 * i, "%2x", &byte) == 1 && block[i] == byte);
    }
}

static void identifier_cases()
{
    reset();
    has_seed = true;
    unsigned char buffer[131];
    bool hardware = false;
    assert(get_identifier_random_bytes(buffer, 64, &hardware) && hardware && !wall_calls);
    reset();
    for (size_t length : {size_t(1), size_t(17), size_t(64), size_t(65), size_t(129)})
    {
        memset(buffer, 0xcc, sizeof(buffer));
        hardware = true;
        assert(get_identifier_random_bytes(buffer + 1, length, &hardware) && !hardware);
        assert(buffer[0] == 0xcc && buffer[length + 1] == 0xcc);
        bool nonzero = false;
        for (size_t i = 1; i <= length; ++i) nonzero |= buffer[i] != 0;
        assert((length == 1 || nonzero) && !seed_calls && !rand_calls && !tsc_calls);
    }
    assert(wall_calls >= 5);
    assert(!get_identifier_random_bytes(nullptr, 64, &hardware) && !hardware);
    assert(!get_identifier_random_bytes(buffer, 0, &hardware));

    reset();
    has_seed = has_rand = has_tsc = true;
    seed_succeeds = rand_succeeds = false;
    assert(get_identifier_random_bytes(buffer, 64, &hardware) && !hardware && tsc_calls >= 1);
    assert(seed_calls >= 10 && rand_calls >= 10);

    // Frozen/missing clocks and a deliberately restarted general PRNG must
    // still get distinct per-request identifier nonces during one boot.
    reset();
    maximum_leaf = 0;
    wall_time = monotonic_time = tsc_time = 0;
    std::set<std::array<unsigned char, 64>> outputs;
    for (unsigned i = 0; i < 64; ++i)
    {
        reset_general_rng();
        std::array<unsigned char, 64> output;
        assert(get_identifier_random_bytes(output.data(), output.size()));
        assert(outputs.insert(output).second);
    }
    assert(!tsc_calls);

    // Cold-start state with changed wall time must not reproduce identifiers.
    outputs.clear();
    for (unsigned i = 0; i < 8; ++i)
    {
        reset();
        wall_time += uint64_t(i) * 1000000000ULL;
        std::array<unsigned char, 64> output;
        assert(get_identifier_random_bytes(output.data(), output.size()));
        assert(outputs.insert(output).second);
    }

    reset();
    identifier_sequence = __UINT64_MAX__;
    memset(buffer, 0xcc, sizeof(buffer));
    assert(!get_identifier_random_bytes(buffer, sizeof(buffer)));
    for (auto byte : buffer) assert(!byte);
    assert(identifier_sequence == __UINT64_MAX__);
}

static void concurrent_identifiers()
{
    reset();
    wall_time = monotonic_time = tsc_time = 0;
    std::mutex lock;
    std::set<std::array<unsigned char, 64>> outputs;
    std::vector<std::thread> workers;
    for (unsigned worker = 0; worker < 8; ++worker)
    {
        workers.emplace_back([&] {
            for (unsigned i = 0; i < 64; ++i)
            {
                std::array<unsigned char, 64> output;
                bool hardware = true;
                assert(get_identifier_random_bytes(output.data(), output.size(), &hardware) && !hardware);
                std::lock_guard<std::mutex> guard(lock);
                assert(outputs.insert(output).second);
            }
        });
    }
    for (auto &worker : workers) worker.join();
    assert(outputs.size() == 512 && identifier_sequence == 512);
}

int main()
{
    known_vector();
    hardware_cases();
    secure_cases();
    identifier_cases();
    concurrent_identifiers();
    std::puts("CPUID, source priority, secure readiness, reseed and identifier fallback passed");
}
