#!/usr/bin/env python3
"""Cold-install, build, test and serve TypeScript; start original Neutrino in XJ380."""
import argparse
import base64
from collections import Counter
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import tarfile
import uuid
from urllib.parse import urlsplit

import run_node_qemu as node
import typescript_http_probe as http

HOME = '/users/runtimeprobe'
SOURCE = node.ROOT / 'resources/nodejs24/typescript'
PROJECT = SOURCE / 'project'


def prepare(stage, token, proxy_url):
    def command(name, value):
        return (f'    {value} > {HOME}/{name}.txt 2> {HOME}/{name}.stderr\n'
                f'    ts_status=$?\n    printf \'%s\\n\' $ts_status > {HOME}/{name}.status\n'
                '    if [ $ts_status != 0 ]; then return $ts_status; fi\n')
    proxy = (f'    export HTTPS_PROXY={shlex.quote(proxy_url)} HTTP_PROXY={shlex.quote(proxy_url)}\n'
             if proxy_url else '')
    script = (
        '    typescript_probe()\n    {\n'
        '    unset HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy NODE_TLS_REJECT_UNAUTHORIZED\n'
        + proxy
        + f'    export npm_config_cache={HOME}/typescript-cache npm_config_update_notifier=false\n'
        + f'    export XJ380_PROBE_SHELL_PID=$$\n'
        + command('typescript-npm-version', 'npm --version')
        + command('typescript-network', 'node ' + ('--use-env-proxy ' if proxy_url else '') +
                  f'/apps/nodejs24/npm-network.js {HOME} {token}')
        + f'    cd {HOME}/typescript-project\n'
        + command('typescript-interfaces', f'node scripts/network-interfaces.cjs {HOME}')
        + command('typescript-ci', 'npm ci --no-audit --no-fund --prefer-online --update-notifier=false '
                  '--fetch-retries=0 --fetch-timeout=30000 --loglevel=http')
        + command('neutrino-help', 'npm run neutrino -- --help')
        + command('typescript-build', 'npm run build')
        + command('typescript-test', 'npm test')
        + command('typescript-probe', f'node scripts/probe.cjs {HOME} {token}')
        + command('neutrino-probe', f'node scripts/neutrino-probe.cjs {HOME} {token}')
        + f'    cd {HOME}\n    }}\n    typescript_probe\n'
        + f'    printf \'%s\\n\' $? > {HOME}/typescript-project.status\n'
        + f'    cd {HOME}\n')
    node.prepare(stage, token, False, before_http=script)
    home = stage / HOME.lstrip('/')
    for name in ('typescript-cache', 'typescript-project', 'neutrino-home'):
        assert not (home / name).exists(), 'acceptance requires a fresh ' + name
    shutil.copytree(PROJECT, home / 'typescript-project')
    assert not (home / 'typescript-project/node_modules').exists()
    assert not (home / 'typescript-project/dist').exists()
    assert not (stage / 'apps/nodejs24/typescript/project/node_modules').exists()


def inspect(evidence, token, task_responses, neutrino_responses):
    home = evidence / 'runtimeprobe'
    names = ('typescript-npm-version', 'typescript-network', 'typescript-interfaces', 'typescript-ci', 'neutrino-help',
             'typescript-build', 'typescript-test', 'typescript-probe', 'neutrino-probe')
    logs = {}
    for name in names:
        logs[name] = {suffix: (home / (name + '.' + suffix)).read_text(errors='replace')
                      for suffix in ('txt', 'stderr', 'status') if (home / (name + '.' + suffix)).is_file()}
    (evidence / 'project-output.json').write_text(json.dumps(logs, ensure_ascii=False, indent=2) + '\n')
    assert (home / 'typescript-project.status').read_text().strip() == '0', logs
    assert all(value.get('status', '').strip() == '0' for value in logs.values()), logs
    assert all(not value['stderr'] for name, value in logs.items() if name != 'typescript-ci'), logs
    assert logs['typescript-npm-version']['txt'].strip() == '11.19.1'
    network = json.loads((home / 'npm-network.json').read_text())
    assert network['token'] == token and network['tlsAuthorized'] is True and network['statusCode'] == 200
    assert network['lookup']['address'] and network['resolve4'], network
    interfaces = json.loads((home / 'network-interfaces.json').read_text())
    assert interfaces['status'] == 'PASS' and interfaces['queries'] == 33
    assert interfaces['baselineFDs'] == interfaces['finalFDs']
    assert 'Neutrino' in logs['neutrino-help']['txt'] and 'Usage:' in logs['neutrino-help']['txt']
    test_output = logs['typescript-test']['txt']
    for label, count in [('tests', 4), ('pass', 4), ('fail', 0), ('cancelled', 0), ('skipped', 0), ('todo', 0)]:
        assert re.search(r'^# ' + label + r' ' + str(count) + r'$', test_output, re.M), test_output
    project = home / 'typescript-project'
    assert (project / 'package-lock.json').read_bytes() == (PROJECT / 'package-lock.json').read_bytes()
    wanted = json.loads((PROJECT / 'package-lock.json').read_text())['packages']
    licenses, checked, neutrino_files = Counter(), [], []
    for relative, package in wanted.items():
        if not relative:
            continue
        assert any('GET 200 ' + package['resolved'] + ' ' in line and '(cache miss)' in line
                   for line in logs['typescript-ci']['stderr'].splitlines()), 'no cold download: ' + relative
        installed = json.loads((project / relative / 'package.json').read_text())
        assert installed['version'] == package['version'], relative
        assert any(item.is_file() and item.name.lower().startswith(('license', 'licence', 'copying'))
                   for item in (project / relative).iterdir()), 'missing package license: ' + relative
        digest = base64.b64decode(package['integrity'].removeprefix('sha512-'), validate=True).hex()
        content = home / 'typescript-cache/_cacache/content-v2/sha512' / digest[:2] / digest[2:4] / digest[4:]
        assert hashlib.sha512(content.read_bytes()).hexdigest() == digest, 'SRI mismatch: ' + relative
        if relative == 'node_modules/@xingjisoft/neutrino':
            with tarfile.open(content) as archive:
                for member in archive.getmembers():
                    if not member.isfile():
                        continue
                    name = member.name.removeprefix('package/')
                    assert not name.startswith('/') and '..' not in Path(name).parts, name
                    original = archive.extractfile(member).read()
                    assert (project / relative / name).read_bytes() == original, 'modified Neutrino file: ' + name
                    neutrino_files.append(name)
        licenses[package['license']] += 1
        checked.append(relative)
    assert len(checked) == 89 and set(licenses) <= {'MIT', 'Apache-2.0', 'ISC', 'BSD-3-Clause'}, licenses
    build_lock = json.loads((SOURCE / 'build-lock.json').read_text())
    emitted = {str(file.relative_to(project / 'dist')): hashlib.sha256(file.read_bytes()).hexdigest()
               for file in sorted((project / 'dist').rglob('*')) if file.is_file()}
    assert emitted == build_lock['dist'], 'guest compiler output differs from pinned host reference'
    service = json.loads((home / 'typescript-service.json').read_text())
    assert service['status'] == 'PASS' and service['token'] == token and service['execArgv'] == [], service
    assert len(service['cycles']) == len(task_responses) == 2
    for cycle, replies in zip(service['cycles'], task_responses):
        assert cycle['retired'] is True and cycle['exit'] == {'code': 0, 'signal': None}
        assert cycle['finalFDs'] == service['baselineFDs'] and len(replies) == 21
        assert cycle['serverPid'] == replies[0]['data']['pid']
    assert len({cycle['serverPid'] for cycle in service['cycles']}) == 2
    persisted = json.loads((home / 'task-data/tasks.json').read_text())
    assert len(persisted['tasks']) == 2 and persisted['nextId'] == 5, persisted
    neutrino = json.loads((home / 'neutrino.json').read_text())
    assert neutrino['status'] == 'PASS' and neutrino['token'] == token and neutrino['execArgv'] == [], neutrino
    assert neutrino['auth'] is True and neutrino['exit'] == {'code': 0, 'signal': None}
    assert neutrino['baselineFDs'] == neutrino['finalFDs']
    assert neutrino['config']['language'] == 'en', neutrino['config']
    assert not (home / 'neutrino-home/background.json').exists(), 'Neutrino service status survived shutdown'
    assert len(neutrino_responses) == 10
    return {'logs': logs, 'network': network, 'interfaces': interfaces, 'dependencies': len(checked), 'licenses': dict(licenses),
            'sri_checked': checked, 'original_neutrino_files_checked': len(neutrino_files),
            'compiled_files': emitted, 'tests': 4,
            'service': service, 'task_http_requests': sum(map(len, task_responses)), 'task_http': task_responses,
            'neutrino': neutrino, 'neutrino_http': neutrino_responses,
            'neutrino_scope': 'original 0.7.0 CLI help and authenticated Web console; no model inference'}


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--cpus', type=int, choices=(1, 4), default=4)
    parser.add_argument('--timeout', type=int, default=3600)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--proxy-url', help='guest HTTP CONNECT proxy; TLS verification remains enabled')
    args = parser.parse_args()
    if args.proxy_url:
        proxy = urlsplit(args.proxy_url)
        if (proxy.scheme != 'http' or not proxy.hostname or proxy.username or proxy.password or proxy.query or
                proxy.fragment or proxy.path not in ('', '/')):
            parser.error('--proxy-url requires an HTTP proxy without credentials, query or path')
    evidence = args.artifact_dir.resolve()
    if evidence.exists():
        parser.error('choose a fresh evidence directory')
    evidence.mkdir(parents=True)
    stage, image = evidence / 'stage', evidence / 'typescript.img'
    token, responses, neutrino_responses = uuid.uuid4().hex, [], []
    assets = json.loads((SOURCE / 'build-lock.json').read_text())['neutrino_assets']
    result = {'status': 'FAIL', 'node': '24.22.3', 'npm': '11.19.1', 'typescript': '5.9.3', 'neutrino': '0.7.0',
              'cpus': args.cpus, 'token': token, 'default_jit': True, 'cold_cache': True, 'single_boot': True,
              'tls_verification': True, 'gui_regression': args.gui_regression, 'proxy_url': args.proxy_url}

    def service(vm, disk, port, run_id, timeout):
        fallback = ('NODE_HTTP_READY ' + token + '\n').encode()
        done = ('NODE_DONE ' + token + '\n').encode()

        def wait(marker, label):
            vm.wait(lambda: disk.find(marker) >= 0 or disk.find(fallback) >= 0 or disk.find(done) >= 0, timeout, label)
            assert disk.find(marker) >= 0, 'guest project failed during ' + label + '; inspect extracted guest output'

        for cycle in range(2):
            wait(f'TYPESCRIPT_READY {token} {cycle}\n'.encode(), 'typescript-service-' + str(cycle))
            responses.append(http.tasks(port, token, cycle, vm.http_source_ports))
            (evidence / 'typescript-http.json').write_text(json.dumps(responses, ensure_ascii=False, indent=2) + '\n')
            print('TYPESCRIPT_HTTP_PASS', args.cpus, cycle, len(responses[-1]), flush=True)
        wait(('TYPESCRIPT_DONE ' + token + '\n').encode(), 'typescript-processes-reaped')
        marker = ('NEUTRINO_READY ' + token + ' ').encode()
        wait(marker, 'neutrino-startup')
        start = disk.find(marker) + len(marker)
        line = disk[start:disk.find(b'\n', start, start + 4096)]
        credential = json.loads(line)
        neutrino_responses.extend(http.neutrino(port, credential, vm.http_source_ports, assets))
        (evidence / 'neutrino-http.json').write_text(json.dumps(neutrino_responses, ensure_ascii=False, indent=2) + '\n')
        wait(('NEUTRINO_DONE ' + token + '\n').encode(), 'neutrino-processes-reaped')
        print('NEUTRINO_HTTP_PASS', args.cpus, len(neutrino_responses), flush=True)
        vm.screenshot('typescript-and-neutrino-complete')

    try:
        prepare(stage, token, args.proxy_url)
        (evidence / 'run-id').write_text(token + '\n')
        lock = node.node_runtime.load_lock()
        result['archive_sha256'] = lock['sha256']
        for key, file in [('kernel_sha256', stage / 'system/kernel.krl'), ('node_sha256', stage / lock['home'] / 'bin/node'),
                          ('project_lock_sha256', PROJECT / 'package-lock.json')]:
            result[key] = node.node_runtime.digest(file)
        spec = importlib.util.spec_from_file_location('typescript_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=1100, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression, service_probe=service)
        finally:
            root = evidence / 'root.img'
            node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)], check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['typescript_project'] = inspect(evidence, token, responses, neutrino_responses)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error)
        raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(result['status'], evidence / 'result.json', result.get('error', ''), flush=True)


if __name__ == '__main__':
    main()
