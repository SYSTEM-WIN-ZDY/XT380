#!/usr/bin/env python3
"""Observe worker_threads and native fs.watch with unchanged Node.js in a disposable XJ380 image."""
import argparse
import importlib.util
import json
from pathlib import Path
import subprocess
import uuid

import run_node_qemu as node


PHASES = ('workers', 'worker-jit', 'watch', 'ipc')


def feature_script(token, phases=PHASES):
    home = '/users/runtimeprobe'
    return ''.join(
        f'    node {"--trace-opt --trace-deopt " if phase == "worker-jit" else ""}'
        f'/apps/nodejs24/development/{"ipc-features.js" if phase == "ipc" else "runtime-features.js"} {phase} {home} {token} '
        f'> {home}/{phase}.txt 2> {home}/{phase}.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/{phase}.status\n'
        for phase in phases)


def inspect(evidence, token, phases=PHASES):
    home = evidence / 'runtimeprobe'
    report = {}
    for phase in phases:
        status = (home / (phase + '.status')).read_text().strip()
        result = json.loads((home / (phase + '.json')).read_text())
        stderr = (home / (phase + '.stderr')).read_text()
        report[phase] = {'exit_status': status, 'stderr': stderr, 'result': result}
        assert status == '0' and not stderr and result['status'] == 'PASS', report[phase]
        assert result['token'] == token and result['runtime'] == 'v24.22.3', result
        assert f'NODE_FEATURE_PASS {phase} {token}' in (home / (phase + '.txt')).read_text().splitlines()
    if 'worker-jit' in phases:
        trace = (home / 'worker-jit.txt').read_text()
        assert any('developmentWorkerHotLoop' in line and 'completed optimizing' in line for line in trace.splitlines()), trace
    return report


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', required=True, type=Path)
    parser.add_argument('--cpus', choices=(1, 4), type=int, default=4)
    parser.add_argument('--timeout', type=int, default=600)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--ipc-only', action='store_true', help='focused diagnostics, not full development acceptance')
    args = parser.parse_args()
    phases = ('ipc',) if args.ipc_only else PHASES
    evidence = args.artifact_dir.resolve()
    if evidence.exists(): parser.error('choose a fresh artifact directory')
    evidence.mkdir(parents=True)
    stage, image = evidence / 'stage', evidence / 'features.img'
    token = uuid.uuid4().hex
    result = {'status': 'FAIL', 'scope': 'runtime features only, not development-project acceptance',
              'token': token, 'cpus': args.cpus, 'default_jit': True}
    try:
        node.prepare(stage, token, False, before_http=feature_script(token, phases))
        (evidence / 'run-id').write_text(token + '\n')
        lock = node.node_runtime.load_lock()
        result['kernel_sha256'] = node.node_runtime.digest(stage / 'system/kernel.krl')
        result['node_sha256'] = node.node_runtime.digest(stage / lock['home'] / 'bin/node')
        spec = importlib.util.spec_from_file_location('feature_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec); spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=706, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression)
        finally:
            root = evidence / 'root.img'; node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)],
                           check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['features'] = inspect(evidence, token, phases)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error); raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(result['status'], str(evidence / 'result.json'), result.get('error', ''), flush=True)


if __name__ == '__main__':
    main()
