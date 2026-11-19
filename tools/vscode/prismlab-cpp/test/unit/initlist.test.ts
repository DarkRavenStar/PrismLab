// Unit tests for the text-only logic: scanner, list parsing, type guess, sort planning. Run: npm run test:unit
import * as assert from 'assert';
import { test } from 'node:test';
import { enclosingBrace, mayHaveSideEffects, parseText, parseList, planSort, typeBefore, designatedLists } from '../../src/initlist';
import { matchBrackets, scan } from '../../src/cppscan';
import { computeMinimalEdit } from '../../src/format';

const CATEGORY_ORDER = ['first', 'second', 'third'];

function sorted(src: string, order = CATEGORY_ORDER): string
{
    const p = parseText(src);
    const open = src.indexOf('{');
    const idx = p.tokens.findIndex((t) => t.start === open);
    const plan = planSort(p, idx, order);
    if (plan.kind !== 'edit')
    {
        return plan.kind === 'sorted' ? src : 'REFUSED: ' + plan.reason;
    }
    return src.slice(0, plan.edit.start) + plan.edit.newText + src.slice(plan.edit.end);
}

test('scanner skips strings, comments, raw strings and preprocessor lines', () =>
{
    const src = 'int a = {1}; // {\n"{" R"x({ ) )x" /* { */ \'{\'\n#define X {\\\n 1 }\n{';
    const braces = scan(src).filter((t) => t.kind === 'punctuation' && (t.text === '{' || t.text === '}'));
    assert.deepStrictEqual(braces.map((t) => t.text), ['{', '}', '{']);
});

test('bracket matching pairs nested brackets', () =>
{
    const toks = scan('f(a, {1, [2]})');
    const m = matchBrackets(toks);
    assert.strictEqual(toks[m[1]].text, ')');
});

test('enclosingBrace finds the innermost open brace and ignores closed ones', () =>
{
    const src = 'X a = { .p = {1}, . };';
    const p = parseText(src);
    const open = enclosingBrace(p, src.indexOf('. }'));
    assert.strictEqual(p.tokens[open].start, src.indexOf('{'));
    assert.strictEqual(enclosingBrace(p, src.length), -1);
});

test('parseList reads designators, commas and comments', () =>
{
    const src = 'X a = {\n  .first = 1, // one\n  // above\n  .third{ 3 }\n};';
    const p = parseText(src);
    const list = parseList(p, p.tokens.findIndex((t) => t.text === '{'));
    assert.deepStrictEqual(list.elements.map((e) => e.name), ['first', 'third']);
    assert.ok(list.elements[0].trailing >= 0, 'same-line comment is trailing');
    assert.ok(list.elements[1].lead < list.elements[1].first, 'own-line comment leads the next element');
});

test('typeBefore handles declarations, temporaries, namespaces and templates', () =>
{
    const cases: [string, string | undefined][] = [
        ['gfx::Texture a = { .w = 1 };', 'gfx::Texture'],
        ['Texture a{ .w = 1 };', 'Texture'],
        ['auto a = Texture{ .w = 1 };', 'Texture'],
        ['return ns::Box<int>{ .count = 1 };', 'ns::Box<int>'],
        ['const Texture a = { .w = 1 };', 'Texture'],
        ['auto a = { .w = 1 };', undefined],
        ['f(0, { .w = 1 });', undefined],
        ['x[2] = { .w = 1 };', undefined],
    ];
    for (const [src, want] of cases)
    {
        const p = parseText(src);
        const open = p.tokens.findIndex((t) => t.text === '{');
        assert.strictEqual(typeBefore(p, open), want, src);
    }
});

test('sort reorders and keeps comments with their elements', () =>
{
    const src = 'X a = {\n    .third = 3, // t\n    // lead of first\n    .first = 1,\n    .second = 2\n};';
    const out = sorted(src);
    assert.strictEqual(out, 'X a = {\n    // lead of first\n    .first = 1,\n    .second = 2,\n    .third = 3 // t\n};');
});

test('sort keeps a missing final comma missing and a present one present', () =>
{
    assert.strictEqual(sorted('X a = { .second = 2, .first = 1 };'), 'X a = { .first = 1, .second = 2 };');
    assert.strictEqual(sorted('X a = {\n .second = 2,\n .first = 1,\n};'), 'X a = {\n .first = 1,\n .second = 2,\n};');
});

test('sort is a no-op on sorted lists and idempotent', () =>
{
    const src = 'X a = { .first = 1, .third = 3 };';
    assert.strictEqual(sorted(src), src);
    const once = sorted('X a = { .third = 3, .first = 1 };');
    assert.strictEqual(sorted(once), once);
});

test('sort refuses positional, unknown, repeated and side-effect reordering', () =>
{
    assert.match(sorted('X a = { 1, .first = 2 };'), /REFUSED: an element is not a designated/);
    assert.match(sorted('X a = { .bogus = 1, .first = 2 };'), /unknown field/);
    assert.match(sorted('X a = { .first = 1, .first = 2 };'), /twice/);
    assert.match(sorted('X a = { .third = Next(), .first = Next() };'), /side effects/);
    assert.match(sorted('X a = { .second = 1 /*c*/, .first = 2 };'), /comment sits between/);
});

test('sort allows one side effect and pure calls to move', () =>
{
    assert.strictEqual(sorted('X a = { .third = Next(), .first = 1 };'), 'X a = { .first = 1, .third = Next() };');
    assert.strictEqual(sorted('X a = { .second = sizeof(int), .first = static_cast<int>(2.5) };'), 'X a = { .first = static_cast<int>(2.5), .second = sizeof(int) };');
});

test('side-effect detector', () =>
{
    const effect = (value: string) =>
    {
        const p = parseText(`X a = { .first = ${value} };`);
        const open = p.tokens.findIndex((t) => t.text === '{');
        return mayHaveSideEffects(p, parseList(p, open).elements[0]);
    };
    assert.ok(effect('Make()'));
    assert.ok(effect('i++'));
    assert.ok(effect('x = 3'));
    assert.ok(effect('new Foo'));
    assert.ok(!effect('a == b'));
    assert.ok(!effect('a <= b ? 1 : 2'));
    assert.ok(!effect('sizeof(int)'));
    assert.ok(!effect('{ .a = 1, .b = 2 }'));
});

test('designatedLists finds lists nested in values', () =>
{
    const p = parseText('X a = { .first = { .x = 1 }, .second = {1, 2} };');
    assert.strictEqual(designatedLists(p).length, 2);
});

test('computeMinimalEdit', () =>
{
    assert.deepStrictEqual(computeMinimalEdit('abcdef', 'abXdef'), { start: 2, end: 3, newText: 'X' });
    assert.strictEqual(computeMinimalEdit('same', 'same'), undefined);
});
