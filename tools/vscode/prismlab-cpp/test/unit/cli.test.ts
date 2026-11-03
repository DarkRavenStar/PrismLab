// Golden tests for the reorder-initializers codemod, run as a real process on a copy of the fixtures.
import * as assert from 'assert';
import { spawnSync } from 'child_process';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { findTool } from '../../src/resolver';

const FIXTURES = path.resolve(__dirname, '..', '..', '..', 'test', 'fixtures');
const CLI = path.resolve(__dirname, '..', '..', 'src', 'cli.js');
const ready = findTool('', ['clang++', 'clang']) !== undefined && findTool('', ['clangd']) !== undefined;

function workspace(): string
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'reorder-'));
    for (const f of ['designated.cpp', 'shapes.h', 'compile_flags.txt'])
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

const read = (dir: string) => fs.readFileSync(path.join(dir, 'designated.cpp'), 'utf8');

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
        assert.match(first.out, /designated\.cpp:\d+: refused \(app::FormatOptions\): reordering would change the order of initializers with side effects/);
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
        const r = run(dir, '--struct', 'app::FormatOptions', '--fields', 'third,second,first', '-q');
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
