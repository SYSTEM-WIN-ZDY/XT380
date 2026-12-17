#!/usr/bin/env python3
"""Cold-install unchanged Express/nodemon, accept eight native-watch reloads in one XJ380 boot."""
import argparse
import base64
import concurrent.futures
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import uuid
from urllib.parse import urlsplit

import run_npm_project_qemu as ci
import run_node_features_qemu as features
import qemu_http_client

node, npm = ci.node, ci.npm
HOME = '/users/runtimeprobe'
PROJECT = node.ROOT / 'resources/nodejs24/development/project'
OPERATIONS = ['initial', 'write-unicode', 'atomic-replace', 'create-file', 'rename-file', 'delete-file',
              'create-nested-file', 'rename-nested-file', 'delete-nested-file']


def expected(generation):
    files = ['message.js', 'nested/base.js']
    extra = {3: 'extra.js', 4: 'renamed.js', 6: 'nested/extra.js', 7: 'nested/renamed.js'}
    if generation in extra:
        files.append(extra[generation])
    return {'revision': min(generation, 2), 'message': 'initial' if generation == 0 else
            '文件监听与自动重启' if generation == 1 else 'atomic replacement', 'files': sorted(files)}


def request(port, token, generation, index, source_ports):
    connection = qemu_http_client.connection(port, 60, source_ports)
    method, target = ('POST', f'/advance?token={token}&generation={generation}') if index == 8 else \
                     ('GET', '/health?request=' + str(index))
    try:
        connection.request(method, target, headers={'Connection': 'close'})
        response = connection.getresponse()
        data = json.loads(response.read())
        assert response.status == 200 and response.getheader('x-xj380-token') == token, data
        assert data['token'] == token and data['generation'] == generation, data
        if index < 8:
            assert {key: data[key] for key in expected(generation)} == expected(generation), data
            assert data['execArgv'] == [] and data['runtime'] == 'v24.22.3' and data['express'] == '5.3.0', data
            assert data['worker']['computed'] == -296967296 and data['worker']['pid'] == data['pid'], data
        return {'method': method, 'url': target, 'status': response.status, 'data': data}
    finally:
        connection.close()


def probe_generation(port, token, generation, source_ports):
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as workers:
        replies = list(workers.map(lambda index: request(port, token, generation, index, source_ports), range(8)))
    assert len({reply['data']['pid'] for reply in replies}) == 1
    replies.append(request(port, token, generation, 8, source_ports))
    assert len({reply['data']['pid'] for reply in replies}) == 1
    return replies


def prepare(stage, token, proxy_url):
    def command(name, value):
        return (f'    {value} > {HOME}/{name}.txt 2> {HOME}/{name}.stderr\n'
                f'    dev_status=$?\n    printf \'%s\\n\' $dev_status > {HOME}/{name}.status\n'
                '    if [ $dev_status != 0 ]; then return $dev_status; fi\n')
    script = features.feature_script(token) + (
        '    development_probe()\n    {\n'
        f'    export XJ380_DEV_TOKEN={token} XJ380_PROBE_SHELL_PID=$$ PORT=18080\n'
        f'    export npm_config_cache={HOME}/development-cache\n'
        f'    cd {HOME}/development-project\n'
        + command('development-ci', 'npm ci --no-audit --no-fund --prefer-online --update-notifier=false '
                  '--fetch-retries=0 --fetch-timeout=30000 --loglevel=http')
        + command('development-verify', 'npm run verify')
        + command('development-probe', f'node probe.js {HOME} {token}')
        + f'    cd {HOME}\n    }}\n    development_probe\n'
        + f'    printf \'%s\\n\' $? > {HOME}/development-project.status\n'
        + f'    cd {HOME}\n')
    npm.prepare(stage, token, False, proxy_url, before_http=script)
    home = stage / HOME.lstrip('/')
    assert not (home / 'development-cache').exists()
    assert not (home / 'development-project').exists()
    shutil.copytree(PROJECT, home / 'development-project')
    assert not (home / 'development-project/node_modules').exists()
    assert not (stage / 'apps/nodejs24/development/project/node_modules').exists()


def inspect(evidence, token, responses):
    home = evidence / 'runtimeprobe'
    assert (home / 'development-project.status').read_text().strip() == '0'
    logs = {name: ci.output(home, name) for name in ('development-ci', 'development-verify', 'development-probe')}
    assert not logs['development-verify']['stderr'] and not logs['development-probe']['stderr'], logs
    assert f'DEVELOPMENT_DEPENDENCIES_PASS {token} packages=91' in logs['development-verify']['txt'].splitlines()
    assert f'DEVELOPMENT_PASS {token} restarts=8' in logs['development-probe']['txt'].splitlines()
    project = home / 'development-project'
    wanted = json.loads((PROJECT / 'package-lock.json').read_text())
    assert json.loads((project / 'package-lock.json').read_text()) == wanted, 'lockfile changed'
    checked = []
    for relative, package in wanted['packages'].items():
        if not relative or package.get('os') and 'linux' not in package['os']:
            continue
        assert any('GET 200 ' + package['resolved'] + ' ' in line and '(cache miss)' in line
                   for line in logs['development-ci']['stderr'].splitlines()), 'missing cold download: ' + relative
        assert json.loads((project / relative / 'package.json').read_text())['version'] == package['version']
        assert any(p.name.lower().startswith(('license', 'licence', 'copying')) for p in (project / relative).iterdir())
        digest = base64.b64decode(package['integrity'].removeprefix('sha512-'), validate=True).hex()
        content = home / 'development-cache/_cacache/content-v2/sha512' / digest[:2] / digest[2:4] / digest[4:]
        assert hashlib.sha512(content.read_bytes()).hexdigest() == digest, 'SRI mismatch: ' + relative
        checked.append(relative)
    assert len(checked) == 91
    report = json.loads((home / 'development.json').read_text())
    assert report['status'] == 'PASS' and report['token'] == token and report['usePolling'] is False, report
    assert len(report['generations']) == 9 and len(responses) == 9
    pids = []
    for generation, item in enumerate(report['generations']):
        assert item['operation'] == OPERATIONS[generation]
        server = json.loads((home / f'server-{generation}.json').read_text())
        assert server['closed'] is True and server['token'] == token and server['generation'] == generation
        assert len(server['requests']) == 9 and len(responses[generation]) == 9, server
        assert server['pid'] == item['pid'] == responses[generation][0]['data']['pid']
        assert {key: server[key] for key in expected(generation)} == expected(generation), server
        assert server['execArgv'] == [] and server['runtime'] == 'v24.22.3'
        pids.append(server['pid'])
    assert len(set(pids)) == 9 and set(pids).issubset(report['retired'])
    samples = [item['resources']['freePhysicalKiB'] for item in report['generations']]
    return {'dependencies': len(checked), 'sri_checked': checked, 'logs': logs, 'controller': report,
            'server_pids': pids, 'http_requests': sum(map(len, responses)), 'http_responses': responses,
            'physical_free_kib': samples, 'final_physical_free_kib': report['finalResources']['freePhysicalKiB'],
            'memory_limit': 'finite observations; not proof that all memory leaks are absent'}


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', required=True, type=Path)
    parser.add_argument('--cpus', type=int, choices=(1, 4), default=4)
    parser.add_argument('--timeout', type=int, default=1800)
    parser.add_argument('--proxy-url')
    parser.add_argument('--gui-regression', action='store_true')
    args = parser.parse_args()
    if args.proxy_url:
        proxy = urlsplit(args.proxy_url)
        if proxy.scheme != 'http' or not proxy.hostname or proxy.username or proxy.password or proxy.query or proxy.fragment:
            parser.error('HTTP proxy must have no credentials, query or fragment')
    evidence = args.artifact_dir.resolve()
    if evidence.exists():
        parser.error('choose a fresh evidence directory')
    evidence.mkdir(parents=True)
    token, responses = uuid.uuid4().hex, []
    stage, image = evidence / 'stage', evidence / 'development.img'
    result = {'status': 'FAIL', 'token': token, 'cpus': args.cpus, 'node': '24.22.3', 'npm': '11.19.1',
              'express': '5.3.0', 'nodemon': '3.1.14', 'default_jit': True, 'cold_cache': True, 'single_boot': True,
              'native_watch': True, 'restarts': 8, 'gui_regression': args.gui_regression, 'proxy_url': args.proxy_url}

    def service(vm, disk, port, run_id, timeout):
        fallback = ('NODE_HTTP_READY ' + token + '\n').encode()
        for generation in range(9):
            marker = f'DEV_READY {token} {generation}\n'.encode()
            vm.wait(lambda: disk.find(marker) >= 0 or disk.find(fallback) >= 0, timeout, f'development-generation-{generation}')
            assert disk.find(marker) >= 0, 'guest development failed before generation ' + str(generation)
            replies = probe_generation(port, token, generation, vm.http_source_ports)
            responses.append(replies)
            (evidence / 'http-responses.json').write_text(json.dumps(responses, ensure_ascii=False, indent=2) + '\n')
            print('DEVELOPMENT_GENERATION_PASS', args.cpus, generation, OPERATIONS[generation], replies[0]['data']['pid'], flush=True)
        marker = ('DEV_DONE ' + token + '\n').encode()
        vm.wait(lambda: disk.find(marker) >= 0 or disk.find(fallback) >= 0, timeout, 'development-process-tree-reaped')
        assert disk.find(marker) >= 0, 'guest development resource/exit checks failed'
        vm.screenshot('development-reloads-complete')
    try:
        prepare(stage, token, args.proxy_url)
        (evidence / 'run-id').write_text(token + '\n')
        lock = node.node_runtime.load_lock()
        for key, file in [('kernel_sha256', stage / 'system/kernel.krl'), ('node_sha256', stage / lock['home'] / 'bin/node'),
                          ('project_lock_sha256', PROJECT / 'package-lock.json')]:
            result[key] = node.node_runtime.digest(file)
        spec = importlib.util.spec_from_file_location('development_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec); spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=850, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression, service_probe=service)
        finally:
            root = evidence / 'root.img'; node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)], check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['npm_regression'] = npm.inspect(evidence, token)
        result['features'] = features.inspect(evidence, token)
        result['development'] = inspect(evidence, token, responses)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error); raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(result['status'], evidence / 'result.json', result.get('error', ''), flush=True)


if __name__ == '__main__':
    main()
