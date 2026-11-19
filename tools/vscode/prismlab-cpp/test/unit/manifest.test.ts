// The manifest is what VS Code reads before it runs any code: these checks catch a broken package without opening a window.
import * as assert from 'node:assert';
import * as fs from 'node:fs';
import * as path from 'node:path';
import { test } from 'node:test';

const ROOT = path.resolve(__dirname, '..', '..', '..');
const manifest = JSON.parse(fs.readFileSync(path.join(ROOT, 'package.json'), 'utf8'));
const extensionSource = fs.readFileSync(path.join(ROOT, 'src', 'extension.ts'), 'utf8');

test('manifest: the entry point is compiled and exports activate and deactivate', () =>
{
    const entry = path.join(ROOT, manifest.main);
    assert.ok(fs.existsSync(entry), `${manifest.main} exists (run npm run compile)`);
    assert.match(fs.readFileSync(entry, 'utf8'), /exports\.activate\s*=/);
    assert.match(fs.readFileSync(entry, 'utf8'), /exports\.deactivate\s*=/);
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
