// exclude.ts - the `Exclude:` key of .codeformat: path segments (below the .codeformat folder) whose files are never
// formatted. Pure functions, no dependency on vscode (unit-tested with node:test). Matches the command line's rule:
// an entry matches as a run of whole path segments anywhere in the path relative to the .codeformat folder.

import * as fs from 'fs';
import * as path from 'path';

/** Path segments of `p`, split on both separators, without empty and `.` segments. */
function segments(p: string): string[]
{
    return p.split(/[\\/]+/).filter((s) => s !== '' && s !== '.');
}

/** The items of `Exclude: [ "A", "B" ]` (or the bracket-less `Exclude: A`) in the text of a .codeformat file; [] when absent. */
export function parseExclude(text: string): string[]
{
    for (const line of text.split(/\r?\n/))
    {
        const m = /^Exclude\s*:(.*)$/.exec(line);
        if (m === null)
        {
            continue;
        }
        const items: string[] = [];
        let value = '';
        let quote = '';
        const flush = (): void =>
        {
            const item = value.trim();
            if (item !== '')
            {
                items.push(item);
            }
            value = '';
        };
        for (const c of m[1])
        {
            if (quote !== '')
            {
                if (c === quote)
                {
                    quote = '';
                }
                else
                {
                    value += c;
                }
            }
            else if (c === '"' || c === "'")
            {
                quote = c;
            }
            else if (c === '#')
            {
                break;
            }
            else if (c === ',')
            {
                flush();
            }
            else if (c !== '[' && c !== ']')
            {
                value += c;
            }
        }
        flush();
        return items;
    }
    return [];
}

/**
 * The folder (absolute path) that makes `file` excluded: the part of the file's path, below `markerDir`, up to and including
 * the last segment of the first matching `Exclude` entry. Undefined when the file is not excluded or lies outside `markerDir`.
 */
export function excludedFolder(markerDir: string, file: string, excludes: readonly string[]): string | undefined
{
    const relative = path.relative(markerDir, file);
    if (relative === '' || relative.startsWith('..') || path.isAbsolute(relative))
    {
        return undefined;
    }
    const parts = segments(relative);
    let best: number | undefined;
    for (const exclude of excludes)
    {
        const wanted = segments(exclude);
        for (let at = 0; wanted.length > 0 && at + wanted.length <= parts.length; at++)
        {
            if (wanted.every((w, i) => parts[at + i] === w))
            {
                best = best === undefined ? at + wanted.length : Math.min(best, at + wanted.length);
                break;
            }
        }
    }
    return best === undefined ? undefined : path.join(markerDir, ...parts.slice(0, best));
}

/** True when `file` is excluded by `excludes` (see excludedFolder). */
export function isExcluded(markerDir: string, file: string, excludes: readonly string[]): boolean
{
    return excludedFolder(markerDir, file, excludes) !== undefined;
}

/**
 * A `.clang-format` (or `_clang-format`) strictly below the excluded folder, at or above the file's folder: the third-party
 * code's own style. Undefined when there is none, in which case an excluded file is left completely untouched.
 */
export function ownClangFormat(excluded: string, file: string): string | undefined
{
    for (let dir = path.dirname(file); dir.length > excluded.length && path.relative(excluded, dir).startsWith('..') === false; dir = path.dirname(dir))
    {
        for (const name of ['.clang-format', '_clang-format'])
        {
            if (fs.existsSync(path.join(dir, name)))
            {
                return path.join(dir, name);
            }
        }
        if (path.dirname(dir) === dir)
        {
            break;
        }
    }
    return undefined;
}

const cache = new Map<string, { mtimeMs: number; excludes: string[] }>();

/** The Exclude list of the .codeformat in `markerDir` (cached until the file changes). */
export function readExclude(markerDir: string, markerFile: string): string[]
{
    const file = path.join(markerDir, markerFile);
    try
    {
        const mtimeMs = fs.statSync(file).mtimeMs;
        const hit = cache.get(file);
        if (hit !== undefined && hit.mtimeMs === mtimeMs)
        {
            return hit.excludes;
        }
        const excludes = parseExclude(fs.readFileSync(file, 'utf8'));
        cache.set(file, { mtimeMs, excludes });
        return excludes;
    }
    catch
    {
        return [];
    }
}
