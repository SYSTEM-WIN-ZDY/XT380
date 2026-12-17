// SPDX-License-Identifier: Apache-2.0

static void test_tick_cadence()
{
    registers_t frame;
    for (const uint64_t tick_ns : {1000000ULL, 4000000ULL})
    {
        for (bool sleeping : {false, true})
        {
            reset(2);
            const uint64_t start = clock_ns;
            if (sleeping) { tasks[1].status = WAIT; tasks[1].wakeup_time = start + 1000000; }
            unsigned ticks = 0;
            while (cpus[0].current_task == &tasks[0] && ticks < 5)
            {
                clock_ns += tick_ns;
                timer_handle(&frame);
                ++ticks;
            }
            assert(cpus[0].current_task == &tasks[1]);
            const auto elapsed = clock_ns - start;
            assert(elapsed == 4000000);
            printf("QUANTUM tick_ns=%llu sleeping=%u dispatch_ns=%llu\n",
                   (unsigned long long)tick_ns, unsigned(sleeping), (unsigned long long)elapsed);
        }
    }
    // A stable KVM clock uses 250 us ticks. The existing four-tick ceiling
    // bounds dispatch latency while runtime accounting still uses elapsed ns.
    reset(2);
    for (unsigned tick = 1; tick <= 4; ++tick)
    {
        clock_ns += 250000;
        timer_handle(&frame);
        assert(cpus[0].current_task == &tasks[tick == 4 ? 1 : 0]);
        assert(tasks[0].cpu_runtime_ns == tick * 250000ULL);
        assert(group.cpu_runtime_ns == tasks[0].cpu_runtime_ns);
    }

    // A task dispatched between periodic ticks gets the remainder of its
    // nanosecond slice, rather than four additional interrupt periods.
    reset(2);
    clock_ns += 1000000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[0]);
    clock_ns += 4000000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]);
    reset(2);
    tasks[0].eevdf_slice = 1000000;
    clock_ns += 1000000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]); // The existing short worker slice is honored.
    reset(2);
    clock_ns += 100000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[0]); // No premature preemption.
    cpus[0].scheduler_ticks = TIME_SLICE;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]); // Explicit yield remains immediate.
    for (bool backwards : {false, true})
    {
        reset(2);
        if (backwards) --clock_ns;
        for (unsigned i = 0; i < 4; ++i) timer_handle(&frame);
        assert(cpus[0].current_task == &tasks[1]); // Clock failure retains bounded tick fallback.
    }
    reset(2);
    tasks[0].status = WAIT;
    tasks[0].wakeup_time = clock_ns + 100000000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]); // A blocker does not consume the remaining slice.
    reset(2);
    cpus[0].scheduler_disable_depth = 1;
    clock_ns += 40000000;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[0]);
    cpus[0].scheduler_disable_depth = 0;
    timer_handle(&frame);
    assert(cpus[0].current_task == &tasks[1]);
}

static unsigned device_calls;

bool apic_handle_device_irq(uint64_t slot)
{
    ++device_calls;
    assert(slot < 2);
    return slot == 0;
}

static void test_scheduler_acknowledgements()
{
    enum class State { Switch, Alone, Booting, Disabled, NoCurrent, NoCpu };
    fpu_context_t fpu{};
    for (State state : {State::Switch, State::Alone, State::Booting, State::Disabled, State::NoCurrent, State::NoCpu})
    {
        for (unsigned vector : {unsigned(SCHEDULER_YIELD_VECTOR), 0U, unsigned(SCHEDULER_RESCHEDULE_VECTOR), 1U, 2U})
        {
            reset(state == State::Alone ? 1 : 2);
            scheduler_boot_ready = state != State::Booting;
            cpus[0].scheduler_disable_depth = state == State::Disabled ? 2 : 0;
            if (state == State::NoCurrent) cpus[0].current_task = nullptr;
            if (state == State::NoCpu) current_cpu = MAX_CPU_NUM;
            cpus[0].scheduler_ticks = TIME_SLICE;
            clock_ns += 100000;
            const bool software = vector == SCHEDULER_YIELD_VECTOR;
            // A software entry returns through a timer frame and vice versa.
            tasks[1].context0.vector = software ? 0 : SCHEDULER_YIELD_VECTOR;
            registers_t frame{vector};
            const tcb_t interrupted = cpus[0].current_task;
            eoi_count = device_calls = 0;
            assert(scheduler_irq_handle_fpu(&frame, &fpu) == &frame);
            assert(eoi_count == (software ? 0U : 1U));
            assert(device_calls == unsigned(vector == 1 || vector == 2));
            // Device slot 1 declined rescheduling in the mock IRQ handler.
            const bool switched = state == State::Switch && vector != 2;
            assert(cpus[0].current_task == (switched ? &tasks[1] : interrupted));
            assert(frame.vector == (switched ? tasks[1].context0.vector : vector));
            if (switched) assert(tasks[0].cpu_runtime_ns == 100000);
        }
    }

    reset(2);
    registers_t timer{};
    eoi_count = device_calls = 0;
    clock_ns += 100000;
    assert(scheduler_irq_handle_fpu(&timer, &fpu) == &timer);
    assert(cpus[0].current_task == &tasks[0] && cpus[0].scheduler_ticks == 1);
    assert(eoi_count == 1 && !device_calls);
}

int main()
{
    test_tick_cadence();
    test_scheduler_acknowledgements();
}
