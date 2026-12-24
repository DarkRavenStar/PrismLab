// Unit tests for the resolver against real clang / clangd and real fixtures (skipped when the tools are missing).
import * as assert from 'assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { CODEFORMAT_NAMES, ClangdClient, FieldService, TOOL_MISS_SECONDS, baseName, clearToolCache, cleanType, findCodeformat, findTool, typeFromArcana, splitJsonDocs, fieldsFromDumps } from '../../Source/Resolver';
import { CodeformatServer, formatPipeline } from '../../Source/Format';

const FIXTURES = path.resolve(__dirname, '..', '..', '..', 'Tests', 'Fixtures');
const SOURCE = path.join(FIXTURES, 'Designated.cpp');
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
const CODEFORMAT = findTool(process.env.CODEFORMAT_EXE ?? '', CODEFORMAT_NAMES) ?? '';
const NO_CODEFORMAT = 'SKIPPED, NOT RUN: no CodeFormat or codeformat on PATH and no CODEFORMAT_EXE; the server tests did not check anything';
if (CODEFORMAT === '')
{
    console.warn(NO_CODEFORMAT); // a skip that hides a missing program has to show in the log
}

test('persistent codeformat server answers repeated requests and ranges', { skip: CODEFORMAT === '' ? NO_CODEFORMAT : false }, async () =>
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
            const style = path.resolve(__dirname, '..', '..', '..', '..', 'Formatter', 'Tests', 'Style', 'x.cpp'); // the style's .clang-format (Out/Tests/Unit -> Tools/CodeFormat)
            const out = await formatPipeline(cf, server, style, 'void F( ){Call(' + 'x'.repeat(130) + ');}\n');
            assert.ok(out !== undefined && out.includes('Call\n'), 'clang-format then codeformat');
        }
    }
    finally
    {
        server.dispose();
    }
});

test('a codeformat that cannot start fails the request at once instead of hanging', async () =>
{
    const server = new CodeformatServer(path.join(FIXTURES, 'no-such-codeformat'));
    const started = Date.now();
    assert.strictEqual(await server.format('a.cpp', 'int x;\n'), undefined);
    assert.strictEqual(await server.format('a.cpp', 'int x;\n'), undefined, 'the next request starts it again and fails the same way');
    assert.ok(Date.now() - started < 5000, 'no wait for the 10 s timer');
    server.dispose();
});

test('a clangd that cannot start answers with nothing at once instead of waiting for the timeout', async () =>
{
    const client = new ClangdClient(path.join(FIXTURES, 'no-such-clangd'), 'file:///' + FIXTURES, FIXTURES);
    const started = Date.now();
    const at = { line: 0, character: 0 };
    assert.strictEqual(await client.initListType('file:///' + FIXTURES + '/a.cpp', 'int x;\n', at, at), undefined);
    assert.ok(Date.now() - started < 5000, 'no wait for the 8 s request timeout');
    client.dispose();
});

test('the project build of codeformat wins over the setting and PATH, for lint as well as format', () =>
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'findcodeformat-'));
    try
    {
        const name = process.platform === 'win32' ? 'CodeFormat.exe' : 'CodeFormat';
        assert.strictEqual(findCodeformat(dir, path.join(dir, 'no', 'such', name)), undefined, 'no project build, a setting that names nothing');
        fs.mkdirSync(path.join(dir, 'Tools', 'Bin'), { recursive: true });
        fs.writeFileSync(path.join(dir, 'Tools', 'Bin', name), '');
        assert.strictEqual(findCodeformat(dir, path.join(dir, 'no', 'such', name)), path.join(dir, 'Tools', 'Bin', name));
        assert.strictEqual(findCodeformat(path.join(dir, 'src', 'deeper'), ''), path.join(dir, 'Tools', 'Bin', name), 'a marker folder below the project root');
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('the project build is found under either spelling of the program name', () =>
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'findcodeformat-names-'));
    try
    {
        const suffix = process.platform === 'win32' ? '.exe' : '';
        fs.mkdirSync(path.join(dir, 'Tools', 'Bin'), { recursive: true });
        fs.writeFileSync(path.join(dir, 'Tools', 'Bin', 'codeformat' + suffix), '');
        assert.strictEqual(path.basename(findCodeformat(dir, '') ?? '').toLowerCase(), 'codeformat' + suffix, 'the older spelling');
        fs.writeFileSync(path.join(dir, 'Tools', 'Bin', 'CodeFormat' + suffix), '');
        assert.strictEqual(findCodeformat(dir, '') ?? '', path.join(dir, 'Tools', 'Bin', 'CodeFormat' + suffix), 'the current spelling wins');
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('PATH lookups are cached: a tool is found again without asking, a miss stays a miss for a while', () =>
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'toolcache-'));
    const oldPath = process.env.PATH;
    try
    {
        const tool = path.join(dir, process.platform === 'win32' ? 'cf-cache-probe.cmd' : 'cf-cache-probe');
        process.env.PATH = dir + path.delimiter + (oldPath ?? '');
        clearToolCache();
        assert.strictEqual(findTool('', ['cf-cache-probe']), undefined);
        fs.writeFileSync(tool, process.platform === 'win32' ? '@echo off\r\n' : '#!/bin/sh\n', { mode: 0o755 });
        assert.strictEqual(findTool('', ['cf-cache-probe']), undefined, `the miss is kept for ${TOOL_MISS_SECONDS} s (a lookup spawns where/which)`);
        clearToolCache();
        assert.strictEqual(path.resolve(findTool('', ['cf-cache-probe']) as string).toLowerCase(), path.resolve(tool).toLowerCase());
        fs.rmSync(tool);
        assert.strictEqual(findTool('', ['cf-cache-probe']), undefined, 'a hit whose file is gone is looked up again');
    }
    finally
    {
        process.env.PATH = oldPath;
        clearToolCache();
        fs.rmSync(dir, { recursive: true, force: true });
    }
});
