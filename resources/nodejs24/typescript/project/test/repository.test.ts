import assert from 'node:assert/strict';
import {mkdtemp, rm, writeFile} from 'node:fs/promises';
import os from 'node:os';
import path from 'node:path';
import {test} from 'node:test';
import {TaskRepository} from '../src/repository.js';

test('concurrent Unicode creates survive reopening', async t => {
    const directory = await mkdtemp(path.join(os.tmpdir(), 'tasks-'));
    t.after(() => rm(directory, {recursive: true, force: true}));
    const repository = await TaskRepository.open(directory);
    const tasks = await Promise.all(['编译', '测试', '运行'].map(title => repository.create(title)));
    assert.deepEqual(tasks.map(task => task.id), ['1', '2', '3']);
    const reopened = await TaskRepository.open(directory);
    assert.deepEqual(reopened.list(), tasks);
    assert.equal((await reopened.create('next')).id, '4');
});

test('invalid requests preserve state and later writes still work', async t => {
    const directory = await mkdtemp(path.join(os.tmpdir(), 'tasks-'));
    t.after(() => rm(directory, {recursive: true, force: true}));
    const repository = await TaskRepository.open(directory);
    await assert.rejects(repository.create(' '), {code: 'invalid_title'});
    const task = await repository.create('finish build');
    await assert.rejects(repository.transition(task.id, 'done'), {code: 'invalid_transition'});
    assert.equal(repository.get(task.id).status, 'todo');
    await repository.transition(task.id, 'doing');
    await repository.transition(task.id, 'done');
    await assert.rejects(repository.transition(task.id, 'todo'), {code: 'invalid_transition'});
    await repository.remove(task.id);
    assert.throws(() => repository.get(task.id), {code: 'task_not_found'});
});

test('corrupt persisted JSON is reported instead of overwritten', async t => {
    const directory = await mkdtemp(path.join(os.tmpdir(), 'tasks-'));
    t.after(() => rm(directory, {recursive: true, force: true}));
    await writeFile(path.join(directory, 'tasks.json'), '{broken');
    await assert.rejects(TaskRepository.open(directory), SyntaxError);
});
