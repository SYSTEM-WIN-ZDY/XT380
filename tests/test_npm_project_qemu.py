"""Reject misleading CI/restart evidence, and check the real process observer on Linux."""
import base64
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import run_npm_project_qemu as ci


class ContinuousEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.home = self.root / 'runtimeprobe'
        self.project = self.home / 'express-project'
        self.source = self.root / 'source'
        self.source.mkdir()
        self.project.mkdir(parents=True)
        self.token = 'isolated-evidence-test'
        self.cycles, self.extra = 3, 16
        self.responses = []
        packages = {'': {'name': 'probe', 'version': '1.0.0'}}
        dependencies = {}
        fetches = []
        for name in ('first', 'second'):
            content = ('tarball-content-' + name).encode()
            digest = hashlib.sha512(content).digest()
            relative = 'node_modules/' + name
            package = {'version': '1.0.0', 'resolved': f'https://registry.npmjs.org/{name}/-/{name}-1.0.0.tgz',
                       'integrity': 'sha512-' + base64.b64encode(digest).decode()}
            packages[relative] = package
            dependencies[relative] = {'name': name, 'version': '1.0.0', 'integrity': package['integrity']}
            self.write_json(self.project / relative / 'package.json', {'name': name, 'version': '1.0.0'})
            (self.project / relative / 'LICENSE').write_text('MIT test fixture\n')
            hexdigest = digest.hex()
            cache = self.home / 'express-cache/_cacache/content-v2/sha512' / hexdigest[:2] / hexdigest[2:4] / hexdigest[4:]
            cache.parent.mkdir(parents=True, exist_ok=True)
            cache.write_bytes(content)
            fetches.append('npm http fetch GET 200 ' + package['resolved'] + ' 2ms (cache miss)')
        self.write_json(self.source / 'package-lock.json', {'packages': packages})
        shutil.copy2(self.source / 'package-lock.json', self.project / 'package-lock.json')
        self.write_json(self.project / 'dependencies.json', {'token': self.token, 'runtime': 'v24.22.3', 'packages': dependencies})
        (self.project / 'public').mkdir()
        (self.project / 'public/large.txt').write_bytes(ci.express.LARGE_CONTENT)
        (self.project / 'lifecycle.txt').write_text('prestart\npoststart\n' * self.cycles)
        for name in ('ci-cold', 'ci-offline', 'ci-sentinel', 'ci-cleanup', 'resources-baseline', 'ci-verify-cold', 'ci-verify-offline'):
            self.log(self.home, name)
        (self.home / 'ci-project.status').write_text('0\n')
        (self.home / 'ci-cold.stderr').write_text('\n'.join(fetches) + '\n')
        for name in ('ci-verify-cold', 'ci-verify-offline'):
            (self.home / (name + '.txt')).write_text(f'EXPRESS_DEPENDENCIES_PASS {self.token} packages=2\n')
        self.baseline = {'token': self.token, 'label': 'baseline', 'parentPid': 20, 'parentFDs': [0, 1, 2, 255],
                         'freePhysicalKiB': 100000}
        self.write_json(self.home / 'resources-baseline.json', self.baseline)
        self.servers = []
        for cycle in range(1, self.cycles + 1):
            directory = self.home / ('cycle-' + str(cycle))
            directory.mkdir()
            token = self.token + '-c' + str(cycle)
            count = 19 + self.extra
            replies = [{'index': index, 'method': method, 'path': path, 'status': status,
                        'headers': {'x-xj380-token': token}}
                       for index, (method, path, status) in enumerate(ci.express.expected_requests(self.extra), 1)]
            self.responses.append(replies)
            ancestors = [100 + cycle * 10 + i for i in range(3)]
            server = {'token': token, 'closed': True, 'requests': count, 'runtime': 'v24.22.3', 'express': '5.3.0',
                      'execArgv': [], 'computed': -296967296, 'responseErrors': [], 'pid': ancestors[0],
                      'ancestors': ancestors, 'completed': [{k: v for k, v in r.items() if k != 'headers'} for r in replies],
                      'closedResponses': [{'index': i, 'finished': True, 'ended': True} for i in range(1, count + 1)]}
            self.servers.append(server)
            self.write_json(directory / 'express-server.json', server)
            self.write_json(directory / 'express-body.json', {'message': 'Express 中文', 'values': [1, 2, 3], 'nonce': token})
            self.write_json(self.home / f'resources-cycle-{cycle}.json',
                            {**self.baseline, 'label': 'cycle-' + str(cycle), 'retired': ancestors})
            self.log(directory, 'start', f'CASE_PASS express-prestart\nCASE_PASS express-poststart\n'
                     f'EXPRESS_HTTP_PASS {token} requests={count}\n')
            self.log(directory, 'reaped', 'RESOURCE_PASS cycle-' + str(cycle) + '\n')
            (directory / 'done.txt').write_text('CI_CYCLE_DONE ' + token + '\n')
        self.addCleanup(patch.stopall)
        patch.object(ci.express, 'PROJECT', self.source).start()

    @staticmethod
    def write_json(path, value):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(value) + '\n')

    @staticmethod
    def log(directory, name, text=''):
        for suffix, content in (('txt', text), ('stderr', ''), ('status', '0\n')):
            (directory / (name + '.' + suffix)).write_text(content)

    def inspect(self):
        return ci.inspect(self.root, self.token, self.responses, self.cycles, self.extra)

    def test_complete_single_boot_evidence(self):
        result = self.inspect()
        self.assertEqual(result['http_requests'], (19 + self.extra) * self.cycles)
        self.assertEqual(len(result['sri_checked']), 2)

    def test_corrupt_cached_tarball_rejected(self):
        cache = next((self.home / 'express-cache/_cacache/content-v2/sha512').glob('*/*/*'))
        cache.write_bytes(b'corrupted transport content')
        with self.assertRaisesRegex(AssertionError, 'SRI mismatch'):
            self.inspect()

    def test_missing_cold_download_rejected(self):
        (self.home / 'ci-cold.stderr').write_text('added packages from cache\n')
        with self.assertRaisesRegex(AssertionError, 'no cold fetch'):
            self.inspect()

    def test_reinstall_must_remove_old_node_modules(self):
        (self.project / 'node_modules/.xj380-ci-sentinel').touch()
        with self.assertRaisesRegex(AssertionError, 'did not clean'):
            self.inspect()

    def test_delivered_body_without_finish_rejected(self):
        self.servers[0]['completed'].pop()
        self.write_json(self.home / 'cycle-1/express-server.json', self.servers[0])
        with self.assertRaises(AssertionError):
            self.inspect()

    def test_aborted_response_rejected(self):
        self.servers[0]['closedResponses'][0]['finished'] = False
        self.write_json(self.home / 'cycle-1/express-server.json', self.servers[0])
        with self.assertRaises(AssertionError):
            self.inspect()

    def test_failed_process_reap_check_rejected(self):
        (self.home / 'cycle-2/reaped.status').write_text('1\n')
        with self.assertRaises(AssertionError):
            self.inspect()

    def test_parent_descriptor_growth_rejected(self):
        value = {**self.baseline, 'label': 'cycle-1', 'retired': self.servers[0]['ancestors'], 'parentFDs': [0, 1, 2, 9, 255]}
        self.write_json(self.home / 'resources-cycle-1.json', value)
        with self.assertRaises(AssertionError):
            self.inspect()

    def test_jit_disabled_rejected(self):
        self.servers[1]['execArgv'] = ['--jitless']
        self.write_json(self.home / 'cycle-2/express-server.json', self.servers[1])
        with self.assertRaises(AssertionError):
            self.inspect()

    def test_distinct_cycles_require_distinct_processes(self):
        self.servers[1]['ancestors'] = self.servers[0]['ancestors']
        self.servers[1]['pid'] = self.servers[0]['pid']
        self.write_json(self.home / 'cycle-2/express-server.json', self.servers[1])
        value = {**self.baseline, 'label': 'cycle-2', 'retired': self.servers[1]['ancestors']}
        self.write_json(self.home / 'resources-cycle-2.json', value)
        with self.assertRaises(AssertionError):
            self.inspect()


class ResourceObserverTests(unittest.TestCase):
    @unittest.skipUnless(os.environ.get('NODE24_TEST_BINARY'), 'set NODE24_TEST_BINARY to test the real proc observer')
    def test_observer_checks_reaped_children_and_waiting_shell_fds(self):
        project = Path(__file__).resolve().parents[1] / 'resources/nodejs24/express'
        with tempfile.TemporaryDirectory() as temporary:
            home = Path(temporary)
            (home / 'cycle-1').mkdir()
            # Bash waits for the child, then the observer must see that child's
            # /proc directory disappear while the same parent FD set survives.
            script = r'''
"$NODE24_TEST_BINARY" "$PROBE_PROJECT/check-reaped.js" "$PROBE_HOME" baseline $$ || exit
for child in 1 2; do
    "$NODE24_TEST_BINARY" -e 'require("node:fs").appendFileSync(process.env.PROBE_HOME + "/child-pids", process.pid + "\n")' || exit
done
"$NODE24_TEST_BINARY" -e 'const fs=require("node:fs"), home=process.env.PROBE_HOME; fs.writeFileSync(home+"/cycle-1/express-server.json", JSON.stringify({closed:true,ancestors:fs.readFileSync(home+"/child-pids","utf8").trim().split("\n").map(Number)}))' || exit
"$NODE24_TEST_BINARY" "$PROBE_PROJECT/check-reaped.js" "$PROBE_HOME" cycle-1 $$
observer_status=$?
exit "$observer_status"
'''
            result = subprocess.run(['bash', '--noprofile', '--norc', '-c', script], capture_output=True, text=True,
                                    env={**os.environ, 'PROBE_HOME': str(home), 'PROBE_PROJECT': str(project),
                                         'XJ380_NPM_RUN_ID': 'host-observer-test'}, timeout=25)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn('RESOURCE_PASS cycle-1', result.stdout)


if __name__ == '__main__':
    unittest.main()
