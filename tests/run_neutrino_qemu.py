#!/usr/bin/env python3
"""Accept the original Neutrino detached launcher with stock Node 24 in XJ380."""
import argparse
import base64
import hashlib
import importlib.util
import json
from pathlib import Path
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


def verify_packages(project, cache):
    """Compare installed files with every SRI-pinned upstream archive."""
    assert (project / 'package-lock.json').read_bytes() == (PROJECT / 'package-lock.json').read_bytes()
    packages = json.loads((PROJECT / 'package-lock.json').read_text())['packages']
    checked, files = {}, {}
    for relative, package in packages.items():
        if not relative:
            continue
        digest = base64.b64decode(package['integrity'].removeprefix('sha512-'), validate=True).hex()
        archive = cache / '_cacache/content-v2/sha512' / digest[:2] / digest[2:4] / digest[4:]
        assert hashlib.sha512(archive.read_bytes()).hexdigest() == digest, 'SRI mismatch: ' + relative
        installed = project / relative
        assert json.loads((installed / 'package.json').read_text())['version'] == package['version'], relative
        count = 0
        with tarfile.open(archive) as upstream:
            for member in upstream.getmembers():
                parts = Path(member.name).parts
                assert parts and not Path(member.name).is_absolute() and '..' not in parts, member.name
                # npm strips the first archive component. DefinitelyTyped
                # packages use their own directory name instead of "package".
                if len(parts) == 1:
                    assert member.isdir(), member.name
                    continue
                name = Path(*parts[1:]).as_posix()
                target = installed / name
                if member.isfile():
                    original = upstream.extractfile(member).read()
                    assert target.read_bytes() == original, 'modified package file: ' + str(target)
                    files[relative + '/' + name] = hashlib.sha256(original).hexdigest()
                    count += 1
                elif member.issym():
                    assert target.is_symlink() and target.readlink().as_posix() == member.linkname, str(target)
                else:
                    assert member.isdir(), 'unsupported archive entry: ' + name
        checked[relative] = {'version': package['version'], 'integrity': package['integrity'], 'files': count}
    assert len(checked) == 89
    assert checked['node_modules/@xingjisoft/neutrino']['files'] == 236
    background = project / 'node_modules/@xingjisoft/neutrino/dist/background.js'
    assert 'const START_TIMEOUT_MS = 12_000;' in background.read_text(), 'upstream launch deadline changed'
    return {'packages': checked, 'files': files, 'upstream_start_timeout_ms': 12000}


def inspect_launcher(home, token, launch, replies):
    assert (home / 'launcher.status').read_text().strip() == '0'
    assert not (home / 'launcher.stderr').read_text()
    # The guest creates this file only when the child's stderr emits data.
    # Its PASS report below also requires the child and both streams to close.
    stderr = home / 'neutrino-web.stderr'
    assert not stderr.exists() or not stderr.read_text()
    report = json.loads((home / 'neutrino.json').read_text())
    assert report['status'] == 'PASS' and report['token'] == token, report
    assert report['runtime'] == 'v24.22.3' and report['execArgv'] == [] and report['nodeOptions'] is None
    assert report['mode'] == 'web' and report['launch'] == launch
    assert 'Serving saved conversations.' in (home / 'neutrino-web.txt').read_text()
    assert report['auth'] is True and report['exit'] == {'code': 0, 'signal': None}
    assert report['baselineFDs'] == report['finalFDs']
    assert report['ownerPid'] and report['servicePid'] != report['ownerPid']
    if launch == 'direct':
        assert report['ownerPid'] == report['npmPid']
        assert Path(report['command'][0]).name == 'neutrino'
        assert report['command'][1:3] == ['web', '--no-tray']
    else:
        assert report['command'][:4] == ['npm', 'run', 'neutrino:web', '--']
    assert report['descendantsReaped'] and report['servicePid'] in report['descendantPids']
    assert report['ownerPid'] in report['descendantPids']
    assert report['serviceArgv'][0].endswith('/node')
    assert report['serviceArgv'][1].endswith('/@xingjisoft/neutrino/dist/bin.js')
    assert report['serviceArgv'][2:4] == ['background', 'run']
    assert not any(arg.startswith(('--jitless', '--no-opt', '--no-turbofan')) for arg in report['serviceArgv'])
    assert report['config']['language'] == 'en'
    assert not (home / 'neutrino-home/background.json').exists()
    assert len(replies) == 10 and replies[-1]['url'] == '/api/background/stop'
    return report


def main():
    node.require_unlocked(node.ROOT)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifact-dir', type=Path, required=True)
    parser.add_argument('--installed-project', type=Path, required=True,
                        help='previously installed pinned project; all package files are reverified before use')
    parser.add_argument('--npm-cache', type=Path, required=True, help='cache containing the SRI-pinned archives')
    parser.add_argument('--cpus', type=int, choices=(1, 4), required=True)
    parser.add_argument('--timeout', type=int, default=900)
    parser.add_argument('--gui-regression', action='store_true')
    parser.add_argument('--proxy-url', help='guest HTTP CONNECT proxy for the original npm version query')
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
    stage, image = evidence / 'stage', evidence / 'neutrino.img'
    token = uuid.uuid4().hex
    replies, launchers = {}, {}
    result = {'status': 'FAIL', 'cpus': args.cpus, 'token': token, 'node': '24.22.3', 'neutrino': '0.7.0',
              'default_jit': True, 'cold_install': False, 'single_boot': True, 'gui_regression': args.gui_regression,
              'proxy_url': args.proxy_url, 'tls_verification': True, 'npm_fetch_timeout_ms': 30000,
              'scope': 'original neutrino web and npm run wrapper; authenticated Web and clean process retirement'}
    commands = []
    for launch in ('direct', 'npm'):
        output = HOME + '/neutrino-' + launch
        case_token = token + '-' + launch
        commands.extend([
            f'    mkdir -p {shlex.quote(output)}\n',
            '    export XJ380_NEUTRINO_LAUNCH=web\n',
            f'    export XJ380_NEUTRINO_COMMAND={launch} XJ380_PROBE_SHELL_PID=$$\n',
            f'    node scripts/neutrino-probe.cjs {shlex.quote(output)} {shlex.quote(case_token)} '
            f'> {shlex.quote(output)}/launcher.txt 2> {shlex.quote(output)}/launcher.stderr\n',
            '    neutrino_launcher_status=$?\n',
            f'    printf \'%s\\n\' $neutrino_launcher_status > {shlex.quote(output)}/launcher.status\n',
            f'    if [ $neutrino_launcher_status != 0 ]; then\n'
            f'        printf \'NEUTRINO_FAILED %s\\n\' {shlex.quote(case_token)} > {shlex.quote(output)}/failed\n'
            '        return $neutrino_launcher_status\n    fi\n'])
    proxy = (f'    export HTTPS_PROXY={shlex.quote(args.proxy_url)} HTTP_PROXY={shlex.quote(args.proxy_url)}\n'
             if args.proxy_url else '')
    script = ('    neutrino_launcher_probe()\n    {\n' + f'    cd {HOME}/neutrino-project\n'
              '    unset NODE_TLS_REJECT_UNAUTHORIZED HTTP_PROXY HTTPS_PROXY ALL_PROXY http_proxy https_proxy all_proxy\n'
              + proxy + f'    export npm_config_cache={HOME}/neutrino-update-cache\n'
              '    export npm_config_update_notifier=false npm_config_fetch_retries=0 npm_config_fetch_timeout=30000\n'
              + ''.join(commands) + '    }\n'
              '    neutrino_launcher_probe\n' + f'    cd {HOME}\n')
    assets = json.loads((SOURCE / 'build-lock.json').read_text())['neutrino_assets']

    def service(vm, disk, port, run_id, timeout):
        fallback = ('NODE_HTTP_READY ' + token + '\n').encode()
        done = ('NODE_DONE ' + token + '\n').encode()
        for launch in ('direct', 'npm'):
            case_token = token + '-' + launch
            marker = ('NEUTRINO_READY ' + case_token + ' ').encode()
            failed = ('NEUTRINO_FAILED ' + case_token + '\n').encode()
            vm.wait(lambda: disk.find(marker) >= 0 or disk.find(failed) >= 0 or
                    disk.find(fallback) >= 0 or disk.find(done) >= 0,
                    timeout, 'original-neutrino-' + launch)
            assert disk.find(marker) >= 0, 'original launcher failed: ' + launch
            start = disk.find(marker) + len(marker)
            credential = json.loads(disk[start:disk.find(b'\n', start, start + 4096)])
            vm.screenshot('neutrino-' + launch + '-serving')
            replies[launch] = http.neutrino(port, credential, vm.http_source_ports, assets)
            (evidence / 'http.json').write_text(json.dumps(replies, indent=2) + '\n')
            marker = ('NEUTRINO_DONE ' + case_token + '\n').encode()
            vm.wait(lambda: disk.find(marker) >= 0 or disk.find(fallback) >= 0 or disk.find(done) >= 0,
                    timeout, 'neutrino-' + launch + '-retirement')
            assert disk.find(marker) >= 0, 'process retirement failed: ' + launch
            print('NEUTRINO_LAUNCH_PASS', args.cpus, launch, len(replies[launch]), flush=True)

    try:
        packages = verify_packages(args.installed_project.resolve(), args.npm_cache.resolve())
        (evidence / 'original-package-files.json').write_text(json.dumps(packages, indent=2) + '\n')
        result['source_parent'] = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=node.ROOT, text=True).strip()
        result['source_core'] = subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=node.ROOT / 'OpenXJ380',
                                                      text=True).strip()
        for name, root in [('parent', node.ROOT), ('core', node.ROOT / 'OpenXJ380')]:
            patch = subprocess.check_output(['git', 'diff', '--binary', 'HEAD'], cwd=root)
            (evidence / ('source-' + name + '.patch')).write_bytes(patch)
        source_files = ['tests/run_neutrino_qemu.py', 'tests/run_node_qemu.py', 'tests/typescript_http_probe.py',
                        'resources/nodejs24/typescript/project/scripts/neutrino-probe.cjs',
                        'OpenXJ380/driver/fs/ext4/ext4.cpp', 'OpenXJ380/driver/fs/ext4/native.cpp',
                        'OpenXJ380/kernel/syscall/sys.cpp', 'OpenXJ380/include/syscall/file_io_scope.h',
                        'OpenXJ380/kernel/task/reaper.cpp', 'include/syscall/file_io_scope.h']
        result['source_files'] = {name: node.node_runtime.digest(node.ROOT / name) for name in source_files}
        shutil.copy2(__file__, evidence / 'reproduce.py')
        node.prepare(stage, token, False, before_http=script)
        project = stage / HOME.lstrip('/') / 'neutrino-project'
        shutil.copytree(PROJECT, project)
        shutil.copytree(args.installed_project / 'node_modules', project / 'node_modules', symlinks=True)
        assert verify_packages(project, args.npm_cache.resolve()) == packages
        lock = node.node_runtime.load_lock()
        result['kernel_sha256'] = node.node_runtime.digest(stage / 'system/kernel.krl')
        result['node_sha256'] = node.node_runtime.digest(stage / lock['home'] / 'bin/node')
        result['archive_sha256'] = lock['sha256']
        spec = importlib.util.spec_from_file_location('neutrino_images', node.ROOT / 'OpenXJ380/tools/make_disk_image.py')
        images = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(images)
        images.build_image(stage, image, filesystem='ext4', size_mib=1100, esp_mib=64)
        try:
            basic = node.boot(image, evidence / 'boot', token, args.cpus, args.timeout, args.gui_regression,
                              service_probe=service)
        finally:
            partition = evidence / 'root.img'
            node.partition(image, partition)
            subprocess.run(['debugfs', '-R', 'rdump /users/runtimeprobe ' + str(evidence), str(partition)],
                           check=True, capture_output=True)
        result['node_regression'] = node.inspect(evidence, lock, basic)
        home = evidence / 'runtimeprobe'
        for launch in ('direct', 'npm'):
            launchers[launch] = inspect_launcher(home / ('neutrino-' + launch), token + '-' + launch,
                                                launch, replies[launch])
        assert launchers['direct']['servicePid'] != launchers['npm']['servicePid']
        assert verify_packages(home / 'neutrino-project', args.npm_cache.resolve()) == packages
        result['launchers'] = launchers
        result['http_requests'] = sum(map(len, replies.values()))
        result['verified_packages'] = len(packages['packages'])
        result['original_files_verified'] = len(packages['files'])
        result['original_neutrino_files_verified'] = packages['packages']['node_modules/@xingjisoft/neutrino']['files']
        result['upstream_start_timeout_ms'] = packages['upstream_start_timeout_ms']
        result['status'] = 'PASS'
    except Exception as error:
        result['error'] = str(error)
        raise
    finally:
        (evidence / 'result.json').write_text(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
        print(result['status'], evidence / 'result.json', result.get('error', ''), flush=True)


if __name__ == '__main__':
    main()
