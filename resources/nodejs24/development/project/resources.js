'use strict';
const fs = require('node:fs');

function status(pid) {
    try {
        return fs.readFileSync('/proc/' + pid + '/status', 'utf8');
    } catch (error) {
        if (error.code === 'ENOENT' || error.code === 'ESRCH') return null;
        throw error;
    }
}

function descriptors(pid) {
    // Read another process's FD directory when checking the waiting shell;
    // the descriptor opened by readdir itself then cannot affect the result.
    return fs.readdirSync('/proc/' + pid + '/fd').map(Number).sort((a, b) => a - b);
}

function ancestors(stopPid) {
    const result = [];
    if (!stopPid) return result;
    let pid = process.pid;
    while (pid && pid !== stopPid) {
        if (result.includes(pid)) throw new Error('cyclic process ancestry');
        const value = status(pid);
        if (!value) throw new Error('missing live ancestor ' + pid);
        const parent = /^PPid:\s+(\d+)/m.exec(value);
        if (!parent) throw new Error('missing PPid for ' + pid);
        result.push(pid);
        pid = Number(parent[1]);
    }
    if (pid !== stopPid) throw new Error('npm process is not a descendant of the probe shell');
    return result;
}

function snapshot() {
    const meminfo = fs.readFileSync('/proc/meminfo', 'utf8');
    const free = /^MemFree:\s+(\d+) kB/m.exec(meminfo);
    if (!free) throw new Error('missing physical memory sample');
    return {pid: process.pid, fds: descriptors(process.pid), memory: process.memoryUsage(),
            active: process.getActiveResourcesInfo().sort(), freePhysicalKiB: Number(free[1])};
}

module.exports = {status, descriptors, ancestors, snapshot};
