"""Reject incomplete Express installs and stale or incomplete guest service evidence."""
import json
import concurrent.futures
from pathlib import Path
import select
import socket
import tempfile
import unittest

import run_express_qemu as runner


class ExpressEvidenceTests(unittest.TestCase):
    def test_client_waits_for_peer_eof_after_content_length(self):
        with socket.socket() as listener, concurrent.futures.ThreadPoolExecutor(max_workers=1) as worker:
            listener.bind(('127.0.0.1', 0))
            listener.listen(1)
            listener.settimeout(5)
            result = worker.submit(runner.exchange, listener.getsockname()[1], 'fresh', 'GET', '/assets/large.txt')
            with listener.accept()[0] as connection:
                connection.settimeout(5)
                request = b''
                while b'\r\n\r\n' not in request:
                    request += connection.recv(4096)
                connection.sendall(b'HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n'
                                   b'X-XJ380-Token: fresh\r\nX-XJ380-Request: 1\r\n\r\nok')
                # A consumed body must not cause client FIN while the server is
                # completing its asynchronous response and graceful close.
                assert not select.select([connection], [], [], .15)[0]
                connection.shutdown(socket.SHUT_WR)
            record, body = result.result(timeout=5)
            self.assertEqual((record['status'], body), (200, b'ok'))

    def test_dependency_downloads_lifecycle_output_and_guest_files_are_required(self):
        with tempfile.TemporaryDirectory(prefix='xj380-express-evidence-') as temporary:
            evidence = Path(temporary)
            home = evidence / 'runtimeprobe'
            project = home / 'express-project'
            project.mkdir(parents=True)
            token = 'fresh-express-guest'
            lock = json.loads((runner.PROJECT / 'package-lock.json').read_text())
            (project / 'package-lock.json').write_text(json.dumps(lock))
            dependencies = {'token': token, 'runtime': 'v24.22.3', 'packages': {}}
            fetches = []
            for relative, package in lock['packages'].items():
                if not relative:
                    continue
                directory = project / relative
                directory.mkdir(parents=True)
                (directory / 'package.json').write_text(json.dumps({'version': package['version']}))
                (directory / 'LICENSE').write_text('upstream notices')
                dependencies['packages'][relative] = {'version': package['version'], 'integrity': package['integrity']}
                fetches.append('npm http fetch GET 200 ' + package['resolved'] + ' 100ms (cache miss)\n')
            (project / 'dependencies.json').write_text(json.dumps(dependencies))
            (project / 'lifecycle.txt').write_text('prestart\npoststart\n')
            public = project / 'public'
            public.mkdir()
            (public / 'large.txt').write_bytes(runner.LARGE_CONTENT)
            (home / 'express-body.json').write_text(json.dumps({'message': 'Express 中文', 'values': [1, 2, 3], 'nonce': token}))
            for name in ('express-environment', 'express-install', 'express-verify', 'express-start'):
                (home / (name + '.status')).write_text('0\n')
                (home / (name + '.stderr')).write_text('')
            environment = {'expected': token, 'token': token, 'spreadToken': token,
                           'output': '/users/runtimeprobe', 'titlePreservesEnvironment': True, 'zeroWrites': True}
            (home / 'express-environment.json').write_text(json.dumps(environment))
            (home / 'express-zero.txt').write_bytes(b'')
            (home / 'express-environment.txt').write_text('EXPRESS_ENVIRONMENT_PASS ' + token + '\n')
            (home / 'express-install.txt').write_text('added packages\n')
            (home / 'express-install.stderr').write_text(''.join(fetches))
            (home / 'express-verify.txt').write_text('EXPRESS_DEPENDENCIES_PASS ' + token +
                                                   ' packages=' + str(len(lock['packages']) - 1) + '\n')
            start = 'CASE_PASS express-prestart\nEXPRESS_READY ' + token + '\n'
            start += 'EXPRESS_HTTP_PASS ' + token + ' requests=19\nCASE_PASS express-poststart\n'
            (home / 'express-start.txt').write_text(start)
            replies = [{'index': index, 'method': method, 'path': path, 'status': status,
                        'headers': {'x-xj380-token': token, 'x-xj380-request': str(index)}}
                       for index, (method, path, status) in enumerate(runner.expected_requests(), 1)]
            server = {'token': token, 'runtime': 'v24.22.3', 'express': '5.3.0', 'closed': True,
                      'requests': 19, 'computed': -296967296, 'execArgv': [], 'completed': replies}
            (home / 'express-server.json').write_text(json.dumps(server))
            runner.inspect(evidence, token, replies)
            changed = json.loads(json.dumps(lock))
            changed['packages']['node_modules/express']['integrity'] = 'sha512-damaged'
            for path, content in (
                (home / 'express-install.status', '1\n'),
                (home / 'express-environment.json', json.dumps({**environment, 'titlePreservesEnvironment': False})),
                (home / 'express-install.stderr', fetches[0].replace('(cache miss)', '(cache hit)') + ''.join(fetches[1:])),
                (home / 'express-start.stderr', 'uncaught server error\n'),
                (home / 'express-start.txt', start.replace('CASE_PASS express-prestart\n', '')),
                (project / 'package-lock.json', json.dumps(changed)),
                (project / 'lifecycle.txt', 'prestart\n'),
                (home / 'express-server.json', json.dumps({**server, 'token': 'stale-run'})),
                (home / 'express-server.json', json.dumps({**server, 'execArgv': ['--jitless']})),
                (home / 'express-server.json', json.dumps({**server, 'closed': False})),
            ):
                with self.subTest(file=path.name, content=content):
                    previous = path.read_text()
                    path.write_text(content)
                    with self.assertRaises(AssertionError):
                        runner.inspect(evidence, token, replies)
                    path.write_text(previous)
            with self.assertRaises(AssertionError):
                runner.inspect(evidence, token, replies[:-1])


if __name__ == '__main__':
    unittest.main()
