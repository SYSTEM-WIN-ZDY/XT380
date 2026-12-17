'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {execFile, fork} = require('node:child_process');
assert.deepEqual(process.execArgv, []);
assert(!process.env.NODE_OPTIONS);
if (process.argv[2] === 'child') {
    const childReport = {pid: process.pid, argv: process.argv, connected: process.connected,
                         channelFD: process.channel && process.channel.fd};
    const saveChild = () => fs.writeFileSync(path.join(process.argv[4], 'ipc-child.json'), JSON.stringify(childReport, null, 2) + '\n');
    process.on('uncaughtException', error => { childReport.error = error.stack; saveChild(); process.exit(1); });
    saveChild();
    process.send({kind: 'ready', token: process.argv[3], pid: process.pid});
    process.once('message', message => {
        assert.deepEqual(message, {kind: 'ping', text: '子进程消息'});
        process.send({kind: 'pong', text: message.text, pid: process.pid}, () => process.disconnect());
    });
} else {
    const [phase, output, token] = process.argv.slice(2);
    const result = {phase, token, runtime: process.version, pid: process.pid, cases: [], status: 'RUNNING'};
    let child;
    const save = () => fs.writeFileSync(path.join(output, phase + '.json'), JSON.stringify(result, null, 2) + '\n');
    const descriptors = () => fs.readdirSync('/proc/self/fd').map(Number).sort((a, b) => a - b);
    const sleep = ms => new Promise(resolve => setTimeout(resolve, ms));
    const ps = () => new Promise((resolve, reject) => execFile('ps', ['-A', '-o', 'ppid,pid'],
        {timeout: 30000}, (error, stdout, stderr) => {
            if (error) { reject(error); return; }
            try {
                assert.equal(stderr, '');
                assert(stdout.split('\n').some(line => Number(line.trim().split(/\s+/)[1]) === process.pid), stdout);
                resolve();
            } catch (error) { reject(error); }
        }));
    let timeoutReject;
    const timeout = new Promise((resolve, reject) => { timeoutReject = reject; });
    const deadline = setTimeout(() => timeoutReject(new Error('child-process IPC deadline')), 180000);
    async function main() {
        save();
        await ps();
        await sleep(100);
        const baseline = descriptors();
        await ps(); result.cases.push('spawn-captured-stdout'); save();
        child = fork(__filename, ['child', token, output], {execArgv: [], stdio: ['ignore', 'pipe', 'pipe', 'ipc']});
        let stdout = '', stderr = '';
        child.stdout.on('data', data => { stdout += data; result.childStdout = stdout; save(); });
        child.stderr.on('data', data => { stderr += data; result.childStderr = stderr; save(); });
        child.on('exit', (code, signal) => { result.childExit = {code, signal}; save(); });
        const messages = [];
        child.on('message', message => {
            messages.push(message); result.messages = messages; save();
            if (message.kind === 'ready') child.send({kind: 'ping', text: '子进程消息'});
        });
        const closed = await new Promise((resolve, reject) => {
            child.once('error', reject);
            child.once('close', (code, signal) => resolve({code, signal}));
        });
        assert.deepEqual(closed, {code: 0, signal: null});
        assert.deepEqual(messages, [{kind: 'ready', token, pid: child.pid},
                                   {kind: 'pong', text: '子进程消息', pid: child.pid}]);
        assert.equal(stdout, ''); assert.equal(stderr, '');
        result.cases.push('fork-ipc', 'child-close');
        for (let iteration = 0; fs.existsSync('/proc/' + child.pid) && iteration < 100; ++iteration) await sleep(100);
        assert(!fs.existsSync('/proc/' + child.pid), 'fork child not reaped');
        result.cases.push('child-reaped');
        await sleep(100);
        assert.deepEqual(descriptors(), baseline, 'child-process descriptors leaked');
        result.cases.push('fd-recovery');
        result.status = 'PASS'; save(); clearTimeout(deadline);
        console.log('NODE_FEATURE_PASS', phase, token);
    }
    Promise.race([main(), timeout]).catch(error => {
        result.status = 'FAIL'; result.error = error.stack; save(); clearTimeout(deadline);
        if (child) {
            if (child.exitCode === null) child.kill('SIGTERM');
            if (child.connected) child.disconnect();
            child.stdout.destroy(); child.stderr.destroy();
        }
        console.error(error); process.exitCode = 1;
    });
}
