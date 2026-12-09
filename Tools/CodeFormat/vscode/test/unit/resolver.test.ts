// Unit tests for the resolver against real clang / clangd and real fixtures (skipped when the tools are missing).
import * as assert from 'assert';
import * as fs from 'fs';
import * as path from 'path';
import { test } from 'node:test';
import { ClangdClient, FieldService, baseName, cleanType, findTool, typeFromArcana, splitJsonDocs, fieldsFromDumps } from '../../src/resolver';
import { CodeformatServer, formatPipeline } from '../../src/format';

const FIXTURES = path.resolve(__dirname, '..', '..', '..', 'test', 'fixtures');
const SOURCE = path.join(FIXTURES, 'designated.cpp');
const settings = () => ({ clangdPath: '', clangPath: '', compileCommandsDir: FIXTURES });
const haveClang = findTool('', ['clang++', 'clang']) !== undefined;
const haveClangd = findTool('', ['clangd']) !== undefined;

test('typeFromArcana prefers the desugared type and strips qualifiers', () =>
{
    assert.strictEqual(typeFromArcana("InitListExpr 0x1 <a.cpp:1:2, col:3> 'const Texture':'const gfx::Texture'"), 'gfx::Texture');
    assert.strictEqual(typeFromArcana("InitListExpr 0x1 <a.cpp:1:2, line:4:5> 'gfx::Texture'"), 'gfx::Texture');
    assert.strictEqual(typeFromArcana("InitListExpr 0x1 <a.cpp:1:2> 'int[3]'"), undefined);
    assert.strictEqual(typeFromArcana('CallExpr 0x1'), undefined);
    assert.strictEqual(cleanType('const Foo &'), 'Foo');
    assert.strictEqual(baseName('ns::Box<int>'), 'ns::Box');
});

test('splitJsonDocs reads concatenated documents and strings with braces', () =>
{
    const docs = splitJsonDocs('{"a":"}{"}\n{"kind":"CXXRecordDecl","name":"S","completeDefinition":true,"inner":[{"kind":"FieldDecl","name":"x"}]}');
    assert.strictEqual(docs.length, 2);
    assert.deepStrictEqual(fieldsFromDumps(docs, 'S'), ['x']);
});

test('field order from clang: namespace, alias target, template, nested', { skip: !haveClang }, async () =>
{
    const service = new FieldService(settings, () => 'file:///');
    const text = fs.readFileSync(SOURCE, 'utf8');
    const get = async (type: string) => (await service.fieldsOf(SOURCE, text, type))?.fields;
    assert.deepStrictEqual(await get('gfx::Texture'), ['debugName', 'width', 'rect', 'height', 'renderTarget']);
    assert.deepStrictEqual(await get('gfx::Rect'), ['x', 'y', 'w']);
    assert.deepStrictEqual(await get('gfx::Box<int>'), ['value', 'count', 'valid']);
    assert.deepStrictEqual(await get('app::Options'), ['first', 'second', 'third']);
    assert.strictEqual(await get('gfx::DoesNotExist'), undefined, 'fail closed on unknown types');
});

test('clangd reports the initialized type for declarations, aliases, call arguments and macros', { skip: !haveClangd }, async () =>
{
    const exe = findTool('', ['clangd']) as string;
    const client = new ClangdClient(exe, 'file:///' + FIXTURES, FIXTURES);
    const text = fs.readFileSync(SOURCE, 'utf8');
    const uri = 'file:///' + SOURCE.split(String.fromCharCode(92)).join('/');
    const lines = text.split('\n');
    const at = (needle: string) =>
    {
        const line = lines.findIndex((l) => l.includes(needle));
        const character = lines[line].indexOf('{', lines[line].indexOf(needle));
        return { start: { line, character }, end: { line, character: character + 1 } };
    };
    try
    {
        const type = (needle: string) => client.initListType(uri, text, at(needle).start, at(needle).end);
        assert.strictEqual(await type('app::Options a = {'), 'app::Options');
        assert.strictEqual(await type('gfx::Tex t{'), 'gfx::Texture');
        assert.strictEqual(await type('gfx::Box<int> b = {'), 'gfx::Box<int>');
        assert.strictEqual(await type('{ .y = 1, .x = 3 }'), 'gfx::Rect');
        assert.strictEqual(await type('{ .height = 1, .width = 2 });'), 'gfx::Texture');
    }
    finally
    {
        client.dispose();
    }
});

// codeformat comes from CODEFORMAT_EXE or PATH (same order as the extension: setting, then PATH); the test is skipped without it.
const CODEFORMAT = findTool(process.env.CODEFORMAT_EXE ?? '', ['codeformat']) ?? '';

test('persistent codeformat server answers repeated requests and ranges', { skip: CODEFORMAT === '' }, async () =>
{
    const server = new CodeformatServer(CODEFORMAT);
    try
    {
        const src = 'void F()\n{\n    Call(\n        1\n    );\n}\n';
        const want = 'void F()\n{\n    Call\n    (\n        1\n    );\n}\n';
        assert.strictEqual(await server.format('a.cpp', src), want);
        assert.strictEqual(await server.format('a.cpp', want), want);
        assert.strictEqual(await server.format('a.cpp', src, 1, 2), src, 'range outside the call changes nothing');
        const cf = findTool('', ['clang-format']);
        if (cf !== undefined)
        {
            const style = path.resolve(__dirname, '..', '..', '..', '..', 'formatter', 'tests', 'proposed', 'x.cpp') // the style's .clang-format (out/test/unit -> repository root);
            const out = await formatPipeline(cf, server, style, 'void F( ){Call(' + 'x'.repeat(130) + ');}\n');
            assert.ok(out !== undefined && out.includes('Call\n'), 'clang-format then codeformat');
        }
    }
    finally
    {
        server.dispose();
    }
});
