// SPDX-License-Identifier: Apache-2.0
#include <cassert>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

struct Process { void *pagedir = nullptr; } process;
struct Task { Process *parent_group = &process; } task;
using tcb_t = Task *;
unsigned char memory[32768];
bool fail_copy = false;
bool copy_to_user_pagedir(void *, void *out, const void *in, size_t length)
{
    auto *p = static_cast<unsigned char *>(out);
    if (fail_copy || p < memory || p > memory + sizeof(memory) || length > size_t(memory + sizeof(memory) - p))
        return false;
    memcpy(out, in, length); return true;
}
#include "stack_strings.inc"

int main()
{
    memset(memory, 0xa5, sizeof(memory));
    uint64_t stack = uintptr_t(memory + sizeof(memory) - 64);
    char *env[] = {const_cast<char *>("XJ380_EXPRESS_TOKEN=fresh-runtime-token"),
                   const_cast<char *>("XJ380_EXPRESS_OUTPUT=/users/runtimeprobe"),
                   const_cast<char *>("PORT=18080")};
    char *argv[] = {const_cast<char *>("/usr/bin/node"), const_cast<char *>("/usr/bin/npm"),
                   const_cast<char *>("--update-notifier=false"), const_cast<char *>("run"),
                   const_cast<char *>("start")};
    uint64_t envp[3]{}, args[5]{};
    assert(push_user_strings(&task, stack, env, 3, envp));
    assert(push_user_strings(&task, stack, argv, 5, args));
    for (unsigned i = 0; i < 3; ++i)
    {
        assert(!strcmp(reinterpret_cast<char *>(envp[i]), env[i]));
        if (i) assert(envp[i] == envp[i - 1] + strlen(env[i - 1]) + 1);
    }
    for (unsigned i = 0; i < 5; ++i)
    {
        assert(!strcmp(reinterpret_cast<char *>(args[i]), argv[i]));
        if (i) assert(args[i] == args[i - 1] + strlen(argv[i - 1]) + 1);
    }
    // libuv bounds process-title writes using the first and last argv strings.
    size_t capacity = args[4] + strlen(argv[4]) + 1 - args[0];
    assert(capacity < 1024 && args[0] + capacity == envp[0]);
    memset(reinterpret_cast<void *>(args[0]), 0, capacity);
    memcpy(reinterpret_cast<void *>(args[0]), "npm run start", 13);
    for (unsigned i = 0; i < 3; ++i) assert(!strcmp(reinterpret_cast<char *>(envp[i]), env[i]));
    assert(memory[0] == 0xa5 && memory[sizeof(memory) - 1] == 0xa5);

    uint64_t empty = stack;
    assert(push_user_strings(&task, stack, nullptr, 0, nullptr) && stack == empty);
    fail_copy = true;
    assert(!push_user_strings(&task, stack, argv, 5, args));
    fail_copy = false;
    stack = 1;
    assert(!push_user_strings(&task, stack, argv, 5, args));
    char *invalid[] = {nullptr};
    assert(!push_user_strings(&task, stack, invalid, 1, args));

    std::vector<std::string> values;
    for (unsigned i = 0; i < 256; ++i) values.push_back("KEY_" + std::to_string(i) + "=UTF-8 中文");
    std::vector<char *> strings;
    for (auto &value : values) strings.push_back(value.data());
    std::vector<uint64_t> addresses(256);
    stack = uintptr_t(memory + sizeof(memory));
    assert(push_user_strings(&task, stack, strings.data(), strings.size(), addresses.data()));
    for (unsigned i = 0; i < 256; ++i)
        assert(!strcmp(reinterpret_cast<char *>(addresses[i]), strings[i]));
}
