'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {spawn} = require('node:child_process');
const {status, descriptors, snapshot} = require('./resources');
const [output, token] = process.argv.slice(2);
const steps = ['initial', 'write-unicode', 'atomic-replace', 'create-file', 'rename-file', 'delete-file',
               'create-nested-file', 'rename-nested-file', 'delete-nested-file'];
const source = path.join(__dirname, 'src');
const baselineFiles = ['message.js', 'nested/base.js'];
const result = {token, status: 'RUNNING', controller: process.pid, defaultJit: true, usePolling: false,
                npmPid: null, generations: [], retired: []};
let npm, exitResult, persistent, stopping = false;
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
function save(name, value) {
    const destination = path.join(output, name);
    const temporary = destination + '.tmp-' + process.pid;
    fs.writeFileSync(temporary, JSON.stringify(value, null, 2) + '\n');
    fs.renameSync(temporary, destination);
}
function json(name) { return JSON.parse(fs.readFileSync(path.join(output, name), 'utf8')); }
function expected(generation) {
    const files = [...baselineFiles];
    if (generation === 3) files.push('extra.js');
    if (generation === 4) files.push('renamed.js');
    if (generation === 6) files.push('nested/extra.js');
    if (generation === 7) files.push('nested/renamed.js');
    return {revision: Math.min(generation, 2), message: generation === 0 ? 'initial' :
            generation === 1 ? '文件监听与自动重启' : 'atomic replacement', files: files.sort()};
}
function edit(generation) {
    if (generation === 1 || generation === 2) {
        const value = expected(generation);
        const content = "'use strict';\nmodule.exports = " + JSON.stringify({revision: value.revision, message: value.message}) + ';\n';
        if (generation === 1) fs.writeFileSync(path.join(source, 'message.js'), content);
        else {
            fs.writeFileSync(path.join(source, 'message.tmp'), content);
            fs.renameSync(path.join(source, 'message.tmp'), path.join(source, 'message.js'));
        }
    } else if (generation === 3) fs.writeFileSync(path.join(source, 'extra.js'), "module.exports = 'new file';\n");
    else if (generation === 4) fs.renameSync(path.join(source, 'extra.js'), path.join(source, 'renamed.js'));
    else if (generation === 5) fs.unlinkSync(path.join(source, 'renamed.js'));
    else if (generation === 6) fs.writeFileSync(path.join(source, 'nested/extra.js'), "module.exports = 'nested';\n");
    else if (generation === 7) fs.renameSync(path.join(source, 'nested/extra.js'), path.join(source, 'nested/renamed.js'));
    else if (generation === 8) fs.unlinkSync(path.join(source, 'nested/renamed.js'));
}
async function waitFor(predicate, label, limit = 180000) {
    const deadline = Date.now() + limit;
    while (!predicate()) {
        assert(stopping || !exitResult, 'npm exited during ' + label + ': ' + JSON.stringify(exitResult));
        assert(Date.now() < deadline, 'timeout: ' + label);
        await sleep(100);
    }
}
async function main() {
    assert.equal(process.version, 'v24.22.3');
    assert.deepEqual(process.execArgv, []);
    assert(!process.env.NODE_OPTIONS);
    const ownFDs = descriptors(process.pid);
    const shellPid = Number(process.env.XJ380_PROBE_SHELL_PID);
    const shellFDs = shellPid ? descriptors(shellPid) : [];
    save('generation.json', {generation: 0});
    const out = fs.openSync(path.join(output, 'npm-dev.txt'), 'w');
    const err = fs.openSync(path.join(output, 'npm-dev.stderr'), 'w');
    npm = spawn('npm', ['run', 'dev'], {cwd: __dirname, env: {...process.env, XJ380_DEV_CONTROLLER: String(process.pid),
                XJ380_DEV_OUTPUT: output, XJ380_DEV_TOKEN: token, CHOKIDAR_USEPOLLING: 'false'}, stdio: ['ignore', out, err]});
    fs.closeSync(out); fs.closeSync(err);
    npm.on('error', error => { exitResult = {error: String(error)}; });
    npm.on('close', (code, signal) => { exitResult = {code, signal}; });
    result.npmPid = npm.pid;
    save('development.json', result);
    for (let generation = 0; generation < steps.length; ++generation) {
        if (generation) {
            save('generation.json', {generation});
            edit(generation);  // nodemon alone performs every restart after this filesystem operation.
        }
        await waitFor(() => fs.existsSync(path.join(output, 'server-ready-' + generation + '.txt')), 'server generation ' + generation);
        if (generation === 0) await waitFor(() => /watching \d+ files?/.test(fs.readFileSync(path.join(output, 'npm-dev.txt'), 'utf8')),
                                            'nodemon native watcher ready');
        const server = json('server-' + generation + '.json');
        assert.equal(server.token, token);
        assert.equal(server.generation, generation);
        assert.equal(server.runtime, 'v24.22.3');
        assert.deepEqual(server.execArgv, []);
        assert.equal(server.express, '5.3.0');
        assert.equal(server.worker.computed, -296967296);
        assert.equal(server.worker.pid, server.pid);
        assert.deepEqual({revision: server.revision, message: server.message, files: server.files}, expected(generation));
        assert(!result.retired.includes(server.pid), 'server PID reused in this finite sequence');
        assert.equal(server.ancestors[0], server.pid);
        assert(server.ancestors.includes(npm.pid));
        if (!persistent) persistent = server.ancestors.slice(1);
        else assert.deepEqual(server.ancestors.slice(1), persistent, 'npm/nodemon ancestry changed during reload');
        if (generation) {
            const previous = result.generations[generation - 1].pid;
            await waitFor(() => !status(previous), 'old server reaped');
            assert(json('server-' + (generation - 1) + '.json').closed, 'restart skipped graceful shutdown');
            result.retired.push(previous);
        }
        await sleep(300);
        const resources = {persistentFDs: persistent.map(pid => ({pid, fds: descriptors(pid)})), ...snapshot()};
        if (generation) assert.deepEqual(resources.persistentFDs.map(item => ({pid: item.pid, count: item.fds.length})),
                result.generations[0].resources.persistentFDs.map(item => ({pid: item.pid, count: item.fds.length})),
                'persistent npm/nodemon leaked FDs');
        result.generations.push({generation, operation: steps[generation], pid: server.pid, resources});
        save('development.json', result);
        fs.writeFileSync(path.join(output, 'dev-ready-' + generation + '.txt'), 'DEV_READY ' + token + ' ' + generation + '\n');
        await waitFor(() => fs.existsSync(path.join(output, 'ack-' + generation + '.json')), 'HTTP acceptance ' + generation, 360000);
        const ack = json('ack-' + generation + '.json');
        assert.deepEqual(ack, {token, generation, pid: server.pid});
    }
    stopping = true;
    // End the persistent development command only after all automatic reloads.
    const last = result.generations[result.generations.length - 1];
    const nodemonPid = persistent[0];
    process.kill(nodemonPid, 'SIGTERM');
    await waitFor(() => exitResult !== undefined, 'npm run dev exit');
    assert.deepEqual(exitResult, {code: 143, signal: null});
    const retired = [last.pid, ...persistent];
    await waitFor(() => retired.every(pid => !status(pid)), 'development process tree reaped');
    result.retired.push(...retired);
    assert(json('server-' + last.generation + '.json').closed, 'final server did not close gracefully');
    assert.deepEqual(descriptors(process.pid), ownFDs, 'controller leaked FDs');
    if (shellPid) assert.deepEqual(descriptors(shellPid), shellFDs, 'shell leaked FDs');
    result.shellPid = shellPid;
    result.shellFDs = shellFDs;
    result.finalResources = snapshot();
    result.exit = exitResult;
    result.status = 'PASS';
    save('development.json', result);
    fs.writeFileSync(path.join(output, 'dev-done.txt'), 'DEV_DONE ' + token + '\n');
    console.log('DEVELOPMENT_PASS', token, 'restarts=' + (steps.length - 1));
}
main().catch(async error => {
    result.status = 'FAIL'; result.error = error.stack; save('development.json', result);
    console.error(error);
    stopping = true;
    if (persistent && status(persistent[0])) process.kill(persistent[0], 'SIGTERM');
    else if (npm && !exitResult) npm.kill('SIGTERM');
    process.exitCode = 1;
});
