'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
assert.equal(process.version, 'v24.22.3');
assert.deepEqual(process.execArgv, []);
assert(!process.env.NODE_OPTIONS);
const lock = require('./package-lock.json');
let installed = 0, skipped = [];
for (const [relative, wanted] of Object.entries(lock.packages)) {
    if (!relative) continue;
    assert(wanted.resolved.startsWith('https://registry.npmjs.org/'));
    assert(wanted.integrity.startsWith('sha512-'));
    if (wanted.os && !wanted.os.includes('linux')) { skipped.push(relative); continue; }
    const actual = JSON.parse(fs.readFileSync(path.join(__dirname, relative, 'package.json'), 'utf8'));
    assert.equal(actual.version, wanted.version, relative);
    assert(!wanted.hasInstallScript, relative + ' unexpectedly runs an install script');
    assert(['MIT', 'ISC', 'BSD-3-Clause', 'BlueOak-1.0.0'].includes(wanted.license), relative);
    assert(fs.readdirSync(path.join(__dirname, relative)).some(name => /^(license|licence|copying)/i.test(name)), relative);
    ++installed;
}
assert.equal(installed, 91);
assert.deepEqual(skipped, ['node_modules/fsevents']);
assert.equal(require('express/package.json').version, '5.3.0');
assert.equal(require('nodemon/package.json').version, '3.1.14');
console.log('DEVELOPMENT_DEPENDENCIES_PASS ' + process.env.XJ380_DEV_TOKEN + ' packages=' + installed);
