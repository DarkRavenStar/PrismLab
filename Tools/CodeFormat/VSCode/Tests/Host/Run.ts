// Run.ts - starts the installed VS Code with the extension under development and runs Suite.ts inside it.
// Uses the VS Code that is already installed (no download). Run: npm run test:host
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { spawnSync } from 'child_process';
import { runTests } from '@vscode/test-electron';

/** VSCODE_EXE, else the Code executable next to the `code` launcher found on PATH. */
function findVSCode(): string | undefined
{
    const configured = process.env.VSCODE_EXE ?? '';
    if (configured !== '')
    {
        return fs.existsSync(configured) ? configured : undefined;
    }
    const r = spawnSync(process.platform === 'win32' ? 'where' : 'which', ['code'], { encoding: 'utf8' });
    if (r.status !== 0)
    {
        return undefined;
    }
    const launcher = r.stdout.split(/\r?\n/)[0].trim();
    if (process.platform !== 'win32')
    {
        return launcher;
    }
    const exe = path.resolve(path.dirname(launcher), '..', 'Code.exe'); // <install>/bin/code.cmd -> <install>/Code.exe
    return fs.existsSync(exe) ? exe : undefined;
}

async function main(): Promise<void>
{
    const root = path.resolve(__dirname, '..', '..', '..');
    const vscodeExecutablePath = findVSCode();
    if (vscodeExecutablePath === undefined)
    {
        throw new Error('No installed VS Code found: set VSCODE_EXE to its executable, or put `code` on PATH');
    }
    delete process.env.ELECTRON_RUN_AS_NODE; // set by hosts that are themselves Electron apps; Code must start as an app
    const userData = fs.mkdtempSync(path.join(os.tmpdir(), 'codeformat-cpp-test-'));
    const launchArgs = [path.join(root, 'Tests', 'Fixtures'), '--disable-extensions', '--disable-workspace-trust', '--user-data-dir', userData];
    await runTests({
        vscodeExecutablePath,
        extensionDevelopmentPath: root,
        extensionTestsPath: path.join(__dirname, 'Suite'),
        launchArgs,
    });
}

main().catch((e) =>
{
    console.error(e);
    process.exit(1);
});
