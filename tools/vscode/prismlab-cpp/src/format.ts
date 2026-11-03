// format.ts - the formatting pipeline: clang-format firstLine, then codeformat through one persistent process.
// No dependency on vscode.

import { ChildProcess, spawn } from 'child_process';
import * as path from 'path';

/** Talks to `codeformat --server`: framed requests, answers in order. */
export class CodeformatServer
{
    private proc: ChildProcess | undefined;
    private buffer = Buffer.alloc(0);
    private readonly waiting: ((r: Buffer | undefined) => void)[] = [];
    private chain: Promise<unknown> = Promise.resolve();

    /** `cwd` is where codeformat looks for the nearest .codeformat file (the workspace folder). */
    constructor(private readonly exe: string, private readonly cwd?: string)
    {
    }

    private ensure(): ChildProcess
    {
        if (this.proc === undefined)
        {
            const p = spawn(this.exe, ['--server'], { stdio: ['pipe', 'pipe', 'ignore'], cwd: this.cwd });
            p.stdout?.on('data', (d: Buffer) =>
            {
                this.buffer = Buffer.concat([this.buffer, d]);
                this.drain();
            });
            p.stdin?.on('error', () => undefined);
            p.on('exit', () =>
            {
                this.proc = undefined;
                this.buffer = Buffer.alloc(0);
                for (const w of this.waiting.splice(0))
                {
                    w(undefined);
                }
            });
            this.proc = p;
        }
        return this.proc;
    }

    private drain(): void
    {
        for (;;)
        {
            const nl = this.buffer.indexOf(10);
            if (nl < 0 || this.waiting.length === 0)
            {
                return;
            }
            const header = this.buffer.subarray(0, nl).toString().split(' ');
            const length = Number(header[1]);
            if (this.buffer.length < nl + 1 + length)
            {
                return;
            }
            const body = this.buffer.subarray(nl + 1, nl + 1 + length);
            this.buffer = this.buffer.subarray(nl + 1 + length);
            (this.waiting.shift() as (r: Buffer | undefined) => void)(header[0] === 'R' ? Buffer.from(body) : undefined);
        }
    }

    /** Formats `text`; firstLine/last are 1-based line bounds (0, 0 = whole file). Undefined on any failure. */
    format(name: string, text: string, firstLine = 0, last = 0): Promise<string | undefined>
    {
        const run = async (): Promise<string | undefined> =>
        {
            const nameBytes = Buffer.from(name);
            const textBytes = Buffer.from(text);
            const result = new Promise<Buffer | undefined>((resolve) => this.waiting.push(resolve));
            const timer = setTimeout(() => this.dispose(), 10_000);
            try
            {
                const p = this.ensure();
                p.stdin?.write(Buffer.concat([Buffer.from(`F ${nameBytes.length} ${textBytes.length} ${firstLine} ${last}\n`), nameBytes, textBytes]));
            }
            catch
            {
                clearTimeout(timer);
                return undefined;
            }
            const r = await result;
            clearTimeout(timer);
            return r?.toString();
        };
        const next = this.chain.then(run, run);
        this.chain = next;
        return next;
    }

    dispose(): void
    {
        this.proc?.kill();
    }
}

export function runClangFormat(exe: string, file: string, text: string, lines?: [number, number]): Promise<string | undefined>
{
    return new Promise((resolve) =>
    {
        const args = ['--assume-filename=' + file];
        if (lines !== undefined)
        {
            args.push(`--lines=${lines[0]}:${lines[1]}`);
        }
        const p = spawn(exe, args, { cwd: path.dirname(file), stdio: ['pipe', 'pipe', 'ignore'] });
        const chunks: Buffer[] = [];
        p.stdout.on('data', (d: Buffer) => chunks.push(d));
        p.on('error', () => resolve(undefined));
        p.on('close', (code) => resolve(code === 0 ? Buffer.concat(chunks).toString() : undefined));
        p.stdin.on('error', () => undefined);
        p.stdin.end(text);
    });
}

const countLines = (s: string) => s.split('\n').length;
const MAX_ROUNDS = 4; // clang-format + codeformat pairs

/** clang-format, then codeformat. Range = 1-based inclusive lines. Undefined when a tool failed (leave the text alone). */
export async function formatPipeline(
    clangFormat: string,
    server: CodeformatServer,
    file: string,
    text: string,
    range?: [number, number]
): Promise<string | undefined>
{
    const cf = await runClangFormat(clangFormat, file, text, range);
    if (cf === undefined)
    {
        return undefined;
    }
    let last = 0;
    if (range !== undefined)
    {
        last = range[1] + (countLines(cf) - countLines(text));
    }
    let result = await server.format(file, cf, range === undefined ? 0 : range[0], last);
    // The standard's layout passes (.codeformat) can produce text that clang-format lays out differently again, so a
    // whole-document run repeats the pair until the text stops changing (the command-line pipeline does the same).
    for (let round = 1; range === undefined && result !== undefined && result !== text && round < MAX_ROUNDS; round++)
    {
        const again = await runClangFormat(clangFormat, file, result, undefined);
        const next = again === undefined ? undefined : await server.format(file, again, 0, 0);
        if (next === undefined || next === result)
        {
            break;
        }
        result = next;
    }
    return result;
}

/** Smallest single edit turning `a` into `b`, in offsets of `a`; undefined when equal. */
export function computeMinimalEdit(a: string, b: string): { start: number; end: number; newText: string } | undefined
{
    if (a === b)
    {
        return undefined;
    }
    let s = 0;
    while (s < a.length && s < b.length && a[s] === b[s])
    {
        s++;
    }
    let ea = a.length;
    let eb = b.length;
    while (ea > s && eb > s && a[ea - 1] === b[eb - 1])
    {
        ea--;
        eb--;
    }
    return { start: s, end: ea, newText: b.slice(s, eb) };
}
