"""Independent host requests shared by stock-Linux and XJ380 TypeScript acceptance."""
import concurrent.futures
import hashlib
import json

import qemu_http_client


def exchange(port, method, url, ports, *, payload=None, headers=None, expected=200):
    connection = qemu_http_client.connection(port, 90, ports)
    sent = {'Connection': 'close', **(headers or {})}
    body = None
    if payload is not None:
        body = json.dumps(payload, ensure_ascii=False).encode()
        sent['Content-Type'] = 'application/json'
    try:
        connection.request(method, url, body=body, headers=sent)
        response = connection.getresponse()
        raw = response.read()
        assert response.status == expected, (method, url, response.status, raw[:1000])
        data = json.loads(raw) if raw and 'application/json' in response.getheader('content-type', '') else None
        return {'method': method, 'url': url, 'status': response.status, 'data': data,
                'bytes': len(raw), 'sha256': hashlib.sha256(raw).hexdigest(),
                'instance': response.getheader('x-service-instance')}, response.getheader('set-cookie')
    finally:
        connection.close()


def tasks(port, token, cycle, ports):
    instance = f'{token}-c{cycle}'
    replies = []

    def call(method, url, payload=None, expected=200):
        reply, _ = exchange(port, method, url, ports, payload=payload, expected=expected)
        assert reply['instance'] == instance, reply
        replies.append(reply)
        return reply['data']

    health = call('GET', '/health')
    assert health['status'] == 'ok' and health['instance'] == instance
    assert health['runtime'] == 'v24.22.3' and health['execArgv'] == [] and health['nodeOptions'] is None
    previous = [{'id': str(2 * index + 1), 'title': f'编译产物-{token}-{index}', 'status': 'done'}
                for index in range(cycle)]
    assert call('GET', '/tasks') == {'tasks': previous}
    first, removed = str(2 * cycle + 1), str(2 * cycle + 2)
    item = {'id': first, 'title': f'编译产物-{token}-{cycle}', 'status': 'todo'}
    assert call('POST', '/tasks', {'title': item['title']}, 201) == item
    assert call('POST', '/tasks', {'title': 'temporary'}, 201)['id'] == removed
    for status in ('doing', 'done'):
        item['status'] = status
        assert call('PATCH', '/tasks/' + first, {'status': status}) == item
    assert call('PATCH', '/tasks/' + first, {'status': 'todo'}, 409) == {'error': 'invalid_transition'}
    assert call('PATCH', '/tasks/' + first, {'status': 'invalid'}, 400) == {'error': 'invalid_status'}
    assert call('POST', '/tasks', {'title': ''}, 400) == {'error': 'invalid_title'}
    assert call('GET', '/tasks/absent', expected=404) == {'error': 'task_not_found'}
    assert call('DELETE', '/tasks/' + removed, expected=204) is None
    assert call('GET', '/tasks/' + removed, expected=404) == {'error': 'task_not_found'}
    wanted = {'tasks': previous + [item]}
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
        parallel = list(pool.map(lambda _: exchange(port, 'GET', '/tasks', ports)[0], range(8)))
    for reply in parallel:
        assert reply['data'] == wanted and reply['instance'] == instance
    replies.extend(parallel)
    assert call('GET', '/tasks?complete=' + instance) == wanted
    return replies


def neutrino(port, credential, ports, assets):
    replies = []
    origin = f'http://127.0.0.1:{port}'
    headers = {'Origin': origin}

    def call(method, url, payload=None, expected=200):
        reply, cookie = exchange(port, method, url, ports, payload=payload, headers=headers, expected=expected)
        replies.append(reply)
        return reply, cookie

    for url, digest in assets.items():
        reply, _ = call('GET', url)
        assert reply['sha256'] == digest, (url, reply)
    call('GET', '/api/settings', expected=401)
    call('POST', '/api/auth/login', {'password': 'incorrect-test-password'}, 401)
    reply, cookie = call('POST', '/api/auth/login', {'password': '114514'})
    assert reply['data'] == {'ok': True} and cookie
    headers['Cookie'] = cookie.split(';')[0]
    reply, _ = call('GET', '/api/settings')
    assert reply['data']['update']['current_version'] == '0.7.0', reply
    reply, _ = call('POST', '/api/settings', {'settings': {'language': 'en'}})
    assert reply['data']['settings']['language'] == 'en', reply
    headers['Authorization'] = 'Bearer ' + credential['serviceToken']
    reply, _ = call('GET', '/api/background/ping')
    assert reply['data']['ok'] is True and reply['data']['pid'] == credential['pid']
    reply, _ = call('POST', '/api/background/stop', {})
    assert reply['data'] == {'ok': True, 'stopping': True}
    return replies
