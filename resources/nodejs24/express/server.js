'use strict';
const assert = require('node:assert/strict');
const crypto = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');
const express = require('express');
const {snapshot, ancestors} = require('./resources.js');
const version = require('express/package.json').version;
const token = process.env.XJ380_EXPRESS_TOKEN || 'manual-express';
const output = process.env.XJ380_EXPRESS_OUTPUT || process.cwd();
const port = Number(process.env.PORT || 18080);
assert.equal(process.env.npm_lifecycle_event, 'start');
assert.equal(process.env.npm_package_name, 'xj380-express-probe');
assert.deepEqual(process.execArgv, []);
assert(!process.env.NODE_OPTIONS);
assert.equal(version, '5.3.0');

function expressHotLoop(seed) {
    let sum = seed;
    for (let i = 0; i < 2000; i++) sum = (sum + i) | 0;
    return sum;
}
let computed = 0;
for (let i = 0; i < 2000; i++) computed = expressHotLoop(computed);
assert.equal(computed, -296967296);
const app = express();
const completed = [];
const closedResponses = [];
const responseErrors = [];
let requests = 0;
let closing = false;
let listeningResources;
app.disable('x-powered-by');
app.use((request, response, next) => {
    request.probeIndex = ++requests;
    response.set('X-XJ380-Token', token);
    response.set('X-XJ380-Request', String(request.probeIndex));
    response.on('finish', () => completed.push({index: request.probeIndex, method: request.method,
                                              path: request.originalUrl, status: response.statusCode}));
    response.on('close', () => closedResponses.push({index: request.probeIndex, finished: response.writableFinished,
                                                   ended: response.writableEnded, destroyed: response.destroyed}));
    response.on('error', error => responseErrors.push({index: request.probeIndex, code: error.code,
                                                     message: error.message}));
    next();
});
app.use(express.json({limit: '64kb'}));
app.get('/health', (request, response) => {
    response.json({token, runtime: process.version, express: version, lifecycle: process.env.npm_lifecycle_event,
                   execArgv: process.execArgv, computed});
});
app.get('/api/items/:id', async (request, response) => {
    await new Promise(resolve => setTimeout(resolve, 5));
    response.json({token, id: request.params.id, query: request.query.q, index: request.probeIndex});
});
app.post('/api/echo', async (request, response) => {
    const encoded = JSON.stringify(request.body) + '\n';
    const temporary = path.join(output, 'express-body.tmp');
    await fs.promises.writeFile(temporary, encoded);
    await fs.promises.rename(temporary, path.join(output, 'express-body.json'));
    response.status(201).json({token, body: request.body,
                              sha256: crypto.createHash('sha256').update(encoded).digest('hex')});
});
app.use('/assets', express.static(path.join(__dirname, 'public')));
app.get('/api/error', async () => {
    const error = new Error('expected Express async error');
    error.status = 418;
    throw error;
});
app.post('/shutdown', (request, response) => {
    if (request.get('X-XJ380-Probe') !== token) return response.sendStatus(403);
    response.json({token, shutdown: true});
    setImmediate(() => process.kill(process.pid, 'SIGTERM'));
});
app.use((request, response) => response.status(404).json({token, error: 'not-found'}));
app.use((error, request, response, next) => {
    if (response.headersSent) return next(error);
    response.status(error.status || 500).json({token, error: error.status === 418 ? 'expected-async-error' : 'invalid-json'});
});
const server = app.listen(port, '0.0.0.0');
server.on('listening', () => {
    listeningResources = snapshot();
    const ready = 'EXPRESS_READY ' + token + '\n';
    fs.writeFileSync(path.join(output, 'express-ready.txt'), ready);
    console.log(ready.trim());
});
server.on('error', error => { console.error(error); process.exitCode = 1; });
process.on('SIGTERM', () => {
    if (closing) return;
    closing = true;
    server.close(error => {
        assert.ifError(error);
        const result = {token, runtime: process.version, express: version, closed: true, requests,
                        completed, closedResponses, responseErrors, execArgv: process.execArgv, computed,
                        pid: process.pid, ancestors: ancestors(Number(process.env.XJ380_PROBE_SHELL_PID || 0)),
                        listeningResources, closingResources: snapshot()};
        fs.writeFileSync(path.join(output, 'express-server.json'), JSON.stringify(result, null, 2) + '\n');
        console.log('EXPRESS_HTTP_PASS ' + token + ' requests=' + requests);
    });
});
