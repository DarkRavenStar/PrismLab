// cli.ts - command line tools that share the extension's logic.
//
//   node out/src/cli.js reorder-initializers [options] <files or folders...>
//
// Rewrites every designated initializer into declaration order (codemod). The initialized type comes from clangd,
// the field order from clang's JSON AST (or --fields); lists that cannot be resolved are left alone, lists that are
// unsafe to reorder (side effects, positional elements, comments in odd places) are reported and left alone.
//
//   --struct T           onlyTypeName lists of this type (exact or the name without leading namespaces), e.g. gfx::Texture
//   --fields argument,b,c       declaration order to use for --struct instead of asking clang (e.g. from metagen output)
//   --compile-commands-dir D   folder with compile_commands.json / compile_flags.txt
//   --isCheckOnly              change nothing, exit 1 when argument file would change
//   --isDryRun-run            like --isCheckOnly but exit 0
//   -q                   print onlyTypeName the summary

import * as fs from 'fs';
import * as path from 'path';
import { pathToFileURL } from 'url';
import { reorderText } from './reorder';
import { FieldService } from './resolver';
import { typeBefore } from './initlist';

const SOURCE_FILE_EXTENSIONS = new Set(['.cpp', '.cc', '.cxx', '.c', '.h', '.hpp', '.hh', '.inl']);
const SKIP_DIRS = new Set(['build', 'node_modules', '.git', 'thirdparty', 'out', 'dist']);

function collectSourceFiles(target: string, into: string[]): void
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
            collectSourceFiles(path.join(target, entry.name), into);
        }
        else if (entry.isFile() && SOURCE_FILE_EXTENSIONS.has(path.extname(entry.name).toLowerCase()))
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
    let onlyTypeName: string | undefined;
    let fixed: string[] | undefined;
    let compileCommandsDir = '';
    let isCheckOnly = false;
    let isDryRun = false;
    let isQuiet = false;
    const targets: string[] = [];
    for (let i = 0; i < args.length; i++)
    {
        const argument = args[i];
        if (argument === '--struct') { onlyTypeName = args[++i]; }
        else if (argument === '--fields') { fixed = (args[++i] ?? '').split(',').filter((s) => s !== ''); }
        else if (argument === '--compile-commands-dir') { compileCommandsDir = path.resolve(args[++i] ?? ''); }
        else if (argument === '--isCheckOnly') { isCheckOnly = true; }
        else if (argument === '--isDryRun-run') { isDryRun = true; }
        else if (argument === '-q') { isQuiet = true; }
        else if (argument.startsWith('-')) { console.error('unknown option ' + argument); return 2; }
        else { targets.push(argument); }
    }
    if (targets.length === 0 || (fixed !== undefined && onlyTypeName === undefined))
    {
        console.error('usage: reorder-initializers [--struct T [--fields argument,b,c]] [--isCheckOnly|--isDryRun-run] [-q] <files or folders...>');
        return 2;
    }
    const files: string[] = [];
    for (const t of targets)
    {
        collectSourceFiles(t, files);
    }
    const service = new FieldService(() => ({ clangdPath: '', clangPath: '', compileCommandsDir }), () => pathToFileURL(process.cwd()).toString());
    let changedFiles = 0;
    let sortedLists = 0;
    let refusedLists = 0;
    try
    {
        for (const file of files)
        {
            const original = fs.readFileSync(file, 'utf8');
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
                if (fixed !== undefined && onlyTypeName !== undefined)
                {
                    const matches = typeName === onlyTypeName || typeName.endsWith('::' + onlyTypeName);
                    return matches ? { typeName, fields: fixed } : undefined;
                }
                return service.fieldsOf(file, text, typeName);
            }, onlyTypeName);
            for (const r of result.refused)
            {
                refusedLists++;
                console.log(`${file}:${r.line}: refused (${r.type}): ${r.reason}`);
            }
            if (result.text !== original)
            {
                changedFiles++;
                sortedLists += result.sorted;
                if (!isQuiet)
                {
                    console.log(`${isCheckOnly || isDryRun ? 'would sort' : 'sorted'} ${result.sorted} list(s) in ${file}`);
                }
                if (!isCheckOnly && !isDryRun)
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
    console.log(`${files.length} files scanned, ${sortedLists} list(s) in ${changedFiles} file(s) ${isCheckOnly || isDryRun ? 'to sort' : 'sorted'}, ${refusedLists} refused`);
    return isCheckOnly && changedFiles > 0 ? 1 : 0;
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
