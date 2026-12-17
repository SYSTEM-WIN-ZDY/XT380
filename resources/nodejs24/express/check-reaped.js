'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const {status, descriptors, snapshot} = require('./resources.js');

async function main() {
    const [home, label, parent] = process.argv.slice(2);
    const parentPid = Number(parent);
    assert(parentPid > 0 && status(parentPid), 'probe shell must remain alive');
    assert.notEqual(parentPid, process.pid, 'observer must run in a separate child process');
    assert.deepEqual(process.execArgv, []);
    assert(!process.env.NODE_OPTIONS);
    const baselineFile = path.join(home, 'resources-baseline.json');
    let retired = [];
    if (label.startsWith('cycle-')) {
        const server = JSON.parse(fs.readFileSync(path.join(home, label, 'express-server.json'), 'utf8'));
        assert.equal(server.closed, true);
        assert(server.ancestors.length >= 2, 'must observe the server and npm ancestry');
        retired = server.ancestors;
        const deadline = Date.now() + 15000;
        while (retired.some(pid => status(pid) !== null) && Date.now() < deadline)
            await new Promise(resolve => setTimeout(resolve, 100));
        assert.deepEqual(retired.filter(pid => status(pid) !== null), [], 'npm/server processes were not reaped');
    }
    const result = {token: process.env.XJ380_NPM_RUN_ID, label, parentPid,
                    parentFDs: descriptors(parentPid), retired, ...snapshot()};
    if (label !== 'baseline') {
        const baseline = JSON.parse(fs.readFileSync(baselineFile, 'utf8'));
        assert.equal(result.parentPid, baseline.parentPid);
        assert.deepEqual(result.parentFDs, baseline.parentFDs, 'probe shell leaked descriptors');
    }
    fs.writeFileSync(path.join(home, 'resources-' + label + '.json'), JSON.stringify(result, null, 2) + '\n');
    console.log('RESOURCE_PASS ' + label);
}

main().catch(error => { console.error(error); process.exitCode = 1; });
