import * as assert from 'node:assert';
import { test } from 'node:test';
import { candidateFiles, lineCommentStart, lineLinksInMarkdown, pathsInCppComment } from '../../Source/DocLinks';

test('comment start ignores // inside a string', () =>
{
    assert.strictEqual(lineCommentStart('int a; // x'), 7);
    assert.strictEqual(lineCommentStart('const char* u = "http://a/b.md"; // c'), 33);
    assert.strictEqual(lineCommentStart('int a;'), -1);
});

test('a guide path in a C++ comment is a link, with its exact range', () =>
{
    const line = '    // Guide: docs/Learn/CommandBuffer.md';
    const links = pathsInCppComment(line);
    assert.strictEqual(links.length, 1);
    assert.strictEqual(line.slice(links[0].start, links[0].end), 'docs/Learn/CommandBuffer.md');
    assert.strictEqual(links[0].path, 'docs/Learn/CommandBuffer.md');
    assert.strictEqual(links[0].line, undefined);
});

test('relative ../ paths and #L line fragments', () =>
{
    const line = '//   see ../../engine/core/Buffer.h#L40 and docs/a.md.';
    const links = pathsInCppComment(line);
    assert.deepStrictEqual(links.map((l) => [l.path, l.line]), [['../../engine/core/Buffer.h', 40], ['docs/a.md', undefined]]);
    assert.strictEqual(line.slice(links[0].start, links[0].end), '../../engine/core/Buffer.h#L40');
});

test('not links: code outside comments, URLs, bare words, division', () =>
{
    assert.deepStrictEqual(pathsInCppComment('#include "engine/core/A.h"'), []);
    assert.deepStrictEqual(pathsInCppComment('auto x = a/b.c;'), []);
    assert.deepStrictEqual(pathsInCppComment('// https://github.com/x/y/blob/main/docs/a.md'), []);
    assert.deepStrictEqual(pathsInCppComment('// version 1.5 and a/b'), []);
    assert.deepStrictEqual(pathsInCppComment('// Z:/docs/x.md'), []);
});

test('Markdown links with a line fragment', () =>
{
    const line = 'See [the buffer](../../engine/core/Buffer.h#L40) and [web](https://x.org/a.h#L3).';
    const links = lineLinksInMarkdown(line);
    assert.strictEqual(links.length, 1);
    assert.strictEqual(line.slice(links[0].start, links[0].end), '../../engine/core/Buffer.h#L40');
    assert.strictEqual(links[0].path, '../../engine/core/Buffer.h');
    assert.strictEqual(links[0].line, 40);
    assert.deepStrictEqual(lineLinksInMarkdown('[a](b.md)'), []);
});

test('candidate files: next to the document first, then the workspace root; ../ is resolved', () =>
{
    assert.deepStrictEqual(candidateFiles('/r/engine/core', '/r', 'docs/learn/a.md'), ['/r/engine/core/docs/learn/a.md', '/r/docs/learn/a.md']);
    assert.deepStrictEqual(candidateFiles('/r/docs/learn', '/r', '../../engine/core/B.h'), ['/r/engine/core/B.h'], 'a ./ or ../ path is relative to the document only');
    assert.deepStrictEqual(candidateFiles('Z:\\r\\docs', undefined, './x/y.md'), ['Z:\\r\\docs\\x\\y.md']);
});
