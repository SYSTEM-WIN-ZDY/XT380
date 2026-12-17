"""Run the actual XAPI launch entry points against a host process-table mock."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]

HARNESS = r"""
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <thread>

struct page_directory_t {};
enum { RUNNING, DEATH, OUT, ZOMBIE };
enum ProcessCredentialSource { XPCS_SESSION, XPCS_VISITOR, XPCS_INHERIT };
struct ProcessLaunchOptions { ProcessCredentialSource credentials = XPCS_SESSION; char *const *envp = nullptr; };
struct Process
{
    const char *exe_path;
    int status;
    int pid;
    page_directory_t *pagedir;
    int identity = 124;
};
using pcb_t = Process *;
struct Node { void *data; };
struct ProcessQueue
{
    std::mutex lock;
    std::list<Node> nodes;
};
static ProcessQueue queue;
static ProcessQueue *pcb_group_queue = &queue;
static std::list<Process> processes;
static page_directory_t directory;
static Process parent = {"/apps/system/dock/dock.elf", RUNNING, 1, &directory};
using tcb_t = struct Task *;
struct Task { pcb_t parent_group; int ime_launch_role = 0; };
static Task task = {&parent};
static Task *get_current_task() { return &task; }
static void spin_lock(std::mutex *lock) { lock->lock(); }
static void spin_unlock(std::mutex *lock) { lock->unlock(); }
#define queue_foreach(q, node) \
    for (Node &entry : (q)->nodes) for (Node *node = &entry; node != nullptr; node = nullptr)

static constexpr const char *XJ380_CTRLMENU_PATH = "/apps/system/ctrlmenu/ctrlmenu.elf";
static constexpr size_t XAPI_USER_PATH_MAX = 4096;
static std::atomic<int> created{0};
static bool fail_first = false;
static bool block_first = false;
static bool loader_started = false;
static bool loader_released = false;
static std::mutex loader_mutex;
static std::condition_variable loader_condition;
static std::string last_argument;
static ProcessCredentialSource last_source;
static std::string last_environment;
int xj380_launch_control_center_with_credentials(pcb_t, char **, ProcessCredentialSource);
static bool permissions_launch_matches(pcb_t process, pcb_t caller, ProcessCredentialSource source)
{ return process->identity == (source == XPCS_VISITOR ? 96 : source == XPCS_INHERIT ? caller->identity : 124); }

static int create_user_process_with_options(char *path, pcb_t caller, char **argv, const ProcessLaunchOptions &options)
{
    assert(caller == &parent);
    int call = ++created;
    // Pause before publishing the process, as can happen during ELF setup.
    if (call == 1 && block_first)
    {
        std::unique_lock<std::mutex> guard(loader_mutex);
        loader_started = true;
        loader_condition.notify_all();
        loader_condition.wait(guard, [] { return loader_released; });
    }
    if (call == 1 && fail_first) return -ENOENT;
    std::lock_guard<std::mutex> guard(queue.lock);
    last_argument = argv != nullptr && argv[0] != nullptr ? argv[0] : "";
    last_source = options.credentials;
    last_environment = options.envp && options.envp[0] ? options.envp[0] : "";
    int identity = options.credentials == XPCS_VISITOR ? 96 :
                   options.credentials == XPCS_INHERIT ? caller->identity : 124;
    processes.push_back({strdup(path), RUNNING, 100 + call, &directory, identity});
    queue.nodes.push_back({&processes.back()});
    return processes.back().pid;
}

static int ime_launch_manager(pcb_t parent, char **argv, ProcessCredentialSource source)
{
    ProcessLaunchOptions options;
    options.credentials = source;
    return create_user_process_with_options((char *)XJ380_CTRLMENU_PATH, parent, argv, options);
}

static void runfile(char *path, ProcessCredentialSource source)
{
    ProcessLaunchOptions options;
    options.credentials = source;
    create_user_process_with_options(path, &parent, nullptr, options);
}
static void switch_page_directory(page_directory_t *) {}
static void write_serial_fmt(const char *, ...) {}
static int xapi_copy_string_from_user(char **out, const char *source, size_t)
{
    *out = strdup(source);
    return 0;
}
static char *vfs_cwd_path_build(const char *path) { return strdup(path); }
static int p_xapi_copy_argv_from_user(char **argv, char ***out, size_t = 128, size_t = 0)
{
    *out = nullptr;
    if (argv == nullptr) return 0;
    size_t count = 0;
    while (argv[count] != nullptr) ++count;
    *out = static_cast<char **>(calloc(count + 1, sizeof(char *)));
    for (size_t i = 0; i < count; ++i) (*out)[i] = strdup(argv[i]);
    return 0;
}
static void p_xapi_free_argv(char **argv)
{
    if (argv == nullptr) return;
    for (size_t i = 0; argv[i] != nullptr; ++i) free(argv[i]);
    free(argv);
}
static constexpr size_t ENVIRONMENT_COUNT_MAX = 256;
static constexpr size_t ENVIRONMENT_FILE_MAX = 65536;
struct EnvironmentTable { char **values = nullptr; };
static int environment_set(EnvironmentTable *, const char *) { return 0; }
static void environment_free(char **values) { p_xapi_free_argv(values); }

"""

SCENARIOS = r"""
int main(int argc, char **argv)
{
    assert(argc == 2);
    char *path = const_cast<char *>(XJ380_CTRLMENU_PATH);
    char *settings_argv[] = {const_cast<char *>("shortdock-open-settings"), nullptr};
    std::string scenario = argv[1];
    if (scenario == "repeated_click")
    {
        do_xapi_Run(path);
        for (int i = 0; i < 20; ++i) do_xapi_Run(path);
        assert(created == 1);
    }
    else if (scenario == "mixed_entry_points")
    {
        uint64_t pid = do_xapi_RunArgs(path, settings_argv);
        assert(last_argument == "shortdock-open-settings");
        do_xapi_Run(path);
        assert(do_xapi_RunArgs(path, settings_argv) == pid);
        assert(created == 1);
    }
    else if (scenario == "during_loading")
    {
        block_first = true;
        std::thread first([&] { do_xapi_Run(path); });
        {
            std::unique_lock<std::mutex> guard(loader_mutex);
            assert(loader_condition.wait_for(guard, std::chrono::seconds(2), [] { return loader_started; }));
        }
        int64_t result = static_cast<int64_t>(do_xapi_RunArgs(path, settings_argv));
        {
            std::lock_guard<std::mutex> guard(loader_mutex);
            loader_released = true;
        }
        loader_condition.notify_all();
        first.join();
        assert(result == -EAGAIN);
        assert(created == 1);
        do_xapi_Run(path);
        assert(created == 1);
    }
    else if (scenario == "failed_launch")
    {
        fail_first = true;
        assert(static_cast<int64_t>(do_xapi_RunArgs(path, nullptr)) == -ENOENT);
        assert(static_cast<int64_t>(do_xapi_RunArgs(path, settings_argv)) > 0);
        do_xapi_Run(path);
        assert(created == 2);
    }
    else if (scenario == "closed" || scenario == "killed" || scenario == "reaped")
    {
        do_xapi_Run(path);
        processes.back().status = scenario == "closed" ? ZOMBIE : scenario == "killed" ? DEATH : OUT;
        do_xapi_Run(path);
        assert(created == 2);
        do_xapi_Run(path);
        assert(created == 2);
    }
    else if (scenario == "other_apps")
    {
        char *other = const_cast<char *>("/apps/system/fmanager/fmanager.elf");
        do_xapi_Run(other);
        do_xapi_RunArgs(other, nullptr);
        assert(created == 2);
        assert(last_source == XPCS_VISITOR);
        do_xapi_SpawnInherited(other, nullptr);
        assert(created == 3 && last_source == XPCS_INHERIT);
    }
    else if (scenario == "explicit_environment")
    {
        char entry[] = "TOKEN=from-shell";
        char *environment[] = {entry, nullptr};
        int pid = (int)do_xapi_RunEnv(path, nullptr, environment);
        assert(pid > 0 && last_environment == entry && last_source == XPCS_VISITOR);
        assert(do_xapi_RunArgs(path, nullptr) == (uint64_t)pid);
        assert(do_xapi_RunEnv(path, nullptr, environment) == (uint64_t)pid && created == 1);
        assert(task.ime_launch_role == 0);
        char other[] = "/apps/ordinary/demo.elf";
        assert((int)do_xapi_RunEnv(other, nullptr, environment) > 0);
        assert(last_environment == entry && last_source == XPCS_VISITOR && created == 2);
    }
    else if (scenario == "identity_separation")
    {
        int kernel_pid = xj380_launch_control_center(&parent, nullptr);
        assert(last_source == XPCS_SESSION && processes.back().identity == 124);
        int visitor_pid = static_cast<int>(do_xapi_RunArgs(path, nullptr));
        assert(visitor_pid != kernel_pid && created == 2);
        assert(last_source == XPCS_VISITOR && processes.back().identity == 96);
        assert(do_xapi_RunArgs(path, nullptr) == static_cast<uint64_t>(visitor_pid));
        assert(do_xapi_SpawnInherited(path, nullptr) == static_cast<uint64_t>(kernel_pid));
        parent.identity = 65; // A Custom parent also keeps its exact set.
        assert(do_xapi_SpawnInherited(path, nullptr) > 0);
        assert(created == 3 && last_source == XPCS_INHERIT && processes.back().identity == 65);
    }
    else
    {
        assert(false);
    }
    for (const Process &process : processes) free(const_cast<char *>(process.exe_path));
}
"""


class ControlCenterSingletonTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("c++")
        if compiler is None:
            raise unittest.SkipTest("A host C++ compiler is required")
        temporary = tempfile.TemporaryDirectory(prefix="xj380-control-center-")
        cls.addClassCleanup(temporary.cleanup)
        cls.binary = Path(temporary.name) / "control_center"
        source = (ROOT / "special/xtui.cpp").read_text(encoding="utf-8")
        start = source.find("static uint32_t control_center_launch_in_progress")
        if start < 0:
            start = source.index("void do_xapi_Run(char *path)")
        end = source.index("\nuint64_t do_xapi_Environment(", start)
        harness = Path(temporary.name) / "control_center.cpp"
        harness.write_text(HARNESS + source[start:end] + SCENARIOS, encoding="utf-8")
        compiled = subprocess.run(
            [compiler, "-std=c++17", "-pthread", str(harness), "-o", str(cls.binary)],
            capture_output=True,
            text=True,
        )
        if compiled.returncode != 0:
            raise RuntimeError(compiled.stderr)

    def test_launch_lifecycle(self):
        for scenario in (
            "repeated_click",
            "mixed_entry_points",
            "during_loading",
            "failed_launch",
            "closed",
            "killed",
            "reaped",
            "other_apps",
            "identity_separation",
            "explicit_environment",
        ):
            with self.subTest(scenario=scenario):
                result = subprocess.run(
                    [str(self.binary), scenario],
                    cwd=self.binary.parent,
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
