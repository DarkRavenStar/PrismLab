// Resolver.ts - finds the field order of the struct behind an initializer list. No dependency on vscode.
//
// Two sources, both fail closed (undefined means "do not guess"):
//   1. clangd (LSP request textDocument/ast) tells which type the '{' initializes, even for call arguments and macros;
//   2. `clang -Xclang -ast-dump=json -Xclang -ast-dump-filter=<Type>` lists the fields of that type in declaration order.
// When clangd is not available the type comes from the text written before the '{' (initlist.typeBefore).

import { ChildProcess, spawn, spawnSync } from 'child_process';
import * as fs from 'fs';
import * as path from 'path';

export interface FieldInfo
{
    typeName: string; // qualified, as the compiler spells it, e.g. gfx::Texture
    fields: string[]; // declaration order
}

export interface Position
{
    line: number;
    character: number;
}

export interface Settings
{
    clangdPath: string;
    clangPath: string;
    compileCommandsDir: string;
    clangdArgs?: string[]; // extra clangd arguments, e.g. --query-driver=... (taken from the clangd extension's settings)
    fallbackFlags?: string[]; // flags for files without a compile database entry
}

/** How long a name that PATH did not hold stays unfound without asking again (lint asks on every edit; a tool installed later is found after this). */
export const TOOL_MISS_SECONDS = 10;
/** How long a found tool is trusted without asking again: a copy installed earlier on PATH, or a lost execute permission, is noticed after this. */
export const TOOL_HIT_SECONDS = 30;
const pathLookups = new Map<string, { found: string | undefined; at: number }>();

/** Forgets every PATH lookup (a test, or the user changed the environment). */
export function clearToolCache(): void
{
    pathLookups.clear();
}

/** `where` / `which` for one name, cached: a hit is trusted for TOOL_HIT_SECONDS while the file exists, a miss for TOOL_MISS_SECONDS; both per PATH value. The spawn blocks the extension host. */
function lookupOnPath(name: string): string | undefined
{
    const key = name + '\0' + (process.env.PATH ?? '');
    const known = pathLookups.get(key);
    if (known !== undefined && (known.found === undefined ? Date.now() - known.at < TOOL_MISS_SECONDS * 1000 : Date.now() - known.at < TOOL_HIT_SECONDS * 1000 && fs.existsSync(known.found)))
    {
        return known.found;
    }
    const r = spawnSync(process.platform === 'win32' ? 'where' : 'which', [name], { encoding: 'utf8' });
    const found = r.status === 0 && r.stdout.trim() !== '' ? r.stdout.split(/\r?\n/)[0].trim() : undefined;
    pathLookups.set(key, { found, at: Date.now() });
    return found;
}

/** Where a tool comes from, in this order: the setting (a path, or a bare name looked up on PATH), then PATH. Nothing else is searched; no per-machine folders. */
export function findTool(configured: string, names: string[]): string | undefined
{
    if (configured !== '')
    {
        if (fs.existsSync(configured))
        {
            return configured;
        }
        if (/[\\/]/.test(configured))
        {
            return undefined; // a path that does not exist: an error, not a silent search
        }
        names = [configured]; // a bare name such as clangd's default `clangd`: look that name up on PATH
    }
    for (const name of names)
    {
        const found = lookupOnPath(name);
        if (found !== undefined)
        {
            return found;
        }
    }
    return undefined;
}

/** The spellings of the program, the current one first: a case-sensitive file system (Linux) finds only the exact one. */
export const CODEFORMAT_NAMES = ['CodeFormat', 'codeformat'];

/** The codeformat for a project: its own build (Tools/Bin) wins over the setting and PATH. Format and lint both use this one rule. */
export function findCodeformat(markerFolder: string, configured: string): string | undefined
{
    return projectCodeformat(markerFolder) ?? findTool(configured, CODEFORMAT_NAMES);
}

/** The codeformat built inside the project: Tools/Bin/CodeFormat(.exe), or the older codeformat(.exe), in the folder of the .codeformat marker or above it. */
export function projectCodeformat(markerFolder: string): string | undefined
{
    const suffix = process.platform === 'win32' ? '.exe' : '';
    for (let dir = markerFolder; ; dir = path.dirname(dir))
    {
        for (const name of CODEFORMAT_NAMES)
        {
            const candidate = path.join(dir, 'Tools', 'Bin', name + suffix);
            if (fs.existsSync(candidate))
            {
                return candidate;
            }
        }
        if (path.dirname(dir) === dir)
        {
            return undefined;
        }
    }
}

/** Changes whenever the exe is rebuilt or replaced: a running server that started with another stamp is stale. */
export function exeStamp(exe: string): string
{
    try
    {
        const info = fs.statSync(exe);
        return `${info.mtimeMs}:${info.size}`;
    }
    catch
    {
        return '';
    }
}

/** The error shown when findTool found nothing: names the setting to fill in and what was searched. */
export function missingToolMessage(tool: string, setting: string, configured: string): string
{
    return configured !== ''
        ? `PrismLab Code Formatter: ${tool} not found at "${configured}" (setting ${setting}). Fix the path or clear the setting to search PATH.`
        : `PrismLab Code Formatter: ${tool} not found on PATH. Install it or set ${setting} to its full path.`;
}

// -- compile flags ------------------------------------------------------------------------------------------------------

const DEFAULT_FLAGS = ['-std=c++20'];

/** `CompilationDatabase: Build/Window` from a .clangd file, resolved against its folder; undefined when absent. */
function clangdDatabaseDir(dir: string): string | undefined
{
    const f = path.join(dir, '.clangd');
    if (!fs.existsSync(f))
    {
        return undefined;
    }
    const m = /^\s*CompilationDatabase:\s*(\S+)/m.exec(fs.readFileSync(f, 'utf8'));
    return m === null ? undefined : path.resolve(dir, m[1]);
}

export function flagsFor(file: string, settings: Settings): string[]
{
    const dirs: string[] = [];
    if (settings.compileCommandsDir !== '')
    {
        dirs.push(settings.compileCommandsDir);
    }
    for (let d = path.dirname(file), prev = ''; d !== prev; prev = d, d = path.dirname(d))
    {
        const configured = clangdDatabaseDir(d);
        if (configured !== undefined)
        {
            dirs.push(configured);
        }
        dirs.push(d, path.join(d, 'Build'), path.join(d, 'build'));
    }
    for (const dir of dirs)
    {
        const cc = path.join(dir, 'compile_commands.json');
        if (fs.existsSync(cc))
        {
            try
            {
                const entries = JSON.parse(fs.readFileSync(cc, 'utf8')) as { file: string; directory?: string; command?: string; arguments?: string[] }[];
                const want = path.normalize(file).toLowerCase();
                const resolved = (e: { file: string; directory?: string }) => path.normalize(path.resolve(e.directory ?? dir, e.file)).toLowerCase();
                // A header or example outside the database borrows the flags of the nearest entry, as clangd does.
                const folder = path.dirname(want);
                const hit = entries.find((e) => resolved(e) === want) ??
                    entries.find((e) => path.dirname(resolved(e)) === folder) ??
                    entries.find((e) => resolved(e).startsWith(path.dirname(folder))) ??
                    entries[0];
                if (hit !== undefined)
                {
                    const args = hit.arguments ?? splitCommand(hit.command ?? '');
                    return cleanArgs(args.slice(1), file);
                }
            }
            catch
            {
                // fall through to the next candidate
            }
        }
        const cf = path.join(dir, 'compile_flags.txt');
        if (fs.existsSync(cf))
        {
            return fs.readFileSync(cf, 'utf8').split(/\r?\n/).map((s) => s.trim()).filter((s) => s !== '');
        }
    }
    return settings.fallbackFlags !== undefined && settings.fallbackFlags.length > 0 ? settings.fallbackFlags : DEFAULT_FLAGS;
}

function splitCommand(cmd: string): string[]
{
    const out: string[] = [];
    const re = /"((?:[^"\\]|\\.)*)"|(\S+)/g;
    for (let m = re.exec(cmd); m !== null; m = re.exec(cmd))
    {
        out.push(m[1] !== undefined ? m[1] : m[2]);
    }
    return out;
}

function cleanArgs(args: string[], file: string): string[]
{
    const out: string[] = [];
    for (let i = 0; i < args.length; i++)
    {
        const a = args[i];
        if (a === '-c' || a === '/c')
        {
            continue;
        }
        if (a === '-o' || a === '/Fo' || a === '-MF' || a === '-MT')
        {
            i++;
            continue;
        }
        if (/^(\/Fo|\/Fd|\/Fe|\/Yu|\/Yc|\/Fp)/.test(a) || path.normalize(a).toLowerCase() === path.normalize(file).toLowerCase())
        {
            continue;
        }
        out.push(a);
    }
    return out;
}

// -- type from clangd ---------------------------------------------------------------------------------------------------

/** Picks the type out of a clangd AST arcana: `InitListExpr 0x.. <loc> 'const Texture':'const gfx::Texture'`. */
export function typeFromArcana(arcana: string): string | undefined
{
    const m = /^InitListExpr\s+\S+\s+<[^>]*>\s+(?:'([^']*)'(?::'([^']*)')?)/.exec(arcana);
    if (m === null)
    {
        return undefined;
    }
    return cleanType(m[2] ?? m[1]);
}

export function cleanType(t: string): string | undefined
{
    const s = t.replace(/\b(const|volatile|struct|class|union)\b/g, '').replace(/[&*]/g, '').replace(/\s+/g, ' ').trim();
    if (s === '' || s.includes('(') || s.includes('[') || s === 'void')
    {
        return undefined;
    }
    return s;
}

export class ClangdClient
{
    private proc: ChildProcess | undefined;
    private buffer = Buffer.alloc(0);
    private nextId = 0;
    private readonly pending = new Map<number, (m: { result?: unknown; error?: unknown }) => void>();
    private ready: Promise<void> | undefined;
    private readonly versions = new Map<string, number>();
    private readonly texts = new Map<string, string>();

    constructor(private readonly exe: string, private readonly rootUri: string, private readonly compileCommandsDir: string,
                private readonly extraArgs: string[] = [], private readonly fallbackFlags: string[] = [])
    {
    }

    private start(): Promise<void>
    {
        if (this.ready === undefined)
        {
            const args = ['--log=error', '--background-index=false'];
            if (this.compileCommandsDir !== '')
            {
                args.push('--compile-commands-dir=' + this.compileCommandsDir);
            }
            args.push(...this.extraArgs);
            const proc = spawn(this.exe, args, { stdio: ['pipe', 'pipe', 'ignore'] });
            this.proc = proc;
            proc.stdout?.on('data', (d: Buffer) => this.onData(d));
            proc.stdin?.on('error', () => undefined);
            // A clangd that cannot start (EACCES, EBUSY, a missing exe) emits only 'error' and never 'exit': without this every
            // request waits for its timeout, and the unhandled 'error' event throws. A stale process must not clear its successor.
            const lost = () =>
            {
                if (this.proc !== proc)
                {
                    return;
                }
                this.ready = undefined;
                this.proc = undefined;
                this.versions.clear();
                this.texts.clear();
                for (const resolve of this.pending.values())
                {
                    resolve({ error: 'clangd exited' });
                }
                this.pending.clear();
            };
            proc.on('error', lost);
            proc.on('exit', lost);
            this.ready = this.request('initialize', { processId: process.pid, rootUri: this.rootUri, capabilities: {}, initializationOptions: { fallbackFlags: this.fallbackFlags } }).then(() =>
            {
                this.notify('initialized', {});
            });
        }
        return this.ready;
    }

    private onData(d: Buffer): void
    {
        this.buffer = Buffer.concat([this.buffer, d]);
        for (;;)
        {
            const headerEnd = this.buffer.indexOf('\r\n\r\n');
            if (headerEnd < 0)
            {
                return;
            }
            const m = /Content-Length: (\d+)/i.exec(this.buffer.subarray(0, headerEnd).toString());
            if (m === null)
            {
                this.buffer = Buffer.alloc(0);
                return;
            }
            const length = Number(m[1]);
            if (this.buffer.length < headerEnd + 4 + length)
            {
                return;
            }
            const message = JSON.parse(this.buffer.subarray(headerEnd + 4, headerEnd + 4 + length).toString()) as { id?: number; result?: unknown; error?: unknown };
            this.buffer = this.buffer.subarray(headerEnd + 4 + length);
            if (message.id !== undefined && this.pending.has(message.id))
            {
                (this.pending.get(message.id) as (m: unknown) => void)(message);
                this.pending.delete(message.id);
            }
        }
    }

    private send(o: unknown): void
    {
        const s = JSON.stringify(o);
        this.proc?.stdin?.write(`Content-Length: ${Buffer.byteLength(s)}\r\n\r\n${s}`);
    }

    private notify(method: string, params: unknown): void
    {
        this.send({ jsonrpc: '2.0', method, params });
    }

    private request(method: string, params: unknown, timeoutMs = 8000): Promise<{ result?: unknown; error?: unknown }>
    {
        if (this.proc === undefined)
        {
            return Promise.resolve({ error: 'clangd is not running' }); // it ended or never started: nobody would answer
        }
        return new Promise((resolve) =>
        {
            const id = ++this.nextId;
            const timer = setTimeout(() =>
            {
                this.pending.delete(id);
                resolve({ error: 'timeout' });
            }, timeoutMs);
            this.pending.set(id, (m) =>
            {
                clearTimeout(timer);
                resolve(m);
            });
            this.send({ jsonrpc: '2.0', id, method, params });
        });
    }

    private async sync(uri: string, text: string): Promise<void>
    {
        const old = this.texts.get(uri);
        if (old === text)
        {
            return;
        }
        const version = (this.versions.get(uri) ?? 0) + 1;
        this.versions.set(uri, version);
        this.texts.set(uri, text);
        if (old === undefined)
        {
            this.notify('textDocument/didOpen', { textDocument: { uri, languageId: 'cpp', version, text } });
        }
        else
        {
            this.notify('textDocument/didChange', { textDocument: { uri, version }, contentChanges: [{ text }] });
        }
    }

    /** The type initialized by the braced list spanning [start, end], or undefined. */
    async initListType(uri: string, text: string, start: Position, end: Position): Promise<string | undefined>
    {
        await this.start();
        await this.sync(uri, text);
        const r = await this.request('textDocument/ast', { textDocument: { uri }, range: { start, end } });
        const node = r.result as { kind?: string; arcana?: string } | null | undefined;
        if (node === null || node === undefined || node.kind !== 'InitList' || node.arcana === undefined)
        {
            return undefined;
        }
        return typeFromArcana(node.arcana);
    }

    dispose(): void
    {
        this.proc?.kill();
    }
}

// -- fields from clang --------------------------------------------------------------------------------------------------

interface AstNode
{
    kind?: string;
    name?: string;
    type?: { qualType?: string };
    tagUsed?: string;
    completeDefinition?: boolean;
    isImplicit?: boolean;
    inner?: AstNode[];
}

/** Splits concatenated top-level JSON documents (clang prints one per matched declaration). */
export function splitJsonDocs(s: string): unknown[]
{
    const docs: unknown[] = [];
    let depth = 0;
    let inString = false;
    let start = -1;
    for (let i = 0; i < s.length; i++)
    {
        const c = s[i];
        if (inString)
        {
            if (c === '\\')
            {
                i++;
            }
            else if (c === '"')
            {
                inString = false;
            }
            continue;
        }
        if (c === '"')
        {
            inString = true;
        }
        else if (c === '{')
        {
            if (depth++ === 0)
            {
                start = i;
            }
        }
        else if (c === '}' && --depth === 0)
        {
            try
            {
                docs.push(JSON.parse(s.slice(start, i + 1)));
            }
            catch
            {
                // skip a damaged document
            }
        }
    }
    return docs;
}

export interface FieldDetail
{
    name: string;
    type: string; // as clang spells it, e.g. "float" or "const char *"
}

function recordFields(node: AstNode): FieldDetail[] | undefined
{
    const fields = (node.inner ?? [])
        .filter((n) => n.kind === 'FieldDecl' && n.name !== undefined && !n.isImplicit)
        .map((n) => ({ name: n.name as string, type: n.type?.qualType ?? '' }));
    return fields.length > 0 ? fields : undefined;
}

/** Declaration-order field names of the named type from the filtered AST dumps (struct, class, template, specialization). */
export function fieldsFromDumps(docs: unknown[], simpleName: string): string[] | undefined
{
    return detailsFromDumps(docs, simpleName)?.map((f) => f.name);
}

/** Same, with each field's type. */
export function detailsFromDumps(docs: unknown[], simpleName: string): FieldDetail[] | undefined
{
    let templated: FieldDetail[] | undefined;
    for (const d of docs)
    {
        const node = d as AstNode;
        if (node.kind === 'CXXRecordDecl' && node.name === simpleName && node.completeDefinition === true)
        {
            const f = recordFields(node);
            if (f !== undefined)
            {
                return f;
            }
        }
        if (node.kind === 'ClassTemplateSpecializationDecl' && node.name === simpleName)
        {
            const f = recordFields(node);
            if (f !== undefined)
            {
                return f;
            }
        }
        if (node.kind === 'ClassTemplateDecl' && node.name === simpleName)
        {
            const rec = (node.inner ?? []).find((n) => n.kind === 'CXXRecordDecl' && n.completeDefinition === true);
            templated = rec !== undefined ? recordFields(rec) : templated;
        }
    }
    return templated;
}

export function runClangDump(clang: string, flags: string[], file: string, text: string, filter: string, timeoutMs: number): Promise<string>
{
    return new Promise((resolve) =>
    {
        const dir = path.dirname(file);
        const args = [...flags, '-I' + dir, '-fsyntax-only', '-ferror-limit=0', '-Xclang', '-ast-dump=json', '-Xclang', '-ast-dump-filter=' + filter, '-x', 'c++', '-'];
        const p = spawn(clang, args, { cwd: dir, stdio: ['pipe', 'pipe', 'ignore'] });
        const chunks: Buffer[] = [];
        const timer = setTimeout(() => p.kill(), timeoutMs);
        p.stdout.on('data', (d: Buffer) => chunks.push(d));
        p.on('close', () =>
        {
            clearTimeout(timer);
            resolve(Buffer.concat(chunks).toString('utf8'));
        });
        p.on('error', () =>
        {
            clearTimeout(timer);
            resolve('');
        });
        p.stdin.on('error', () => undefined);
        p.stdin.end(text);
    });
}

/** Strips template arguments: `ns::Box<int>` -> `ns::Box`. */
export function baseName(qualified: string): string
{
    const lt = qualified.indexOf('<');
    return lt < 0 ? qualified : qualified.slice(0, lt);
}

export class FieldService
{
    private clangd: ClangdClient | undefined;
    private clangdTried = false;
    private readonly reported = new Set<string>();
    /** Called once per missing tool with a message that names the setting to fill in. */
    onProblem: (message: string) => void = () =>
    {
    };
    private readonly cache = new Map<string, { fields: FieldDetail[]; stamp: number }>();

    constructor(private readonly getSettings: () => Settings, private readonly rootUri: () => string)
    {
    }

    invalidate(): void
    {
        this.cache.clear();
    }

    problem(message: string): void
    {
        if (!this.reported.has(message))
        {
            this.reported.add(message);
            this.onProblem(message);
        }
    }

    dispose(): void
    {
        this.clangd?.dispose();
    }

    private getClangd(): ClangdClient | undefined
    {
        if (this.clangd === undefined && !this.clangdTried)
        {
            this.clangdTried = true;
            const s = this.getSettings();
            const exe = findTool(s.clangdPath, ['clangd']);
            if (exe !== undefined)
            {
                this.clangd = new ClangdClient(exe, this.rootUri(), s.compileCommandsDir, s.clangdArgs ?? [], s.fallbackFlags ?? []);
            }
            else
            {
                this.problem(missingToolMessage('clangd', 'codeformat.clangdPath', s.clangdPath));
            }
        }
        return this.clangd;
    }

    /** Type of the '{' at [start,end] using clangd, or the textual guess; undefined when neither is available. */
    async typeOf(file: string, uri: string, text: string, start: Position, end: Position, guess: string | undefined): Promise<string | undefined>
    {
        const clangd = this.getClangd();
        if (clangd !== undefined)
        {
            const t = await clangd.initListType(uri, text, start, end);
            if (t !== undefined)
            {
                return t;
            }
        }
        return guess;
    }

    async fieldsOf(file: string, text: string, typeName: string): Promise<FieldInfo | undefined>
    {
        const details = await this.detailsOf(file, text, typeName, []);
        return details === undefined ? undefined : { typeName, fields: details.map((f) => f.name) };
    }

    /** Fields with types; `extraFlags` (for example `-include`, header) lets a file that does not include the type's header ask anyway. */
    async detailsOf(file: string, text: string, typeName: string, extraFlags: string[]): Promise<FieldDetail[] | undefined>
    {
        const key = typeName + '|' + extraFlags.join(' ');
        const hit = this.cache.get(key);
        if (hit !== undefined && Date.now() - hit.stamp < 60_000)
        {
            return hit.fields;
        }
        const s = this.getSettings();
        const clang = findTool(s.clangPath, ['clang++', 'clang']);
        if (clang === undefined)
        {
            this.problem(missingToolMessage('clang', 'codeformat.clangPath', s.clangPath));
            return undefined;
        }
        const simple = baseName(typeName);
        const out = await runClangDump(clang, [...flagsFor(file, s), ...extraFlags], file, text, simple, 15000);
        const fields = detailsFromDumps(splitJsonDocs(out), simple.split('::').pop() as string);
        if (fields === undefined)
        {
            return undefined;
        }
        this.cache.set(key, { fields, stamp: Date.now() });
        return fields;
    }
}
