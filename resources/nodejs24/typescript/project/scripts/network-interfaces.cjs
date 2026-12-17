'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {descriptors} = require('./resources.cjs');

assert.equal(process.version, 'v24.22.3');
assert.deepEqual(process.execArgv, []);
assert(!process.env.NODE_OPTIONS);
const interfaces = os.networkInterfaces();
assert(interfaces.lo.some(item => item.family === 'IPv4' && item.address === '127.0.0.1' && item.internal));
const ethernet = interfaces.e0.find(item => item.family === 'IPv4');
assert.equal(ethernet.address, '10.0.2.15');
assert.equal(ethernet.netmask, '255.255.255.0');
assert.equal(ethernet.cidr, '10.0.2.15/24');
assert.equal(ethernet.mac, '52:54:00:12:34:56');
assert.equal(ethernet.internal, false);
const baselineFDs = descriptors(process.pid);
for (let count = 0; count < 32; ++count) assert.deepEqual(os.networkInterfaces(), interfaces);
const finalFDs = descriptors(process.pid);
assert.deepEqual(finalFDs, baselineFDs);
fs.writeFileSync(path.join(process.argv[2], 'network-interfaces.json'), JSON.stringify({
    status: 'PASS', runtime: process.version, execArgv: process.execArgv, interfaces, queries: 33,
    baselineFDs, finalFDs,
}, null, 2) + '\n');
console.log('NETWORK_INTERFACES_PASS');
