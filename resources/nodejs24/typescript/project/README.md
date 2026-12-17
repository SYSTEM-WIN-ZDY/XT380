# TypeScript task service

This runnable Express service compiles strict TypeScript with the unchanged
TypeScript compiler. Its JSON task repository persists Unicode data by atomic
replacement and serializes concurrent writes. The compiled tests use Node's
standard test runner and a real loopback HTTP listener.

```
npm ci
npm run build
npm test
npm start
```

The service listens on port 18080. `PORT`, `DATA_DIR`, and `SERVICE_INSTANCE`
configure its listener, persisted data directory, and instance identifier.
`GET /tasks`, `POST /tasks`, `PATCH /tasks/:id`, and `DELETE /tasks/:id` manage
tasks. Status progresses from todo to doing to done. `/health` identifies the
running instance. No TypeScript execution shortcut or JIT-disabling option is
used: the service runs JavaScript emitted into `dist`.

The development dependencies also pin the original `@xingjisoft/neutrino`
distribution. `npm run neutrino -- --help` shows its CLI.
Run the original detached Web launcher with either installed entry point:

```
NEUTRINO_HOME="$HOME/neutrino-demo" ./node_modules/.bin/neutrino web --no-tray --port 8765
NEUTRINO_HOME="$HOME/neutrino-demo" npm run neutrino:web -- --port 8765
```

The Web console retains authentication and its management API. The current
kernel supplies bounded contiguous ext4 reads, sleeping child waits and
collection of Linux children adopted by the kernel after their parent exits.
The published package, its 12-second background startup deadline and Node's
default JIT are unchanged. `NEUTRINO_HOME` selects an isolated configuration
directory. `npm run neutrino:serve -- --port 8765` remains available to run the
original `background run` service directly in the foreground.
Neutrino is tested as its published distribution, independently of this
service's TypeScript compilation. Its package does not publish the TypeScript
source or upstream test suite. Installed dependency notices are preserved.
