import assert from 'node:assert/strict';
import {mkdtemp, rm} from 'node:fs/promises';
import os from 'node:os';
import path from 'node:path';
import {test} from 'node:test';
import {once} from 'node:events';
import {createApplication} from '../src/app.js';
import {TaskRepository} from '../src/repository.js';

test('compiled Express API serves CRUD, validation and persisted state', async t => {
    const directory = await mkdtemp(path.join(os.tmpdir(), 'http-tasks-'));
    t.after(() => rm(directory, {recursive: true, force: true}));
    const repository = await TaskRepository.open(directory);
    const server = createApplication(repository, 'test-instance').listen(0, '127.0.0.1');
    t.after(() => new Promise<void>((resolve, reject) => server.close(error => error ? reject(error) : resolve())));
    await once(server, 'listening');
    const address = server.address();
    assert(address && typeof address !== 'string');
    const base = 'http://127.0.0.1:' + address.port;
    const request = (url: string, method = 'GET', data?: object) => fetch(base + url, {
        method, headers: {'content-type': 'application/json', connection: 'close'},
        body: data ? JSON.stringify(data) : undefined,
    });
    const health = await request('/health');
    assert.equal(health.headers.get('x-service-instance'), 'test-instance');
    assert.equal((await health.json() as {status: string}).status, 'ok');
    const created = await request('/tasks', 'POST', {title: '构建产物 HTTP'});
    assert.equal(created.status, 201);
    assert.deepEqual(await created.json(), {id: '1', title: '构建产物 HTTP', status: 'todo'});
    assert.equal((await request('/tasks/1', 'PATCH', {status: 'done'})).status, 409);
    assert.equal((await request('/tasks/1', 'PATCH', {status: 'doing'})).status, 200);
    assert.equal((await request('/tasks/1', 'PATCH', {status: 'done'})).status, 200);
    assert.equal((await TaskRepository.open(directory)).get('1').status, 'done');
    assert.equal((await request('/tasks', 'POST', {title: ''})).status, 400);
    assert.equal((await request('/tasks/absent')).status, 404);
    assert.equal((await request('/tasks/1', 'DELETE')).status, 204);
    assert.deepEqual(await (await request('/tasks')).json(), {tasks: []});
});
