'use strict';
const assert = require('node:assert/strict');
const dns = require('node:dns');
const fs = require('node:fs');
const https = require('node:https');
const output = process.argv[2];
const token = process.argv[3];
const evidence = {token, runtime: process.version, servers: dns.getServers(),
                  usingEnvProxy: process.execArgv.includes('--use-env-proxy')};
const deadline = setTimeout(() => { console.error('npm network probe timed out'); process.exit(1); }, 60000);
function save() {
    fs.writeFileSync(output + '/npm-network.json', JSON.stringify(evidence, null, 2) + '\n');
}
async function main() {
    save();
    evidence.lookup = await dns.promises.lookup('registry.npmjs.org', {family: 4});
    save();
    console.log('CASE_PASS dns-lookup ' + evidence.lookup.address);
    evidence.resolve4 = await dns.promises.resolve4('registry.npmjs.org');
    assert(evidence.resolve4.length > 0);
    save();
    console.log('CASE_PASS dns-resolve4 ' + evidence.resolve4.join(','));
    await new Promise((resolve, reject) => {
        const request = https.get('https://registry.npmjs.org/is-number/7.0.0', response => {
            evidence.tlsAuthorized = response.socket.authorized;
            evidence.tlsProtocol = response.socket.getProtocol();
            evidence.statusCode = response.statusCode;
            let body = '';
            response.setEncoding('utf8');
            response.on('data', data => { body += data; });
            response.on('error', reject);
            response.on('end', () => {
                try {
                    assert.equal(evidence.tlsAuthorized, true);
                    assert.equal(evidence.statusCode, 200);
                    const metadata = JSON.parse(body);
                    assert.equal(metadata.name, 'is-number');
                    assert.equal(metadata.version, '7.0.0');
                    evidence.package = {name: metadata.name, version: metadata.version, integrity: metadata.dist.integrity};
                    save();
                    resolve();
                } catch (error) { reject(error); }
            });
        });
        request.setTimeout(25000, () => request.destroy(new Error('HTTPS timeout')));
        request.on('error', reject);
    });
    console.log('CASE_PASS https-verified');
    console.log('NPM_NETWORK_PASS ' + token);
}
main().catch(error => { console.error(error); process.exitCode = 1; }).finally(() => clearTimeout(deadline));
