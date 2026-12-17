"""Require real launcher, JIT, authentication and retirement evidence together."""
import copy
import json
from pathlib import Path
import tempfile
import unittest

import run_neutrino_qemu as runner


class NeutrinoEvidenceTests(unittest.TestCase):
    def test_success_marker_cannot_hide_runtime_or_lifetime_failure(self):
        with tempfile.TemporaryDirectory(prefix='xj380-neutrino-evidence-') as temporary:
            home = Path(temporary)
            (home / 'neutrino-home').mkdir()
            (home / 'launcher.stderr').write_text('')
            (home / 'launcher.status').write_text('0\n')
            (home / 'neutrino-web.txt').write_text('Serving saved conversations.\n')
            report = {'status': 'PASS', 'token': 'test-direct', 'runtime': 'v24.22.3', 'execArgv': [],
                      'nodeOptions': None, 'mode': 'web', 'launch': 'direct', 'auth': True,
                      'exit': {'code': 0, 'signal': None}, 'baselineFDs': [0, 1, 2], 'finalFDs': [0, 1, 2],
                      'npmPid': 11, 'ownerPid': 11, 'servicePid': 12, 'descendantsReaped': True,
                      'descendantPids': [11, 12, 13], 'config': {'language': 'en'},
                      'command': ['/project/node_modules/.bin/neutrino', 'web', '--no-tray',
                                  '--port', '18080', '--host', '0.0.0.0'],
                      'serviceArgv': ['/usr/lib/nodejs/node-24/bin/node',
                                      '/project/node_modules/@xingjisoft/neutrino/dist/bin.js',
                                      'background', 'run', '--port', '18080']}
            replies = [{'url': '/'} for _ in range(9)] + [{'url': '/api/background/stop'}]

            def inspect(value, responses=replies):
                (home / 'neutrino.json').write_text(json.dumps(value))
                return runner.inspect_launcher(home, 'test-direct', 'direct', responses)

            self.assertEqual(inspect(report), report)
            (home / 'neutrino-web.stderr').write_text('')
            self.assertEqual(inspect(report), report)
            (home / 'neutrino-web.stderr').unlink()
            changes = [('status', 'FAIL'), ('token', 'stale'), ('runtime', 'v22.0.0'),
                       ('execArgv', ['--jitless']), ('nodeOptions', '--no-opt'), ('mode', 'serve'),
                       ('launch', 'npm'), ('auth', False), ('exit', {'code': 1, 'signal': None}),
                       ('finalFDs', [0, 1, 2, 9]), ('ownerPid', None), ('servicePid', 11),
                       ('descendantsReaped', False), ('descendantPids', [11]),
                       ('serviceArgv', report['serviceArgv'] + ['--no-opt'])]
            for key, value in changes:
                with self.subTest(field=key):
                    altered = copy.deepcopy(report)
                    altered[key] = value
                    with self.assertRaises(AssertionError):
                        inspect(altered)
            with self.assertRaises(AssertionError):
                inspect(report, replies[:-1])
            for name, value in [('launcher.status', '1\n'), ('launcher.stderr', 'uncaught error'),
                                ('neutrino-web.stderr', 'failed to start web server')]:
                path = home / name
                original = path.read_text() if path.exists() else None
                path.write_text(value)
                with self.subTest(file=name), self.assertRaises(AssertionError):
                    inspect(report)
                if original is None:
                    path.unlink()
                else:
                    path.write_text(original)
            (home / 'neutrino-home/background.json').write_text('{}')
            with self.assertRaises(AssertionError):
                inspect(report)


if __name__ == '__main__':
    unittest.main()
