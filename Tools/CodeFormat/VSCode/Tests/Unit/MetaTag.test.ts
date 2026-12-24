import * as assert from 'node:assert';
import { spawnSync } from 'node:child_process';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { test } from 'node:test';
import { stripTags, structNameForTag, tagContextAt, tagFieldAt } from '../../Source/MetaTag';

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

test('grammar: the text inside //[[meta::...]] gets C++ colouring, other comments stay plain', { skip: vscodeApp === undefined }, () =>
{
    const extension = path.resolve(__dirname, '..', '..', '..');
    const input = '//[[meta::property[.Slider(0.0f, 1.0f), .Name = "x"]]]\n// 1.0f is only a comment here\nfloat m = 1.0f;\n';
    const env = { ...process.env, ELECTRON_RUN_AS_NODE: '1' };
    const r = spawnSync((vscodeApp as { exe: string }).exe, [path.join(extension, 'Tests', 'Grammar', 'Tokenize.js'), (vscodeApp as { app: string }).app, extension], { input, env, encoding: 'utf8' });
    assert.strictEqual(r.status, 0, r.stderr);
    const lines = JSON.parse(r.stdout) as { tokens: { text: string; scopes: string[] }[] }[];
    const scopesOf = (line: number, text: string) => lines[line].tokens.filter((t) => t.text === text).map((t) => t.scopes.join(' '));
    assert.ok(scopesOf(0, 'Slider').some((s) => s.includes('entity.name.function')), 'a call is coloured as a call');
    assert.ok(scopesOf(0, 'Name').some((s) => s.includes('variable')), 'a field name is a variable');
    assert.ok(scopesOf(0, '=').some((s) => s.includes('keyword.operator')), 'operators');
    assert.ok(lines[0].tokens.some((t) => t.scopes.some((s) => s.startsWith('string.quoted'))), 'strings');
    assert.ok(lines[0].tokens.some((t) => t.scopes.some((s) => s.startsWith('constant.numeric'))), 'numbers');
    assert.ok(lines[1].tokens.every((t) => !t.scopes.some((s) => s.startsWith('constant.numeric'))), 'an ordinary comment is not coloured');
    assert.ok(lines[2].tokens.some((t) => t.scopes.some((s) => s.startsWith('constant.numeric'))), 'code after the comment is untouched');
});
