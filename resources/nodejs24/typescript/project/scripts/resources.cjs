'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const {spawn} = require('node:child_process');

function descriptors(pid) {
    // readdir's own descriptor has closed when we inspect the returned names.
    return fs.readdirSync('/proc/' + pid + '/fd').map(Number).filter(fd => {
        try { fs.lstatSync('/proc/' + pid + '/fd/' + fd); return true; }
        catch (error) { if (error.code === 'ENOENT') return false; throw error; }
    }).sort((a, b) => a - b);
}

async function initializeChildStdio() {
    // libuv retains one /dev/null descriptor after the first ignored child
    // stream. Initialize it before measuring repeated service lifetimes.
    const child = spawn(process.execPath, ['--version'], {stdio: ['ignore', 'pipe', 'pipe']});
    let stdout = '', stderr = '';
    child.stdout.on('data', bytes => { stdout += bytes; });
    child.stderr.on('data', bytes => { stderr += bytes; });
    await new Promise((resolve, reject) => {
        child.once('error', reject);
        child.once('close', (code, signal) => {
            try {
                assert.equal(code, 0); assert.equal(signal, null);
                assert.equal(stdout.trim(), process.version); assert.equal(stderr, '');
                resolve();
            } catch (error) { reject(error); }
        });
    });
}

module.exports = {descriptors, initializeChildStdio};
