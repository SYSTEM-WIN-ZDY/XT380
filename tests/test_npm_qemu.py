"""Guest acceptance must reject cached downloads, stale results and unverified TLS."""
import json
from pathlib import Path
import tempfile
import unittest

import run_npm_qemu as runner


class NpmEvidenceTests(unittest.TestCase):
    def test_failed_or_stale_evidence_cannot_pass(self):
        with tempfile.TemporaryDirectory(prefix='xj380-npm-evidence-') as temporary:
            work = Path(temporary)
            home = work / 'runtimeprobe'
            project = home / 'npm-project'
            project.mkdir(parents=True)
            token = 'fresh-guest-nonce'
            output = {
                'npm-version': '11.19.1\n',
                'npm-network': 'NPM_NETWORK_PASS ' + token + '\n',
                'npm-install': 'added 2 packages\n',
                'npm-run': 'CASE_PASS preverify\nNPM_RUN_PASS ' + token + '\nCASE_PASS postverify\n',
            }
            for name, content in output.items():
                (home / (name + '.txt')).write_text(content)
                (home / (name + '.stderr')).write_text('')
                (home / (name + '.status')).write_text('0\n')
            network = {'token': token, 'tlsAuthorized': True, 'statusCode': 200,
                       'lookup': {'address': '192.0.2.1'}, 'resolve4': ['192.0.2.1']}
            (home / 'npm-network.json').write_text(json.dumps(network))
            installed = {'token': token, 'runtime': 'v24.22.3',
                         'installed': {name: value[0] for name, value in runner.PACKAGES.items()}}
            (project / 'npm-result.json').write_text(json.dumps(installed))
            (project / 'lifecycle.txt').write_text('preverify\nverify\npostverify\n')
            lock = {'packages': {'': {}}}
            fetches = []
            for name, (version, integrity) in runner.PACKAGES.items():
                url = f'https://registry.npmjs.org/{name}/-/{name}-{version}.tgz'
                lock['packages']['node_modules/' + name] = {
                    'version': version, 'integrity': integrity, 'resolved': url}
                directory = project / 'node_modules' / name
                directory.mkdir(parents=True)
                (directory / 'LICENSE').write_text('upstream license')
                fetches.append('npm http fetch GET 200 ' + url + ' 100ms (cache miss)\n')
            (home / 'npm-install.stderr').write_text(''.join(fetches))
            (project / 'package-lock.json').write_text(json.dumps(lock))
            runner.inspect(work, token)
            for path, contents in (
                (home / 'npm-install.status', '1\n'),
                (home / 'npm-run.stderr', 'uncaught child error\n'),
                (home / 'npm-run.txt', output['npm-run'].replace('CASE_PASS preverify\n', '')),
                (home / 'npm-install.stderr', ''.join(fetches).replace('(cache miss)', '(cache hit)')),
                (home / 'npm-install.stderr', fetches[0].replace('(cache miss)', '(cache hit)') + fetches[1]),
                (home / 'npm-network.json', json.dumps({**network, 'tlsAuthorized': False})),
                (project / 'npm-result.json', json.dumps({**installed, 'token': 'stale-guest-nonce'})),
                (project / 'lifecycle.txt', 'preverify\nverify\n'),
                (project / 'package-lock.json', json.dumps(lock).replace('sha512-', 'wrong-')),
            ):
                with self.subTest(file=path.name, contents=contents):
                    previous = path.read_text()
                    path.write_text(contents)
                    with self.assertRaises(AssertionError):
                        runner.inspect(work, token)
                    path.write_text(previous)


if __name__ == '__main__':
    unittest.main()
