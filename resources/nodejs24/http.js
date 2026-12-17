'use strict';
const http = require('node:http');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const output = process.argv[2];
const token = process.argv[3];
let requests = 0;
const server = http.createServer((request, response) => {
    requests++;
    response.writeHead(200, {'content-type': 'application/json', 'connection': 'close'});
    response.end(JSON.stringify({runtime: process.version, token, path: request.url, requests}) + '\n');
    if (request.url === '/shutdown') setImmediate(() => process.kill(process.pid, 'SIGTERM'));
});
server.on('error', error => { console.error(error); process.exitCode = 1; });
server.listen(18080, '0.0.0.0', () => {
    fs.writeFileSync(output + '/http-ready.txt', 'NODE_HTTP_READY ' + token + '\n');
    console.log('NODE_HTTP_READY ' + token);
});
process.on('SIGTERM', () => {
    server.close(error => {
        assert.ifError(error);
        fs.writeFileSync(output + '/http-count.txt', String(requests) + '\n');
        console.log('NODE_HTTP_PASS requests=' + requests);
    });
});
