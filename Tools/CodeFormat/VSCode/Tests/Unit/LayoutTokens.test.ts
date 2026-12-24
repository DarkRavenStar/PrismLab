import * as assert from 'node:assert';
import { test } from 'node:test';
import { layoutTokens } from '../../Source/LayoutTokens';

// "line:text:type[+declaration]" for each token, so a failure shows what was coloured.
function show(source: string): string[]
{
    const lines = source.split('\n');
    return layoutTokens(source).map((t) => `${t.line}:${lines[t.line].slice(t.character, t.character + t.length)}:${t.type}${t.declaration ? '+declaration' : ''}`);
}

test('declaration with ( on its own line: name, parameter types and names', () =>
{
    const source = [
        'int CallDefaultLambda',
        '(',
        '\tint value,',
        '\tconst std::function<int(int)>& callback =',
        '\t[](int input)',
        '\t{',
        '\t\treturn input + 1;',
        '\t}',
        ')',
        '{',
        '\treturn callback(value);',
        '}',
    ].join('\n');
    assert.deepStrictEqual(show(source), [
        '0:CallDefaultLambda:function+declaration',
        '2:value:parameter+declaration',
        '3:std:namespace',
        '3:function:type',
        '3:callback:parameter+declaration',
    ]);
});

test('call with ( on its own line: only the name, as a function', () =>
{
    const source = ['\tconst std::string report = FormatReport', '\t(', '\t\t"title",', '\t\t1', '\t);', '\tstd::sort', '\t(', '\t\ta,', '\t\tb', '\t);'].join('\n');
    assert.deepStrictEqual(show(source), ['0:FormatReport:function', '5:sort:function']);
});

test('template with < on its own line: the template name is a type', () =>
{
    const source = ['using LongTuple =', '\tstd::tuple', '\t<', '\t\tstd::array<int, 4>,', '\t\tstd::vector<int>', '\t>;'].join('\n');
    assert.deepStrictEqual(show(source), ['1:tuple:type']);
});

test('nothing for keywords, one-line layouts, comments, and a ( line after a keyword', () =>
{
    const source = [
        'void F(int a);',
        'if (a)',
        '{',
        '}',
        'return',
        '(',
        '\t1',
        ');',
        '// Name',
        '(',
        'int',
        '(',
    ].join('\n');
    assert.deepStrictEqual(show(source), []);
});

test('an unnamed parameter and a parameter with a default are coloured without guessing', () =>
{
    const source = ['void Set', '(', '\tstd::size_t,', '\tint count = 3', ');'].join('\n');
    assert.deepStrictEqual(show(source), ['0:Set:function+declaration', '3:count:parameter+declaration']);
});
