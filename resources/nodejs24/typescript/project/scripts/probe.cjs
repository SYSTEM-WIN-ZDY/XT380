'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {spawn} = require('node:child_process');
const {descriptors: fds, initializeChildStdio} = require('./resources.cjs');
const [output, token] = process.argv.slice(2);
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
function save(name, value) {
    const destination = path.join(output, name), temporary = destination + '.tmp-' + process.pid;
    fs.writeFileSync(temporary, JSON.stringify(value, null, 2) + '\n'); fs.renameSync(temporary, destination);
}
function exists(pid) { return fs.existsSync('/proc/' + pid + '/status'); }
async function waitFor(predicate, label, child) {
    const deadline = Date.now() + 240000;
    while (!predicate()) {
        assert(!child || child.exitCode === null, 'child exited during ' + label);
        assert(Date.now() < deadline, 'timeout: ' + label);
        await sleep(100);
    }
}
const report = {status: 'RUNNING', token, runtime: process.version, execArgv: process.execArgv, cycles: []};
let child, serverPid;
async function main() {
    assert.equal(process.version, 'v24.22.3'); assert.deepEqual(process.execArgv, []); assert(!process.env.NODE_OPTIONS);
    await initializeChildStdio();
    const baseline = fds(process.pid), shell = Number(process.env.XJ380_PROBE_SHELL_PID), shellFDs = shell ? fds(shell) : [];
    report.baselineFDs = baseline;
    for (let cycle = 0; cycle < 2; ++cycle) {
        const instance = token + '-c' + cycle;
        let stdout = '', stderr = '', closed;
        child = spawn('npm', ['start'], {env: {...process.env, PORT: '18080', SERVICE_INSTANCE: instance,
            DATA_DIR: path.join(output, 'task-data')}, stdio: ['ignore', 'pipe', 'pipe']});
        const exited = new Promise(resolve => child.once('close', (code, signal) => { closed = {code, signal}; resolve(closed); }));
        child.on('error', error => { throw error; });
        child.stdout.on('data', bytes => { stdout += bytes; fs.writeFileSync(path.join(output, 'typescript-start-' + cycle + '.txt'), stdout); });
        child.stderr.on('data', bytes => { stderr += bytes; fs.writeFileSync(path.join(output, 'typescript-start-' + cycle + '.stderr'), stderr); });
        const ready = new RegExp('TASK_SERVICE_READY ' + instance + ' (\\d+) 18080');
        await waitFor(() => ready.test(stdout), 'compiled server listening', child);
        serverPid = Number(ready.exec(stdout)[1]);
        const record = {cycle, instance, serverPid, npmPid: child.pid, exit: null, retired: false};
        report.cycles.push(record); save('typescript-service.json', report);
        fs.writeFileSync(path.join(output, 'typescript-ready-' + cycle), 'TYPESCRIPT_READY ' + token + ' ' + cycle + '\n');
        const completed = 'HTTP_COMPLETED GET /tasks?complete=' + instance + ' 200';
        await waitFor(() => stdout.includes(completed), 'host HTTP acceptance', child);
        process.kill(serverPid, 'SIGTERM');
        await waitFor(() => closed !== undefined, 'npm start exit'); await exited;
        assert.deepEqual(closed, {code: 0, signal: null}); assert.equal(stderr, '');
        assert(stdout.includes('TASK_SERVICE_CLOSED ' + instance + ' ' + serverPid));
        await waitFor(() => !exists(serverPid) && !exists(child.pid), 'service processes reaped');
        record.exit = closed; record.retired = true;
        assert.deepEqual(fds(process.pid), baseline, 'controller descriptor growth');
        record.finalFDs = fds(process.pid);
        if (shell) assert.deepEqual(fds(shell), shellFDs, 'waiting shell descriptor growth');
        save('typescript-service.json', report);
    }
    report.status = 'PASS'; save('typescript-service.json', report);
    fs.writeFileSync(path.join(output, 'typescript-done'), 'TYPESCRIPT_DONE ' + token + '\n');
    console.log('TYPESCRIPT_SERVICE_PASS', token);
}
main().catch(error => {
    report.status = 'FAIL'; report.error = error.stack; save('typescript-service.json', report); console.error(error);
    if (serverPid && exists(serverPid)) process.kill(serverPid, 'SIGTERM');
    if (child && child.exitCode === null) child.kill('SIGTERM');
    process.exitCode = 1;
});
