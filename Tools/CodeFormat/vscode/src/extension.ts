// extension.ts - PrismLab Code Formatter: C++ helpers (opt-in per project by a .codeformat file) for VS Code. clangd stays the
// IntelliSense engine; this adds four parts, each switched by a codeformat.parts.<name> setting:
//   Format        clang-format + codeformat formatting (Format Document; format on save through VS Code's editor.formatOnSave);
//   Initializers  designated-initializer completion in declaration order, a type inlay hint before anonymous '{' arguments,
//                 "Sort Designated Initializer" and optional safe sort on save, //[[meta::...]] tag completion and hover;
//   Syntax        colours for the own-line '(' and '<' layouts, clickable guide paths in comments and Markdown line links;
//   Lint          a diagnostic on each range that Format Document would change (the file is not in the project style there).
// Everything that can fail returns "nothing" instead of guessing (fail closed).

import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { CodeformatServer, formatPipeline, ifUnchanged, lineRange, minimalEdit, runClangFormat } from './format';
import { designatedLists, enclosingBrace, ListInfo, mayHaveSideEffects, parse, Parsed, parseList, planSort, typeBefore } from './initlist';
import { exeStamp, FieldInfo, FieldService, findCodeformat, findTool, missingToolMessage, Settings } from './resolver';
import { MARKER_FILE, excludedFolderOf, markerDir, setting } from './config';
import { ownClangFormat } from './exclude';
import { stripTags, structNameForTag, tagContextAt, tagFieldAt } from './metatag';
import { layoutTokens } from './layouttokens';
import { candidateFiles, lineLinksInMarkdown, pathsInCppComment, PathLink } from './doclinks';
import { execFile } from 'child_process';
import { isFindingOfFile, parseLintReport } from './projectlint';

const LANGUAGES = ['cpp', 'c'];
const SELECTOR: vscode.DocumentSelector = LANGUAGES.map((language) => ({ language, scheme: 'file' }));
const MAX_HINTS_PER_REQUEST = 40;
const MAX_SORT_PASSES = 20;
const DISPLAY_NAME = 'PrismLab Code Formatter';
// Lint waits this long after the last edit before it formats the file in the background.
const LINT_DELAY_MS = 800;

type Part = 'format' | 'initializers' | 'syntax' | 'lint';

// codeformat.parts.<name>; Format also honours the older codeformat.format.enabled when that is set to false.
// A change takes effect after reloading the window (providers are registered once, at activation).
function part(name: Part): boolean
{
    const on = setting<boolean>('parts.' + name, true);
    return name === 'format' ? on && setting<boolean>('format.enabled', true) : on;
}

function settings(): Settings
{
    const clangd = vscode.workspace.getConfiguration('clangd');
    // Share the clangd extension's settings so both processes see the same toolchain; only arguments that describe
    // the toolchain are copied (no indexing, clang-tidy or job flags: this process only answers AST questions).
    const toolchainArgs = ['--query-driver', '--compile-commands-dir', '--resource-dir', '--enable-config', '--no-config'];
    const args = clangd.get<string[]>('arguments', []).filter((a) => toolchainArgs.some((p) => a.startsWith(p)));
    return {
        clangdPath: setting<string>('clangdPath', '') || clangd.get<string>('path', ''),
        clangPath: setting<string>('clangPath', ''),
        compileCommandsDir: setting<string>('compileCommandsDir', ''),
        clangdArgs: args,
        fallbackFlags: clangd.get<string[]>('fallbackFlags', []),
    };
}

function flag(name: string): boolean
{
    return setting<boolean>(name, false);
}

/**
 * The project opted in (a .codeformat file at or above the document): designated-initializer helpers and codeformat apply.
 * A file below an `Exclude:` folder of that .codeformat (third-party code) never counts as opted in.
 */
function optedIn(doc: vscode.TextDocument): boolean
{
    return doc.uri.scheme === 'file' && markerDir(doc.uri.fsPath) !== undefined && excludedFolderOf(doc.uri.fsPath) === undefined;
}

function toPosition(text: string, offset: number): vscode.Position
{
    let line = 0;
    let last = -1;
    for (let i = text.indexOf('\n'); i >= 0 && i < offset; i = text.indexOf('\n', i + 1))
    {
        line++;
        last = i;
    }
    return new vscode.Position(line, offset - last - 1);
}

class Features
{
    readonly fields: FieldService;
    private readonly servers = new Map<string, CodeformatServer>();
    private readonly serverStamps = new Map<string, string>(); // the exe's modified time and size when its server started
    private readonly hintCache = new Map<string, string | undefined>();

    constructor()
    {
        this.fields = new FieldService(settings, () => vscode.workspace.workspaceFolders?.[0]?.uri.toString() ?? 'file:///');
        this.fields.onProblem = (message) =>
        {
            void vscode.window.showErrorMessage(message, 'Open Settings').then((choice) =>
            {
                if (choice !== undefined)
                {
                    void vscode.commands.executeCommand('workbench.action.openSettings', 'codeformat');
                }
            });
        };
    }

    dispose(): void
    {
        this.fields.dispose();
        this.resetServers();
    }

    /** Type name and declaration-order fields for the '{' at token `open`; undefined when anything is unknown. */
    async resolve(doc: vscode.TextDocument, text: string, p: Parsed, open: number): Promise<FieldInfo | undefined>
    {
        const file = doc.uri.fsPath;
        const start = toPosition(text, p.tokens[open].start);
        const end = toPosition(text, p.tokens[open].end);
        const typeName = await this.fields.typeOf(file, doc.uri.toString(), text, start, end, typeBefore(p, open));
        if (typeName === undefined)
        {
            return undefined;
        }
        return this.fields.fieldsOf(file, text, typeName);
    }

    // (a) completion ---------------------------------------------------------------------------------------------------

    /** Designated-initializer context at the cursor: the list, its struct and the half-typed designator; undefined elsewhere. */
    async designatorContext(doc: vscode.TextDocument, pos: vscode.Position): Promise<{ p: Parsed; list: ListInfo; info: FieldInfo; dot: number; wordStart: number; wordEnd: number } | undefined>
    {
        if (!optedIn(doc) || setting<string>('completion.mode', 'on') === 'off')
        {
            return undefined;
        }
        const full = doc.getText();
        const offset = doc.offsetAt(pos);
        let wordStart = offset;
        while (wordStart > 0 && /[A-Za-z0-9_]/.test(full[wordStart - 1]))
        {
            wordStart--;
        }
        if (full[wordStart - 1] !== '.')
        {
            return undefined;
        }
        // Tools see the text without the half-typed designator, which would not compile.
        const dot = wordStart - 1;
        let wordEnd = offset;
        while (wordEnd < full.length && /[A-Za-z0-9_]/.test(full[wordEnd]))
        {
            wordEnd++;
        }
        const text = full.slice(0, dot) + full.slice(wordEnd);
        const p = parse(text);
        const open = enclosingBrace(p, dot);
        if (open < 0)
        {
            return undefined;
        }
        const list = parseList(p, open);
        if (list.elements.some((e) => e.name === undefined))
        {
            return undefined; // positional or mixed list: designators do not apply
        }
        const info = await this.resolve(doc, text, p, open);
        return info === undefined ? undefined : { p, list, info, dot, wordStart, wordEnd };
    }

    // (e) //[[meta::...]] tags ------------------------------------------------------------------------------------------

    /** Fields of the real meta struct a tag stands for: `meta::property` is the struct `meta::Property`. */
    private async metaFields(doc: vscode.TextDocument, tag: string, kindNamespace: string): Promise<import('./resolver').FieldDetail[] | undefined>
    {
        const header = setting<string>('meta.schemaHeader', '', doc.uri);
        const root = vscode.workspace.getWorkspaceFolder(doc.uri)?.uri.fsPath ?? path.dirname(doc.uri.fsPath);
        const flags = header === '' ? [] : ['-include', path.resolve(root, header)];
        const typeName = (kindNamespace !== '' ? kindNamespace : setting<string>('meta.namespace', 'meta', doc.uri)) + '::' + structNameForTag(tag);
        return this.fields.detailsOf(doc.uri.fsPath, doc.getText(), typeName, flags);
    }

    async metaComplete(doc: vscode.TextDocument, pos: vscode.Position): Promise<vscode.CompletionItem[] | undefined>
    {
        const line = doc.lineAt(pos.line).text;
        const context = tagContextAt(line, pos.character);
        if (context === undefined)
        {
            return undefined;
        }
        const fields = await this.metaFields(doc, context.tag, context.namespace);
        if (fields === undefined)
        {
            return undefined;
        }
        const hasDot = line[context.prefixStart - 1] === '.';
        const range = new vscode.Range(pos.line, context.prefixStart, pos.line, pos.character);
        return fields.filter((f) => !context.used.includes(f.name)).map((f, i) =>
        {
            const item = new vscode.CompletionItem(f.name, vscode.CompletionItemKind.Field);
            item.detail = f.type;
            item.insertText = hasDot ? f.name : '.' + f.name;
            item.sortText = String(i).padStart(3, '0'); // declaration order
            item.range = range;
            return item;
        });
    }

    async metaHover(doc: vscode.TextDocument, pos: vscode.Position): Promise<vscode.Hover | undefined>
    {
        const hit = tagFieldAt(doc.lineAt(pos.line).text, pos.character);
        if (hit === undefined)
        {
            return undefined;
        }
        const field = (await this.metaFields(doc, hit.tag, hit.namespace))?.find((f) => f.name === hit.field);
        if (field === undefined)
        {
            return undefined;
        }
        const text = new vscode.MarkdownString().appendCodeblock(`${field.type} ${field.name}`, 'cpp');
        return new vscode.Hover(text, new vscode.Range(pos.line, hit.start, pos.line, hit.end));
    }

    async complete(doc: vscode.TextDocument, pos: vscode.Position): Promise<vscode.CompletionItem[] | undefined>
    {
        const context = await this.designatorContext(doc, pos);
        if (context === undefined)
        {
            return undefined;
        }
        const { p, list, info, dot, wordStart, wordEnd } = context;
        const index = new Map(info.fields.map((f, i) => [f, i] as const));
        const used = new Set<string>();
        let lastUsed = -1;
        for (const e of list.elements)
        {
            const name = e.name as string;
            used.add(name);
            if (p.tokens[e.first].start < dot)
            {
                lastUsed = Math.max(lastUsed, index.get(name) ?? -1);
            }
        }
        const replace = new vscode.Range(doc.positionAt(wordStart), doc.positionAt(wordEnd));
        let preselected = false;
        return info.fields.map((name, i) =>
        {
            const item = new vscode.CompletionItem(name, vscode.CompletionItemKind.Field);
            const valid = i > lastUsed && !used.has(name);
            item.insertText = `${name} = `;
            item.range = replace;
            item.filterText = name;
            item.detail = valid ? info.typeName : `${info.typeName} (${used.has(name) ? 'already set' : 'declared before the last field set'})`;
            item.sortText = (valid ? '0' : '9') + String(i).padStart(4, '0');
            if (!valid)
            {
                item.tags = [vscode.CompletionItemTag.Deprecated];
            }
            else if (!preselected)
            {
                item.preselect = true;
                preselected = true;
            }
            return item;
        });
    }

    // (b) inlay hints --------------------------------------------------------------------------------------------------

    async hints(doc: vscode.TextDocument, range: vscode.Range, token: vscode.CancellationToken): Promise<vscode.InlayHint[]>
    {
        if (!flag('inlayHints.enabled'))
        {
            return [];
        }
        const text = doc.getText();
        const p = parse(text);
        const from = doc.offsetAt(range.start);
        const to = doc.offsetAt(range.end);
        const stack: string[] = [];
        const hints: vscode.InlayHint[] = [];
        for (let i = 0; i < p.tokens.length && hints.length < MAX_HINTS_PER_REQUEST; i++)
        {
            const t = p.tokens[i];
            if (t.kind !== 'punctuation')
            {
                continue;
            }
            if (t.text === '(' || t.text === '[' || t.text === '{')
            {
                const prev = p.tokens[i - 1];
                const anonymousArgument = t.text === '{' && stack[stack.length - 1] === '(' && prev !== undefined && prev.kind === 'punctuation' && (prev.text === '(' || prev.text === ',');
                if (anonymousArgument && t.start >= from && t.start <= to && p.match[i] >= 0)
                {
                    if (token.isCancellationRequested)
                    {
                        return hints;
                    }
                    const type = await this.hintType(doc, text, p, i);
                    if (type !== undefined)
                    {
                        const hint = new vscode.InlayHint(doc.positionAt(t.start), `${type}`, vscode.InlayHintKind.Type);
                        hint.paddingRight = true;
                        hints.push(hint);
                    }
                }
                stack.push(t.text);
            }
            else if ((t.text === ')' || t.text === ']' || t.text === '}') && stack.length > 0)
            {
                stack.pop();
            }
        }
        return hints;
    }

    private async hintType(doc: vscode.TextDocument, text: string, p: Parsed, open: number): Promise<string | undefined>
    {
        const key = `${doc.uri.toString()}@${doc.version}@${open}`;
        if (this.hintCache.has(key))
        {
            return this.hintCache.get(key);
        }
        const start = toPosition(text, p.tokens[open].start);
        const end = toPosition(text, p.tokens[open].end);
        const full = await this.fields.typeOf(doc.uri.fsPath, doc.uri.toString(), text, start, end, undefined);
        const shown = full === undefined ? undefined : (full.split('::').pop() as string);
        if (this.hintCache.size > 2000)
        {
            this.hintCache.clear();
        }
        this.hintCache.set(key, shown);
        return shown;
    }

    // (c) sort ---------------------------------------------------------------------------------------------------------

    /** Sorts one list; returns the new text, or a reason it was refused / nothing to do. */
    private async sortList(doc: vscode.TextDocument, text: string, open: number): Promise<{ text?: string; message: string }>
    {
        const p = parse(text);
        const info = await this.resolve(doc, text, p, open);
        if (info === undefined)
        {
            return { message: 'field order unknown (type not resolved)' };
        }
        const plan = planSort(p, open, info.fields);
        if (plan.kind === 'sorted')
        {
            return { message: 'already in declaration order' };
        }
        if (plan.kind === 'refused')
        {
            return { message: 'refused: ' + plan.reason };
        }
        return { text: text.slice(0, plan.edit.start) + plan.edit.newText + text.slice(plan.edit.end), message: 'sorted' };
    }

    async sortAtCursor(editor: vscode.TextEditor): Promise<string>
    {
        const doc = editor.document;
        const text = doc.getText();
        const offset = doc.offsetAt(editor.selection.active);
        const p = parse(text);
        const candidates = designatedLists(p).filter((i) => p.tokens[i].start < offset && offset <= p.tokens[p.match[i]].end);
        const open = candidates.length > 0 ? candidates[candidates.length - 1] : -1; // innermost: opened last
        if (open < 0)
        {
            return 'no designated initializer list at the cursor';
        }
        const r = await ifUnchanged(() => doc.version, () => this.sortList(doc, text, open));
        if (r === undefined)
        {
            return 'the document changed while the order was looked up; nothing was changed';
        }
        if (r.text === undefined)
        {
            return r.message;
        }
        const edit = minimalEdit(text, r.text) as { start: number; end: number; newText: string };
        await editor.edit((b) => b.replace(new vscode.Range(doc.positionAt(edit.start), doc.positionAt(edit.end)), edit.newText));
        return r.message;
    }

    /** Sorts every unsorted, resolvable and safe list of a document; returns edits for will-save. */
    async sortAll(doc: vscode.TextDocument): Promise<vscode.TextEdit[]>
    {
        const original = doc.getText();
        let text = original;
        const skipped = new Set<string>();
        for (let pass = 0; pass < MAX_SORT_PASSES; pass++)
        {
            const p = parse(text);
            let changed = false;
            for (const open of designatedLists(p))
            {
                const key = text.slice(p.tokens[open].start, p.tokens[p.match[open]].end);
                if (skipped.has(key))
                {
                    continue;
                }
                const r = await this.sortList(doc, text, open);
                if (r.text !== undefined)
                {
                    text = r.text;
                    changed = true;
                    break; // positions moved: parse again
                }
                skipped.add(key);
            }
            if (!changed)
            {
                break;
            }
        }
        const edit = minimalEdit(original, text);
        return edit === undefined ? [] : [vscode.TextEdit.replace(new vscode.Range(doc.positionAt(edit.start), doc.positionAt(edit.end)), edit.newText)];
    }

    // (d) formatting ---------------------------------------------------------------------------------------------------

    /** clang-format, and for an opted-in project (marker .codeformat) the codeformat server that reads that marker. */
    private tools(doc: vscode.TextDocument): { clangFormat: string; server: CodeformatServer | undefined } | undefined
    {
        const clangFormatSetting = setting<string>('clangFormatPath', '');
        const clangFormat = findTool(clangFormatSetting, ['clang-format']);
        if (clangFormat === undefined)
        {
            this.fields.problem(missingToolMessage('clang-format', 'codeformat.clangFormatPath', clangFormatSetting));
            return undefined;
        }
        const dir = markerDir(doc.uri.fsPath);
        if (dir === undefined)
        {
            // Not opted in. Formatting a file of a project without a .codeformat marker changes files the user never chose, so
            // it happens only when the user asked for the plain clang-format fallback (codeformat.formatOutsideProjects).
            return setting<boolean>('formatOutsideProjects', false) ? { clangFormat, server: undefined } : undefined;
        }
        // The project's own build (Tools/bin/codeformat) wins over the setting and PATH, so a rebuild reaches every window and a stale
        // copy on this machine can never format with an older style than the source in front of you.
        const codeformatSetting = setting<string>('codeformatPath', '');
        const exe = findCodeformat(dir, codeformatSetting);
        if (exe === undefined)
        {
            this.fields.problem(missingToolMessage('codeformat', 'codeformat.codeformatPath', codeformatSetting));
            return undefined;
        }
        const stamp = exeStamp(exe);
        let server = this.servers.get(dir);
        if (server !== undefined && this.serverStamps.get(dir) !== stamp)
        {
            server.dispose(); // the exe was rebuilt (or replaced): the running server still holds the old code
            this.servers.delete(dir);
            server = undefined;
        }
        if (server === undefined)
        {
            server = new CodeformatServer(exe, dir); // cwd = marker folder: codeformat loads that .codeformat
            this.servers.set(dir, server);
            this.serverStamps.set(dir, stamp);
        }
        return { clangFormat, server };
    }

    /** A saved marker may change the passes: drop the servers so the next request starts with the new file. */
    resetServers(): void
    {
        this.servers.forEach((s) => s.dispose());
        this.servers.clear();
    }

    async format(doc: vscode.TextDocument, range?: vscode.Range): Promise<vscode.TextEdit[]>
    {
        try
        {
            return await this.formatUnsafe(doc, range);
        }
        catch (e)
        {
            console.error('codeformat-cpp format failed:', e);
            return [];
        }
    }

    private async formatUnsafe(doc: vscode.TextDocument, range?: vscode.Range): Promise<vscode.TextEdit[]>
    {
        const excluded = excludedFolderOf(doc.uri.fsPath);
        if (excluded !== undefined)
        {
            // Excluded (third-party) code: never the project's rules. Only a .clang-format of its own, below the excluded
            // folder, formats it (plain clang-format); otherwise no edits at all.
            if (ownClangFormat(excluded.folder, doc.uri.fsPath) === undefined)
            {
                return [];
            }
            const clangFormat = findTool(setting<string>('clangFormatPath', ''), ['clang-format']);
            const original = doc.getText();
            const raw = clangFormat === undefined
                ? undefined
                : await runClangFormat(clangFormat, doc.uri.fsPath, original, range === undefined ? undefined : lineRange(range.start.line, range.end.line, range.end.character));
            const change = raw === undefined ? undefined : minimalEdit(original, raw);
            return change === undefined ? [] : [vscode.TextEdit.replace(new vscode.Range(doc.positionAt(change.start), doc.positionAt(change.end)), change.newText)];
        }
        const tools = this.tools(doc);
        if (tools === undefined)
        {
            return [];
        }
        const text = doc.getText();
        const lines: [number, number] | undefined = range === undefined ? undefined : lineRange(range.start.line, range.end.line, range.end.character);
        const out = tools.server === undefined
            ? await runClangFormat(tools.clangFormat, doc.uri.fsPath, text, lines)
            : await formatPipeline(tools.clangFormat, tools.server, doc.uri.fsPath, text, lines);
        const edit = out === undefined ? undefined : minimalEdit(text, out);
        return edit === undefined ? [] : [vscode.TextEdit.replace(new vscode.Range(doc.positionAt(edit.start), doc.positionAt(edit.end)), edit.newText)];
    }
}

export interface Api
{
    features: Features;
    mayHaveSideEffects: typeof mayHaveSideEffects;
}

interface ClangdMiddleware
{
    provideHover?: (doc: vscode.TextDocument, pos: vscode.Position, token: vscode.CancellationToken,
        next: (...args: unknown[]) => unknown) => Promise<vscode.Hover | null | undefined>;
    provideCompletionItem?: (doc: vscode.TextDocument, pos: vscode.Position, ctx: vscode.CompletionContext, token: vscode.CancellationToken,
        next: (...args: unknown[]) => unknown) => Promise<unknown>;
}

const HOOK_MARK = Symbol.for('codeformat-cpp.completion-hook');

/**
 * Inside a designated initializer our list replaces clangd's own designator entries: the clangd extension exposes its
 * language client (getApi(1)), whose completion middleware we wrap so that Field items naming one of the struct's
 * fields are dropped there. Outside designated initializers clangd's answer passes through untouched.
 */
async function hookClangdCompletion(f: Features, context: vscode.ExtensionContext): Promise<void>
{
    const ext = vscode.extensions.getExtension('llvm-vs-code-extensions.vscode-clangd');
    if (ext === undefined)
    {
        return;
    }
    const exported = (await ext.activate()) as { getApi?: (v: number) => { languageClient?: { middleware: ClangdMiddleware } } } | undefined;
    for (let attempt = 0; attempt < 60; attempt++)
    {
        const client = exported?.getApi?.(1)?.languageClient;
        if (client !== undefined && client !== null)
        {
            const middleware = client.middleware as ClangdMiddleware & { [HOOK_MARK]?: boolean };
            if (middleware[HOOK_MARK] === true)
            {
                return;
            }
            middleware[HOOK_MARK] = true;
            const prior = middleware.provideCompletionItem;
            middleware.provideCompletionItem = async (doc, pos, ctx, token, next) =>
            {
                const answer = await (prior !== undefined ? prior(doc, pos, ctx, token, next) : next(doc, pos, ctx, token));
                if (answer === undefined || answer === null)
                {
                    return answer;
                }
                const designators = await f.designatorContext(doc, pos);
                if (designators === undefined)
                {
                    return answer;
                }
                const fields = new Set(designators.info.fields);
                const isDuplicate = (i: vscode.CompletionItem) =>
                    fields.has((typeof i.label === 'string' ? i.label : i.label.label).trim().replace(/^[.]/, ''));
                if (Array.isArray(answer))
                {
                    return (answer as vscode.CompletionItem[]).filter((i) => !isDuplicate(i));
                }
                const list = answer as vscode.CompletionList;
                return new vscode.CompletionList(list.items.filter((i) => !isDuplicate(i)), list.isIncomplete);
            };
            // Hover: clangd puts the comment lines above a declaration into its documentation, so `//[[meta::...]]` tags show
            // up there. codeformat.hover.metaTags = "hide" removes them from clangd's hover text.
            const priorHover = middleware.provideHover;
            middleware.provideHover = async (doc, pos, token, next) =>
            {
                const hover = (await (priorHover !== undefined ? priorHover(doc, pos, token, next) : next(doc, pos, token))) as vscode.Hover | null | undefined;
                if (!hover || setting<string>('hover.metaTags', 'show') !== 'hide')
                {
                    return hover;
                }
                const contents = (Array.isArray(hover.contents) ? hover.contents : [hover.contents]).map((c) =>
                    typeof c === 'string' ? stripTags(c) : new vscode.MarkdownString(stripTags((c as vscode.MarkdownString).value)));
                return new vscode.Hover(contents, hover.range);
            };
            context.subscriptions.push({ dispose: () => { middleware.provideCompletionItem = prior; middleware.provideHover = priorHover; middleware[HOOK_MARK] = false; } });
            return;
        }
        await new Promise((r) => setTimeout(r, 1000));
    }
}

// codeformat.syntax.layoutTokens: 'on', 'off', or 'auto' (on unless clangd or C/C++ IntelliSense already gives semantic tokens).
function layoutTokensWanted(): boolean
{
    const mode = setting<string>('syntax.layoutTokens', 'auto');
    if (mode !== 'auto')
    {
        return mode === 'on';
    }
    const clangdOn = vscode.extensions.getExtension('llvm-vs-code-extensions.vscode-clangd') !== undefined && vscode.workspace.getConfiguration('clangd').get<boolean>('enable', true);
    const cpptoolsOn = vscode.extensions.getExtension('ms-vscode.cpptools') !== undefined && vscode.workspace.getConfiguration('C_Cpp').get<string>('intelliSenseEngine', 'default') !== 'disabled';
    return !clangdOn && !cpptoolsOn;
}

/** Clickable guide paths: `// Guide: docs/learn/x.md` in C and C++ comments, `[text](../a/B.h#L40)` in Markdown. Only paths of files that exist become links. */
function provideDocumentLinks(document: vscode.TextDocument, find: (line: string) => PathLink[]): vscode.DocumentLink[]
{
    const links: vscode.DocumentLink[] = [];
    const documentFolder = path.dirname(document.uri.fsPath);
    const workspaceFolder = vscode.workspace.getWorkspaceFolder(document.uri)?.uri.fsPath;
    for (let lineNumber = 0; lineNumber < document.lineCount; lineNumber++)
    {
        for (const found of find(document.lineAt(lineNumber).text))
        {
            const target = candidateFiles(documentFolder, workspaceFolder, found.path).find((file) => fs.existsSync(file) && fs.statSync(file).isFile());
            if (target === undefined)
            {
                continue;
            }
            const uri = vscode.Uri.file(target).with({ fragment: found.line === undefined ? '' : `L${found.line}` });
            const link = new vscode.DocumentLink(new vscode.Range(lineNumber, found.start, lineNumber, found.end), uri);
            link.tooltip = found.line === undefined ? 'Open ' + found.path : `Open ${found.path} at line ${found.line}`;
            links.push(link);
        }
    }
    return links;
}

// Lint: formats an opted-in file in the background (the same pipeline as Format Document, nothing is written) and marks each
// range that formatting would change. Runs on open, on save and shortly after an edit; a closed file loses its marks.
function registerLint(f: Features, context: vscode.ExtensionContext): void
{
    const diagnostics = vscode.languages.createDiagnosticCollection('codeformat');
    const timers = new Map<string, ReturnType<typeof setTimeout>>();
    const lint = async (d: vscode.TextDocument): Promise<void> =>
    {
        if (!LANGUAGES.includes(d.languageId) || !optedIn(d))
        {
            return;
        }
        const marker = markerDir(d.uri.fsPath);
        if (marker === undefined || findTool(setting<string>('clangFormatPath', ''), ['clang-format']) === undefined || findCodeformat(marker, setting<string>('codeformatPath', '')) === undefined)
        {
            return; // tools missing: stay silent here, Format Document reports it when the user asks for formatting
        }
        const version = d.version;
        const edits = await f.format(d);
        if (d.isClosed || d.version !== version)
        {
            return; // edited meanwhile: the next run reports
        }
        diagnostics.set(d.uri, edits.map((e) =>
        {
            const marked = e.range.isEmpty ? d.lineAt(e.range.start.line).range : e.range;
            const item = new vscode.Diagnostic(marked, 'Not in the project style here: Format Document would change this.', vscode.DiagnosticSeverity.Information);
            item.source = 'codeformat';
            return item;
        }));
    };
    const later = (d: vscode.TextDocument): void =>
    {
        const key = d.uri.toString();
        clearTimeout(timers.get(key));
        timers.set(key, setTimeout(() => { timers.delete(key); void lint(d); }, LINT_DELAY_MS));
    };
    context.subscriptions.push(
        diagnostics,
        vscode.workspace.onDidOpenTextDocument((d) => void lint(d)),
        vscode.workspace.onDidSaveTextDocument((d) => void lint(d)),
        vscode.workspace.onDidChangeTextDocument((e) => later(e.document)),
        vscode.workspace.onDidCloseTextDocument((d) => diagnostics.delete(d.uri)),
        { dispose: () => timers.forEach((t) => clearTimeout(t)) }
    );
    vscode.workspace.textDocuments.forEach((d) => void lint(d));
}

// Project lint: after a file is saved (so after format on save), runs the program named by codeformat.lint.executable with
// `--file <saved file>` from the workspace folder and marks each finding it prints (path:line: message) in the Problems panel.
// Off while the setting is empty, so a project without such a program (and every other project) sees no change.
function registerProjectLint(context: vscode.ExtensionContext): void
{
    const diagnostics = vscode.languages.createDiagnosticCollection('prismlab-lint');
    const latestRun = new Map<string, number>(); // the newest save of each file: an older run that ends later is dropped
    let runCount = 0;
    const lintOnSave = (d: vscode.TextDocument): void =>
    {
        const folder = vscode.workspace.getWorkspaceFolder(d.uri);
        const configured = setting<string>('lint.executable', '', d.uri);
        if (folder === undefined || configured === '' || d.uri.scheme !== 'file')
        {
            return;
        }
        const root = folder.uri.fsPath;
        let executable = configured.replace('${workspaceFolder}', root);
        if (process.platform !== 'win32' && executable.endsWith('.exe'))
        {
            executable = executable.slice(0, -'.exe'.length); // the same setting serves the other systems' build of the program
        }
        if (!fs.existsSync(executable))
        {
            return; // not built yet: stay silent, the lint task builds it
        }
        const key = d.uri.toString();
        const run = ++runCount;
        latestRun.set(key, run);
        // --all-matches: a rule within its allowance still lists its matches in this file
        execFile(executable, ['--file', d.uri.fsPath, '--all-matches'], { cwd: root, timeout: 20000 }, (_error, stdout) =>
        {
            if (latestRun.get(key) !== run || d.isClosed)
            {
                return; // a newer save, or the file was closed meanwhile
            }
            const marks = parseLintReport(String(stdout)).filter((x) => isFindingOfFile(x, root, d.uri.fsPath)).map((x) =>
            {
                const line = Math.max(0, Math.min(x.line - 1, d.lineCount - 1));
                const item = new vscode.Diagnostic(d.lineAt(line).range, x.message, vscode.DiagnosticSeverity.Warning);
                item.source = 'prismlab_lint';
                return item;
            });
            diagnostics.set(d.uri, marks);
        });
    };
    context.subscriptions.push(
        diagnostics,
        vscode.workspace.onDidSaveTextDocument(lintOnSave),
        vscode.workspace.onDidCloseTextDocument((d) => diagnostics.delete(d.uri))
    );
}

export function activate(context: vscode.ExtensionContext): Api
{
    registerProjectLint(context);
    const f = new Features();
    context.subscriptions.push({ dispose: () => f.dispose() });

    if (part('initializers'))
    {
        context.subscriptions.push(
            vscode.languages.registerCompletionItemProvider(SELECTOR, { provideCompletionItems: (d, p) => (optedIn(d) ? f.complete(d, p) : undefined) }, '.'),
            vscode.languages.registerInlayHintsProvider(SELECTOR, { provideInlayHints: (d, r, t) => (optedIn(d) ? f.hints(d, r, t) : undefined) }),
            vscode.languages.registerCompletionItemProvider(SELECTOR, { provideCompletionItems: (d, p) => (optedIn(d) ? f.metaComplete(d, p) : undefined) }, '.', '[', '(', ','),
            vscode.languages.registerHoverProvider(SELECTOR, { provideHover: (d, p) => (optedIn(d) ? f.metaHover(d, p) : undefined) })
        );
    }

    context.subscriptions.push(
        vscode.commands.registerCommand('codeformat.toggleMetaTagsInHover', async (): Promise<string> =>
        {
            const next = setting<string>('hover.metaTags', 'show') === 'hide' ? 'show' : 'hide';
            await vscode.workspace.getConfiguration('codeformat').update('hover.metaTags', next, vscode.ConfigurationTarget.Global);
            return next;
        }),
        vscode.commands.registerCommand('codeformat.sortDesignatedInitializer', async (): Promise<string> =>
        {
            const editor = vscode.window.activeTextEditor;
            const message = editor === undefined ? 'no active editor' : await f.sortAtCursor(editor);
            void vscode.window.setStatusBarMessage(DISPLAY_NAME + ': ' + message, 5000);
            return message; // also the command's result, so tests and other extensions can read why nothing happened
        }),
        vscode.commands.registerCommand('codeformat.formatDocument', async () =>
        {
            const editor = vscode.window.activeTextEditor;
            if (editor !== undefined)
            {
                const doc = editor.document;
                const edits = await ifUnchanged(() => doc.version, () => f.format(doc));
                if (edits === undefined)
                {
                    void vscode.window.setStatusBarMessage(DISPLAY_NAME + ': the document changed while it was formatted; nothing was changed', 5000);
                    return;
                }
                await editor.edit((b) => edits.forEach((e) => b.replace(e.range, e.newText)));
            }
        }),
        vscode.workspace.onWillSaveTextDocument((e) =>
        {
            if (LANGUAGES.includes(e.document.languageId) && optedIn(e.document) && part('initializers') && flag('sortDesignatedOnSave'))
            {
                e.waitUntil(f.sortAll(e.document));
            }
        }),
        vscode.workspace.onDidSaveTextDocument((d) =>
        {
            f.fields.invalidate();
            if (path.basename(d.uri.fsPath) === MARKER_FILE)
            {
                f.resetServers();
            }
        })
    );

    // Colours for the own-line '(' and '<' layouts that the line-based grammar cannot see.
    // VS Code uses the first semantic-token provider that answers, so in 'auto' this one stands aside whenever clangd or the
    // C/C++ extension's IntelliSense is on: their tokens are richer and already layout-independent.
    if (part('syntax') && layoutTokensWanted())
    {
        const legend = new vscode.SemanticTokensLegend(['function', 'type', 'parameter', 'namespace'], ['declaration']);
        context.subscriptions.push(vscode.languages.registerDocumentSemanticTokensProvider(SELECTOR, {
            provideDocumentSemanticTokens: (d) =>
            {
                const builder = new vscode.SemanticTokensBuilder(legend);
                for (const t of layoutTokens(d.getText()))
                {
                    builder.push(t.line, t.character, t.length, legend.tokenTypes.indexOf(t.type), t.declaration ? 1 : 0);
                }
                return builder.build();
            },
        }, legend));
    }

    if (part('syntax'))
    {
        context.subscriptions.push(
            vscode.languages.registerDocumentLinkProvider(SELECTOR, { provideDocumentLinks: (d) => provideDocumentLinks(d, pathsInCppComment) }),
            vscode.languages.registerDocumentLinkProvider({ language: 'markdown', scheme: 'file' }, { provideDocumentLinks: (d) => provideDocumentLinks(d, lineLinksInMarkdown) })
        );
    }

    if (part('lint'))
    {
        registerLint(f, context);
    }

    void hookClangdCompletion(f, context);

    if (part('format'))
    {
        context.subscriptions.push(
            vscode.languages.registerDocumentFormattingEditProvider(SELECTOR, { provideDocumentFormattingEdits: (d) => f.format(d) }),
            vscode.languages.registerDocumentRangeFormattingEditProvider(SELECTOR, { provideDocumentRangeFormattingEdits: (d, r) => f.format(d, r) })
        );
    }
    return { features: f, mayHaveSideEffects };
}

export function deactivate(): void
{
}
