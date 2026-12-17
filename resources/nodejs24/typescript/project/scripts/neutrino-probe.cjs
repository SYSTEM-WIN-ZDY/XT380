'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {spawn} = require('node:child_process');
const {descriptors: fds, initializeChildStdio} = require('./resources.cjs');
const [output, token] = process.argv.slice(2);
const directory = path.join(output, 'neutrino-home');
const statusFile = path.join(directory, 'background.json');
const mode = process.env.XJ380_NEUTRINO_LAUNCH || 'serve';
const launch = process.env.XJ380_NEUTRINO_COMMAND || 'npm';
const report = {status: 'RUNNING', token, runtime: process.version, execArgv: process.execArgv,
    nodeOptions: process.env.NODE_OPTIONS || null, mode, launch};
const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
function save(name, value) {
    const destination = path.join(output, name), temporary = destination + '.tmp-' + process.pid;
    fs.writeFileSync(temporary, JSON.stringify(value, null, 2) + '\n'); fs.renameSync(temporary, destination);
}
function exists(pid) { return fs.existsSync('/proc/' + pid + '/status'); }
async function waitFor(predicate, label) {
    const deadline = Date.now() + 300000;
    while (!predicate()) { assert(Date.now() < deadline, 'timeout: ' + label); await sleep(100); }
}
let child, service;
const descendants = new Set();
function observeChildren() {
    const parents = [];
    for (const entry of fs.readdirSync('/proc')) {
        if (!/^\d+$/.test(entry)) continue;
        try {
            const status = fs.readFileSync('/proc/' + entry + '/status', 'utf8');
            const parent = /^PPid:\s+(\d+)/m.exec(status);
            if (parent) parents.push([Number(entry), Number(parent[1])]);
        } catch (error) { if (error.code !== 'ENOENT') throw error; }
    }
    let changed;
    do {
        changed = false;
        for (const [pid, parent] of parents) if (descendants.has(parent) && !descendants.has(pid)) {
            descendants.add(pid); changed = true;
        }
    } while (changed);
}
async function main() {
    assert.equal(process.version, 'v24.22.3'); assert.deepEqual(process.execArgv, []); assert(!process.env.NODE_OPTIONS);
    assert(!fs.existsSync(directory), 'Neutrino must start with a fresh isolated configuration');
    await initializeChildStdio();
    const baseline = fds(process.pid), shell = Number(process.env.XJ380_PROBE_SHELL_PID), shellFDs = shell ? fds(shell) : [];
    report.baselineFDs = baseline;
    let stdout = '', stderr = '', closed;
    assert(['serve', 'web'].includes(mode)); assert(['npm', 'direct'].includes(launch));
    const command = launch === 'direct' ? path.join(process.cwd(), 'node_modules/.bin/neutrino') : 'npm';
    const args = launch === 'direct' ? (mode === 'web' ? ['web', '--no-tray'] : ['background', 'run', '--no-tray']) :
        ['run', 'neutrino:' + mode, '--'];
    args.push('--port', '18080', '--host', '0.0.0.0');
    report.command = [command, ...args];
    const startedAt = Date.now();
    child = spawn(command, args, {
        env: {...process.env, NEUTRINO_HOME: directory, NEUTRINO_API_PORT: '0'}, stdio: ['ignore', 'pipe', 'pipe']});
    descendants.add(child.pid);
    child.stdout.on('data', bytes => { stdout += bytes; fs.writeFileSync(path.join(output, 'neutrino-web.txt'), stdout); });
    child.stderr.on('data', bytes => { stderr += bytes; fs.writeFileSync(path.join(output, 'neutrino-web.stderr'), stderr); });
    child.once('close', (code, signal) => { closed = {code, signal}; });
    child.on('error', error => { throw error; });
    await waitFor(() => closed || (mode === 'web' ? stdout.includes('Serving saved conversations.') :
        fs.existsSync(statusFile)), 'Neutrino Web startup');
    assert(!closed, stdout + '\n' + stderr);
    report.startupMs = Date.now() - startedAt;
    service = JSON.parse(fs.readFileSync(statusFile, 'utf8'));
    assert.equal(service.port, 18080); assert.equal(service.host, '0.0.0.0'); assert.equal(service.auth_required, true);
    assert.equal(service.owner_pids.length, mode === 'web' ? 1 : 0);
    if (mode === 'serve') assert.equal(service.resident, true);
    report.npmPid = child.pid; report.servicePid = service.pid; report.ownerPid = service.owner_pids[0] || null;
    if (launch === 'direct' && mode === 'web') assert.equal(report.ownerPid, child.pid);
    report.serviceArgv = fs.readFileSync('/proc/' + service.pid + '/cmdline', 'utf8').split('\0').filter(Boolean);
    assert(!report.serviceArgv.some(arg => /^--(?:jitless|no-opt|no-turbofan)(?:=|$)/.test(arg)));
    descendants.add(service.pid); if (report.ownerPid) descendants.add(report.ownerPid);
    observeChildren();
    const observer = setInterval(observeChildren, 500); observer.unref();
    save('neutrino.json', report);
    // This credential belongs solely to this disposable VM. The host needs it
    // for the upstream service's authenticated ping and graceful stop endpoints.
    fs.writeFileSync(path.join(output, 'neutrino-ready'), 'NEUTRINO_READY ' + token + ' ' +
        JSON.stringify({pid: service.pid, serviceToken: service.token}) + '\n');
    await waitFor(() => !fs.existsSync(statusFile), 'host Web/API acceptance and service shutdown');
    await waitFor(() => !exists(service.pid), 'Neutrino service reaped');
    if (report.ownerPid) process.kill(report.ownerPid, 'SIGTERM');
    await waitFor(() => closed !== undefined, 'Neutrino owner exit');
    assert.deepEqual(closed, {code: 0, signal: null});
    await waitFor(() => (!report.ownerPid || !exists(report.ownerPid)) && !exists(child.pid), 'Neutrino owner/npm reaped');
    observeChildren();
    await waitFor(() => { observeChildren(); return [...descendants].every(pid => !exists(pid)); },
        'Neutrino descendants reaped');
    clearInterval(observer);
    report.descendantPids = [...descendants].sort((a, b) => a - b); report.descendantsReaped = true;
    assert.deepEqual(fds(process.pid), baseline); if (shell) assert.deepEqual(fds(shell), shellFDs);
    report.finalFDs = fds(process.pid);
    report.status = 'PASS'; report.exit = closed; report.auth = true;
    report.config = JSON.parse(fs.readFileSync(path.join(directory, 'config.json'), 'utf8'));
    save('neutrino.json', report);
    fs.writeFileSync(path.join(output, 'neutrino-done'), 'NEUTRINO_DONE ' + token + '\n');
    console.log('NEUTRINO_WEB_PASS', token);
}
main().catch(error => {
    report.status = 'FAIL'; report.error = error.stack;
    report.descendantPids = [...descendants].filter(Number.isInteger).sort((a, b) => a - b);
    report.remainingProcesses = report.descendantPids.filter(exists).map(pid => {
        try { return {pid, status: fs.readFileSync('/proc/' + pid + '/status', 'utf8')}; }
        catch (error) { return {pid, error: error.code}; }
    });
    save('neutrino.json', report); console.error(error);
    for (const pid of new Set([service?.pid, report.ownerPid, child?.pid, ...descendants])) if (pid && exists(pid)) {
        try { process.kill(pid, 'SIGTERM'); } catch (error) { if (error.code !== 'ESRCH') throw error; }
    }
    process.exitCode = 1;
});
