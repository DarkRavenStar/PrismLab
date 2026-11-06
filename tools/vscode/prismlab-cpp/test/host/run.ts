// run.ts - starts the installed VS Code with the extension under development and runs suite.ts inside it.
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

/** The host tests open a visible VS Code window that takes the focus: they run only on request (background-only rule). */
const ALLOW_WINDOW_VARIABLE = 'PRISMLAB_ALLOW_WINDOW';

async function main(): Promise<void>
{
    if (process.env[ALLOW_WINDOW_VARIABLE] !== '1')
    {
        console.log(`SKIPPED: the host tests open a visible VS Code window that takes the focus. Set ${ALLOW_WINDOW_VARIABLE}=1 to run them.`);
        return;
    }
    const root = path.resolve(__dirname, '..', '..', '..');
    const vscodeExecutablePath = findVSCode();
    if (vscodeExecutablePath === undefined)
    {
        throw new Error('No installed VS Code found: set VSCODE_EXE to its executable, or put `code` on PATH');
    }
    delete process.env.ELECTRON_RUN_AS_NODE; // set by hosts that are themselves Electron apps; Code must start as an app
    const userData = fs.mkdtempSync(path.join(os.tmpdir(), 'prismlab-cpp-test-'));
    // SUITE=prismlab: the PrismLab workspace with the clangd extension active (the other C++ extension stays off);
    // default: the fixtures with every other extension off.
    const prismlab = process.env.SUITE === 'prismlab';
    const prismlabRoot = process.env.PRISMLAB_ROOT ?? '';
    if (prismlab && !fs.existsSync(path.join(prismlabRoot, 'docs', 'style')))
    {
        throw new Error('SUITE=prismlab needs PRISMLAB_ROOT set to the prismlab checkout (the folder that holds docs/style)');
    }
    const launchArgs = prismlab
        ? [prismlabRoot, '--disable-extension=ms-vscode.cpptools', '--disable-extension=ms-vscode.cpptools-extension-pack', '--disable-workspace-trust', '--user-data-dir', userData, '--extensions-dir', path.join(os.homedir(), '.vscode', 'extensions')]
        : [path.join(root, 'test', 'fixtures'), '--disable-extensions', '--disable-workspace-trust', '--user-data-dir', userData];
    await runTests({
        vscodeExecutablePath,
        extensionDevelopmentPath: root,
        extensionTestsPath: path.join(__dirname, prismlab ? 'suite_prismlab' : 'suite'),
        launchArgs,
        extensionTestsEnv: { PRISMLAB_ROOT: prismlabRoot },
    });
}

main().catch((e) =>
{
    console.error(e);
    process.exit(1);
});
