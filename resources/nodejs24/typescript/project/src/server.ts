import {randomUUID} from 'node:crypto';
import path from 'node:path';
import {createApplication} from './app.js';
import {TaskRepository} from './repository.js';

const instance = process.env.SERVICE_INSTANCE || randomUUID();
const repository = await TaskRepository.open(process.env.DATA_DIR || path.join(process.cwd(), 'data'));
const app = createApplication(repository, instance);
const server = app.listen(Number(process.env.PORT || 18080), '0.0.0.0', () => {
    const address = server.address();
    if (!address || typeof address === 'string') throw new Error('missing TCP listener');
    console.log('TASK_SERVICE_READY', instance, process.pid, address.port);
});
let closing = false;
function close() {
    if (closing) return;
    closing = true;
    server.close(error => {
        if (error) { console.error(error); process.exitCode = 1; }
        else console.log('TASK_SERVICE_CLOSED', instance, process.pid);
    });
}
process.once('SIGINT', close);
process.once('SIGTERM', close);
