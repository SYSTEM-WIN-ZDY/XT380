'use strict';
const {parentPort, threadId} = require('node:worker_threads');
const assert = require('node:assert/strict');
assert.deepEqual(process.execArgv, []);
function developmentWorkerHotLoop(seed) {
    let value = seed | 0;
    for (let index = 0; index < 2000; ++index) value = (value + index) | 0;
    return value;
}
let computed = 0;
for (let iteration = 0; iteration < 2000; ++iteration) computed = developmentWorkerHotLoop(computed);
parentPort.postMessage({pid: process.pid, threadId, computed, execArgv: process.execArgv});
parentPort.on('message', message => { if (message === 'close') parentPort.close(); });
