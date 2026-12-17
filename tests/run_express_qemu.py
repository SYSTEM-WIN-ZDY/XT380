#!/usr/bin/env python3
"""Install the pinned Express project in XJ380, start it through npm and exercise real HTTP requests."""
import argparse
from collections import Counter
import concurrent.futures
import hashlib
import http.client
import importlib.util
import json
from pathlib import Path
import shutil
import subprocess
import uuid
from urllib.parse import urlsplit

import run_npm_qemu as npm

node = npm.node
PROJECT = node.ROOT / 'resources/nodejs24/express'
LARGE_CONTENT = b'0123456789abcdef\n' * 8192


def expected_requests(extra_requests=0):
    routed = [('GET', '/api/items/item-' + str(i) + '?q=hello%20%E4%B8%AD%E6%96%87', 200) for i in range(8)]
    return [('GET', '/health', 200), *routed, ('POST', '/api/echo', 201),
            ('GET', '/assets/hello.txt', 200), ('HEAD', '/assets/hello.txt', 200),
            ('GET', '/assets/hello.txt', 304), ('GET', '/assets/hello.txt', 206),
            ('GET', '/assets/large.txt', 200), ('GET', '/api/error', 418),
            ('POST', '/api/echo', 400), ('GET', '/missing', 404),
            *(('GET', '/api/items/load-' + str(i) + '?q=load%20' + str(i), 200)
              for i in range(extra_requests)), ('POST', '/shutdown', 200)]


def prepare(stage, token, reuse, proxy_url):
    home = '/users/runtimeprobe'
    script = (
        f'    export XJ380_EXPRESS_TOKEN={token} XJ380_EXPRESS_OUTPUT={home} PORT=18080\n'
        f'    export npm_config_cache={home}/express-cache\n'
        f'    node /apps/nodejs24/express/environment.js {home} {token} '
        f'> {home}/express-environment.txt 2> {home}/express-environment.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/express-environment.status\n'
        f'    cd {home}/express-project\n'
        '    npm install --no-audit --no-fund --prefer-online --update-notifier=false '
        '--fetch-retries=0 --fetch-timeout=30000 --loglevel=http '
        f'> {home}/express-install.txt 2> {home}/express-install.stderr\n'
        '    express_install_status=$?\n'
        f'    printf \'%s\\n\' $express_install_status > {home}/express-install.status\n'
        '    if [ $express_install_status = 0 ]; then\n'
        f'      npm --update-notifier=false run verify > {home}/express-verify.txt 2> {home}/express-verify.stderr\n'
        '      express_verify_status=$?\n'
        f'      printf \'%s\\n\' $express_verify_status > {home}/express-verify.status\n'
        '      if [ $express_verify_status = 0 ]; then\n'
        f'        npm --update-notifier=false run start > {home}/express-start.txt 2> {home}/express-start.stderr\n'
        f'        printf \'%s\\n\' $? > {home}/express-start.status\n'
        '      fi\n'
        '    fi\n'
        f'    cd {home}\n'
    )
    npm.prepare(stage, token, reuse, proxy_url, before_http=script)
    guest_home = stage / home.lstrip('/')
    assert not (guest_home / 'express-cache').exists(), 'Express requires a separate empty npm cache'
    project = guest_home / 'express-project'
    assert not project.exists(), 'Express requires a fresh project'
    shutil.copytree(PROJECT, project)
    assert not (project / 'node_modules').exists()
    assert not (project / 'public/large.txt').exists(), 'large static file must be created by guest prestart'


def exchange(port, token, method, path, body=None, headers=None, source_ports=None):
    connection = node.qemu_http_client.connection(port, 40, source_ports)
    peer = None
    try:
        request_headers = {'Connection': 'close', **(headers or {})}
        if isinstance(body, dict):
            body = json.dumps(body, ensure_ascii=False, separators=(',', ':')).encode()
            request_headers['Content-Type'] = 'application/json'
        connection.request(method, path, body=body, headers=request_headers)
        # Keep the TCP endpoint alive after HTTPResponse consumes Content-Length.
        # Otherwise its file close sends FIN before a slow guest file stream
        # reaches EOF, which legitimately aborts ServerResponse before 'finish'.
        peer = connection.sock.dup()
        response = connection.getresponse()
        data = response.read()
        if response.will_close:
            assert peer.recv(1) == b'', 'server sent trailing data after its HTTP response'
        received = {name.lower(): value for name, value in response.getheaders()}
        assert received.get('x-xj380-token') == token, received
        record = {'method': method, 'path': path, 'status': response.status, 'headers': received,
                  'index': int(received['x-xj380-request']), 'size': len(data),
                  'sha256': hashlib.sha256(data).hexdigest()}
        if 'application/json' in received.get('content-type', ''):
            record['json'] = json.loads(data)
            assert record['json']['token'] == token, record
        return record, data
    finally:
        connection.close()
        if peer:
            peer.close()


def probe(port, token, replies=None, save=None, extra_requests=0, source_ports=None):
    if replies is None:
        replies = []
    def remember(record):
        replies.append(record)
        if save:
            save(replies)
    def request(method, path, body=None, headers=None):
        record, data = exchange(port, token, method, path, body, headers, source_ports)
        remember(record)
        return record, data
    health, _ = request('GET', '/health')
    assert health['status'] == 200 and health['json'] == {
        'token': token, 'runtime': 'v24.22.3', 'express': '5.3.0', 'lifecycle': 'start',
        'execArgv': [], 'computed': -296967296}, health
    paths = ['/api/items/item-' + str(index) + '?q=hello%20%E4%B8%AD%E6%96%87' for index in range(8)]
    with concurrent.futures.ThreadPoolExecutor(max_workers=4) as workers:
        routed = {workers.submit(exchange, port, token, 'GET', path, source_ports=source_ports): index
                  for index, path in enumerate(paths)}
        for future in concurrent.futures.as_completed(routed):
            index, (record, _) = routed[future], future.result()
            assert record['status'] == 200 and record['json']['id'] == 'item-' + str(index), record
            assert record['json']['query'] == 'hello 中文' and record['json']['index'] == record['index'], record
            remember(record)
    payload = {'message': 'Express 中文', 'values': [1, 2, 3], 'nonce': token}
    echoed, _ = request('POST', '/api/echo', payload)
    encoded = (json.dumps(payload, ensure_ascii=False, separators=(',', ':')) + '\n').encode()
    assert echoed['status'] == 201 and echoed['json']['body'] == payload, echoed
    assert echoed['json']['sha256'] == hashlib.sha256(encoded).hexdigest(), echoed
    static, data = request('GET', '/assets/hello.txt')
    expected = (PROJECT / 'public/hello.txt').read_bytes()
    assert static['status'] == 200 and data == expected, static
    assert static['headers'].get('etag') and static['headers'].get('last-modified'), static
    head, data = request('HEAD', '/assets/hello.txt')
    assert head['status'] == 200 and not data and int(head['headers']['content-length']) == len(expected), head
    cached, data = request('GET', '/assets/hello.txt', headers={'If-None-Match': static['headers']['etag']})
    assert cached['status'] == 304 and not data, cached
    ranged, data = request('GET', '/assets/hello.txt', headers={'Range': 'bytes=0-6'})
    assert ranged['status'] == 206 and data == expected[:7], ranged
    assert ranged['headers']['content-range'] == 'bytes 0-6/' + str(len(expected)), ranged
    large, data = request('GET', '/assets/large.txt')
    assert large['status'] == 200 and data == LARGE_CONTENT, large
    failed, _ = request('GET', '/api/error')
    assert failed['status'] == 418 and failed['json']['error'] == 'expected-async-error', failed
    malformed, _ = request('POST', '/api/echo', b'{"broken":', {'Content-Type': 'application/json'})
    assert malformed['status'] == 400 and malformed['json']['error'] == 'invalid-json', malformed
    missing, _ = request('GET', '/missing')
    assert missing['status'] == 404 and missing['json']['error'] == 'not-found', missing
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as workers:
        loaded = {workers.submit(exchange, port, token, 'GET',
                                 '/api/items/load-' + str(i) + '?q=load%20' + str(i), source_ports=source_ports): i
                  for i in range(extra_requests)}
        for future in concurrent.futures.as_completed(loaded):
            index, (record, _) = loaded[future], future.result()
            assert record['status'] == 200 and record['json']['id'] == 'load-' + str(index), record
            assert record['json']['query'] == 'load ' + str(index) and record['json']['index'] == record['index'], record
            remember(record)
    closed, _ = request('POST', '/shutdown', headers={'X-XJ380-Probe': token})
    assert closed['status'] == 200 and closed['json']['shutdown'] is True, closed
    assert len(replies) == 19 + extra_requests
    return replies


def inspect(evidence, token, replies):
    home = evidence / 'runtimeprobe'
    output = {name: {suffix: (home / (name + '.' + suffix)).read_text(errors='replace')
                     for suffix in ('txt', 'stderr', 'status') if (home / (name + '.' + suffix)).exists()}
              for name in ('express-environment', 'express-install', 'express-verify', 'express-start')}
    (evidence / 'express-output.json').write_text(json.dumps(output, indent=2) + '\n')
    assert all(item.get('status', '').strip() == '0' for item in output.values()), output
    assert all(not output[name]['stderr'] for name in ('express-environment', 'express-verify', 'express-start')), output
    environment = json.loads((home / 'express-environment.json').read_text())
    assert environment['expected'] == environment['token'] == environment['spreadToken'] == token, environment
    assert environment['titlePreservesEnvironment'] is True and environment['output'] == '/users/runtimeprobe', environment
    assert environment['zeroWrites'] is True and (home / 'express-zero.txt').read_bytes() == b'', environment
    project = home / 'express-project'
    wanted = json.loads((PROJECT / 'package-lock.json').read_text())['packages']
    lock = json.loads((project / 'package-lock.json').read_text())['packages']
    assert set(lock) == set(wanted), 'installed lockfile changed the pinned graph'
    dependencies = json.loads((project / 'dependencies.json').read_text())
    assert dependencies['token'] == token and dependencies['runtime'] == 'v24.22.3', dependencies
    assert set(dependencies['packages']) == set(wanted) - {''}, dependencies
    fetches = output['express-install']['stderr'].splitlines()
    for relative, package in wanted.items():
        if not relative:
            continue
        for name in ('version', 'resolved', 'integrity', 'dependencies'):
            assert lock[relative].get(name) == package.get(name), (relative, name)
        assert any('GET 200 ' + package['resolved'] + ' ' in line and '(cache miss)' in line for line in fetches), relative
        actual = json.loads((project / relative / 'package.json').read_text())
        assert actual['version'] == package['version'], relative
        assert any(path.is_file() and path.name.lower().startswith(('license', 'licence', 'copying'))
                   for path in (project / relative).iterdir()), 'missing package license: ' + relative
        assert dependencies['packages'][relative]['version'] == package['version'], relative
        assert dependencies['packages'][relative]['integrity'] == package['integrity'], relative
    assert 'EXPRESS_DEPENDENCIES_PASS ' + token + ' packages=' + str(len(wanted) - 1) in output['express-verify']['txt'].splitlines()
    assert (project / 'lifecycle.txt').read_text().splitlines() == ['prestart', 'poststart']
    for event in ('prestart', 'poststart'):
        assert 'CASE_PASS express-' + event in output['express-start']['txt'].splitlines(), output
    assert 'EXPRESS_READY ' + token in output['express-start']['txt'].splitlines(), output
    assert 'EXPRESS_HTTP_PASS ' + token + ' requests=19' in output['express-start']['txt'].splitlines(), output
    server = json.loads((home / 'express-server.json').read_text())
    assert server['token'] == token and server['closed'] is True and server['requests'] == 19, server
    assert server['runtime'] == 'v24.22.3' and server['express'] == '5.3.0', server
    assert server['execArgv'] == [] and server['computed'] == -296967296, server
    assert len(replies) == 19 and sorted(reply['index'] for reply in replies) == list(range(1, 20)), replies
    assert Counter((item['method'], item['path'], item['status']) for item in replies) == Counter(expected_requests()), replies
    for reply in replies:
        assert reply['headers']['x-xj380-token'] == token, reply
        assert reply['headers']['x-xj380-request'] == str(reply['index']), reply
    completed = {(item['index'], item['method'], item['path'], item['status']) for item in server['completed']}
    assert completed == {(item['index'], item['method'], item['path'], item['status']) for item in replies}, server
    assert (project / 'public/large.txt').read_bytes() == LARGE_CONTENT
    assert json.loads((home / 'express-body.json').read_text()) == {'message': 'Express 中文', 'values': [1, 2, 3], 'nonce': token}
    return {'dependency_count': len(wanted) - 1, 'dependencies': dependencies, 'server': server,
            'http_responses': replies, 'output': output}


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--cpus', type=int, choices=(1, 4), default=4)
    parser.add_argument('--timeout', type=int, default=2400)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--reuse-stage', action='store_true')
    parser.add_argument('--proxy-url', help='optional guest HTTP CONNECT proxy; HTTPS verification stays enabled')
    args = parser.parse_args()
    if args.proxy_url:
        proxy = urlsplit(args.proxy_url)
        if (proxy.scheme != 'http' or not proxy.hostname or proxy.username or proxy.password or proxy.query or
                proxy.fragment or proxy.path not in ('', '/')):
            parser.error('--proxy-url requires an HTTP proxy without credentials, query or path')
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    stage, image = evidence / 'stage', evidence / 'express.img'
    if ((stage.exists() and not args.reuse_stage) or (evidence / 'boot').exists() or
            (args.reuse_stage and not (evidence / 'run-id').is_file())):
        parser.error('choose a fresh evidence directory; reuse requires this runner\'s owned clean stage')
    token = uuid.uuid4().hex
    lock = node.node_runtime.load_lock()
    result = {'status': 'FAIL', 'node': lock['version'], 'npm': '11.19.1', 'express': '5.3.0', 'cpus': args.cpus,
              'token': token, 'default_jit': True, 'empty_cache': True, 'proxy_url': args.proxy_url,
              'gui_regression': args.gui_regression, 'archive_sha256': lock['sha256']}
    express_replies = []
    def service(vm, disk, port, run_id, timeout):
        ready = ('EXPRESS_READY ' + run_id + '\n').encode()
        fallback = ('NODE_HTTP_READY ' + run_id + '\n').encode()
        done = ('NODE_DONE ' + run_id + '\n').encode()
        vm.wait(lambda: disk.find(ready) >= 0 or disk.find(fallback) >= 0 or disk.find(done) >= 0,
                timeout, 'express-install-and-start')
        if disk.find(ready) >= 0:
            def save(replies):
                (evidence / 'express-responses.json').write_text(json.dumps(replies, ensure_ascii=False, indent=2) + '\n')
            probe(port, run_id, express_replies, save, source_ports=vm.http_source_ports)
            vm.screenshot('express-http-complete')
    try:
        prepare(stage, token, args.reuse_stage, args.proxy_url)
        (evidence / 'run-id').write_text(token + '\n')
        result['kernel_sha256'] = node.node_runtime.digest(stage / 'system/kernel.krl')
        result['node_sha256'] = node.node_runtime.digest(stage / lock['home'] / 'bin/node')
        result['project_lock_sha256'] = node.node_runtime.digest(PROJECT / 'package-lock.json')
        spec = importlib.util.spec_from_file_location('express_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=706, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression, service_probe=service)
        finally:
            root = evidence / 'root.img'
            node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)], check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['npm_regression'] = npm.inspect(evidence, token)
        result['express_acceptance'] = inspect(evidence, token, express_replies)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error)
        raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)


if __name__ == '__main__':
    main()
