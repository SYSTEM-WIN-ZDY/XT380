#include <screen_capture.h>
#include <highlight_notice.h>
#include <lock_queue.h>
#include <smp/smp.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <thread>

thread_local unsigned test_spin_depth;
static thread_local tcb_t current;
static PROCESSOR_INFO cpus[MAX_CPU_NUM] = {};
static int notice_result, notice_count;
static uint32_t notice_style;
static char notice_text[1025];

tcb_t get_current_task() { return current; }
uint64_t get_cpu_num() { return MAX_CPU_NUM; }
PROCESSOR_INFO *get_cpu(uint64_t index) { return &cpus[index]; }
bool scheduler_task_referenced(tcb_t task)
{
    for (unsigned i = 0; i < MAX_CPU_NUM; ++i)
        if (__atomic_load_n(&cpus[i].current_task, __ATOMIC_ACQUIRE) == task) return true;
    return false;
}
void scheduler_yield() { assert(!test_spin_depth); std::this_thread::yield(); }
int highlight_notice_post(uint32_t style, const char *text)
{
    assert(!test_spin_depth);
    ++notice_count;
    notice_style = style;
    strcpy(notice_text, text);
    return notice_result;
}

struct TestProcess
{
    process_control_block pcb;
    thread_control_block task{&pcb};
    lock_node node{&task, nullptr};
    lock_queue threads;
    TestProcess() { threads.head = &node; pcb.thread_queue = &threads; }
    void use() { current = &task; }
    void exit()
    {
        task.status = DEATH;
        pcb.status = ZOMBIE;
        screen_capture_process_exit(&pcb);
    }
};

static unsigned char frame[16] = {1, 2, 3, 4};
static struct
{
    bool ready = true;
    unsigned char *buffer = frame;
    size_t total_bytes = sizeof(frame);
    uint64_t phys = 0x12345000;
} g_fbdev;
static int mapped_calls;
static void *get_current_directory() { return nullptr; }
static void page_map_range(void *, uint64_t, uint64_t, size_t, uint64_t) { ++mapped_calls; }
#define PAGE_SIZE 4096
#define PTE_USER 1
#define PTE_PRESENT 2
#define PTE_WRITEABLE 4
#define PTE_NO_EXECUTE 8
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define PADDING_UP(n, a) (((n) + (a) - 1) & ~((a) - 1))
#define VFS_STATUS_FAILED ((size_t)-1)
#include "fb_read.inc"
#include "fb_map.inc"

static void lifetime()
{
    TestProcess a, b, child;
    a.use();
    assert(screen_capture_set_secret() == 0);
    assert(screen_capture_set_secret() == 0);
    screen_capture_process_inherit(&a.pcb, &child.pcb);
    screen_capture_process_inherit(&a.pcb, &child.pcb);
    b.use();
    assert(screen_capture_begin() == -EACCES);
    assert(screen_capture_set_secret() == 0);
    a.exit();
    assert(screen_capture_begin() == -EACCES);
    b.exit();
    a.task.status = RUNNING;
    a.pcb.status = RUNNING;
    a.use();
    assert(screen_capture_begin() == -EACCES); // The fork child still owns protection.
    child.exit();
    assert(screen_capture_begin() == 0);
    screen_capture_end();
    assert(screen_capture_set_secret() == 0);
    // Zombies cannot keep capturing disabled merely because their parent never waits.
    a.task.status = DEATH;
    a.pcb.status = ZOMBIE;
    __atomic_store_n(&cpus[0].current_task, &a.task, __ATOMIC_RELEASE);
    b.task.status = RUNNING;
    b.pcb.status = RUNNING;
    b.use();
    assert(screen_capture_begin() == -EACCES); // Still finishing a kernel operation.
    __atomic_store_n(&cpus[0].current_task, (tcb_t)nullptr, __ATOMIC_RELEASE);
    assert(screen_capture_begin() == 0);
    screen_capture_end();
    a.exit();
    a.exit(); // Teardown and terminal-state retirement must be idempotent.
    assert(screen_capture_begin() == 0);
    screen_capture_end();
}

static void framebuffer()
{
    TestProcess owner, reader, mapper, child;
    unsigned char pixels[16]{};
    owner.use();
    assert(screen_capture_set_secret() == 0);
    reader.use();
    assert(fbdev_read(0, pixels, sizeof(pixels), 0) == (size_t)-EACCES);
    assert(!pixels[0] && !notice_count);
    assert(!fbdev_map(0, pixels, 16) && !mapped_calls);
    owner.exit();
    assert(fbdev_read(0, pixels, sizeof(pixels), 0) == sizeof(pixels));
    assert(!memcmp(pixels, frame, sizeof(frame)) && notice_style == XHIGHLIGHT_ALERT);
    mapper.use();
    assert(fbdev_map(0, pixels, 16) == pixels && mapped_calls == 1);
    screen_capture_process_inherit(&mapper.pcb, &child.pcb);
    reader.use();
    assert(screen_capture_set_secret() == -EBUSY && !reader.pcb.screen_secret);
    mapper.exit();
    assert(screen_capture_set_secret() == -EBUSY); // The child retains the mapping.
    child.exit();
    assert(screen_capture_set_secret() == 0);
    assert(!fbdev_map(0, pixels, 16) && mapped_calls == 1);
    reader.exit();
}

static void concurrency()
{
    TestProcess reader, secret;
    reader.use();
    assert(screen_capture_begin() == 0);
    std::atomic<bool> started{false}, completed{false};
    std::thread waiter([&] {
        secret.use();
        started = true;
        assert(screen_capture_set_secret() == 0);
        completed = true;
    });
    while (!started) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(!completed); // Delivery is still in progress under the capture lease.
    screen_capture_end();
    waiter.join();
    assert(completed && screen_capture_begin() == -EACCES);
    secret.exit();

    assert(screen_capture_begin() == 0);
    __atomic_store_n(&reader.task.status, DEATH, __ATOMIC_RELEASE);
    __atomic_store_n(&cpus[0].current_task, &reader.task, __ATOMIC_RELEASE);
    started = completed = false;
    std::thread recovery([&] {
        secret.task.status = RUNNING;
        secret.pcb.status = RUNNING;
        secret.use();
        started = true;
        assert(screen_capture_set_secret() == 0);
        completed = true;
    });
    while (!started) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    assert(!completed); // Terminal status alone cannot steal an active CPU's lease.
    __atomic_store_n(&cpus[0].current_task, (tcb_t)nullptr, __ATOMIC_RELEASE);
    recovery.join();
    assert(completed);
    reader.exit();
    secret.exit();
    reader.task.status = RUNNING;
    reader.pcb.status = RUNNING;
    assert(screen_capture_begin() == 0);
    screen_capture_end();
}

static void notice()
{
    TestProcess app;
    app.use();
    strcpy(app.pcb.name, "reader");
    app.pcb.pid = 42;
    unsigned char pixels[16]{};
    notice_result = -EAGAIN;
    assert(fbdev_read(0, pixels, sizeof(pixels), 0) == (size_t)-EAGAIN && !pixels[0]);
    assert(notice_count == 1 && notice_style == XHIGHLIGHT_ALERT);
    assert(strstr(notice_text, "reader") && strstr(notice_text, "42"));
    assert(!fbdev_map(0, pixels, 16) && !app.pcb.screen_raw_mapped);
    notice_result = -ENODEV;
    assert(fbdev_read(0, pixels, sizeof(pixels), 0) == (size_t)-ENODEV && !pixels[0]);
    notice_result = 0;
    assert(fbdev_read(0, pixels, sizeof(pixels), 0) == sizeof(pixels));
    assert(pixels[0] == 1);
    int before = notice_count;
    assert(fbdev_read(0, pixels, 0, 0) == 0 && before == notice_count);
    app.pcb.name[0] = (char)0xc0; // Invalid executable-name bytes cannot suppress notice delivery.
    assert(screen_capture_post_notice() == 0 && strstr(notice_text, "42"));
    current = nullptr;
    assert(screen_capture_post_notice() == -ESRCH);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "lifetime")) lifetime();
    else if (!strcmp(argv[1], "framebuffer")) framebuffer();
    else if (!strcmp(argv[1], "concurrency")) concurrency();
    else if (!strcmp(argv[1], "notice")) notice();
    else assert(false);
    assert(!test_spin_depth);
}
