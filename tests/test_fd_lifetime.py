# SPDX-License-Identifier: Apache-2.0
"""Production FD operation references, retirement and ordinary IO close races."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
from linux_abi_test_support import without_includes, write_pid_identity

ROOT = Path(__file__).resolve().parents[1]


class FdLifetimeTests(unittest.TestCase):
    def test_concurrent_close_reuse_task_cleanup_and_io(self):
        provider = ROOT / 'OpenXJ380'
        source = (provider / 'kernel/syscall/sys.cpp').read_text()

        def function(marker):
            start = source.index(marker)
            first = source.index('{', start)
            depth, end = 1, first + 1
            while depth:
                depth += (source[end] == '{') - (source[end] == '}')
                end += 1
            return source[start:end]

        markers = ['sys_(close,', 'sys_(close_range,', 'static int duplicate_descriptor(',
                   'sys_(dup2,', 'sys_(dup3,', 'sys_(dup,', 'static int fd_dup_from(', 'sys_(fcntl,',
                   'static bool wait4_pid_matches(',
                   'static bool wait4_has_child(', 'static pcb_t wait4_find_zombie_child(',
                   'static void wait_release_child(', 'static uint64_t wait4_reap_child(',
                   'static bool linux_desktop_sandbox_trace(', 'sys_(write,', 'static uint64_t read_from_handle(',
                   'sys_(read,', 'sys_(writev,', 'sys_(readv,', 'sys_(fstat,', 'sys_(pread,', 'sys_(pwrite,',
                   'sys_(ftruncate,', 'sys_(fsync,', 'sys_(pipe2,', 'static bool add_u64_i64(',
                   'sys_(lseek,', 'sys_(flock,', 'sys_(fadvise64,', 'sys_(copy_file_range,',
                   'sys_(sendfile,', 'sys_(fstatfs,', 'static epoll_file_t *epoll_from_handle(',
                   'static int epoll_snapshot(', 'static void epoll_release_snapshot(',
                   'static void epoll_advance_cursor(', 'static int epoll_poll_tree(',
                   'static int epoll_poll_node(vfs_node_t node, uint32_t events, uint32_t *revents, bool *notifying =',
                   'sys_(epoll_wait,']
        with tempfile.TemporaryDirectory(prefix='xj380-fd-lifetime-') as directory:
            work = Path(directory)
            write_pid_identity(work)
            types = (provider / 'include/fs/vfs/vfs.h').read_text()
            start = types.index('enum {\n    file_none')
            (work/'fd_types.inc').write_text(types[start:types.index('};', start)+2])
            (work / 'fd_api.inc').write_text(without_includes(provider / 'include/syscall/fd_lifetime.h'))
            (work / 'poll_types.inc').write_text(without_includes(provider / 'include/task/poll.h'))
            (work / 'fd_production.inc').write_text(without_includes(provider / 'kernel/syscall/fd_lifetime.cpp'))
            render = without_includes(provider / 'include/graphics/render_file.h')
            (work / 'fd_handlers.inc').write_text(render + '\n' + '\n'.join(function(marker) for marker in markers))
            source = (provider / 'kernel/task/pcb.cpp').read_text()
            cleanup = ['static bool fd_table_unref(pcb_t pcb)\n{', 'static void close_process_file_table(pcb_t pcb)\n{',
                       'static bool process_current_on_cpu(', 'static void abandon_quiesced_block_access(',
                       'static bool pid_namespace_exit_ready_locked(', 'static lock_node *detach_process_entry(',
                       'static pcb_t process_orphan_collector_locked(',
                       'static void adopt_process_children_locked(pcb_t process)\n{',
                       'void reap_quiesced_file_descriptors()', 'static int claim_process_collection(',
                       'static bool detach_process_child(', 'void process_complete_wait(',
                       'static bool wait_owner_quiescent(', 'static void release_wait_claims(',
                       'void process_release_wait_claims(', 'void process_reap_wait_claims(']
            exit_status = without_includes(provider / 'include/task/exit_status.h')
            (work / 'fd_cleanup.inc').write_text(exit_status + '\n' + '\n'.join(function(marker) for marker in cleanup))
            binary = work/'fd'
            subprocess.run(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-O1','-g','-pthread',
                            '-fsanitize=address,undefined','-fno-omit-frame-pointer','-I',str(work),
                            str(ROOT/'tests/fd_lifetime_harness.cpp'),'-o',str(binary)],check=True)
            subprocess.run([str(binary)],check=True,timeout=30,
                           env={**os.environ,'ASAN_OPTIONS':'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS':'halt_on_error=1'})
if __name__ == '__main__': unittest.main()
