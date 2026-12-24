// The manifest is what VS Code reads before it runs any code: these checks catch a broken package without opening a window.
import * as assert from 'node:assert';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { test } from 'node:test';

const ROOT = path.resolve(__dirname, '..', '..', '..');
const manifest = JSON.parse(fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8'));
const extensionSource = fs.readFileSync(path.join(ROOT, 'Source', 'Extension.ts'), 'utf8');

/** True when the file exists with exactly this spelling: a case-insensitive disk (Windows, macOS) answers yes to any case, a case-sensitive one (Linux) does not. */
function existsExactly(file: string): boolean
{
    for (let current = file; current !== ROOT && current !== path.dirname(current); current = path.dirname(current))
    {
        const parent = path.dirname(current);
        if (!fs.existsSync(parent) || !fs.readdirSync(parent).includes(path.basename(current)))
        {
            return false;
        }
    }
    return true;
}

test('manifest: the entry point is compiled and exports activate and deactivate', () =>
{
    const entry = path.join(ROOT, manifest.main);
    assert.ok(existsExactly(entry), `${manifest.main} exists with exactly this spelling (delete the Out folder and run npm run compile again: an old Out keeps its lower-case names on a case-insensitive disk)`);
    assert.match(fs.readFileSync(entry, 'utf8'), /exports\.activate\s*=/);
    assert.match(fs.readFileSync(entry, 'utf8'), /exports\.deactivate\s*=/);
});

test('manifest: the compiled files named by the scripts exist with exactly that spelling', () =>
{
    for (const [name, script] of Object.entries<string>(manifest.scripts))
    {
        for (const match of script.matchAll(/\bOut\/[A-Za-z0-9_./-]+\.js\b/g))
        {
            if (!match[0].includes('*'))
            {
                assert.ok(existsExactly(path.join(ROOT, match[0])), `script ${name}: ${match[0]}`);
            }
        }
    }
});

test('manifest: every contributed command is registered by the extension', () =>
{
    for (const command of manifest.contributes.commands)
    {
        assert.ok(extensionSource.includes(`registerCommand('${command.command}'`), command.command);
    }
});

test('manifest: grammar files exist and parse; activation covers C, C++ and Markdown', () =>
{
    for (const grammar of manifest.contributes.grammars)
    {
        JSON.parse(fs.readFileSync(path.join(ROOT, grammar.path), 'utf8'));
    }
    for (const language of ['cpp', 'c', 'markdown'])
    {
        assert.ok(manifest.activationEvents.includes(`onLanguage:${language}`), language);
    }
});

test('manifest: dependencies are pinned to exact versions', () =>
{
    for (const [name, version] of Object.entries<string>({ ...manifest.dependencies, ...manifest.devDependencies }))
    {
        assert.match(version, /^\d+\.\d+\.\d+$/, `${name} is "${version}"`);
    }
});
