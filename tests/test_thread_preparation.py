"""Execute actual thread construction with instrumented IRQ/lock boundaries."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest
ROOT = Path(__file__).resolve().parents[1]


def function(source, marker):
    start = source.index(marker)
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


class ThreadPreparationTests(unittest.TestCase):
    def test_preparation_publication_cleanup_and_collection_race(self):
        pcb = (ROOT / 'OpenXJ380/kernel/task/pcb.cpp').read_text()
        queue = (ROOT / 'OpenXJ380/kernel/lock_queue.cpp').read_text()
        registry = pcb[pcb.index('// Private pins stabilize'):pcb.index('static bool wait_owner_quiescent(')]
        methods = '\n'.join(function(pcb, marker) for marker in (
            'static void restore_runtime_state(', 'static int claim_process_collection(',
            'static void clear_child_tid_if_requested(', 'void reap_quiesced_thread_tids(',
            'static void cleanup_thread_draft(ProcessPreparation *pin)\n{',
            'static size_t prepare_application_thread(', 'size_t create_user_thread(', 'size_t create_message_thread(',
            'static size_t publish_process_node(', 'pcb_t create_process_group_prepared('))
        zeroed = function(pcb, 'static tcb_t alloc_zeroed_tcb(')
        zeroed = re.sub(r'    static_assert\(.*?;\n', '', zeroed, flags=re.S)
        with tempfile.TemporaryDirectory(prefix='xj380-thread-prepare-') as directory:
            work = Path(directory)
            (work / 'registry.inc').write_text(registry)
            clone = pcb[pcb.index('static constexpr uint64_t CLONE_VM_FLAG'):pcb.index('uint64_t thread_clone(')]
            (work / 'production.inc').write_text(clone + '\n' + zeroed + '\n' + methods)
            (work / 'queue.inc').write_text('\n'.join(function(queue, marker) for marker in (
                'static inline void queue_append_node(', 'size_t queue_enqueue_preallocated(',
                'bool queue_detach_preallocated(')))
            binary = work / 'prepare'
            subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-O1', '-g',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer', '-I', str(work),
                            str(ROOT / 'tests/thread_preparation_harness.cpp'), '-o', str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=30,
                           env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0:abort_on_error=1',
                                'UBSAN_OPTIONS': 'halt_on_error=1'})

    def test_message_stub_and_exec_keep_preparation_boundaries(self):
        pcb = (ROOT / 'OpenXJ380/kernel/task/pcb.cpp').read_text()
        stub = function(pcb, 'static bool ensure_message_entry_stub(')
        self.assertNotIn('switch_page_directory', stub)
        self.assertIn('copy_to_user_pagedir(', stub)
        self.assertIn('process->pagedir != old_page_dir || process_has_preparation(process)', pcb)
        self.assertIn('abandon_process_preparations(task);', function(pcb, 'void kill_thread0('))
        self.assertIn('abandon_process_preparations(NULL);', function(pcb, 'void reap_quiesced_file_descriptors('))
        commit = function(pcb, 'static size_t prepare_application_thread(')
        self.assertNotIn('disable_scheduler();', commit)
        self.assertNotIn('write_serial_', commit)
        self.assertIn('queue_detach_preallocated(', commit)
        self.assertLess(commit.index('tid = alloc_tid();'), commit.index('add_task_preallocated('))


if __name__ == '__main__': unittest.main()
