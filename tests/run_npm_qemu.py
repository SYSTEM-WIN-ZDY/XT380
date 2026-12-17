#!/usr/bin/env python3
"""Install pure JavaScript packages over verified HTTPS and run npm scripts inside XJ380."""
import argparse
import importlib.util
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import uuid
from urllib.parse import urlsplit

import run_node_qemu as node


PACKAGES = {
    'is-number': ('7.0.0', 'sha512-41Cifkg6e8TylSpdtTpeLVMqvSBEVzTttHvERD741+pnZ8ANv0004MRL43QKPDlK9cGvNp6NZWZUBlbGXYxxng=='),
    'picocolors': ('1.1.1', 'sha512-xceH2snhtb5M9liqDsmEw56le376mTZkEX/jEb/RxNFyegNul7eNslCXP9FDj/Lcu0X8KEyMceP2ntpaHrDEVA=='),
}


def prepare(stage, token, reuse, proxy_url=None, before_http=""):
    home = '/users/runtimeprobe'
    proxy = (f'    export HTTPS_PROXY={shlex.quote(proxy_url)} HTTP_PROXY={shlex.quote(proxy_url)}\n'
             if proxy_url else '')
    network_flags = '--use-env-proxy ' if proxy_url else ''
    script = (
        f'    export npm_config_cache={home}/npm-cache npm_config_update_notifier=false\n'
        f'    export XJ380_NPM_RUN_ID={token}\n'
        '    unset HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy NODE_TLS_REJECT_UNAUTHORIZED\n'
        + proxy +
        f'    npm --version > {home}/npm-version.txt 2> {home}/npm-version.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/npm-version.status\n'
        f'    node {network_flags}/apps/nodejs24/npm-network.js {home} {token} '
        f'> {home}/npm-network.txt 2> {home}/npm-network.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/npm-network.status\n'
        f'    cd {home}/npm-project\n'
        '    npm install --save-exact is-number@7.0.0 picocolors@1.1.1 --no-audit --no-fund --prefer-online '
        f'--fetch-retries=0 --fetch-timeout=30000 --loglevel=http > {home}/npm-install.txt 2> {home}/npm-install.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/npm-install.status\n'
        f'    npm run verify > {home}/npm-run.txt 2> {home}/npm-run.stderr\n'
        f'    printf \'%s\\n\' $? > {home}/npm-run.status\n'
        f'    cd {home}\n'
    )
    node.prepare(stage, token, reuse, before_http=script + before_http)
    guest_home = stage / 'users/runtimeprobe'
    assert not (guest_home / 'npm-cache').exists(), 'network test requires an empty cache'
    project = guest_home / 'npm-project'
    assert not project.exists(), 'network test requires a fresh project'
    shutil.copytree(node.ROOT / 'resources/nodejs24/npm', project)
    assert not (project / 'node_modules').exists()
    assert not (project / 'package-lock.json').exists()


def inspect(evidence, token):
    home = evidence / 'runtimeprobe'
    report = {}
    for name in ('npm-version', 'npm-network', 'npm-install', 'npm-run'):
        report[name] = {suffix: (home / (name + '.' + suffix)).read_text(errors='replace')
                        for suffix in ('txt', 'stderr', 'status') if (home / (name + '.' + suffix)).exists()}
    (evidence / 'npm-output.json').write_text(json.dumps(report, indent=2) + '\n')
    assert all(item.get('status', '').strip() == '0' for item in report.values()), report
    assert report['npm-version']['txt'].strip() == '11.19.1', report
    assert not report['npm-version']['stderr'] and not report['npm-network']['stderr'], report
    assert not report['npm-run']['stderr'], report
    network = json.loads((home / 'npm-network.json').read_text())
    assert network['token'] == token and network['tlsAuthorized'] is True and network['statusCode'] == 200, network
    assert network['lookup']['address'] and network['resolve4'], network
    assert 'NPM_NETWORK_PASS ' + token in report['npm-network']['txt'].splitlines(), report
    project = home / 'npm-project'
    installed = json.loads((project / 'npm-result.json').read_text())
    assert installed['token'] == token and installed['runtime'] == 'v24.22.3', installed
    assert installed['installed'] == {name: value[0] for name, value in PACKAGES.items()}, installed
    assert (project / 'lifecycle.txt').read_text().splitlines() == ['preverify', 'verify', 'postverify']
    assert 'NPM_RUN_PASS ' + token in report['npm-run']['txt'].splitlines(), report
    for event in ('preverify', 'postverify'):
        assert 'CASE_PASS ' + event in report['npm-run']['txt'].splitlines(), report
    lock = json.loads((project / 'package-lock.json').read_text())
    assert set(lock['packages']) == {'', *('node_modules/' + name for name in PACKAGES)}, lock
    for name, (version, integrity) in PACKAGES.items():
        package = lock['packages']['node_modules/' + name]
        assert package['version'] == version and package['integrity'] == integrity, package
        url = f'https://registry.npmjs.org/{name}/-/{name}-{version}.tgz'
        assert package['resolved'] == url, package
        fetches = report['npm-install']['stderr'].splitlines()
        assert any('GET 200 ' + url + ' ' in line and '(cache miss)' in line for line in fetches), report
        assert (project / 'node_modules' / name / 'LICENSE').is_file()
    return {'network': network, 'installed': installed, 'lockfile': lock, 'output': report}


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--cpus', type=int, choices=(1, 4), default=4)
    parser.add_argument('--timeout', type=int, default=360)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--reuse-stage', action='store_true')
    parser.add_argument('--proxy-url', help='optional HTTP CONNECT proxy reachable from the guest; TLS stays verified')
    args = parser.parse_args()
    if args.proxy_url:
        proxy = urlsplit(args.proxy_url)
        if (proxy.scheme != 'http' or not proxy.hostname or proxy.username or proxy.password or
                proxy.query or proxy.fragment or proxy.path not in ('', '/')):
            parser.error('--proxy-url requires an HTTP proxy without credentials, query or path')
    evidence = args.artifact_dir.resolve()
    evidence.mkdir(parents=True, exist_ok=True)
    stage, image = evidence / 'stage', evidence / 'npm.img'
    if ((stage.exists() and not args.reuse_stage) or (evidence / 'boot').exists() or
            (args.reuse_stage and not (evidence / 'run-id').is_file())):
        parser.error('choose a fresh evidence directory; --reuse-stage must refer to an owned clean stage')
    token = uuid.uuid4().hex
    lock = node.node_runtime.load_lock()
    result = {'status': 'FAIL', 'node': lock['version'], 'npm': '11.19.1', 'cpus': args.cpus,
              'token': token, 'default_jit': True, 'tls_verification': True, 'empty_cache': True,
              'gui_regression': args.gui_regression, 'archive_sha256': lock['sha256']}
    result['proxy_url'] = args.proxy_url
    try:
        prepare(stage, token, args.reuse_stage, args.proxy_url)
        (evidence / 'run-id').write_text(token + '\n')
        result['kernel_sha256'] = node.node_runtime.digest(stage / 'system/kernel.krl')
        result['node_sha256'] = node.node_runtime.digest(stage / lock['home'] / 'bin/node')
        spec = importlib.util.spec_from_file_location('npm_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=706, esp_mib=64)
        try:
            replies = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression)
        finally:
            root = evidence / 'root.img'
            node.partition(image, root)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(root)],
                           check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, replies)
        result['npm_acceptance'] = inspect(evidence, token)
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error)
        raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(json.dumps(result, ensure_ascii=False, indent=2), flush=True)


if __name__ == '__main__':
    main()
