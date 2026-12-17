#!/usr/bin/env python3
"""Cold npm ci, offline reinstall and repeated Express lifecycles in one unmodified XJ380 boot."""
import argparse
import base64
from collections import Counter
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import uuid
from urllib.parse import urlsplit

import run_express_qemu as express

npm, node = express.npm, express.node
HOME = '/users/runtimeprobe'


def prepare(stage, token, proxy_url, cycles):
    # All commands run autonomously in the guest shell. No command injection
    # through keyboard timing, preinstalled dependencies or interim reboot.
    def command(name, value):
        return (f'    {value} > {HOME}/{name}.txt 2> {HOME}/{name}.stderr\n'
                f'    ci_status=$?\n    printf \'%s\\n\' $ci_status > {HOME}/{name}.status\n'
                '    if [ $ci_status != 0 ]; then return $ci_status; fi\n')
    ci_flags = '--no-audit --no-fund --update-notifier=false --fetch-retries=0 --fetch-timeout=30000 --loglevel=http'
    script = (
        '    npm_ci_probe()\n    {\n'
        f'    export XJ380_EXPRESS_TOKEN={token} XJ380_EXPRESS_OUTPUT={HOME} PORT=18080\n'
        f'    export XJ380_PROBE_SHELL_PID=$$ npm_config_cache={HOME}/express-cache\n'
        f'    cd {HOME}/express-project\n'
        + command('ci-cold', 'npm ci --prefer-online ' + ci_flags)
        + command('ci-verify-cold', 'npm run verify') +
        '    : > node_modules/.xj380-ci-sentinel\n'
        + command('ci-sentinel', 'test -f node_modules/.xj380-ci-sentinel')
        + command('ci-offline', 'npm ci --offline ' + ci_flags)
        + command('ci-cleanup', 'test ! -e node_modules/.xj380-ci-sentinel')
        + command('ci-verify-offline', 'npm run verify')
        + command('resources-baseline', f'node check-reaped.js {HOME} baseline $$') +
        f'    for ci_cycle in {" ".join(str(i) for i in range(1, cycles + 1))}; do\n'
        f'      export XJ380_EXPRESS_TOKEN={token}-c$ci_cycle XJ380_EXPRESS_OUTPUT={HOME}/cycle-$ci_cycle\n'
        f'      npm run start > {HOME}/cycle-$ci_cycle/start.txt 2> {HOME}/cycle-$ci_cycle/start.stderr\n'
        f'      ci_status=$?\n      printf \'%s\\n\' $ci_status > {HOME}/cycle-$ci_cycle/start.status\n'
        '      if [ $ci_status != 0 ]; then return $ci_status; fi\n'
        f'      node check-reaped.js {HOME} cycle-$ci_cycle $$ '
        f'> {HOME}/cycle-$ci_cycle/reaped.txt 2> {HOME}/cycle-$ci_cycle/reaped.stderr\n'
        f'      ci_status=$?\n      printf \'%s\\n\' $ci_status > {HOME}/cycle-$ci_cycle/reaped.status\n'
        '      if [ $ci_status != 0 ]; then return $ci_status; fi\n'
        f'      printf \'CI_CYCLE_%s %s\\n\' DONE "$XJ380_EXPRESS_TOKEN" > {HOME}/cycle-$ci_cycle/done.txt\n'
        '    done\n    }\n    npm_ci_probe\n'
        f'    printf \'%s\\n\' $? > {HOME}/ci-project.status\n'
        f'    cd {HOME}\n'
    )
    npm.prepare(stage, token, False, proxy_url, before_http=script)
    home = stage / HOME.lstrip('/')
    assert not (home / 'express-cache').exists(), 'cold CI requires a separate empty cache'
    project = home / 'express-project'
    assert not project.exists(), 'cold CI requires a fresh project'
    shutil.copytree(express.PROJECT, project)
    assert not (project / 'node_modules').exists()
    assert not (project / 'public/large.txt').exists()
    for cycle in range(1, cycles + 1):
        (home / ('cycle-' + str(cycle))).mkdir()


def output(directory, name):
    result = {suffix: (directory / (name + '.' + suffix)).read_text(errors='replace')
              for suffix in ('txt', 'stderr', 'status') if (directory / (name + '.' + suffix)).is_file()}
    assert result.get('status', '').strip() == '0', (str(directory / name), result)
    return result


def inspect(evidence, token, responses, cycles, extra_requests):
    home = evidence / 'runtimeprobe'
    logs = {name: output(home, name) for name in
            ('ci-cold', 'ci-verify-cold', 'ci-sentinel', 'ci-offline', 'ci-cleanup', 'ci-verify-offline', 'resources-baseline')}
    assert (home / 'ci-project.status').read_text().strip() == '0', 'incomplete project lifecycle sequence'
    for name in ('ci-verify-cold', 'ci-verify-offline', 'ci-sentinel', 'ci-cleanup', 'resources-baseline'):
        assert not logs[name]['stderr'], (name, logs[name])
    project = home / 'express-project'
    assert not (project / 'node_modules/.xj380-ci-sentinel').exists(), 'npm ci did not clean node_modules'
    assert (project / 'package-lock.json').read_bytes() == (express.PROJECT / 'package-lock.json').read_bytes(), \
        'npm ci modified the exact pinned lockfile'
    wanted = json.loads((express.PROJECT / 'package-lock.json').read_text())['packages']
    dependencies = json.loads((project / 'dependencies.json').read_text())
    assert dependencies['token'] == token and dependencies['runtime'] == 'v24.22.3', dependencies
    assert set(dependencies['packages']) == set(wanted) - {''}, dependencies
    sri_checked = []
    for relative, package in wanted.items():
        if not relative:
            continue
        assert any('GET 200 ' + package['resolved'] + ' ' in line and '(cache miss)' in line
                   for line in logs['ci-cold']['stderr'].splitlines()), 'no cold fetch: ' + relative
        actual = json.loads((project / relative / 'package.json').read_text())
        assert actual['version'] == package['version'], relative
        assert dependencies['packages'][relative]['integrity'] == package['integrity'], relative
        assert any(item.is_file() and item.name.lower().startswith(('license', 'licence', 'copying'))
                   for item in (project / relative).iterdir()), 'missing package license: ' + relative
        digest = base64.b64decode(package['integrity'].removeprefix('sha512-'), validate=True).hex()
        content = home / 'express-cache/_cacache/content-v2/sha512' / digest[:2] / digest[2:4] / digest[4:]
        assert hashlib.sha512(content.read_bytes()).hexdigest() == digest, 'cache SRI mismatch: ' + relative
        sri_checked.append(relative)
    assert 'cache miss' not in logs['ci-offline']['stderr'], 'offline reinstall fetched uncached content'
    for name in ('ci-verify-cold', 'ci-verify-offline'):
        assert f'EXPRESS_DEPENDENCIES_PASS {token} packages={len(wanted) - 1}' in logs[name]['txt'].splitlines()
    assert (project / 'lifecycle.txt').read_text().splitlines() == ['prestart', 'poststart'] * cycles
    baseline = json.loads((home / 'resources-baseline.json').read_text())
    assert baseline['token'] == token and baseline['label'] == 'baseline', baseline
    cycle_results = []
    retired = set()
    expected = 19 + extra_requests
    for cycle in range(1, cycles + 1):
        label, nonce = 'cycle-' + str(cycle), token + '-c' + str(cycle)
        directory = home / label
        start, reaped = output(directory, 'start'), output(directory, 'reaped')
        assert not start['stderr'] and not reaped['stderr'], (start, reaped)
        for event in ('prestart', 'poststart'):
            assert 'CASE_PASS express-' + event in start['txt'].splitlines(), start
        assert f'EXPRESS_HTTP_PASS {nonce} requests={expected}' in start['txt'].splitlines(), start
        assert (directory / 'done.txt').read_text() == 'CI_CYCLE_DONE ' + nonce + '\n'
        server = json.loads((directory / 'express-server.json').read_text())
        assert server['token'] == nonce and server['closed'] is True and server['requests'] == expected, server
        assert server['runtime'] == 'v24.22.3' and server['express'] == '5.3.0', server
        assert server['execArgv'] == [] and server['computed'] == -296967296, server
        assert not server['responseErrors'], server
        replies = responses[cycle - 1]
        assert len(replies) == expected and sorted(r['index'] for r in replies) == list(range(1, expected + 1))
        assert Counter((r['method'], r['path'], r['status']) for r in replies) == Counter(express.expected_requests(extra_requests))
        assert all(r['headers']['x-xj380-token'] == nonce for r in replies)
        completed = [(r['index'], r['method'], r['path'], r['status']) for r in server['completed']]
        assert len(completed) == expected and set(completed) == {
            (r['index'], r['method'], r['path'], r['status']) for r in replies}, server
        assert len(server['closedResponses']) == expected and all(
            r['finished'] and r['ended'] for r in server['closedResponses']), server
        resources = json.loads((home / ('resources-' + label + '.json')).read_text())
        assert resources['token'] == token and resources['label'] == label, resources
        assert resources['parentPid'] == baseline['parentPid'] and resources['parentFDs'] == baseline['parentFDs'], resources
        assert len(resources['retired']) >= 2 and resources['retired'] == server['ancestors'], resources
        assert server['pid'] == resources['retired'][0] and not retired.intersection(resources['retired']), resources
        retired.update(resources['retired'])
        assert resources['freePhysicalKiB'] > 0, resources
        assert json.loads((directory / 'express-body.json').read_text()) == {
            'message': 'Express 中文', 'values': [1, 2, 3], 'nonce': nonce}
        cycle_results.append({'server': server, 'resources': resources, 'output': {'start': start, 'reaped': reaped},
                              'http_responses': replies})
    assert (project / 'public/large.txt').read_bytes() == express.LARGE_CONTENT
    samples = [baseline['freePhysicalKiB'], *(c['resources']['freePhysicalKiB'] for c in cycle_results)]
    return {'dependency_count': len(wanted) - 1, 'sri_checked': sri_checked, 'logs': logs, 'baseline': baseline,
            'cycles': cycle_results, 'http_requests': expected * cycles,
            'physical_free_kib': samples, 'physical_free_delta_kib': [b - a for a, b in zip(samples, samples[1:])],
            'memory_limit': 'observations only; finite lifecycles do not establish absence of memory leaks'}


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--cpus', type=int, choices=(1, 4), default=4)
    parser.add_argument('--timeout', type=int, default=3000)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--cycles', type=int, choices=range(3, 11), default=3)
    parser.add_argument('--extra-requests', type=int, default=64)
    parser.add_argument('--proxy-url', help='guest HTTP CONNECT proxy; TLS verification remains enabled')
    args = parser.parse_args()
    if not 16 <= args.extra_requests <= 1024:
        parser.error('--extra-requests must be between 16 and 1024')
    if args.proxy_url:
        proxy = urlsplit(args.proxy_url)
        if (proxy.scheme != 'http' or not proxy.hostname or proxy.username or proxy.password or proxy.query or
                proxy.fragment or proxy.path not in ('', '/')):
            parser.error('--proxy-url requires an HTTP proxy without credentials, query or path')
    evidence = args.artifact_dir.resolve()
    if evidence.exists():
        parser.error('choose a fresh evidence directory')
    evidence.mkdir(parents=True)
    stage, image = evidence / 'stage', evidence / 'npm-project.img'
    token = uuid.uuid4().hex
    responses = [[] for _ in range(args.cycles)]
    result = {'status': 'FAIL', 'token': token, 'cpus': args.cpus, 'node': '24.22.3', 'npm': '11.19.1',
              'express': '5.3.0', 'default_jit': True, 'single_boot': True, 'cold_cache': True,
              'offline_reinstall': True, 'cycles': args.cycles, 'extra_requests_per_cycle': args.extra_requests,
              'gui_regression': args.gui_regression, 'proxy_url': args.proxy_url}

    def service(vm, disk, port, run_id, timeout):
        fallback = ('NODE_HTTP_READY ' + run_id + '\n').encode()
        done = ('NODE_DONE ' + run_id + '\n').encode()
        for cycle in range(1, args.cycles + 1):
            nonce = run_id + '-c' + str(cycle)
            ready = ('EXPRESS_READY ' + nonce + '\n').encode()
            vm.wait(lambda: disk.find(ready) >= 0 or disk.find(fallback) >= 0 or disk.find(done) >= 0,
                    timeout, 'ci-install-and-cycle-' + str(cycle))
            assert disk.find(ready) >= 0, 'guest CI/lifecycle failed before cycle ' + str(cycle) + '; inspect guest output'
            def save(replies):
                (evidence / ('cycle-' + str(cycle) + '-responses.json')).write_text(
                    json.dumps(replies, ensure_ascii=False, indent=2) + '\n')
            express.probe(port, nonce, responses[cycle - 1], save, extra_requests=args.extra_requests,
                          source_ports=vm.http_source_ports)
            marker = ('CI_CYCLE_DONE ' + nonce + '\n').encode()
            vm.wait(lambda: disk.find(marker) >= 0 or disk.find(fallback) >= 0 or disk.find(done) >= 0,
                    timeout, 'cycle-' + str(cycle) + '-reaped')
            assert disk.find(marker) >= 0, 'guest process/FD checks failed after cycle ' + str(cycle)
            vm.screenshot('ci-cycle-' + str(cycle) + '-complete')
            print('CI_CYCLE_PASS', args.cpus, cycle, flush=True)
    try:
        prepare(stage, token, args.proxy_url, args.cycles)
        (evidence / 'run-id').write_text(token + '\n')
        lock = node.node_runtime.load_lock()
        result['archive_sha256'] = lock['sha256']
        result['kernel_sha256'] = node.node_runtime.digest(stage / 'system/kernel.krl')
        result['node_sha256'] = node.node_runtime.digest(stage / lock['home'] / 'bin/node')
        result['project_lock_sha256'] = node.node_runtime.digest(express.PROJECT / 'package-lock.json')
        spec = importlib.util.spec_from_file_location('ci_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=706, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression,
                                service_probe=service)
        finally:
            root = evidence / 'root.img'
            node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)],
                           check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['npm_regression'] = npm.inspect(evidence, token)
        result['project_acceptance'] = inspect(evidence, token, responses, args.cycles, args.extra_requests)
        ports = json.loads((evidence / 'boot/http-source-ports.json').read_text())
        assert len(ports) == len(set(ports)) == (19 + args.extra_requests) * args.cycles + 9, ports
        result['distinct_host_tcp_source_ports'] = len(ports)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error)
        raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(json.dumps({key: result[key] for key in ('status', 'cpus', 'error') if key in result}),
              str(evidence / 'result.json'), flush=True)


if __name__ == '__main__':
    main()
