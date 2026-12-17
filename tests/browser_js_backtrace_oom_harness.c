/* Exercise the production error formatter with deterministic allocation faults.
 * Including the core keeps its private backtrace entry point private in builds.
 */
#ifndef XJ380_TEST_QUICKJS_SOURCE
#define XJ380_TEST_QUICKJS_SOURCE "../third_party/quickjs/quickjs.c"
#endif
#include XJ380_TEST_QUICKJS_SOURCE

/* The engine forbids direct libc allocation internally. The fault-injection
 * callbacks below implement the allocator boundary itself. */
#undef malloc
#undef realloc
#undef free

#include <assert.h>
#include <stddef.h>

typedef union FaultAllocation {
    max_align_t alignment;
    size_t size;
} FaultAllocation;

typedef struct FaultState {
    size_t calls, fail_at, failures, live_allocations;
    BOOL armed;
} FaultState;

static BOOL fault_requested(JSMallocState *state)
{
    FaultState *fault = state->opaque;
    return fault->armed && ++fault->calls == fault->fail_at && ++fault->failures;
}

static void *fault_allocate(JSMallocState *state, size_t size)
{
    FaultAllocation *allocation;
    FaultState *fault = state->opaque;
    if (fault_requested(state) || size > state->malloc_limit ||
        state->malloc_size > state->malloc_limit - size || size > SIZE_MAX - sizeof(*allocation))
        return NULL;
    allocation = malloc(sizeof(*allocation) + size);
    if (!allocation)
        return NULL;
    allocation->size = size;
    state->malloc_size += size;
    state->malloc_count++;
    fault->live_allocations++;
    return allocation + 1;
}

static void fault_release(JSMallocState *state, void *pointer)
{
    FaultAllocation *allocation;
    FaultState *fault = state->opaque;
    if (!pointer)
        return;
    allocation = (FaultAllocation *)pointer - 1;
    state->malloc_size -= allocation->size;
    state->malloc_count--;
    fault->live_allocations--;
    free(allocation);
}

static void *fault_resize(JSMallocState *state, void *pointer, size_t size)
{
    FaultAllocation *allocation;
    size_t previous;
    if (!pointer)
        return fault_allocate(state, size);
    if (!size) {
        fault_release(state, pointer);
        return NULL;
    }
    allocation = (FaultAllocation *)pointer - 1;
    previous = allocation->size;
    if (fault_requested(state) || size > state->malloc_limit ||
        state->malloc_size - previous > state->malloc_limit - size || size > SIZE_MAX - sizeof(*allocation))
        return NULL;
    allocation = realloc(allocation, sizeof(*allocation) + size);
    if (!allocation)
        return NULL;
    allocation->size = size;
    state->malloc_size = state->malloc_size - previous + size;
    return allocation + 1;
}

static size_t fault_size(const void *pointer)
{
    return pointer ? ((const FaultAllocation *)pointer - 1)->size : 0;
}

static size_t exercise_backtrace(size_t fail_at, BOOL filename)
{
    const JSMallocFunctions functions = {fault_allocate, fault_release, fault_resize, fault_size};
    FaultState fault = {0};
    JSRuntime *runtime = JS_NewRuntime2(&functions, &fault);
    JSContext *context;
    JSValue exception, stack;
    char long_filename[2048];
    assert(runtime);
    JS_SetMemoryLimit(runtime, 64 * 1024 * 1024);
    context = JS_NewContext(runtime);
    assert(context);
    memset(long_filename, 'x', sizeof(long_filename) - 1);
    long_filename[sizeof(long_filename) - 1] = '\0';
    exception = JS_NewError(context);
    assert(!JS_IsException(exception));
    JS_Throw(context, exception); /* current_exception is the only strong owner. */
    fault.armed = TRUE;
    fault.fail_at = fail_at;
    build_backtrace(context, runtime->current_exception, filename ? long_filename : NULL, 1, 2, 0);
    fault.armed = FALSE;
    assert(JS_HasException(context));
    exception = JS_GetException(context);
    if (JS_IsObject(exception)) {
        assert(JS_IsLiveObject(runtime, exception));
        stack = JS_GetPropertyStr(context, exception, "stack");
        assert(!JS_IsException(stack));
        if (!fail_at)
            assert(JS_IsString(stack));
        JS_FreeValue(context, stack);
    }
    JS_FreeValue(context, exception);
    JS_RunGC(runtime);
    JS_FreeContext(context);
    JS_FreeRuntime(runtime);
    assert(fault.live_allocations == 0);
    return fault.calls;
}

int main(int argc, char **argv)
{
    size_t cases = 0;
    int filename;
    if (argc == 3) {
        exercise_backtrace((size_t)strtoul(argv[1], NULL, 10), atoi(argv[2]) != 0);
        return 0;
    }
    for (filename = 0; filename <= 1; filename++) {
        const size_t allocation_sites = exercise_backtrace(0, filename);
        size_t fail_at;
        assert(allocation_sites > 0);
        for (fail_at = 1; fail_at <= allocation_sites; fail_at++) {
            exercise_backtrace(fail_at, filename);
            cases++;
        }
    }
    printf("production QuickJS backtrace allocation faults: PASS (%zu cases)\n", cases);
    return 0;
}
