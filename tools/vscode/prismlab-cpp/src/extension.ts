// extension.ts - PrismLab C++ helpers for VS Code. clangd stays the IntelliSense engine; this adds:
//   (a) designated-initializer completion in declaration order, (b) a type inlay hint before anonymous '{' arguments,
//   (c) "Sort Designated Initializer" and optional safe sort on save, (d) clang-format + codeformat formatting.
// Everything that can fail returns "nothing" instead of guessing (fail closed).

import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { CodeformatServer, formatPipeline, minimalEdit } from './format';
import { designatedLists, enclosingBrace, ListInfo, mayHaveSideEffects, parse, Parsed, parseList, planSort, typeBefore } from './initlist';
import { FieldInfo, FieldService, findTool, missingToolMessage, Settings } from './resolver';
import { stripTags, structNameForTag, tagContextAt, tagFieldAt } from './metatag';

const LANGUAGES = ['cpp', 'c'];
const SELECTOR: vscode.DocumentSelector = LANGUAGES.map((language) => ({ language, scheme: 'file' }));
const MAX_HINTS_PER_REQUEST = 40;
const MAX_SORT_PASSES = 20;

function settings(): Settings
{
    const c = vscode.workspace.getConfiguration('prismlabCpp');
    const clangd = vscode.workspace.getConfiguration('clangd');
    // Share the clangd extension's settings so both processes see the same toolchain; only arguments that describe
    // the toolchain are copied (no indexing, clang-tidy or job flags: this process only answers AST questions).
    const toolchainArgs = ['--query-driver', '--compile-commands-dir', '--resource-dir', '--enable-config', '--no-config'];
    const args = clangd.get<string[]>('arguments', []).filter((a) => toolchainArgs.some((p) => a.startsWith(p)));
    return {
        clangdPath: c.get<string>('clangdPath', '') || clangd.get<string>('path', ''),
        clangPath: c.get<string>('clangPath', ''),
        compileCommandsDir: c.get<string>('compileCommandsDir', ''),
        clangdArgs: args,
        fallbackFlags: clangd.get<string[]>('fallbackFlags', []),
    };
}

function flag(name: string): boolean
{
    return vscode.workspace.getConfiguration('prismlabCpp').get<boolean>(name, false);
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
    private server: CodeformatServer | undefined;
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
                    void vscode.commands.executeCommand('workbench.action.openSettings', 'prismlabCpp');
                }
            });
        };
    }

    dispose(): void
    {
        this.fields.dispose();
        this.server?.dispose();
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
        if (vscode.workspace.getConfiguration('prismlabCpp').get<string>('completion.mode', 'on') === 'off')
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
        const c = vscode.workspace.getConfiguration('prismlabCpp');
        const header = c.get<string>('meta.schemaHeader', '');
        const root = vscode.workspace.getWorkspaceFolder(doc.uri)?.uri.fsPath ?? path.dirname(doc.uri.fsPath);
        const flags = header === '' ? [] : ['-include', path.resolve(root, header)];
        const typeName = (kindNamespace !== '' ? kindNamespace : c.get<string>('meta.namespace', 'meta')) + '::' + structNameForTag(tag);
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
        const r = await this.sortList(doc, text, open);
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

    private tools(): { clangFormat: string; server: CodeformatServer } | undefined
    {
        const c = vscode.workspace.getConfiguration('prismlabCpp');
        const clangFormatSetting = c.get<string>('clangFormatPath', '');
        const codeformatSetting = c.get<string>('codeformatPath', '');
        const clangFormat = findTool(clangFormatSetting, ['clang-format']);
        const exe = findTool(codeformatSetting, ['codeformat']);
        if (clangFormat === undefined)
        {
            this.fields.problem(missingToolMessage('clang-format', 'prismlabCpp.clangFormatPath', clangFormatSetting));
        }
        if (exe === undefined)
        {
            this.fields.problem(missingToolMessage('codeformat', 'prismlabCpp.codeformatPath', codeformatSetting));
        }
        if (clangFormat === undefined || exe === undefined)
        {
            return undefined;
        }
        if (this.server === undefined)
        {
            this.server = new CodeformatServer(exe, vscode.workspace.workspaceFolders?.[0]?.uri.fsPath);
        }
        return { clangFormat, server: this.server };
    }

    async format(doc: vscode.TextDocument, range?: vscode.Range): Promise<vscode.TextEdit[]>
    {
        try
        {
            return await this.formatUnsafe(doc, range);
        }
        catch (e)
        {
            console.error('prismlab-cpp format failed:', e);
            return [];
        }
    }

    private async formatUnsafe(doc: vscode.TextDocument, range?: vscode.Range): Promise<vscode.TextEdit[]>
    {
        const tools = this.tools();
        if (tools === undefined)
        {
            return [];
        }
        const text = doc.getText();
        const lines: [number, number] | undefined = range === undefined ? undefined : [range.start.line + 1, range.end.line + 1];
        const out = await formatPipeline(tools.clangFormat, tools.server, doc.uri.fsPath, text, lines);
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

const HOOK_MARK = Symbol.for('prismlab-cpp.completion-hook');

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
            // up there. prismlabCpp.hover.metaTags = "hide" removes them from clangd's hover text.
            const priorHover = middleware.provideHover;
            middleware.provideHover = async (doc, pos, token, next) =>
            {
                const hover = (await (priorHover !== undefined ? priorHover(doc, pos, token, next) : next(doc, pos, token))) as vscode.Hover | null | undefined;
                if (!hover || vscode.workspace.getConfiguration('prismlabCpp').get<string>('hover.metaTags', 'show') !== 'hide')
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

export function activate(context: vscode.ExtensionContext): Api
{
    const f = new Features();
    context.subscriptions.push({ dispose: () => f.dispose() });

    context.subscriptions.push(
        vscode.languages.registerCompletionItemProvider(SELECTOR, { provideCompletionItems: (d, p) => f.complete(d, p) }, '.'),
        vscode.languages.registerInlayHintsProvider(SELECTOR, { provideInlayHints: (d, r, t) => f.hints(d, r, t) }),
        vscode.languages.registerCompletionItemProvider(SELECTOR, { provideCompletionItems: (d, p) => f.metaComplete(d, p) }, '.', '[', '(', ','),
        vscode.languages.registerHoverProvider(SELECTOR, { provideHover: (d, p) => f.metaHover(d, p) }),
        vscode.commands.registerCommand('prismlabCpp.toggleMetaTagsInHover', async (): Promise<string> =>
        {
            const c = vscode.workspace.getConfiguration('prismlabCpp');
            const next = c.get<string>('hover.metaTags', 'show') === 'hide' ? 'show' : 'hide';
            await c.update('hover.metaTags', next, vscode.ConfigurationTarget.Global);
            return next;
        }),
        vscode.commands.registerCommand('prismlabCpp.sortDesignatedInitializer', async (): Promise<string> =>
        {
            const editor = vscode.window.activeTextEditor;
            const message = editor === undefined ? 'no active editor' : await f.sortAtCursor(editor);
            void vscode.window.setStatusBarMessage('PrismLab: ' + message, 5000);
            return message; // also the command's result, so tests and other extensions can read why nothing happened
        }),
        vscode.commands.registerCommand('prismlabCpp.formatDocument', async () =>
        {
            const editor = vscode.window.activeTextEditor;
            if (editor !== undefined)
            {
                const edits = await f.format(editor.document);
                await editor.edit((b) => edits.forEach((e) => b.replace(e.range, e.newText)));
            }
        }),
        vscode.workspace.onWillSaveTextDocument((e) =>
        {
            if (LANGUAGES.includes(e.document.languageId) && flag('sortDesignatedOnSave'))
            {
                e.waitUntil(f.sortAll(e.document));
            }
        }),
        vscode.workspace.onDidSaveTextDocument(() => f.fields.invalidate())
    );

    void hookClangdCompletion(f, context);

    if (vscode.workspace.getConfiguration('prismlabCpp').get<boolean>('format.enabled', true))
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
