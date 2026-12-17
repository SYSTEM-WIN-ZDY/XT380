'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {Worker} = require('node:worker_threads');
const express = require('express');
const {ancestors} = require('./resources');
const source = require('./src/message');
const output = process.env.XJ380_DEV_OUTPUT;
const token = process.env.XJ380_DEV_TOKEN;
const generation = JSON.parse(fs.readFileSync(path.join(output, 'generation.json'), 'utf8')).generation;
assert.deepEqual(process.execArgv, []);
assert(!process.env.NODE_OPTIONS);
function files(directory, prefix = '') {
    return fs.readdirSync(directory, {withFileTypes: true}).flatMap(entry => entry.isDirectory() ?
        files(path.join(directory, entry.name), prefix + entry.name + '/') : [prefix + entry.name]).sort();
}
function save(name, data) {
    const destination = path.join(output, name);
    const temporary = destination + '.tmp-' + process.pid;
    fs.writeFileSync(temporary, JSON.stringify(data, null, 2) + '\n');
    fs.renameSync(temporary, destination);
}
const report = {token, generation, pid: process.pid, runtime: process.version, execArgv: process.execArgv,
                express: require('express/package.json').version, ...source, files: files(path.join(__dirname, 'src')),
                ancestors: ancestors(Number(process.env.XJ380_DEV_CONTROLLER)), requests: [], closed: false};
const worker = new Worker(path.join(__dirname, 'worker.js'));
worker.on('error', error => { console.error(error); process.exitCode = 1; });
worker.once('message', result => {
    assert.equal(result.computed, -296967296);
    assert.equal(result.pid, process.pid);
    assert(result.threadId > 0);
    report.worker = result;
    const app = express();
    app.disable('x-powered-by');
    app.use((request, response, next) => {
        response.set('x-xj380-token', token);
        report.requests.push({method: request.method, url: request.url});
        next();
    });
    app.get('/health', (request, response) => response.json(report));
    app.post('/advance', (request, response) => {
        assert.equal(request.query.token, token);
        assert.equal(Number(request.query.generation), generation);
        response.once('finish', () => save('ack-' + generation + '.json', {token, generation, pid: process.pid}));
        response.json({token, generation, pid: process.pid});
    });
    const server = app.listen(Number(process.env.PORT || 18080), '0.0.0.0', () => {
        save('server-' + generation + '.json', report);
        fs.writeFileSync(path.join(output, 'server-ready-' + generation + '.txt'),
                         'SERVER_READY ' + token + ' ' + generation + '\n');
        console.log('SERVER_READY', token, generation, process.pid);
    });
    server.on('error', error => { console.error(error); process.exitCode = 1; });
    let closing = false;
    function close() {
        // Nodemon's quit path sends SIGINT as well as SIGTERM. Both signals
        // must enter the same idempotent shutdown while worker exit is pending.
        if (closing) return;
        closing = true;
        server.close(async error => {
            assert.ifError(error);
            worker.postMessage('close');
            await new Promise(resolve => worker.once('exit', resolve));
            report.closed = true;
            save('server-' + generation + '.json', report);
            console.log('SERVER_CLOSED', token, generation, process.pid);
        });
    }
    process.once('SIGTERM', close);
    process.once('SIGINT', close);
});
