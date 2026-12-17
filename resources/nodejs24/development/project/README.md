# Node.js 24 development project

The unchanged Express 5.3.0 and nodemon 3.1.14 packages are installed with
`npm ci` from the committed lockfile. Linux installs 91 packages; the sole
Darwin-only optional fsevents package is skipped normally. Dependencies are
user-space JavaScript, with MIT (80), ISC (9), BSD-3-Clause (1), and BlueOak-1.0.0
(1) notices retained in their installed packages. No new kernel library is linked.

The QEMU acceptance runner copies this uninstalled project to a disposable
user home. Its controller starts `npm run dev` once and changes files under
`src`; nodemon performs all eight automatic restarts. The host independently
checks nine generations through HTTP before permitting the next edit. The
controller never manually restarts a server between edits. Each generation
runs a worker thread with default JIT, and old server PIDs must be reaped.

Both nodemon `legacyWatch` and chokidar `usePolling` are false, including the
CHOKIDAR_USEPOLLING environment override. Coordination-file polling in the
acceptance controller only synchronizes host HTTP checks; it does not watch
application source or restart the service. The project does not patch packages,
preload modules or disable JIT. See tests/run_node_development_qemu.py for the
cold-cache, SHA-512, HTTP, process and descriptor checks.

The `probe.js` controller supplies the output directory, nonce and generation
metadata required by this test service. Run the supplied QEMU acceptance runner
to exercise the complete project; this fixture is not a standalone web template.
