// suite.ts - runs inside the VS Code extension host against the real fixtures in test/fixtures.
// A tiny sequential runner (no mocha): each test is awaited, any throw fails the run.
import * as assert from 'assert';
import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';

const FIXTURES = path.resolve(__dirname, '..', '..', '..', 'test', 'fixtures');
const STYLE = path.resolve(FIXTURES, '..', '..', '..', '..', 'style', '.clang-format');
const SCRATCH = path.join(FIXTURES, '.scratch');
const TIMEOUT = 90_000;

type TestFn = () => Promise<void>;
const tests: [string, TestFn][] = [];
const test = (name: string, fn: TestFn) => tests.push([name, fn]);

async function open(file: string): Promise<vscode.TextEditor>
{
    const doc = await vscode.workspace.openTextDocument(vscode.Uri.file(file));
    return vscode.window.showTextDocument(doc);
}

/** Moves the cursor to the first occurrence of `needle` at or after `fromLine`, `delta` characters from its start. */
function cursorAt(editor: vscode.TextEditor, needle: string, delta = 0, fromLine = 0): vscode.Position
{
    for (let l = fromLine; l < editor.document.lineCount; l++)
    {
        const c = editor.document.lineAt(l).text.indexOf(needle);
        if (c >= 0)
        {
            const pos = new vscode.Position(l, c + delta);
            editor.selection = new vscode.Selection(pos, pos);
            return pos;
        }
    }
    throw new Error('not found: ' + needle);
}

let lastMessage = '';

async function sortedText(file: string, needle: string, delta = 0): Promise<string>
{
    const editor = await open(file);
    const before = editor.document.getText();
    cursorAt(editor, needle, delta);
    lastMessage = await vscode.commands.executeCommand<string>('prismlabCpp.sortDesignatedInitializer');
    const after = editor.document.getText();
    await editor.edit((b) => b.replace(new vscode.Range(editor.document.positionAt(0), editor.document.positionAt(after.length)), before));
    return after;
}

/** The lines of `text` from the first one containing `needle`, `count` lines long (for readable assertion failures). */
function excerpt(text: string, needle: string, count = 1): string
{
    const lines = text.split('\n');
    const at = lines.findIndex((l) => l.includes(needle));
    return lines.slice(at, at + count).join('\n');
}

/** Format-document edits; retries while VS Code has not attached the provider to a freshly opened document yet. */
async function formatEdits(uri: vscode.Uri): Promise<vscode.TextEdit[]>
{
    for (let attempt = 0; attempt < 50; attempt++)
    {
        const edits = await vscode.commands.executeCommand<vscode.TextEdit[] | undefined>('vscode.executeFormatDocumentProvider', uri, { tabSize: 4, insertSpaces: true });
        if (edits !== undefined)
        {
            return edits;
        }
        await new Promise((r) => setTimeout(r, 200));
    }
    const doc = vscode.workspace.textDocuments.find((d) => d.uri.toString() === uri.toString());
    throw new Error('no formatting provider answered; language=' + doc?.languageId + ' enabled=' + vscode.workspace.getConfiguration('prismlabCpp').get('format.enabled') + ' commands=' + (await vscode.commands.getCommands(true)).filter((c) => c.startsWith('prismlab')).join(','));
}

const designated = path.join(FIXTURES, 'designated.cpp');

test('completion offers fields in declaration order, earlier ones dimmed', async () =>
{
    const editor = await open(designated);
    let line = 0;
    while (editor.document.lineAt(line).text.trim() !== '.')
    {
        line++;
    }
    const pos = new vscode.Position(line, editor.document.lineAt(line).text.length);
    editor.selection = new vscode.Selection(pos, pos);
    const list = await vscode.commands.executeCommand<vscode.CompletionList>('vscode.executeCompletionItemProvider', editor.document.uri, pos, '.');
    const items = list.items.filter((i) => i.detail?.startsWith('app::FormatOptions'));
    assert.deepStrictEqual(items.map((i) => (typeof i.label === 'string' ? i.label : i.label.label)), ['second', 'third', 'first'], 'valid fields first, then the dimmed ones');
    const byLabel = new Map(items.map((i) => [typeof i.label === 'string' ? i.label : i.label.label, i] as const));
    assert.ok(byLabel.get('first')?.tags?.includes(vscode.CompletionItemTag.Deprecated), 'first is already set');
    assert.ok(!byLabel.get('second')?.tags?.length && !byLabel.get('third')?.tags?.length, 'later fields are valid');
    assert.ok(String(byLabel.get('second')?.sortText) < String(byLabel.get('third')?.sortText));
    assert.ok(String(byLabel.get('third')?.sortText) < String(byLabel.get('first')?.sortText), 'dimmed ones sort last');
    assert.strictEqual(byLabel.get('second')?.insertText, 'second = ');
});

test('completion fails closed outside designated lists', async () =>
{
    const editor = await open(designated);
    const pos = cursorAt(editor, 'gfx::Tex t{', 0);
    const list = await vscode.commands.executeCommand<vscode.CompletionList>('vscode.executeCompletionItemProvider', editor.document.uri, pos, '.');
    assert.strictEqual(list.items.filter((i) => i.detail?.includes('gfx::')).length, 0);
});

test('inlay hint shows the struct type before an anonymous call argument only', async () =>
{
    const editor = await open(designated);
    const range = new vscode.Range(0, 0, editor.document.lineCount, 0);
    const hints = await vscode.commands.executeCommand<vscode.InlayHint[]>('vscode.executeInlayHintProvider', editor.document.uri, range);
    const mine = hints.filter((h) => h.label === 'Texture');
    assert.strictEqual(mine.length, 1, JSON.stringify(hints.map((h) => h.label)));
    const line = editor.document.lineAt(mine[0].position.line).text;
    assert.ok(line.includes('CreateTexture(0, { .height'), line);
    assert.strictEqual(line[mine[0].position.character], '{');
});

test('sort: plain, alias across headers, template, call argument', async () =>
{
    assert.match(excerpt(await sortedText(designated, '.first = 1,'), 'app::FormatOptions a', 4), /\.first = 1,\s+\.third = 3,/);
    assert.match(excerpt(await sortedText(designated, 'gfx::Tex t{', 14), 'gfx::Tex t') + lastMessage, /\{ \.debugName = "late", \.width = 4 \}/);
    assert.match(excerpt(await sortedText(designated, 'gfx::Box<int> b', 22), 'gfx::Box<int> b'), /\{ \.value = 7, \.count = 2 \}/);
    assert.match(excerpt(await sortedText(designated, 'CreateTexture(0, {', 22), 'CreateTexture(0'), /\{ \.width = 2, \.height = 1 \}/);
});

test('sort: nested aggregates sort the list under the cursor, outer keeps the inner text', async () =>
{
    const inner = await sortedText(designated, '.rect = { .y = 1', 12);
    assert.match(inner, /\.rect = \{ \.x = 3, \.y = 1 \}/);
    assert.match(inner, /\.height = 2,\s+\.rect/, 'outer list untouched');
    const outer = await sortedText(designated, '.height = 2', 2);
    assert.match(outer, /\.width = 5,\s+\.rect = \{ \.y = 1, \.x = 3 \},\s+\.height = 2,/);
});

test('sort: refuses when side effects would be reordered, keeps comments with elements', async () =>
{
    const effects = await sortedText(designated, '.third = gfx::Counter()');
    assert.match(effects, /\.third = gfx::Counter\(\),\s+\.first = gfx::Counter\(\)/, 'unchanged');
    const pure = await sortedText(designated, '.third = 3, // keep');
    assert.match(pure, /\.first = static_cast<int>\(1\.5\),\s+\/\/ leading comment of second\s+\.second = sizeof\(int\),\s+\.third = 3, \/\/ keep with third/);
});

test('sort: macro arguments are not braced lists, so nothing happens (fail closed)', async () =>
{
    const editor = await open(designated);
    const before = editor.document.getText();
    cursorAt(editor, 'MAKE_TEXTURE(', 14);
    await vscode.commands.executeCommand('prismlabCpp.sortDesignatedInitializer');
    assert.strictEqual(editor.document.getText(), before);
});

test('sort on save, and formatting through clang-format then codeformat', async () =>
{
    const codeformat = process.env.CODEFORMAT_EXE ?? ''; // else codeformat must be on PATH (same lookup as the extension)
    if (codeformat !== '')
    {
        await vscode.workspace.getConfiguration('prismlabCpp').update('codeformatPath', codeformat, vscode.ConfigurationTarget.Global);
    }
    fs.rmSync(SCRATCH, { recursive: true, force: true });
    fs.mkdirSync(SCRATCH, { recursive: true });
    for (const f of ['shapes.h', 'compile_flags.txt'])
    {
        fs.copyFileSync(path.join(FIXTURES, f), path.join(SCRATCH, f));
    }
    fs.copyFileSync(STYLE, path.join(SCRATCH, '.clang-format'));
    const file = path.join(SCRATCH, 'save.cpp');
    const long = 'x'.repeat(130);
    fs.writeFileSync(file, '#include "shapes.h"\n\nvoid F()\n{\n    gfx::Texture t = { .height = 1, .width = 2 };\n    Call(' + long + ');\n}\n');
    try
    {
        await vscode.workspace.getConfiguration('prismlabCpp').update('sortDesignatedOnSave', true, vscode.ConfigurationTarget.Global);
        const editor = await open(file);
        await editor.edit((b) => b.insert(new vscode.Position(0, 0), '\n'));
        assert.ok(await editor.document.save());
        assert.match(fs.readFileSync(file, 'utf8'), /\{ \.width = 2, \.height = 1 \}/, 'sorted on save');

        const edits = await formatEdits(editor.document.uri);
        assert.ok(edits !== undefined, 'a formatting provider answered (language ' + editor.document.languageId + ')');
        assert.ok(edits.length > 0, 'formatter returned edits');
        const we = new vscode.WorkspaceEdit();
        we.set(editor.document.uri, edits);
        await vscode.workspace.applyEdit(we);
        const text = editor.document.getText();
        assert.ok(text.includes('    Call\n    (\n        ' + long + '\n    );'), text);
        // VS Code answers undefined when a provider has nothing to change
        const again = await vscode.commands.executeCommand<vscode.TextEdit[] | undefined>('vscode.executeFormatDocumentProvider', editor.document.uri, { tabSize: 4, insertSpaces: true });
        assert.strictEqual((again ?? []).length, 0, 'formatting the formatted text changes nothing');
    }
    finally
    {
        await vscode.workspace.getConfiguration('prismlabCpp').update('sortDesignatedOnSave', undefined, vscode.ConfigurationTarget.Global);
        await vscode.workspace.getConfiguration('prismlabCpp').update('codeformatPath', undefined, vscode.ConfigurationTarget.Global);
        await vscode.commands.executeCommand('workbench.action.closeAllEditors');
        fs.rmSync(SCRATCH, { recursive: true, force: true });
    }
});

test('meta tags: completion and hover read the real meta struct, the unused fields only', async () =>
{
    const editor = await open(path.join(FIXTURES, 'meta_tags.cpp'));
    const line = editor.document.lineAt(4).text;
    const pos = new vscode.Position(4, line.indexOf(', .]]]') + 3); // right after the typed dot
    let labels: string[] = [];
    for (let attempt = 0; attempt < 30 && labels.length === 0; attempt++)
    {
        const list = await vscode.commands.executeCommand<vscode.CompletionList>('vscode.executeCompletionItemProvider', editor.document.uri, pos);
        labels = list.items.map((i) => (typeof i.label === 'string' ? i.label : i.label.label)).filter((l) => ['EditorOnly', 'Serialize', 'DebugName'].includes(l));
        await new Promise((r) => setTimeout(r, 300));
    }
    assert.deepStrictEqual(labels, ['Serialize', 'DebugName'], 'EditorOnly is already written, the others follow in declaration order');
    const hovers = await vscode.commands.executeCommand<vscode.Hover[]>('vscode.executeHoverProvider', editor.document.uri, new vscode.Position(4, line.indexOf('EditorOnly') + 2));
    const text = hovers.flatMap((h) => h.contents.map((c) => (typeof c === 'string' ? c : (c as vscode.MarkdownString).value))).join('\n');
    assert.match(text, /bool EditorOnly/);
    const outside = await vscode.commands.executeCommand<vscode.CompletionList>('vscode.executeCompletionItemProvider', editor.document.uri, new vscode.Position(8, 8));
    assert.ok(!outside.items.some((i) => i.kind === vscode.CompletionItemKind.Field && (typeof i.label === 'string' ? i.label : i.label.label) === 'EditorOnly'), 'no field offered outside a tag (plain word suggestions do not count)');
});

test('document links: a guide path in a comment, a path with a line, and a Markdown link with a line', async () =>
{
    const editor = await open(path.join(FIXTURES, 'guide_links.cpp'));
    let links: vscode.DocumentLink[] = [];
    for (let attempt = 0; attempt < 30 && links.length === 0; attempt++)
    {
        links = (await vscode.commands.executeCommand<vscode.DocumentLink[]>('vscode.executeLinkProvider', editor.document.uri)) ?? [];
        await new Promise((r) => setTimeout(r, 200));
    }
    const ours = links.filter((l) => l.target?.scheme === 'file' && /learn[\\/]command-buffer\.md$|guide_links\.h$/.test(l.target.fsPath));
    assert.deepStrictEqual(ours.map((l) => editor.document.getText(l.range)), ['learn/command-buffer.md', 'guide_links.h#L3'], 'the missing file is not a link');
    assert.strictEqual(ours[1].target?.fragment, 'L3');
    const guide = await open(path.join(FIXTURES, 'learn', 'command-buffer.md'));
    const mdLinks = (await vscode.commands.executeCommand<vscode.DocumentLink[]>('vscode.executeLinkProvider', guide.document.uri)) ?? [];
    assert.ok(mdLinks.some((l) => guide.document.getText(l.range) === '../guide_links.h#L3' && l.target?.fragment === 'L3'), 'Markdown link with a line fragment');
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
