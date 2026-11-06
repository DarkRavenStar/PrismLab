import * as assert from 'node:assert';
import { spawnSync } from 'node:child_process';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { test } from 'node:test';
import { stripTags, structNameForTag, tagContextAt, tagFieldAt } from '../../src/metatag';

test('tag context: field name being typed, fields already written, values and arguments are not names', () =>
{
    const line = '    //[[meta::property[.EditorOnly = true, .Slider(0.0f, 1.0f), .Se';
    const context = tagContextAt(line, line.length);
    assert.deepStrictEqual(context, { tag: 'property', namespace: 'meta', prefix: 'Se', prefixStart: line.length - 2, used: ['EditorOnly', 'Slider'] });
    const user = '//[[game::replicate[.Mode = 1, .';
    assert.deepStrictEqual(tagContextAt(user, user.length), { tag: 'replicate', namespace: 'game', prefix: '', prefixStart: user.length, used: ['Mode'] }, 'a user kind outside meta::');
    assert.strictEqual(tagContextAt('//[[meta::property[.A = ', 24), undefined, 'after = is a value');
    assert.strictEqual(tagContextAt('//[[meta::property[.Slider(0.0f, ', 33), undefined, 'inside an argument list');
    assert.strictEqual(tagContextAt('    float x = 1;', 10), undefined, 'not a tag line');
    assert.strictEqual(tagContextAt('//[[meta::property[.A = "a, .B"', 31)?.used.length, undefined, 'a comma in a string does not split');
    assert.deepStrictEqual(tagContextAt('//[[meta::system(stage = "Extract", na', 38)?.used, ['stage'], 'parenthesised payload, plain names');
    assert.strictEqual(tagContextAt('//[[meta::property[.', 20)?.prefix, '', 'right after the dot');
});

test('tag field under the cursor, for hover', () =>
{
    const line = '//[[meta::property[.EditorOnly = true, .Slider(0.0f, 1.0f)]]]';
    assert.strictEqual(tagFieldAt(line, line.indexOf('EditorOnly') + 3)?.field, 'EditorOnly');
    assert.strictEqual(tagFieldAt(line, line.indexOf('Slider') + 1)?.field, 'Slider');
    assert.strictEqual(tagFieldAt(line, line.indexOf('true') + 1), undefined, 'a value is not a field');
    assert.strictEqual(tagFieldAt(line, line.indexOf('property') + 1), undefined, 'the tag name is not a field');
});

test('tag word to struct name, and tag removal from hover text', () =>
{
    assert.strictEqual(structNameForTag('property'), 'Property');
    assert.strictEqual(structNameForTag('editor_only'), 'EditorOnly');
    const hover = 'Type: float\n[[meta::property[.EditorOnly = true]]] [[meta::property[.Slider(0.0f, 1.0f, 0.1f)]]] Brightness of the light.\n\npublic: float m_Intensity';
    assert.strictEqual(stripTags(hover), 'Type: float\nBrightness of the light.\n\npublic: float m_Intensity');
    assert.strictEqual(stripTags('[[meta::read]]'), '');
});

// The TextMate injection: needs the installed VS Code (it carries vscode-textmate, vscode-oniguruma and the cpp grammar);
// found through VSCODE_EXE or the `code` launcher on PATH. Skipped without it.
function findVSCodeApp(): { exe: string; app: string } | undefined
{
    let exe = process.env.VSCODE_EXE ?? '';
    if (exe === '')
    {
        const r = spawnSync(process.platform === 'win32' ? 'where' : 'which', ['code'], { encoding: 'utf8' });
        const launcher = r.status === 0 ? r.stdout.split(/\r?\n/)[0].trim() : '';
        exe = launcher === '' ? '' : path.resolve(path.dirname(launcher), '..', process.platform === 'win32' ? 'Code.exe' : 'code');
    }
    if (exe === '' || !fs.existsSync(exe))
    {
        return undefined;
    }
    const root = path.dirname(exe);
    const candidates = [path.join(root, 'resources', 'app'), ...fs.readdirSync(root).map((d) => path.join(root, d, 'resources', 'app'))];
    const app = candidates.find((c) => fs.existsSync(path.join(c, 'node_modules.asar')));
    return app === undefined ? undefined : { exe, app };
}

const vscodeApp = findVSCodeApp();

type Line = { line: string; tokens: { text: string; scopes: string[] }[] };

// Tokenizes `input` with VS Code's cpp grammar plus both injection grammars of this extension.
function tokenize(input: string): Line[]
{
    const extension = path.resolve(__dirname, '..', '..', '..');
    const env = { ...process.env, ELECTRON_RUN_AS_NODE: '1' };
    const r = spawnSync((vscodeApp as { exe: string }).exe, [path.join(extension, 'test', 'grammar', 'tokenize.js'), (vscodeApp as { app: string }).app, extension], { input, env, encoding: 'utf8' });
    assert.strictEqual(r.status, 0, r.stderr);
    return JSON.parse(r.stdout) as Line[];
}

const scopesOf = (line: Line, text: string): string[] => line.tokens.filter((t) => t.text === text).map((t) => t.scopes.join(' '));
const hasScope = (line: Line, text: string, scope: string): boolean => scopesOf(line, text).some((s) => s.split(' ').some((x) => x.startsWith(scope)));

test('grammar: meta tag name, designators and values are coloured, other comments stay plain', { skip: vscodeApp === undefined }, () =>
{
    const lines = tokenize('//[[meta::property[.Serialize = true, .DebugName = "Test", .Min = 0.5f, .Slider(0.0f, 1.0f)]]]\n//[[meta::struct]]\n// 1.0f is only a comment here\nfloat m = 1.0f;\n');
    assert.ok(hasScope(lines[0], 'meta::', 'entity.name.namespace'), 'namespace of the tag');
    assert.ok(hasScope(lines[0], 'property', 'entity.name.type.struct'), 'tag name');
    assert.ok(hasScope(lines[0], 'Serialize', 'variable.other.property.designator'), 'designator');
    assert.ok(hasScope(lines[0], 'DebugName', 'variable.other.property.designator'), 'second designator');
    assert.ok(hasScope(lines[0], 'Slider', 'variable.other.property.designator'), 'designator written as a call');
    assert.ok(hasScope(lines[0], 'true', 'constant.language'), 'bool value');
    assert.ok(hasScope(lines[0], 'Test', 'string.quoted'), 'string value');
    assert.ok(hasScope(lines[0], '5', 'constant.numeric'), 'number value');
    assert.ok(hasScope(lines[0], '=', 'keyword.operator'), 'operators');
    assert.ok(hasScope(lines[0], ']]', 'punctuation.definition.attribute.end'), 'closing brackets');
    assert.ok(hasScope(lines[1], 'struct', 'entity.name.type.struct'), 'a tag without a payload');
    assert.ok(lines[2].tokens.every((t) => !t.scopes.some((s) => s.startsWith('constant.numeric'))), 'an ordinary comment is not coloured');
    assert.ok(lines[3].tokens.some((t) => t.scopes.some((s) => s.startsWith('constant.numeric'))), 'code after the comment is untouched');
});

test('grammar: a call with the open parenthesis on its own line colours the function name', { skip: vscodeApp === undefined }, () =>
{
    const lines = tokenize([
        'Texture shadowMap = createTexture',
        '(',
        '    device,',
        '    { .width = 2 }',
        ');',
        'drawScene',
        '(',
        ');',
        'result.value = renderer.draw',
        '(',
        ');',
        'MY_MACRO',
        'makeIt;',
        'Texture tile = createTexture(device, 1);',
        '',
    ].join('\n'));
    const isCall = (line: Line, text: string) => hasScope(line, text, 'entity.name.function');
    assert.ok(isCall(lines[0], 'createTexture'), 'name after = with ( on the next line');
    assert.ok(isCall(lines[5], 'drawScene'), 'a name alone on its line');
    assert.ok(isCall(lines[8], 'draw'), 'a member call');
    assert.ok(!isCall(lines[0], 'Texture') && !isCall(lines[0], 'shadowMap'), 'the declaration around it is not a call');
    assert.ok(!isCall(lines[11], 'MY_MACRO') && !isCall(lines[12], 'makeIt'), 'an ALL_CAPS name on its own line is a macro, not a call');
    assert.ok(isCall(lines[13], 'createTexture'), 'the one-line layout keeps the cpp grammar colouring');
});
