// suite_prismlab.ts - runs in the extension host with the PrismLab workspace open (docs/style/style_options.cpp and the
// engine headers) and with the clangd extension active, to prove the two do not fight. Files are never saved: every
// edit is made in the editor buffer and reverted.
import * as assert from 'assert';
import * as path from 'path';
import * as vscode from 'vscode';

const PRISMLAB = process.env.PRISMLAB_ROOT ?? ''; // set by run.ts from the environment; no default
const STYLE = path.join(PRISMLAB, 'tools', 'vscode', 'prismlab-cpp', 'test', 'host', 'fixtures', 'designated_initializers.cpp');
const HANDLE_POOL = path.join(PRISMLAB, 'engine', 'core', 'include', 'core', 'handle_pool.h');
const TIMEOUT = 180_000;
const sleep = (ms: number) => new Promise((r) => setTimeout(r, ms));

const tests: [string, () => Promise<void>][] = [];
const test = (name: string, fn: () => Promise<void>) => tests.push([name, fn]);

const labelOf = (i: vscode.CompletionItem) => (typeof i.label === 'string' ? i.label : i.label.label);

async function open(file: string): Promise<vscode.TextEditor>
{
    const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(file));
    return vscode.window.showTextDocument(doc);
}

async function revert(): Promise<void>
{
    await vscode.commands.executeCommand('workbench.action.files.revert');
}

/** Retries a provider query until `ok` accepts the answer (clangd and clang start lazily). */
async function until<T>(query: () => Thenable<T>, ok: (v: T) => boolean, what: string): Promise<T>
{
    let last: T | undefined;
    for (let i = 0; i < 60; i++)
    {
        last = await query();
        if (ok(last))
        {
            return last;
        }
        await sleep(1000);
    }
    throw new Error('timed out waiting for ' + what + ': ' + JSON.stringify(last)?.slice(0, 300));
}

test('both extensions are active', async () =>
{
    const clangd = vscode.extensions.getExtension('llvm-vs-code-extensions.vscode-clangd');
    assert.ok(clangd, 'clangd extension installed');
    await clangd.activate();
    assert.ok(vscode.extensions.getExtension('prismlab.prismlab-cpp')?.isActive);
});

test('completion in the fixture: only fields after the last one set are valid; no duplicate entries', async () =>
{
    const editor = await open(STYLE);
    const doc = editor.document;
    // Add a new line `.` after the first `.debugName = "ShadowMap",` of the fixture (width, height, ... follow it).
    let line = 0;
    while (!doc.lineAt(line).text.includes('.debugName = "ShadowMap",'))
    {
        line++;
    }
    const indent = doc.lineAt(line).text.match(/^\s*/)?.[0] ?? '';
    await editor.edit((b) => b.insert(new vscode.Position(line, doc.lineAt(line).text.length), '\n' + indent + '.mip'));
    const pos = new vscode.Position(line + 1, indent.length + 4);
    editor.selection = new vscode.Selection(pos, pos);
    try
    {
        const list = await until(
            () => vscode.commands.executeCommand<vscode.CompletionList>('vscode.executeCompletionItemProvider', doc.uri, pos, '.'),
            (l) => l.items.some((i) => labelOf(i) === 'mipCount' && i.detail?.includes('TextureDesc') === true),
            'our field completion'
        );
        const ours = list.items.filter((i) => i.detail?.includes('TextureDesc') === true && ['debugName', 'width', 'height', 'mipCount', 'filter', 'renderTarget'].includes(labelOf(i)));
        assert.deepStrictEqual(ours.map(labelOf).sort(), ['debugName', 'filter', 'height', 'mipCount', 'renderTarget', 'width']);
        const valid = ours.filter((i) => !i.tags?.includes(vscode.CompletionItemTag.Deprecated)).map(labelOf);
        assert.deepStrictEqual(valid, ['mipCount'], 'width/height/filter/renderTarget are set further down the list, debugName above');
        console.log('     entries mentioning mipCount:', JSON.stringify(list.items.filter((i) => labelOf(i).includes('mipCount')).map((i) => [labelOf(i), i.detail, i.sortText, i.insertText])));
        const dupes = new Map<string, number>();
        for (const i of list.items)
        {
            const name = labelOf(i).trim();
            dupes.set(name, (dupes.get(name) ?? 0) + 1);
        }
        const duplicated = ['debugName', 'width', 'height', 'mipCount', 'filter', 'renderTarget'].filter((n) => (dupes.get(n) ?? 0) > 1);
        console.log('     other providers also list designators:', list.items.filter((i) => !i.detail?.includes('TextureDesc') && ['mipCount'].includes(labelOf(i))).length, 'extra "mipCount" entries; duplicated labels:', duplicated.join(',') || 'none');
        assert.deepStrictEqual(duplicated, [], 'one entry per field: clangd designator entries are filtered by the middleware hook');
    }
    finally
    {
        await revert();
    }
});

test('type inlay hint before the anonymous { argument, none before = {', async () =>
{
    const editor = await open(STYLE);
    const doc = editor.document;
    const hints = await until(
        () => vscode.commands.executeCommand<vscode.InlayHint[]>('vscode.executeInlayHintProvider', doc.uri, new vscode.Range(0, 0, doc.lineCount, 0)),
        (h) => h.some((x) => x.label === 'TextureDesc' || x.label === 'BufferDesc'),
        'type hints'
    );
    const mine = hints.filter((h) => h.label === 'TextureDesc' || h.label === 'BufferDesc');
    assert.ok(mine.length >= 1);
    for (const h of mine)
    {
        assert.strictEqual(doc.lineAt(h.position.line).text[h.position.character], '{', 'hint sits on the brace');
        // the braces may start their own line (Allman call layout): look at the text before them across lines
        const before = doc.getText(new vscode.Range(new vscode.Position(Math.max(0, h.position.line - 3), 0), h.position.translate(0, 0))).trimEnd();
        assert.ok(before.endsWith('(') || before.endsWith(','), 'only call arguments: ' + before.slice(-40));
    }
    console.log('     hints:', mine.map((h) => h.label + '@' + (h.position.line + 1)).join(' '));
});

test('sort command on a mis-ordered list typed into the buffer', async () =>
{
    const editor = await open(STYLE);
    const doc = editor.document;
    const last = doc.lineCount;
    const snippet = '\nvoid tmpSort(ex::Device& device)\n{\n    ex::createTexture(device, { .renderTarget = true, .height = 4, .width = 2 });\n}\n';
    await editor.edit((b) => b.insert(new vscode.Position(last, 0), snippet));
    try
    {
        const text = doc.getText();
        const offset = text.indexOf('.renderTarget = true, .height = 4') + 2;
        const pos = doc.positionAt(offset);
        editor.selection = new vscode.Selection(pos, pos);
        const message = await until(
            async () =>
            {
                const m = await vscode.commands.executeCommand<string>('prismlabCpp.sortDesignatedInitializer');
                return { m, text: doc.getText() };
            },
            (r) => r.text.includes('{ .width = 2, .height = 4, .renderTarget = true }'),
            'sorted list'
        );
        assert.ok(message.text.includes('{ .width = 2, .height = 4, .renderTarget = true }'));
    }
    finally
    {
        await revert();
    }
});

test('engine header: template Handle<T>{ .index, .generation } is left alone and completes in order', async () =>
{
    const editor = await open(HANDLE_POOL);
    const doc = editor.document;
    const text = doc.getText();
    const at = text.indexOf('return Handle<T>{ .index = index, .generation');
    assert.ok(at > 0);
    const before = text;
    const hints = await vscode.commands.executeCommand<vscode.InlayHint[]>('vscode.executeInlayHintProvider', doc.uri, new vscode.Range(0, 0, doc.lineCount, 0));
    assert.strictEqual(hints.filter((h) => h.label === 'Handle<T>' || h.label === 'Handle').length, 0, 'no type hint on a braced temporary that names its type');
    const inside = doc.positionAt(at + 'return Handle<T>{ .'.length);
    editor.selection = new vscode.Selection(inside, inside);
    const message = await vscode.commands.executeCommand<string>('prismlabCpp.sortDesignatedInitializer');
    assert.strictEqual(doc.getText(), before, 'sorting an already ordered list changes nothing (' + message + ')');
});

export async function run(): Promise<void>
{
    const ext = vscode.extensions.getExtension('prismlab.prismlab-cpp');
    assert.ok(ext, 'extension found');
    await ext.activate();
    let failed = 0;
    for (const [name, fn] of tests)
    {
        const started = Date.now();
        try
        {
            await Promise.race([fn(), new Promise<never>((_, reject) => setTimeout(() => reject(new Error('timeout')), TIMEOUT))]);
            console.log(`ok   ${name} (${Date.now() - started} ms)`);
        }
        catch (e)
        {
            failed++;
            console.log(`FAIL ${name}: ${(e as Error).message}`);
        }
    }
    console.log(`${tests.length} tests, ${failed} failures`);
    if (failed > 0)
    {
        throw new Error(`${failed} host tests failed`);
    }
}
