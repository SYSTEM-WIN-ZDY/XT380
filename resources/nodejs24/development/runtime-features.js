'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {once} = require('node:events');
const {Worker, MessageChannel, isMainThread, parentPort, workerData, threadId} = require('node:worker_threads');
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));

function developmentWorkerHotLoop(seed) {
    let sum = seed;
    for (let i = 0; i < 2000; i++) sum = (sum + i) | 0;
    return sum;
}

if (!isMainThread) {
    if (workerData.mode === 'error') throw new Error('expected-development-worker-error');
    if (workerData.mode === 'terminate') {
        parentPort.postMessage({ready: true});
        setInterval(() => {}, 1000);
    } else {
        let computed = 0;
        for (let i = 0; i < 2000; i++) computed = developmentWorkerHotLoop(computed);
        assert.equal(computed, -296967296);
        const shared = new Int32Array(workerData.shared);
        assert.equal(Atomics.wait(shared, 3, 0, 20), 'timed-out');
        parentPort.once('message', async message => {
            assert.equal(message.text, 'worker 中文');
            parentPort.postMessage({waiting: true});
            const waited = Atomics.wait(shared, 0, 0, 30000);
            assert(['ok', 'not-equal'].includes(waited), waited);
            Atomics.add(shared, 1, 1);
            const sum = [...new Uint8Array(message.buffer)].reduce((a, b) => a + b, 0);
            await sleep(50);
            workerData.port.postMessage({pid: process.pid, threadId, computed, sum, waited,
                                        execArgv: process.execArgv, text: message.text});
            workerData.port.close();
            parentPort.close();
        });
        parentPort.postMessage({ready: true});
    }
} else {
    const [phase, output, token] = process.argv.slice(2);
    const result = {phase, token, runtime: process.version, pid: process.pid, cases: []};
    const report = path.join(output, phase + '.json');
    const save = () => fs.writeFileSync(report, JSON.stringify(result, null, 2) + '\n');
    const descriptors = () => fs.readdirSync('/proc/self/fd').map(Number).sort((a, b) => a - b);
    const deadline = setTimeout(() => {
        result.error = 'runtime feature probe timed out'; save(); console.error(result.error); process.exit(1);
    }, 240000);
    assert.deepEqual(process.execArgv, phase === 'worker-jit' ? ['--trace-opt', '--trace-deopt'] : []);
    assert(!process.env.NODE_OPTIONS);

    async function computeBatch(count) {
        const shared = new SharedArrayBuffer(16);
        const values = new Int32Array(shared);
        const tasks = [];
        for (let i = 0; i < count; i++) {
            const channel = new MessageChannel();
            const worker = new Worker(__filename, {workerData: {mode: 'compute', shared, port: channel.port2},
                transferList: [channel.port2], execArgv: []});
            worker.on('error', error => { result.workerError = error.stack; save(); });
            const exited = once(worker, 'exit');
            const answer = once(channel.port1, 'message');
            assert.deepEqual((await once(worker, 'message'))[0], {ready: true});
            const waiting = once(worker, 'message');
            const buffer = Uint8Array.from([1, 2, 3, 4]).buffer;
            worker.postMessage({text: 'worker 中文', buffer}, [buffer]);
            assert.equal(buffer.byteLength, 0, 'transfer must detach the parent ArrayBuffer');
            assert.deepEqual((await waiting)[0], {waiting: true});
            tasks.push({worker, answer, exited, port: channel.port1});
        }
        await sleep(50);
        Atomics.store(values, 0, 1);
        Atomics.notify(values, 0, count);
        const answers = [];
        for (const task of tasks) {
            const value = (await task.answer)[0];
            assert.equal(value.pid, process.pid);
            assert.equal(value.computed, -296967296);
            assert.equal(value.sum, 10);
            assert.equal(value.text, 'worker 中文');
            assert.equal((await task.exited)[0], 0);
            task.port.close();
            assert.deepEqual(value.execArgv, []);
            answers.push(value);
        }
        assert.equal(Atomics.load(values, 1), count);
        assert.equal(new Set(answers.map(answer => answer.threadId)).size, count);
        return answers;
    }

    async function workers() {
        result.running = 'worker warmup'; save();
        await computeBatch(1);
        await sleep(100);
        result.baselineFDs = descriptors();
        result.running = 'parallel messages, shared memory and Atomics'; save();
        result.parallel = await computeBatch(2);
        result.cases.push('messages', 'arraybuffer-transfer', 'shared-arraybuffer', 'atomics', 'natural-exit');
        result.running = 'worker error'; save();
        const failing = new Worker(__filename, {workerData: {mode: 'error'}, execArgv: []});
        const error = new Promise(resolve => failing.once('error', resolve));
        const exit = new Promise(resolve => failing.once('exit', resolve));
        assert.equal((await error).message, 'expected-development-worker-error');
        assert.equal(await exit, 1);
        result.cases.push('error-propagation');
        result.running = 'worker terminate'; save();
        const terminating = new Worker(__filename, {workerData: {mode: 'terminate'}, execArgv: []});
        await once(terminating, 'message');
        assert.equal(await terminating.terminate(), 1);
        result.cases.push('terminate');
        await sleep(100);
        result.finalFDs = descriptors();
        assert.deepEqual(result.finalFDs, result.baselineFDs, 'worker descriptors were not released');
        result.cases.push('fd-recovery');
    }

    async function watch() {
        const directory = path.join(output, 'watch-directory');
        fs.mkdirSync(directory);
        const events = [];
        const watcher = fs.watch(directory, {encoding: 'utf8'}, (type, name) => events.push({type, name}));
        watcher.on('error', error => { result.watcherError = error.stack; save(); });
        async function expected(name, type, action) {
            result.running = 'watch ' + type + ' ' + name; save();
            const start = events.length;
            action();
            const limit = Date.now() + 10000;
            while (!events.slice(start).some(event => event.name === name && event.type === type)) {
                if (Date.now() > limit) throw new Error('missing fs.watch event: ' + type + ' ' + name);
                await sleep(10);
            }
        }
        try {
            await expected('first.txt', 'rename', () => fs.writeFileSync(path.join(directory, 'first.txt'), 'first 中文'));
            await expected('first.txt', 'change', () => fs.appendFileSync(path.join(directory, 'first.txt'), '\nchanged'));
            await expected('renamed.txt', 'rename', () => fs.renameSync(path.join(directory, 'first.txt'), path.join(directory, 'renamed.txt')));
            await expected('renamed.txt', 'rename', () => fs.unlinkSync(path.join(directory, 'renamed.txt')));
            await expected('nested', 'rename', () => fs.mkdirSync(path.join(directory, 'nested')));
            await expected('nested', 'rename', () => fs.rmdirSync(path.join(directory, 'nested')));
        } finally {
            const closed = once(watcher, 'close'); watcher.close(); await closed;
        }
        const count = events.length;
        fs.writeFileSync(path.join(directory, 'after-close.txt'), 'closed watcher');
        await sleep(100);
        assert.equal(events.length, count);
        result.events = events;
        result.cases.push('create', 'modify', 'rename', 'delete', 'directory-create-delete', 'close');
    }

    (async () => {
        save();
        if (phase === 'workers') await workers();
        else if (phase === 'worker-jit') {
            result.parallel = await computeBatch(1);
            result.cases.push('worker-jit');
        }
        else if (phase === 'watch') await watch();
        else throw new Error('unknown probe phase: ' + phase);
        result.status = 'PASS'; delete result.running; save();
        console.log('NODE_FEATURE_PASS ' + phase + ' ' + token);
    })().catch(error => {
        result.status = 'FAIL'; result.error = error.stack; save(); console.error(error); process.exitCode = 1;
    }).finally(() => clearTimeout(deadline));
}
