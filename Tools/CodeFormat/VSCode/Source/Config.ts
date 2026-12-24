// Config.ts - neutral settings and the opt-in marker. No dependency on vscode except for reading settings.
//
// Opt-in: a source file is handled only when a `.codeformat` file exists in its folder or a parent folder (the same file the
// codeformat executable reads, so one file both switches the project on and holds the pass list). Without it the
// extension adds nothing and formatting falls back to plain clang-format.

import * as fs from 'fs';
import * as path from 'path';
import * as vscode from 'vscode';
import { excludedFolder, readExclude } from './Exclude';

/** Marker (and codeformat configuration) file name. */
export const MARKER_FILE = '.codeformat';
/** Settings section. */
export const SECTION = 'codeformat';

/** Setting `codeformat.<name>` when explicitly set in any scope, else `fallback`. */
export function setting<T>(name: string, fallback: T, resource?: vscode.Uri): T
{
    const i = vscode.workspace.getConfiguration(SECTION, resource).inspect<T>(name);
    return i?.workspaceFolderLanguageValue ?? i?.workspaceFolderValue ?? i?.workspaceLanguageValue ?? i?.workspaceValue
        ?? i?.globalLanguageValue ?? i?.globalValue ?? fallback;
}

/** Folder holding the nearest marker at or above `file`; undefined when the file's project did not opt in. */
export function markerDir(file: string): string | undefined
{
    for (let dir = path.dirname(file); ; dir = path.dirname(path.resolve(dir)))
    {
        if (fs.existsSync(path.join(dir, MARKER_FILE)))
        {
            return dir;
        }
        if (path.dirname(dir) === dir)
        {
            return undefined;
        }
    }
}

/** `Exclude:` of the nearest .codeformat: path segments whose files are never formatted by codeformat. */
export function excludeList(markerFolder: string): string[]
{
    return readExclude(markerFolder, MARKER_FILE);
}

/** The folder that excludes `file` (an `Exclude` segment below the nearest .codeformat), else undefined. */
export function excludedFolderOf(file: string): { marker: string; folder: string } | undefined
{
    const marker = markerDir(file);
    const folder = marker === undefined ? undefined : excludedFolder(marker, file, excludeList(marker));
    return marker === undefined || folder === undefined ? undefined : { marker, folder };
}
