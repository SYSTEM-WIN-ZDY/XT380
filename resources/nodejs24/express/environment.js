'use strict';
const fs = require('node:fs');
const assert = require('node:assert/strict');
const output = process.argv[2];
const evidence = {expected: process.argv[3], token: process.env.XJ380_EXPRESS_TOKEN || null,
                  output: process.env.XJ380_EXPRESS_OUTPUT || null, port: process.env.PORT || null,
                  npmRun: process.env.XJ380_NPM_RUN_ID || null};
evidence.spreadToken = ({...process.env}).XJ380_EXPRESS_TOKEN || null;
evidence.keys = Object.keys(process.env).filter(name => name.startsWith('XJ380_'));
process.title = 'npm lifecycle environment regression ' + process.argv[3];
assert.equal(process.env.XJ380_EXPRESS_TOKEN, evidence.expected);
assert.equal(({...process.env}).XJ380_EXPRESS_TOKEN, evidence.expected);
assert.equal(process.env.XJ380_EXPRESS_OUTPUT, output);
assert.equal(process.env.XJ380_NPM_RUN_ID, evidence.expected);
evidence.titlePreservesEnvironment = true;
const file = fs.openSync(output + '/express-zero.txt', 'w');
assert.equal(fs.writeSync(file, Buffer.alloc(0)), 0);
assert.equal(fs.writevSync(file, [Buffer.alloc(0), Buffer.alloc(0)]), 0);
assert.equal(fs.fstatSync(file).size, 0);
fs.closeSync(file);
evidence.zeroWrites = true;
fs.writeFileSync(output + '/express-environment.json', JSON.stringify(evidence, null, 2) + '\n');
console.log('EXPRESS_ENVIRONMENT_PASS ' + evidence.expected);
