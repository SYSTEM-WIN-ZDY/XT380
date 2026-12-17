'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const lock = require('./package-lock.json');
const token = process.env.XJ380_EXPRESS_TOKEN || 'manual-express';
const packages = {};
for (const [relative, expected] of Object.entries(lock.packages)) {
    if (!relative) continue;
    const installed = JSON.parse(fs.readFileSync(path.join(__dirname, relative, 'package.json'), 'utf8'));
    assert.equal(installed.version, expected.version, relative);
    assert(expected.resolved.startsWith('https://registry.npmjs.org/'));
    assert(expected.integrity.startsWith('sha512-'));
    packages[relative] = {name: installed.name, version: installed.version, integrity: expected.integrity};
}
assert.equal(require('express/package.json').version, '5.3.0');
function checkJavaScript(directory) {
    for (const entry of fs.readdirSync(directory, {withFileTypes: true})) {
        const name = path.join(directory, entry.name);
        if (entry.isDirectory()) checkJavaScript(name);
        else assert(!entry.name.endsWith('.node'), 'unexpected native addon: ' + name);
    }
}
checkJavaScript(path.join(__dirname, 'node_modules'));
fs.writeFileSync('dependencies.json', JSON.stringify({token, runtime: process.version, packages}, null, 2) + '\n');
console.log('EXPRESS_DEPENDENCIES_PASS ' + token + ' packages=' + Object.keys(packages).length);
