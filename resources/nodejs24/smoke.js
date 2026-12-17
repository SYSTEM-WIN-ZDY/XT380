'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const crypto = require('node:crypto');

function xj380HotLoop(seed) {
    let value = seed | 0;
    for (let index = 0; index < 2000; index++) value = (value + index) | 0;
    return value;
}

async function main() {
    assert.equal(process.version, 'v24.22.3');
    assert(!process.execArgv.includes('--jitless'));
    // Keep the function hot while the default concurrent optimizer compiles
    // and installs its code. A single short loop can exit after Maglev OSR
    // without reaching the TurboFan completion required by the inspector.
    let warmup = 0;
    for (let batch = 0; batch < 20; batch++) {
        for (let index = 0; index < 1000; index++) warmup = (warmup + xj380HotLoop(index)) | 0;
        await new Promise(resolve => setImmediate(resolve));
    }
    assert.equal(warmup, 1335284336);
    let value = 0;
    for (let index = 0; index < 2000; index++) value = xj380HotLoop(value);
    assert.equal(value, -296967296);
    console.log('CASE_PASS script');
    await new Promise(resolve => setTimeout(resolve, 25));
    assert.equal(await Promise.resolve(42), 42);
    console.log('CASE_PASS timers');
    const path = process.argv[2] + '/node-data.txt';
    const content = 'Node.js on XJ380: 中文\n';
    await fs.writeFile(path, content);
    assert.equal(await fs.readFile(path, 'utf8'), content);
    console.log('CASE_PASS files');
    assert.equal(crypto.randomBytes(32).length, 32);
    assert.equal(crypto.createHash('sha256').update('abc').digest('hex'),
                 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad');
    console.log('CASE_PASS crypto');
    console.log('NODE_SCRIPT_PASS');
}
main().catch(error => { console.error(error); process.exitCode = 1; });
