// CLI.ts - command line tools that share the extension's logic.
//
//   node Out/Source/CLI.js reorder-initializers [options] <files or folders...>
//
// Rewrites every designated initializer into declaration order (codemod). The initialized type comes from clangd,
// the field order from clang's JSON AST (or --fields); lists that cannot be resolved are left alone, lists that are
// unsafe to reorder (side effects, positional elements, comments in odd places) are reported and left alone.
//
//   --struct T           only lists of this type (exact or the name without leading namespaces), e.g. gfx::Texture
//   --fields a,b,c       declaration order to use for --struct instead of asking clang (e.g. from metagen output)
//   --compile-commands-dir D   folder with compile_commands.json / compile_flags.txt
//   --check              change nothing, exit 1 when a file would change, 3 when none would but a file was skipped (not UTF-8)
//   --dry-run            like --check but exit 0
//   -q                   print only the summary

import * as fs from 'fs';
import * as path from 'path';
import { pathToFileURL } from 'url';
import { decodeUtf8Exact, reorderText } from './Reorder';
import { FieldService, findTool } from './Resolver';
import { typeBefore } from './InitList';

const EXTENSIONS = new Set(['.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.hh', '.inl']);
const SKIP_DIRS = new Set(['build', 'Build', 'node_modules', '.git', 'thirdparty', 'out', 'Out', 'dist', 'Dist']);

function collect(target: string, into: string[]): void
{
    const stat = fs.statSync(target);
    if (stat.isFile())
    {
        into.push(path.resolve(target));
        return;
    }
    for (const entry of fs.readdirSync(target, { withFileTypes: true }))
    {
        if (entry.isDirectory() && !SKIP_DIRS.has(entry.name) && !entry.name.startsWith('.'))
        {
            collect(path.join(target, entry.name), into);
        }
        else if (entry.isFile() && EXTENSIONS.has(path.extname(entry.name).toLowerCase()))
        {
            into.push(path.join(target, entry.name));
        }
    }
}

function positionAt(text: string, offset: number): { line: number; character: number }
{
    const before = text.slice(0, offset);
    const line = before.split('\n').length - 1;
    return { line, character: offset - (before.lastIndexOf('\n') + 1) };
}

async function reorderInitializers(args: string[]): Promise<number>
{
    let only: string | undefined;
    let fixed: string[] | undefined;
    let compileCommandsDir = '';
    let check = false;
    let dry = false;
    let quiet = false;
    const targets: string[] = [];
    for (let i = 0; i < args.length; i++)
    {
        const a = args[i];
        if (a === '--struct') { only = args[++i]; }
        else if (a === '--fields') { fixed = (args[++i] ?? '').split(',').filter((s) => s !== ''); }
        else if (a === '--compile-commands-dir') { compileCommandsDir = path.resolve(args[++i] ?? ''); }
        else if (a === '--check') { check = true; }
        else if (a === '--dry-run') { dry = true; }
        else if (a === '-q') { quiet = true; }
        else if (a.startsWith('-')) { console.error('unknown option ' + a); return 2; }
        else { targets.push(a); }
    }
    if (targets.length === 0 || (fixed !== undefined && only === undefined))
    {
        console.error('usage: reorder-initializers [--struct T [--fields a,b,c]] [--check|--dry-run] [-q] <files or folders...>');
        return 2;
    }
    // Without clangd and clang no list can be resolved: say so and fail, instead of scanning everything, finding nothing to sort and
    // exiting 0 (a --check in a script would read that as "all sorted"). With --struct and --fields the order is given and a type
    // written out in the source still resolves without them, so that form runs and reports the lists it could not resolve.
    const missing = fixed !== undefined ? [] :
        [findTool('', ['clangd']) === undefined ? 'clangd' : '', findTool('', ['clang++', 'clang']) === undefined ? 'clang' : ''].filter((name) => name !== '');
    if (missing.length > 0)
    {
        console.error(`reorder-initializers needs ${missing.join(' and ')} on PATH to resolve the initialized types; none was changed`);
        return 2;
    }
    const files: string[] = [];
    for (const t of targets)
    {
        collect(t, files);
    }
    const service = new FieldService(() => ({ clangdPath: '', clangPath: '', compileCommandsDir }), () => pathToFileURL(process.cwd()).toString());
    let changedFiles = 0;
    let sortedLists = 0;
    let refusedLists = 0;
    let skippedFiles = 0;
    try
    {
        for (const file of files)
        {
            const original = decodeUtf8Exact(fs.readFileSync(file));
            if (original === undefined)
            {
                skippedFiles++;
                console.log(`${file}: skipped, not valid UTF-8 (writing it back would replace the bytes that are not)`);
                continue;
            }
            if (!original.includes('.'))
            {
                continue;
            }
            const uri = pathToFileURL(file).toString();
            const result = await reorderText(original, async (text, p, open) =>
            {
                const start = positionAt(text, p.tokens[open].start);
                const end = positionAt(text, p.tokens[open].end);
                const typeName = await service.typeOf(file, uri, text, start, end, typeBefore(p, open));
                if (typeName === undefined)
                {
                    return undefined;
                }
                if (fixed !== undefined && only !== undefined)
                {
                    const matches = typeName === only || typeName.endsWith('::' + only);
                    return matches ? { typeName, fields: fixed } : undefined;
                }
                return service.fieldsOf(file, text, typeName);
            }, only);
            for (const r of result.refused)
            {
                refusedLists++;
                console.log(`${file}:${r.line}: refused (${r.type}): ${r.reason}`);
            }
            if (result.text !== original)
            {
                changedFiles++;
                sortedLists += result.sorted;
                if (!quiet)
                {
                    console.log(`${check || dry ? 'would sort' : 'sorted'} ${result.sorted} list(s) in ${file}`);
                }
                if (!check && !dry)
                {
                    fs.writeFileSync(file, result.text, 'utf8');
                }
            }
        }
    }
    finally
    {
        service.dispose();
    }
    console.log(`${files.length} files scanned, ${sortedLists} list(s) in ${changedFiles} file(s) ${check || dry ? 'to sort' : 'sorted'}, ${refusedLists} refused${skippedFiles > 0 ? `, ${skippedFiles} skipped (not UTF-8)` : ''}`);
    if (check && changedFiles > 0)
    {
        return 1;
    }
    return check && skippedFiles > 0 ? 3 : 0; // 3: not every file could be checked
}

async function main(): Promise<number>
{
    const [command, ...rest] = process.argv.slice(2);
    if (command === 'reorder-initializers')
    {
        return reorderInitializers(rest);
    }
    console.error('commands: reorder-initializers');
    return 2;
}

main().then((code) => process.exit(code), (e) =>
{
    console.error(e);
    process.exit(2);
});
