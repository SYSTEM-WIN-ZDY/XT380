import {mkdir, readFile, rename, writeFile} from 'node:fs/promises';
import path from 'node:path';

export type TaskStatus = 'todo' | 'doing' | 'done';
export interface Task { id: string; title: string; status: TaskStatus }
interface Data { version: 1; nextId: number; tasks: Task[] }

export class ServiceError extends Error {
    constructor(public readonly status: number, public readonly code: string) { super(code); }
}

/** Serializes writes and publishes each complete JSON snapshot by rename. */
export class TaskRepository {
    private pending: Promise<void> = Promise.resolve();
    private constructor(private readonly file: string, private data: Data) {}

    static async open(directory: string): Promise<TaskRepository> {
        await mkdir(directory, {recursive: true});
        const file = path.join(directory, 'tasks.json');
        let data: Data = {version: 1, nextId: 1, tasks: []};
        try {
            data = JSON.parse(await readFile(file, 'utf8')) as Data;
            if (data.version !== 1 || !Number.isSafeInteger(data.nextId) || !Array.isArray(data.tasks)) {
                throw new Error('unsupported task data');
            }
        } catch (error) {
            if ((error as NodeJS.ErrnoException).code !== 'ENOENT') throw error;
        }
        return new TaskRepository(file, data);
    }

    list(): Task[] { return structuredClone(this.data.tasks); }

    get(id: string): Task {
        const item = this.data.tasks.find(task => task.id === id);
        if (!item) throw new ServiceError(404, 'task_not_found');
        return structuredClone(item);
    }

    private transaction<T>(operation: (draft: Data) => T): Promise<T> {
        const result = this.pending.then(async () => {
            const draft = structuredClone(this.data);
            const value = operation(draft);
            const temporary = this.file + '.tmp';
            await writeFile(temporary, JSON.stringify(draft) + '\n', 'utf8');
            await rename(temporary, this.file);
            this.data = draft;
            return structuredClone(value);
        });
        // A rejected request must not prevent the next valid transaction.
        this.pending = result.then(() => undefined, () => undefined);
        return result;
    }

    create(title: unknown): Promise<Task> {
        if (typeof title !== 'string' || !title.trim() || title.length > 128) {
            return Promise.reject(new ServiceError(400, 'invalid_title'));
        }
        return this.transaction(data => {
            const task: Task = {id: String(data.nextId++), title: title.trim(), status: 'todo'};
            data.tasks.push(task);
            return task;
        });
    }

    transition(id: string, status: unknown): Promise<Task> {
        return this.transaction(data => {
            const task = data.tasks.find(item => item.id === id);
            if (!task) throw new ServiceError(404, 'task_not_found');
            if (status !== 'todo' && status !== 'doing' && status !== 'done') {
                throw new ServiceError(400, 'invalid_status');
            }
            if (!((task.status === 'todo' && status === 'doing') || (task.status === 'doing' && status === 'done'))) {
                throw new ServiceError(409, 'invalid_transition');
            }
            task.status = status;
            return task;
        });
    }

    remove(id: string): Promise<void> {
        return this.transaction(data => {
            const index = data.tasks.findIndex(item => item.id === id);
            if (index < 0) throw new ServiceError(404, 'task_not_found');
            data.tasks.splice(index, 1);
        });
    }
}
