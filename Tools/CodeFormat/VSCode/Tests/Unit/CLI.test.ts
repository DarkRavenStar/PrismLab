// Golden tests for the reorder-initializers codemod, run as a real process on a copy of the fixtures.
import * as assert from 'assert';
import { spawnSync } from 'child_process';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { findTool } from '../../Source/Resolver';

const FIXTURES = path.resolve(__dirname, '..', '..', '..', 'Tests', 'Fixtures');
const CLI = path.resolve(__dirname, '..', '..', 'Source', 'CLI.js');
const ready = findTool('', ['clang++', 'clang']) !== undefined && findTool('', ['clangd']) !== undefined;

function workspace(): string
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'reorder-'));
    for (const f of ['Designated.cpp', 'Shapes.h', 'compile_flags.txt'])
    {
        fs.copyFileSync(path.join(FIXTURES, f), path.join(dir, f));
    }
    return dir;
}

function run(dir: string, ...args: string[]): { code: number; out: string }
{
    const r = spawnSync(process.execPath, [CLI, 'reorder-initializers', ...args, dir], { encoding: 'utf8', cwd: dir });
    return { code: r.status ?? -1, out: r.stdout + r.stderr };
}

const read = (dir: string) => fs.readFileSync(path.join(dir, 'Designated.cpp'), 'utf8');

test('codemod: --check reports, a run sorts, a second run is a no-op, unsafe lists are reported and untouched', { skip: !ready }, () =>
{
    const dir = workspace();
    try
    {
        const original = read(dir);
        const check = run(dir, '--check', '-q');
        assert.strictEqual(check.code, 1, check.out);
        assert.strictEqual(read(dir), original, '--check changes nothing');

        const first = run(dir);
        assert.strictEqual(first.code, 0, first.out);
        const text = read(dir);
        assert.match(text, /gfx::Tex t\{ \.debugName = "late", \.width = 4 \}/, 'alias across a header');
        assert.match(text, /gfx::Box<int> b = \{ \.value = 7, \.count = 2 \}/, 'template');
        assert.match(text, /\{ \.width = 2, \.height = 1 \}\);/, 'call argument');
        assert.match(text, /\.width = 5,\s+\.rect = \{ \.x = 3, \.y = 1 \},\s+\.height = 2,/, 'nested aggregates, inner and outer');
        assert.match(text, /\.third = gfx::Counter\(\),\s+\.first = gfx::Counter\(\)/, 'side effects stay as written');
        assert.match(first.out, /Designated\.cpp:\d+: refused \(app::Options\): reordering would change the order of initializers with side effects/);
        assert.match(text, /\.first = static_cast<int>\(1\.5\),\s+\/\/ leading comment of second\s+\.second = sizeof\(int\),\s+\.third = 3, \/\/ keep with third/);

        const second = run(dir, '--check', '-q');
        assert.strictEqual(second.code, 0, 'idempotent: ' + second.out);
        assert.strictEqual(read(dir), text);
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('codemod: --struct with --fields applies a new declaration order to that struct only', { skip: !ready }, () =>
{
    const dir = workspace();
    try
    {
        const r = run(dir, '--struct', 'app::Options', '--fields', 'third,second,first', '-q');
        assert.strictEqual(r.code, 0, r.out);
        const text = read(dir);
        assert.match(text, /\.third = 3,\s+\.first = 1,/, 'Plain() follows the new order');
        assert.match(text, /gfx::Tex t\{ \.width = 4, \.debugName = "late" \}/, 'other structs untouched');
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('codemod: without clangd on PATH it fails with exit 2 and says why, instead of exiting 0 having sorted nothing', () =>
{
    const dir = workspace();
    try
    {
        const emptyPath = fs.mkdtempSync(path.join(os.tmpdir(), 'nopath-'));
        const r = spawnSync(process.execPath, [CLI, 'reorder-initializers', '--check', '-q', dir], { encoding: 'utf8', cwd: dir, env: { ...process.env, PATH: emptyPath } });
        fs.rmSync(emptyPath, { recursive: true, force: true });
        assert.strictEqual(r.status, 2, r.stdout + r.stderr);
        assert.match(r.stderr, /needs clangd/);
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('codemod: a file that is not valid UTF-8 is skipped and its bytes stay', { skip: !ready }, () =>
{
    const dir = workspace();
    try
    {
        const file = path.join(dir, 'latin1.cpp');
        const bytes = Buffer.concat([Buffer.from('// caf'), Buffer.from([0xe9]), Buffer.from('\nstruct S { int a; int b; };\nS s = { .b = 1, .a = 2 };\n')]);
        fs.writeFileSync(file, bytes);
        const r = run(dir);
        assert.match(r.out, /latin1\.cpp: skipped, not valid UTF-8/);
        assert.ok(fs.readFileSync(file).equals(bytes), 'the bytes are untouched');
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});

test('codemod: --check does not report success when it had to skip a file, and --fields needs no clangd', () =>
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'skipcheck-'));
    const emptyPath = fs.mkdtempSync(path.join(os.tmpdir(), 'nopath-'));
    try
    {
        fs.writeFileSync(path.join(dir, 'latin1.cpp'), Buffer.concat([Buffer.from('// caf'), Buffer.from([0xe9]), Buffer.from('\nS s = { .b = 1, .a = 2 };\n')]));
        const r = spawnSync(process.execPath, [CLI, 'reorder-initializers', '--struct', 'S', '--fields', 'a,b', '--check', '-q', dir], { encoding: 'utf8', cwd: dir, env: { ...process.env, PATH: emptyPath } });
        assert.strictEqual(r.status, 3, r.stdout + r.stderr);
        assert.match(r.stdout, /skipped, not valid UTF-8/);
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
        fs.rmSync(emptyPath, { recursive: true, force: true });
    }
});
