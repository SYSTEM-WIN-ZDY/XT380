'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const event = process.argv[2];
const token = process.env.XJ380_EXPRESS_TOKEN || 'manual-express';
const output = process.env.XJ380_EXPRESS_OUTPUT || process.cwd();
assert.equal(process.env.npm_lifecycle_event, event);
assert.equal(process.env.npm_package_name, 'xj380-express-probe');
if (event === 'prestart') fs.writeFileSync('public/large.txt', '0123456789abcdef\n'.repeat(8192));
if (event === 'poststart') {
    const result = JSON.parse(fs.readFileSync(output + '/express-server.json', 'utf8'));
    assert.equal(result.closed, true);
    assert.equal(result.token, token);
}
fs.appendFileSync('lifecycle.txt', event + '\n');
console.log('CASE_PASS express-' + event);
