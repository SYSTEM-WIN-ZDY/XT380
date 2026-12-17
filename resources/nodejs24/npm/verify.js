'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const isNumber = require('is-number');
const colors = require('picocolors').createColors(true);
const token = process.env.XJ380_NPM_RUN_ID;
assert(token);
assert.equal(process.env.npm_lifecycle_event, 'verify');
assert.equal(isNumber(42), true);
assert.equal(isNumber('3.14'), true);
assert.equal(isNumber('not a number'), false);
assert.equal(isNumber(Infinity), false);
assert.equal(colors.green('XJ380'), '\x1b[32mXJ380\x1b[39m');
const installed = {};
for (const name of ['is-number', 'picocolors']) {
    installed[name] = require(name + '/package.json').version;
}
assert.deepEqual(installed, {'is-number': '7.0.0', picocolors: '1.1.1'});
const result = {token, runtime: process.version, installed, cwd: process.cwd(), event: process.env.npm_lifecycle_event};
fs.writeFileSync('npm-result.tmp', JSON.stringify(result, null, 2) + '\n');
fs.renameSync('npm-result.tmp', 'npm-result.json');
fs.appendFileSync('lifecycle.txt', 'verify\n');
console.log('NPM_RUN_PASS ' + token);
