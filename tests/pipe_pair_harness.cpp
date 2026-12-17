#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

static int allocation, fail_at = -1, locked;
static std::unordered_set<void *> allocations;
static void *checked_calloc(size_t n, size_t size)
{
    assert(!locked);
    if (allocation++ == fail_at) return nullptr;
    void *p = calloc(n, size);
    assert(p);
    allocations.insert(p);
    return p;
}
static void checked_free(void *p)
{
    assert(!locked);
    if (!p) return;
    assert(allocations.erase(p) == 1);
    free(p);
}
static constexpr int PIPE_BUFF = 8192, PIEFS_REGISTER_ID = 6, file_pipe = 256;
struct Node
{
    char *name;
    int type, fsid, dev, refcount;
    uint64_t inode;
    Node *root;
    void *handle;
};
using vfs_node_t = Node *;
struct pipe_specific;
struct task_block_list_t { task_block_list_t *next; };
struct pipe_info_t
{
    uint32_t ptr;
    char *buf;
    int read_fds, write_fds, lock;
    pipe_specific *read_spec, *write_spec;
    task_block_list_t blocking_read, blocking_write;
};
struct pipe_specific { bool write; pipe_info_t *info; Node *node; };
using pipe_specific_t = pipe_specific;
static Node pipe_root;
static Node *pipefs_root = &pipe_root;
static int pipefs_id = 7;
#define SPIN_INIT 0
static void spin_lock(int *) { assert(!locked); ++locked; }
static void spin_unlock(int *) { assert(locked == 1); --locked; }
static task_block_list_t *pipe_detach_waiters(task_block_list_t *head)
{ auto *list = head->next; head->next = nullptr; return list; }
static void pipe_wake_waiters(task_block_list_t *waiters) { assert(!locked && !waiters); }
static unsigned readiness_changes;
static void poll_notify_readiness()
{
    assert(!locked);
    ++readiness_changes;
}
static Node *vfs_node_alloc(Node *parent, const char *name)
{
    assert(!parent);
    auto node = (Node *)checked_calloc(1, sizeof(Node));
    if (!node) return nullptr;
    node->name = (char *)checked_calloc(strlen(name) + 1, 1);
    if (!node->name) { checked_free(node); return nullptr; }
    strcpy(node->name, name);
    node->refcount = 1;
    return node;
}
#define calloc checked_calloc
#define free checked_free
#include "production.inc"
#undef calloc
#undef free

static void close_node(Node *node)
{
    pipefs_close(node->handle);
    if (--node->refcount) return;
    checked_free(node->name);
    checked_free(node);
}

int main()
{
    Node *reader, *writer;
    assert(pipefs_create_pair(nullptr, &writer) == -EINVAL);
    pipefs_root = nullptr;
    assert(pipefs_create_pair(&reader, &writer) == -ENOSYS && !reader && !writer);
    pipefs_root = &pipe_root;
    assert(pipefs_create_pair(&reader, &writer) == 0);
    int allocation_points = allocation;
    assert(reader->inode == writer->inode && reader->root == &pipe_root && writer->root == &pipe_root);
    close_node(reader);
    close_node(writer);
    assert(allocations.empty() && readiness_changes == 2);
    for (int i = 0; i < allocation_points; ++i)
    {
        allocation = 0;
        fail_at = i;
        assert(pipefs_create_pair(&reader, &writer) == -ENOMEM && !reader && !writer);
        assert(allocations.empty());
    }
    fail_at = -1;
    assert(pipefs_create_pair(&reader, &writer) == 0);
    auto spec = (pipe_specific *)reader->handle;
    ++reader->refcount;
    ++spec->info->read_fds; // A duplicated read descriptor has independent ownership.
    readiness_changes = 0;
    close_node(writer);
    close_node(reader);
    assert(spec->info->read_fds == 1 && !spec->info->write_fds && readiness_changes == 1);
    close_node(reader);
    assert(allocations.empty() && readiness_changes == 2);
    puts("private pipe allocation failures, endpoint close order and duplicate ownership passed");
}
