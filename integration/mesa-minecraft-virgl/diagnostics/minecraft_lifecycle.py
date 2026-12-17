# SPDX-License-Identifier: Apache-2.0
"""Verify the exit_group record for the single Java process under test."""
import re


JVM_GROUP_NAMES = ('java', 'Client Shutdown', 'Logging-Cleaner', 'VM Periodic Tas',
                   'pool-1-thread-1', 'DestroyJavaVM', 'StreamCloser', 'Frame time writ')
GROUP_EXIT = re.compile(
    r'(?m)^task: Process (' + '|'.join(map(re.escape, JVM_GROUP_NAMES)) + r') exit with code (-?\d+)\.$')


def java_group_exit(serial):
    # On the pinned kernels, PR_SET_NAME can rename the shared process record
    # from any Java thread. sys_exit and exit_group have distinct log prefixes.
    launches = list(re.finditer(r'(?m)^execve process name :java\s*$', serial))
    if len(launches) != 1:
        return None
    tail = serial[launches[0].end():]
    exits = GROUP_EXIT.findall(tail)
    if len(exits) != 1:
        return None
    name, code = exits[0]
    return name, int(code)


def java_exit_observed(serial):
    observed = java_group_exit(serial)
    if observed is None or observed[1] != 0:
        return False
    name = observed[0]
    if name == 'java':
        return True
    after_launch = serial.split('execve process name :java', 1)[1]
    frame_output = re.search(
        r'(?m)^\[xapi-serial task=wayland [^\n]*?\] WAYLAND_WINDOW_FRAMES surface=\d+ frames=[1-9]\d*\b',
        after_launch)
    matching_thread_exit = re.search(
        rf'(?m)^sys_exit: Thread {re.escape(name)} exit with code 0\.$', after_launch)
    return bool(frame_output and matching_thread_exit)
