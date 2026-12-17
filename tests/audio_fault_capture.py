"""Opt-in, read-only first-audio-fault GDB capture for an existing HMP VM.

The normal audio runner never imports or enables this helper. A diagnostic
driver can call ``capture = AudioFaultCapture(vm.work / 'first-audio-fault')``;
``capture.start(vm)`` BEFORE launching audio; and ``capture.close()`` in its
finally block. ``start`` returns only after the watchpoint is armed. The VM
must already be running without another GDB server. No guest function calls,
memory writes, register writes, software breakpoints, or saved-context swaps
are used. Attaching briefly stops all CPUs, and a fault capture stops them
again; this is diagnostic instrumentation, not a quiet acceptance run.

One hardware WRITE watchpoint observes the nm-validated audio_failed byte.
Reset-to-false stops auto-continue. The first true store captures BEFORE the
inlined hda_stop and failure logs, then automatically detaches/resumes. The
AudioFailure struct can therefore still be empty; caller locals are included.
Other CPUs may have stopped partway through metadata publication. No guest
locks are acquired and a queue walk is bounded to 64 nodes per CPU.

``python3 tests/audio_fault_capture.py --self-test`` runs offline fixtures.
``--prepare DIR`` only writes the standalone GDB script/config; it starts no VM
or debugger. Actual hardware-watchpoint support is checked after attaching.
"""
import argparse
import json
import os
from pathlib import Path
import re
import signal
import socket
import subprocess
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
_REQUIRED = {
    "audio_failed": 1, "audio_running": 1, "audio_worker": 8, "audio_ready": 8,
    "audio_sequence": 8, "audio_position": 4, "audio_poll_time": 8,
    "audio_progress_time": 8, "audio_irq_count": 8, "xsi": 8,
}
_OPTIONAL = {
    "audio_failure", "audio_dma_lock", "scheduler_references",
    "scheduler_boot_ready", "no_interrupt", "(anonymous namespace)::render_underruns",
    "(anonymous namespace)::g_overlay_lock",
}


def parse_symbols(output):
    result = {}
    for line in output.splitlines():
        found = re.fullmatch(r"\s*([\da-fA-F]+)\s+([\da-fA-F]+)\s+([A-Za-z])\s+(.+?)\s*", line)
        if not found or found[4] not in _REQUIRED.keys() | _OPTIONAL:
            continue
        address, size, kind, name = int(found[1], 16), int(found[2], 16), found[3], found[4]
        if name in result or kind not in "bBdD" or not 0xffff800000000000 <= address < 1 << 64:
            raise ValueError("ambiguous/non-kernel audio capture symbol: " + name)
        if name in _REQUIRED and size != _REQUIRED[name]:
            raise ValueError("unexpected audio capture symbol size: " + name)
        result[name] = {"address": address, "size": size}
    missing = _REQUIRED.keys() - result.keys()
    if missing:
        raise ValueError("missing audio capture symbols: " + ", ".join(sorted(missing)))
    return result


# This program runs INSIDE GDB, not in the host driver's Python interpreter.
# All target accesses use read_memory, typed value reads, frame locals or
# read_register. Commands only control debugger/target execution and read state.
_GDB_PYTHON = r'''
import gdb, json, os, time, traceback

def save_json(name, value):
    path = os.path.join(CONFIG['directory'], name)
    temporary = path + '.tmp'
    with open(temporary, 'w') as output:
        json.dump(value, output, indent=2)
        output.write('\n')
    os.replace(temporary, path)

def read_uint(name):
    item = CONFIG['symbols'][name]
    return int.from_bytes(bytes(gdb.selected_inferior().read_memory(item['address'], item['size'])), 'little')

def address(value):
    return int(value)

def kernel_pointer(value):
    number = int(value)
    if number == 0:
        return 0
    if number < 0xffff800000000000 or number >= 1 << 64 or number % 8:
        raise ValueError('invalid kernel pointer: ' + hex(number))
    return number

def typed_at(number, typename):
    kernel_pointer(number)
    return gdb.Value(number).cast(gdb.lookup_type(typename).pointer()).dereference()

def scalar_fields(value, names):
    result = {}
    for name in names:
        try:
            result[name] = int(value[name])
        except (gdb.error, ValueError, TypeError) as error:
            result[name] = {'unavailable': str(error)[:180]}
    return result

TASK_FIELDS = ('tid', 'status', 'task_level', 'wakeup_time', 'cpu_id', 'parent_group',
               'queue_index', 'sched_node', 'kernel_stack', 'syscall_stack',
               'syscall_user_rsp', 'main', 'user_stack', 'user_stack_top',
               'eevdf_vruntime', 'eevdf_deadline', 'eevdf_slice',
               'eevdf_last_start', 'runtime_ticks')
CONTEXT_FIELDS = ('rip', 'rsp', 'rbp', 'rflags', 'rax', 'rbx', 'rcx', 'rdx',
                  'rdi', 'rsi', 'r8', 'r9', 'r10', 'r11', 'r12', 'r13',
                  'r14', 'r15', 'cs', 'ss', 'ds', 'es')

def task_snapshot(number):
    check_budget()
    if not number:
        return None
    if str(number) in tasks:
        return {'address': number, 'task_table_key': str(number)}
    task = typed_at(number, 'thread_control_block')
    result = {'address': number, **scalar_fields(task, TASK_FIELDS)}
    try:
        result['name'] = task['name'].string(errors='replace', length=32).split('\0', 1)[0]
    except gdb.error as error:
        result['name_error'] = str(error)[:180]
    result['saved_context'] = scalar_fields(task['context0'], CONTEXT_FIELDS)
    try:
        parent = task['parent_group']
        if kernel_pointer(parent):
            result['parent_pid'] = int(parent['pid'])
            result['parent_status'] = int(parent['status'])
    except (gdb.error, ValueError) as error:
        result['parent_error'] = str(error)[:180]
    tasks[str(number)] = result
    result['saved_kernel_stack'] = saved_kernel_stack_snapshot(result)
    return {'address': number, 'task_table_key': str(number)}

def queue_type():
    # Some LLVM CUs contain only an incomplete anonymous lock_queue typedef.
    # Resolve the actual layout from its implementation CU instead of guessing
    # offsets or depending on whichever incomplete typedef GDB finds first.
    function = gdb.lookup_global_symbol('queue_init()')
    if function is None or function.symtab is None:
        raise ValueError('queue_init DWARF unavailable')
    result = gdb.lookup_type('lock_queue', function.symtab.global_block()).strip_typedefs()
    if not result.fields() or result.sizeof <= 0:
        raise ValueError('complete lock_queue DWARF unavailable')
    return result

def queue_snapshot(number, layout):
    check_budget()
    if not number:
        return None
    kernel_pointer(number)
    queue = gdb.Value(number).cast(layout.pointer()).dereference()
    result = {'address': number, **scalar_fields(queue, ('size', 'head', 'tail', 'rr_cursor', 'next_index')),
              'lock': scalar_fields(queue['lock'], ('lock', 'rflags')),
              'iter_lock': scalar_fields(queue['iter_lock'], ('lock', 'rflags')),
              'nodes': [], 'sampled_without_guest_locks': True}
    node = int(queue['head'])
    visited = set()
    while node and len(result['nodes']) < CONFIG['queue_limit']:
        check_budget()
        if node in visited:
            result['walk_end'] = 'cycle'
            break
        visited.add(node)
        item = typed_at(node, 'LockNode')
        entry = {'address': node, **scalar_fields(item, ('data', 'next', 'prev', 'index'))}
        result['nodes'].append(entry)
        try:
            entry['task'] = task_snapshot(int(item['data']))
        except (gdb.error, ValueError) as error:
            entry['task_error'] = str(error)[:180]
        node = int(item['next'])
    result.setdefault('walk_end', 'limit' if node else 'null')
    return result

def check_budget():
    if time.monotonic() >= capture_deadline:
        raise TimeoutError('bounded fault snapshot deadline exceeded')

def frame_register_objects():
    """Read live typed stack objects, never a TCB's older saved context."""
    result = []
    wanted = {'timer_handle': 'reg', 'timer_handle_fpu': 'reg',
              'change_proccess': 'reg', 'c_syscall_handler': 'regs'}
    frame = gdb.newest_frame()
    for depth in range(32):
        check_budget()
        if frame is None:
            break
        function = frame.name()
        parameter = wanted.get(function)
        if parameter:
            entry = {'frame_depth': depth, 'function': function, 'frame_pc': int(frame.pc()),
                     'parameter': parameter,
                     'source': 'live DWARF-typed stack register object; no TCB substitution',
                     'note': 'A scheduler frame may already be modifying this object at the captured PC.'}
            result.append(entry)
            try:
                pointer = frame.read_var(parameter)
                if pointer.type.strip_typedefs().code != gdb.TYPE_CODE_PTR:
                    raise ValueError('register parameter is not a DWARF pointer')
                entry['address'] = kernel_pointer(pointer)
                if not entry['address']:
                    raise ValueError('null register parameter')
                layout = pointer.type.target().strip_typedefs()
                entry['dwarf_type'] = str(layout)
                if not 0 < layout.sizeof <= 512:
                    raise ValueError('unexpected register object size')
                fields = {field.name for field in layout.fields()}
                if not {'rip', 'rflags', 'rsp', 'rbp', 'rax'} <= fields:
                    raise ValueError('incomplete register object DWARF')
                value = pointer.dereference()
                names = CONTEXT_FIELDS + ('vector', 'err_code', 'func', 'errcode')
                entry['registers'] = scalar_fields(value, [name for name in names if name in fields])
                flags = entry['registers'].get('rflags')
                if isinstance(flags, int):
                    entry['registers']['interrupts_enabled'] = bool(flags & 0x200)
            except (gdb.error, ValueError, TypeError) as error:
                entry['unavailable'] = str(error)[:240]
        try:
            frame = frame.older()
        except gdb.error as error:
            result.append({'frame_depth': depth, 'unwind_error': str(error)[:180]})
            break
    return result

def raw_stack_snapshot(rsp):
    # Both kernel and user stacks are useful. Read only the current page and
    # never more than 2KiB; GDB memory errors remain explicit in the artifact.
    rsp = int(rsp) & ((1 << 64) - 1)
    size = min(2048, 4096 - (rsp & 4095))
    result = {'address': rsp, 'size': size, 'crosses_page': False}
    try:
        result['data_hex'] = bytes(gdb.selected_inferior().read_memory(rsp, size)).hex()
    except (gdb.error, ValueError) as error:
        result['unavailable'] = str(error)[:180]
    return result

def saved_kernel_stack_snapshot(task):
    """Bounded old-task evidence, distinct from the currently running CPU."""
    check_budget()
    context = task.get('saved_context', {})
    if task.get('status') in (3, 6, 7):
        return {'skipped': 'terminal task'}
    if not isinstance(context.get('cs'), int) or context['cs'] & 3:
        return {'skipped': 'saved context is not kernel mode'}
    try:
        rsp, rbp = kernel_pointer(context['rsp']), int(context['rbp'])
        if not rsp:
            raise ValueError('null saved RSP')
        # Both stack fields are tops. A kernel context can be suspended on its
        # syscall stack (not its ordinary interrupt/kernel stack). Current
        # proto.hpp uses 1MiB; restricting to [saved_rsp, nearest owned top)
        # makes the subsequent ascending walk more conservative than that.
        owned = []
        for name in ('kernel_stack', 'syscall_stack'):
            top = task.get(name)
            if isinstance(top, int) and top > rsp and top % 4096 == 0 and top - rsp <= 1048576:
                owned.append((top, name))
        if not owned:
            return {'skipped': 'saved RSP outside bounded owned kernel/syscall stack'}
        top, kind = min(owned)
        result = {'source': 'TCB saved kernel context, not current CPU registers',
                  'stack_kind': kind, 'stack_top': top, 'saved_rsp': rsp, 'saved_rbp': rbp,
                  'raw': {'address': rsp, 'size': min(1024, 4096 - (rsp & 4095), top - rsp)},
                  'frames': []}
        inferior = gdb.selected_inferior()
        try:
            result['raw']['data_hex'] = bytes(inferior.read_memory(rsp, result['raw']['size'])).hex()
        except (gdb.error, ValueError) as error:
            result['raw']['unavailable'] = str(error)[:180]
        previous = rsp - 1
        for depth in range(16):
            check_budget()
            if not rbp:
                result['walk_end'] = 'null frame pointer'
                break
            try:
                kernel_pointer(rbp)
            except ValueError:
                result['walk_end'] = 'noncanonical or unaligned frame pointer'
                break
            if rbp <= previous:
                result['walk_end'] = 'frame pointer is not increasing'
                break
            if rbp < rsp or rbp + 16 > top or (rbp & 4095) + 16 > 4096:
                result['walk_end'] = 'frame crosses saved stack/page boundary'
                break
            try:
                data = bytes(inferior.read_memory(rbp, 16))
                next_rbp = int.from_bytes(data[:8], 'little')
                retaddr = int.from_bytes(data[8:], 'little')
                result['frames'].append({'depth': depth, 'rbp': rbp, 'next_rbp': next_rbp,
                                         'return_address': retaddr})
            except (gdb.error, ValueError) as error:
                result['walk_end'] = 'unreadable frame: ' + str(error)[:180]
                break
            previous, rbp = rbp, next_rbp
        result.setdefault('walk_end', '16-frame limit')
        return result
    except (gdb.error, KeyError, TypeError, ValueError) as error:
        return {'unavailable': str(error)[:180]}

def interrupt_controller_snapshot(apic_ids):
    # HMP's optional argument is an architectural APIC ID (cpu_by_arch_id),
    # not an xsi array index. These read-only commands run only after fault.
    result = {'local_apics': [], 'pic': None}
    commands = [('pic', None, 'monitor info pic')]
    commands += [('lapic', int(apic_id), 'monitor info lapic %d' % int(apic_id)) for apic_id in apic_ids]
    with open(os.path.join(CONFIG['directory'], 'interrupt-controllers.txt'), 'w') as output:
        for kind, apic_id, command in commands:
            check_budget()
            item = {'command': command}
            if apic_id is not None:
                item['apic_id'] = apic_id
            try:
                text = gdb.execute(command, to_string=True)
                item['text'] = text[:32768]
                lowered = text.lower()
                if not text.strip() or any(marker in lowered for marker in
                                           ('unknown command', 'no cpu available', 'not supported', 'not implemented')):
                    item['unavailable'] = 'HMP command returned no supported device dump'
            except gdb.error as error:
                item['unavailable'] = str(error)[:240]
            output.write(command + '\n' + item.get('text', item.get('unavailable', '')) + '\n\n')
            output.flush()
            if kind == 'pic':
                result['pic'] = item
            else:
                result['local_apics'].append(item)
    return result

class FirstAudioFault(gdb.Breakpoint):
    def __init__(self, initial_failed=False):
        expression = '*(unsigned char *)0x%x' % CONFIG['symbols']['audio_failed']['address']
        super().__init__(expression, type=gdb.BP_WATCHPOINT, wp_class=gdb.WP_WRITE, internal=True)
        self.fault = False
        self.initial_failed = bool(initial_failed)
        self.seen_false = not self.initial_failed
        self.reset_hits = 0
        self.read_error = None
        self.hit_mono_ns = None
    def stop(self):
        # Do not switch threads/frames, delete breakpoints, or change execution
        # inside stop(). The outer program captures after continue() returns.
        try:
            failed = bool(read_uint('audio_failed'))
        except (gdb.error, ValueError) as error:
            self.read_error = str(error)[:180]
            return True
        if not failed:
            self.seen_false = True
            self.reset_hits += 1
            return False
        if not self.seen_false:
            # A stopped old PCM session can retain failed=true. Wait for the
            # next hda_audio_start reset; never clear guest state ourselves.
            return False
        self.fault = True
        self.hit_mono_ns = time.monotonic_ns()
        return True

def capture_fault(watch):
    global capture_deadline, tasks, partial_capture
    capture_deadline = time.monotonic() + CONFIG['capture_seconds']
    tasks = {}
    result = {'captured': True, 'host_stop_mono_ns': watch.hit_mono_ns,
              'hardware_watchpoint': True, 'reset_hits_ignored': watch.reset_hits,
              'initially_waiting_for_reset': watch.initial_failed,
              'metadata_before_failure_log': True, 'diagnostics': [],
              'note': 'AudioFailure may not yet be assigned. Queues may be stopped mid-publication.',
              'tasks': tasks}
    partial_capture = result
    save_json('capture-started.json', {'host_mono_ns': time.monotonic_ns()})
    # Preserve the actual stopping stack before commands select other CPUs.
    original = gdb.selected_thread()
    result['stopping_thread'] = {'number': original.global_num, 'name': original.name,
                                 'ptid': list(original.ptid)}
    # Save stacks first so a malformed/partially published queue cannot prevent
    # the most important evidence from reaching disk. -c retains other CPUs
    # even if one unwinder reports an error.
    with open(os.path.join(CONFIG['directory'], 'backtraces.txt'), 'w') as output:
        for command in ('thread apply all -c bt 32', 'thread apply all -c info registers'):
            try:
                output.write(gdb.execute(command, to_string=True))
                output.write('\n')
                output.flush()
            except gdb.error as error:
                result['diagnostics'].append('backtrace/registers: ' + str(error)[:180])
    original.switch()
    # Capture the actual timer/syscall register objects before optional queue
    # walks. current_task can be mid-handoff and its saved context can be old.
    result['threads'] = []
    registers = ('rax', 'rbx', 'rcx', 'rdx', 'rdi', 'rsi', 'r8', 'r9', 'r10', 'r11',
                 'r12', 'r13', 'r14', 'r15', 'rip', 'rsp', 'rbp', 'eflags', 'cs', 'ss',
                 'fs_base', 'gs_base', 'cr0', 'cr2', 'cr3', 'cr4')
    for thread in gdb.selected_inferior().threads()[:CONFIG['cpu_limit']]:
        check_budget()
        thread.switch()
        values = {}
        for name in registers:
            try:
                values[name] = int(gdb.newest_frame().read_register(name))
            except (gdb.error, ValueError):
                pass
        values['interrupts_enabled'] = bool(values.get('eflags', 0) & 0x200)
        entry = {'number': thread.global_num, 'name': thread.name,
                 'ptid': list(thread.ptid), 'registers': values}
        result['threads'].append(entry)
        entry['frame_register_objects'] = frame_register_objects()
        if 'rsp' in values:
            entry['raw_stack'] = raw_stack_snapshot(values['rsp'])
    original.switch()
    caller = []
    frame = gdb.newest_frame()
    for depth in range(6):
        if frame is None:
            break
        entry = {'depth': depth, 'function': frame.name(), 'pc': int(frame.pc()), 'locals': {}}
        for name in ('reason', 'position', 'active', 'advanced', 'poll_elapsed', 'progress_elapsed', 'status', 'now'):
            try:
                entry['locals'][name] = int(frame.read_var(name))
            except (gdb.error, ValueError, TypeError):
                pass
        caller.append(entry)
        frame = frame.older()
    result['fault_callers'] = caller
    result['hda'] = {name: read_uint(name) for name in
                     ('audio_failed', 'audio_sequence', 'audio_position', 'audio_poll_time',
                      'audio_progress_time', 'audio_irq_count')}
    ready = CONFIG['symbols']['audio_ready']
    result['hda']['audio_ready'] = list(bytes(gdb.selected_inferior().read_memory(ready['address'], ready['size'])))
    for name in ('audio_running', 'scheduler_boot_ready', 'no_interrupt', '(anonymous namespace)::render_underruns'):
        if name in CONFIG['symbols']:
            result['hda'][name] = read_uint(name)
    try:
        result['audio_worker'] = task_snapshot(read_uint('audio_worker'))
    except (gdb.error, ValueError) as error:
        result['audio_worker_error'] = str(error)[:180]
    layout = queue_type()
    xsi_pointer = read_uint('xsi')
    info = typed_at(xsi_pointer, 'XSK_SMP_INFO')
    count = int(info['cpu_count'])
    if not 1 <= count <= 256:
        raise ValueError('invalid xsi cpu_count: ' + str(count))
    result['cpu_count'] = count
    result['cpus_truncated'] = count > CONFIG['cpu_limit']
    result['interrupt_controllers'] = interrupt_controller_snapshot(
        [int(info['pcr_inf'][index]['lapic_id']) for index in range(min(count, CONFIG['cpu_limit']))])
    result['cpus'] = []
    for index in range(min(count, CONFIG['cpu_limit'])):
        check_budget()
        cpu = info['pcr_inf'][index]
        item = {'index': index, 'address': int(cpu.address),
                **scalar_fields(cpu, ('processor_id', 'lapic_id', 'current_task',
                                      'scheduler_disable_depth', 'scheduler_ticks',
                                      'syscall_user_rsp', 'syscall_user_rax'))}
        result['cpus'].append(item)
        try:
            item['current_task_snapshot'] = task_snapshot(int(cpu['current_task']))
        except (gdb.error, ValueError) as error:
            item['current_task_error'] = str(error)[:180]
        try:
            item['scheduler_queue'] = queue_snapshot(int(cpu['scheduler_queue']), layout)
        except (gdb.error, ValueError) as error:
            item['queue_error'] = str(error)[:180]
        try:
            symbol = gdb.lookup_static_symbol('scheduler_references')
            if symbol:
                refs = symbol.value()[index]
                item['scheduler_references'] = scalar_fields(refs, ('selected', 'previous'))
                for field in ('selected', 'previous'):
                    task_snapshot(int(refs[field]))
        except (gdb.error, ValueError) as error:
            item['reference_error'] = str(error)[:180]
    result['tasks'] = tasks
    check_budget()
    result['host_capture_done_mono_ns'] = time.monotonic_ns()
    return result

attached = False
watch = None
partial_capture = None
result = {'captured': False, 'host_start_mono_ns': time.monotonic_ns(), 'diagnostics': []}
try:
    for command in ('set pagination off', 'set confirm off', 'set non-stop off',
                    'set remotetimeout 3', 'set print elements 64', 'set print frame-arguments scalars',
                    'set max-value-size 1048576', 'set may-call-functions off',
                    'set may-write-memory off', 'set may-write-registers off',
                    'set can-use-hw-watchpoints 1', 'set breakpoint always-inserted on'):
        gdb.execute(command, to_string=True)
    gdb.execute('target remote 127.0.0.1:%d' % CONFIG['port'], to_string=True)
    attached = True
    initial_failed = bool(read_uint('audio_failed'))
    initial_running = bool(read_uint('audio_running'))
    if initial_failed and initial_running:
        raise ValueError('audio_failed already true while running; attach before the active failure')
    queue_type()  # Validate complete CU-specific layout before resuming the VM.
    watch = FirstAudioFault(initial_failed)
    if watch.type != gdb.BP_HARDWARE_WATCHPOINT:
        raise ValueError('hardware write watchpoint unavailable; software fallback rejected')
    save_json('armed.json', {'host_mono_ns': time.monotonic_ns(),
                            'watchpoint_type': int(watch.type), 'watch_address': CONFIG['symbols']['audio_failed']['address'],
                            'waiting_for_reset': not watch.seen_false,
                            'initial_audio_failed': initial_failed, 'initial_audio_running': initial_running,
                            'queue_layout_bytes': queue_type().sizeof})
    gdb.execute('continue', to_string=True)
    if watch.fault:
        result = capture_fault(watch)
    else:
        result['diagnostics'].append(watch.read_error or 'unexpected stop or interrupted diagnostic session')
except BaseException as error:
    if partial_capture is not None:
        result = partial_capture
    result['diagnostics'].append(type(error).__name__ + ': ' + str(error)[:500])
    result['traceback'] = traceback.format_exc()[-3000:]
finally:
    if watch is not None:
        try:
            watch.delete()
        except gdb.error as error:
            result['diagnostics'].append('watchpoint cleanup: ' + str(error)[:180])
    if attached:
        try:
            gdb.execute('detach', to_string=True)
            result['detached'] = True
        except gdb.error as error:
            result['detached'] = False
            result['diagnostics'].append('detach: ' + str(error)[:180])
    result['host_done_mono_ns'] = time.monotonic_ns()
    save_json('result.json', result)
'''


def make_gdb_script(config):
    # repr of the serialized object is Python source quoting, never shell text.
    program = "import json\nCONFIG = json.loads(" + repr(json.dumps(config)) + ")\n" + _GDB_PYTHON
    compile(program, "audio-fault-gdb.py", "exec")
    return "python\n" + program + "\nend\n"


class AudioFaultCapture:
    def __init__(self, directory, kernel=None, *, gdb="gdb", nm="nm", port=0,
                 max_seconds=420, capture_seconds=12, _nm_output=None):
        self.directory = Path(directory).resolve()
        self.kernel = Path(kernel or ROOT / "out/kernel.krl").resolve()
        self.gdb = gdb
        self.port = int(port)
        self.max_seconds = float(max_seconds)
        self.capture_seconds = float(capture_seconds)
        if not 0 <= self.port <= 65535 or not 1 <= self.max_seconds <= 3600 or not 1 <= self.capture_seconds <= 30:
            raise ValueError("invalid diagnostic port/deadline")
        if _nm_output is None:
            _nm_output = subprocess.run([nm, "-a", "-S", "-C", str(self.kernel)],
                                        check=True, capture_output=True, text=True, timeout=10).stdout
        self.symbols = parse_symbols(_nm_output)
        info = self.kernel.stat()
        self.identity = (info.st_size, info.st_mtime_ns)
        self.process = None
        self.vm = None
        self._log = None
        self._server_owned = False
        self._done = threading.Event()
        self._close_lock = threading.Lock()
        self._closed = False
        self.cleanup = []

    def prepare(self):
        self.directory.mkdir(parents=True, exist_ok=True)
        if any((self.directory / name).exists() for name in ('armed.json', 'result.json', 'capture-started.json')):
            raise ValueError("choose a fresh capture directory; previous results already exist")
        config = {"directory": str(self.directory), "port": self.port,
                  "kernel": str(self.kernel), "elf_size": self.identity[0], "elf_mtime_ns": self.identity[1],
                  "symbols": self.symbols, "queue_limit": 64, "cpu_limit": 16,
                  "capture_seconds": self.capture_seconds}
        (self.directory / "config.json").write_text(json.dumps(config, indent=2) + "\n")
        script = self.directory / "capture.gdb"
        script.write_text(make_gdb_script(config))
        return script

    def start(self, vm, *, attach_seconds=12):
        if self.process is not None or self._closed:
            raise RuntimeError("audio capture already started")
        info = self.kernel.stat()
        if (info.st_size, info.st_mtime_ns) != self.identity:
            raise ValueError("kernel ELF changed after capture symbol resolution")
        status = str(vm.monitor("info status"))
        if not re.search(r"VM status:\s*running\b", status, re.I):
            raise RuntimeError("attach only to an already running diagnostic VM")
        # gdbserver_start replaces an existing listener: never take over another
        # user's debugger or a DEBUG=1 server.
        if re.search(r"(?m)^\s*gdb:\s*filename=", str(vm.monitor("info chardev"))):
            raise RuntimeError("VM already has a GDB chardev; refusing to replace it")
        if not self.port:
            with socket.socket() as reservation:
                reservation.bind(("127.0.0.1", 0))
                self.port = reservation.getsockname()[1]
        script = self.prepare()
        self.vm = vm
        try:
            response = str(vm.monitor(f"gdbserver tcp:127.0.0.1:{self.port}"))
            if re.search(r"failed|error|could not|cannot|unknown command", response, re.I):
                raise RuntimeError("could not start private GDB listener: " + response[-300:])
            self._server_owned = True
            self._log = (self.directory / "gdb.log").open("wb")
            self.process = subprocess.Popen([self.gdb, "-q", "-nx", "-batch", str(self.kernel), "-x", str(script)],
                                             stdout=self._log, stderr=subprocess.STDOUT, start_new_session=True)
            deadline = time.monotonic() + attach_seconds
            while not (self.directory / "armed.json").exists():
                if self.process.poll() is not None:
                    raise RuntimeError("GDB capture failed to arm; see " + str(self.directory / "gdb.log"))
                if time.monotonic() >= deadline:
                    raise TimeoutError("audio fault watchpoint did not arm before attach deadline")
                time.sleep(.02)
            self._armed_at = time.monotonic()
            threading.Thread(target=self._watch_deadlines, daemon=True).start()
            return self
        except BaseException:
            self.close()
            raise

    def _watch_deadlines(self):
        capture_start = None
        while not self._done.wait(.25):
            if self.process.poll() is not None:
                return
            marker = self.directory / "capture-started.json"
            if capture_start is None and marker.exists():
                try:
                    capture_start = json.loads(marker.read_text())["host_mono_ns"] / 1e9
                except (OSError, ValueError, KeyError):
                    pass
            if (time.monotonic() - self._armed_at >= self.max_seconds or
                    capture_start is not None and time.monotonic() - capture_start >= self.capture_seconds + 3):
                self.close()
                return

    def result(self):
        try:
            return json.loads((self.directory / "result.json").read_text())
        except FileNotFoundError:
            return None

    def close(self):
        with self._close_lock:
            if self._closed:
                return
            self._closed = True
            self._done.set()
            forced = False
            if self.process is not None and self.process.poll() is None:
                # Interrupt GDB's continue so its Python finally block deletes
                # the hardware watchpoint and sends detach (which resumes QEMU).
                try:
                    self.process.send_signal(signal.SIGINT)
                    try:
                        self.process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        forced = True
                        self.process.kill()
                        self.process.wait(timeout=2)
                except (OSError, subprocess.TimeoutExpired) as error:
                    forced = True
                    self.cleanup.append('GDB process cleanup: ' + str(error)[:200])
            if self._server_owned and self.vm is not None:
                for command in (("gdbserver none", "cont") if forced or not (self.result() or {}).get("detached")
                                else ("gdbserver none",)):
                    try:
                        self.vm.monitor(command)
                    except Exception as error:
                        self.cleanup.append(command + ": " + str(error)[:200])
                self._server_owned = False
            if self._log is not None:
                self._log.close()
                self._log = None
            if self.directory.exists():
                (self.directory / "cleanup.json").write_text(json.dumps({"forced_gdb_exit": forced,
                    "host_done_mono_ns": time.monotonic_ns(), "diagnostics": self.cleanup}, indent=2) + "\n")


class _OfflineFixtures(unittest.TestCase):
    def symbols(self):
        return "\n".join(f"{0xffffffff80001000 + index * 16:016x} {size:016x} b {name}"
                         for index, (name, size) in enumerate(_REQUIRED.items()))

    def test_symbol_validation(self):
        symbols = parse_symbols(self.symbols())
        self.assertEqual(symbols["audio_failed"]["size"], 1)
        for invalid in ("", self.symbols() + "\n" + self.symbols(),
                        self.symbols().replace("0000000000000001 b audio_failed", "0000000000000008 b audio_failed")):
            with self.assertRaises(ValueError):
                parse_symbols(invalid)

    def test_script_quoting_and_read_only_contract(self):
        config = {"directory": "/tmp/a 'quoted' folder", "port": 23456, "symbols": parse_symbols(self.symbols()),
                  "queue_limit": 64, "cpu_limit": 16, "capture_seconds": 12}
        script = make_gdb_script(config)
        self.assertIn("BP_HARDWARE_WATCHPOINT", script)
        self.assertIn("wp_class=gdb.WP_WRITE", script)
        self.assertIn("set may-write-memory off", script)
        self.assertIn("set may-write-registers off", script)
        self.assertNotIn("write_memory(", script)
        self.assertNotIn("set $", script)
        self.assertNotIn("gdb.execute('call", script)
        self.assertNotIn("BP_BREAKPOINT", script)

    def test_fault_watchpoint_ignores_reset_and_latches_true(self):
        import types
        class Breakpoint:
            def __init__(self, *args, **kwargs):
                self.args, self.kwargs = args, kwargs
        fake = types.SimpleNamespace(Breakpoint=Breakpoint, BP_WATCHPOINT=6, WP_WRITE=0, error=RuntimeError)
        # Test the actual GDB stop callback without a target, GDB process or VM.
        start = _GDB_PYTHON.index("class FirstAudioFault")
        stop = _GDB_PYTHON.index("def capture_fault", start)
        state = {"value": 0}
        namespace = {"gdb": fake, "time": time, "CONFIG": {"symbols": {"audio_failed": {"address": 0xffff800000001000}}},
                     "read_uint": lambda name: state["value"]}
        exec(_GDB_PYTHON[start:stop], namespace)
        watch = namespace["FirstAudioFault"]()
        self.assertFalse(watch.stop())
        self.assertFalse(watch.fault)
        self.assertEqual(watch.reset_hits, 1)
        state["value"] = 1
        self.assertTrue(watch.stop())
        self.assertTrue(watch.fault)
        self.assertIsNotNone(watch.hit_mono_ns)

    def test_stopped_old_failure_waits_for_reset_before_capturing(self):
        import types
        class Breakpoint:
            def __init__(self, *args, **kwargs):
                pass
        fake = types.SimpleNamespace(Breakpoint=Breakpoint, BP_WATCHPOINT=6, WP_WRITE=0, error=RuntimeError)
        state = {'value': 1}
        namespace = {'gdb': fake, 'time': time,
                     'CONFIG': {'symbols': {'audio_failed': {'address': 0xffff800000001000}}},
                     'read_uint': lambda name: state['value']}
        start = _GDB_PYTHON.index('class FirstAudioFault')
        stop = _GDB_PYTHON.index('def capture_fault', start)
        exec(_GDB_PYTHON[start:stop], namespace)
        watch = namespace['FirstAudioFault'](initial_failed=True)
        self.assertFalse(watch.seen_false)
        self.assertFalse(watch.stop())
        self.assertFalse(watch.fault)
        state['value'] = 0
        self.assertFalse(watch.stop())
        self.assertTrue(watch.seen_false)
        self.assertEqual(watch.reset_hits, 1)
        state['value'] = 1
        self.assertTrue(watch.stop())
        self.assertTrue(watch.fault)
        self.assertTrue(watch.initial_failed)

    def test_live_frame_register_objects_keep_their_dwarf_layout(self):
        import types
        class Layout:
            code = 1
            sizeof = 192
            def strip_typedefs(self):
                return self
            def target(self):
                return self
            def fields(self):
                return [types.SimpleNamespace(name=name) for name in ('rip', 'rsp', 'rbp', 'rax', 'rflags')]
        class Pointer:
            type = Layout()
            def __init__(self, rip, flags):
                self.values = {'rip': rip, 'rsp': 0xffff800000003000, 'rbp': 0xffff800000003100,
                               'rax': 55, 'rflags': flags}
            def __int__(self):
                return 0xffff800000002000
            def dereference(self):
                return self.values
        class Frame:
            def __init__(self, name, variable, pointer, older=None):
                self.function, self.variable, self.pointer, self.previous = name, variable, pointer, older
            def name(self):
                return self.function
            def pc(self):
                return 0xffffffff80001000
            def read_var(self, name):
                if name != self.variable:
                    raise RuntimeError('wrong parameter name')
                return self.pointer
            def older(self):
                return self.previous
        syscall = Frame('c_syscall_handler', 'regs', Pointer(0x210001, 0x246))
        timer = Frame('timer_handle', 'reg', Pointer(0xffffffff80002000, 0x86), syscall)
        fake = types.SimpleNamespace(newest_frame=lambda: timer, error=RuntimeError, TYPE_CODE_PTR=1)
        namespace = {'gdb': fake, 'check_budget': lambda: None,
                     'kernel_pointer': lambda value: int(value),
                     'CONTEXT_FIELDS': ('rip', 'rsp', 'rbp', 'rax', 'rflags'),
                     'scalar_fields': lambda value, names: {key: int(value[key]) for key in names}}
        start = _GDB_PYTHON.index('def frame_register_objects')
        stop = _GDB_PYTHON.index('class FirstAudioFault', start)
        exec(_GDB_PYTHON[start:stop], namespace)
        frames = namespace['frame_register_objects']()
        self.assertEqual(frames[0]['parameter'], 'reg')
        self.assertEqual(frames[0]['registers']['rip'], 0xffffffff80002000)
        self.assertFalse(frames[0]['registers']['interrupts_enabled'])
        self.assertEqual(frames[1]['parameter'], 'regs')
        self.assertEqual(frames[1]['registers']['rip'], 0x210001)
        self.assertTrue(frames[1]['registers']['interrupts_enabled'])

    def test_raw_stack_is_at_most_two_kib_and_never_crosses_a_page(self):
        import types
        reads = []
        class Inferior:
            def read_memory(self, address, size):
                reads.append((address, size))
                return bytes(size)
        fake = types.SimpleNamespace(selected_inferior=lambda: Inferior(), error=RuntimeError)
        namespace = {'gdb': fake}
        start = _GDB_PYTHON.index('def raw_stack_snapshot')
        stop = _GDB_PYTHON.index('class FirstAudioFault', start)
        exec(_GDB_PYTHON[start:stop], namespace)
        for rsp in (0xffff800000001fc0, 0xffff800000002000, 0x400000fffdf0, -4097):
            result = namespace['raw_stack_snapshot'](rsp)
            address, size = reads[-1]
            self.assertLessEqual(size, 2048)
            self.assertLessEqual((address & 4095) + size, 4096)
            self.assertEqual(len(result['data_hex']), size * 2)

    def test_saved_kernel_stack_uses_owned_syscall_stack_and_bounded_frames(self):
        import types
        base = 0xffff800000100000
        memory = bytearray(4096)
        frames = ((base + 0x300, 0xffffffff80001000), (0, 0xffffffff80002000))
        for position, (next_rbp, retaddr) in zip((0x200, 0x300), frames):
            memory[position:position + 16] = next_rbp.to_bytes(8, 'little') + retaddr.to_bytes(8, 'little')
        reads = []
        class Inferior:
            def read_memory(self, address, size):
                reads.append((address, size))
                return bytes(memory[address - base:address - base + size])
        def pointer(number):
            if number and (number < 0xffff800000000000 or number % 8):
                raise ValueError('invalid pointer')
            return number
        fake = types.SimpleNamespace(selected_inferior=lambda: Inferior(), error=RuntimeError)
        namespace = {'gdb': fake, 'check_budget': lambda: None, 'kernel_pointer': pointer}
        start = _GDB_PYTHON.index('def saved_kernel_stack_snapshot')
        stop = _GDB_PYTHON.index('class FirstAudioFault', start)
        exec(_GDB_PYTHON[start:stop], namespace)
        task = {'status': 4, 'kernel_stack': base, 'syscall_stack': base + 4096,
                'saved_context': {'cs': 8, 'rsp': base + 0x180, 'rbp': base + 0x200}}
        capture = namespace['saved_kernel_stack_snapshot'](task)
        self.assertEqual(capture['stack_kind'], 'syscall_stack')
        self.assertEqual([f['return_address'] for f in capture['frames']],
                         [0xffffffff80001000, 0xffffffff80002000])
        self.assertEqual(capture['walk_end'], 'null frame pointer')
        self.assertLessEqual(capture['raw']['size'], 1024)
        for address, size in reads:
            self.assertLessEqual((address & 4095) + size, 4096)
            self.assertLessEqual(address + size, base + 4096)
        reads.clear()
        task['status'] = 3
        self.assertIn('skipped', namespace['saved_kernel_stack_snapshot'](task))
        self.assertFalse(reads)
        task['status'] = 4
        task['saved_context']['rbp'] = base + 4096 - 8
        capture = namespace['saved_kernel_stack_snapshot'](task)
        self.assertFalse(capture['frames'])
        self.assertIn('boundary', capture['walk_end'])
        task['saved_context']['rbp'] = base + 0x200
        memory[0x200:0x208] = (base + 0x100).to_bytes(8, 'little')
        capture = namespace['saved_kernel_stack_snapshot'](task)
        self.assertEqual(len(capture['frames']), 1)
        self.assertIn('not increasing', capture['walk_end'])

    def test_interrupt_dump_uses_apic_ids_and_records_unavailable(self):
        import tempfile
        import types
        calls = []
        def execute(command, to_string):
            self.assertTrue(to_string)
            calls.append(command)
            return 'No CPU available\n' if command.endswith('19') else 'LVT timer: periodic\n'
        fake = types.SimpleNamespace(execute=execute, error=RuntimeError)
        with tempfile.TemporaryDirectory() as directory:
            namespace = {'gdb': fake, 'check_budget': lambda: None, 'os': os,
                         'CONFIG': {'directory': directory}}
            start = _GDB_PYTHON.index('def interrupt_controller_snapshot')
            stop = _GDB_PYTHON.index('class FirstAudioFault', start)
            exec(_GDB_PYTHON[start:stop], namespace)
            capture = namespace['interrupt_controller_snapshot']([2, 19])
            self.assertEqual(calls, ['monitor info pic', 'monitor info lapic 2', 'monitor info lapic 19'])
            self.assertNotIn('unavailable', capture['local_apics'][0])
            self.assertIn('unavailable', capture['local_apics'][1])
            self.assertIn('monitor info lapic 19', (Path(directory) / 'interrupt-controllers.txt').read_text())

    def test_deadline_cleanup_resumes_vm_and_is_idempotent(self):
        import tempfile
        class Process:
            def __init__(self):
                self.signals = []
                self.killed = False
            def poll(self):
                return None
            def send_signal(self, number):
                self.signals.append(number)
            def wait(self, timeout):
                if not self.killed:
                    raise subprocess.TimeoutExpired('offline-gdb', timeout)
                return -9
            def kill(self):
                self.killed = True
        class VM:
            def __init__(self):
                self.commands = []
            def monitor(self, command):
                self.commands.append(command)
                return ''
        with tempfile.TemporaryDirectory() as directory:
            capture = AudioFaultCapture(directory, __file__, _nm_output=self.symbols())
            capture.vm, capture.process, capture._server_owned = VM(), Process(), True
            capture.close()
            self.assertEqual(capture.process.signals, [signal.SIGINT])
            self.assertTrue(capture.process.killed)
            self.assertEqual(capture.vm.commands, ['gdbserver none', 'cont'])
            self.assertTrue(json.loads((Path(directory) / 'cleanup.json').read_text())['forced_gdb_exit'])
            capture.close()
            self.assertEqual(capture.vm.commands, ['gdbserver none', 'cont'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--prepare", type=Path, help="only emit script/config, without attaching")
    parser.add_argument("--kernel", type=Path, default=ROOT / "out/kernel.krl")
    parser.add_argument("--port", type=int, default=23456)
    args = parser.parse_args()
    if args.self_test:
        unittest.main(argv=[__file__])
    elif args.prepare:
        capture = AudioFaultCapture(args.prepare, args.kernel, port=args.port)
        print(capture.prepare())
    else:
        parser.error("choose --self-test or --prepare; live use is opt-in through AudioFaultCapture.start(vm)")


if __name__ == "__main__":
    main()
