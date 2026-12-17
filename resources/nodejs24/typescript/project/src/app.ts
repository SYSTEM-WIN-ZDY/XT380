import express, {type ErrorRequestHandler} from 'express';
import {ServiceError, type TaskRepository} from './repository.js';

export function createApplication(repository: TaskRepository, instance: string) {
    const app = express();
    app.disable('x-powered-by');
    app.use(express.json({limit: '16kb'}));
    app.use((request, response, next) => {
        response.set('x-service-instance', instance);
        response.once('finish', () => console.log('HTTP_COMPLETED', request.method, request.originalUrl, response.statusCode));
        next();
    });
    app.get('/health', (_request, response) => response.json({status: 'ok', instance, runtime: process.version,
        pid: process.pid, execArgv: process.execArgv, nodeOptions: process.env.NODE_OPTIONS ?? null}));
    app.get('/tasks', (_request, response) => response.json({tasks: repository.list()}));
    app.get('/tasks/:id', (request, response) => response.json(repository.get(request.params.id)));
    app.post('/tasks', async (request, response) => response.status(201).json(await repository.create(request.body?.title)));
    app.patch('/tasks/:id', async (request, response) => response.json(await repository.transition(request.params.id, request.body?.status)));
    app.delete('/tasks/:id', async (request, response) => { await repository.remove(request.params.id); response.status(204).end(); });
    const errors: ErrorRequestHandler = (error, _request, response, _next) => {
        if (error instanceof ServiceError) response.status(error.status).json({error: error.code});
        else if (error instanceof SyntaxError) response.status(400).json({error: 'invalid_json'});
        else { console.error(error); response.status(500).json({error: 'internal_error'}); }
    };
    app.use(errors);
    return app;
}
