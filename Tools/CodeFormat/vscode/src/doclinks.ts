// doclinks.ts - finds relative file paths that should be clickable: a path to a guide inside a C++ comment
// (`// Guide: docs/learn/command-buffer.md`) and a Markdown link with a line fragment (`[x](../Engine/A.h#L40)`).
// No vscode dependency, so the unit tests run in plain node.

/** One path found in a line: [start, end) is the text to underline, `line` is the 1-based target line when the path ends in #L<n>. */
export interface PathLink
{
    start: number;
    end: number;
    path: string;
    line: number | undefined;
}

// A path has at least one '/', no spaces, and ends in a file extension; a #L<line> (or #L<line>C<column>) fragment may follow.
const PATH_PATTERN = /(?<![\w./:\-])((?:\.{1,2}\/|[\w-]+\/)(?:[\w.-]+\/)*[\w.-]+\.[A-Za-z][\w]*)(?:#L(\d+))?/g;
// A Markdown inline link target that carries a line fragment: ](target#L40).
const MARKDOWN_LINE_LINK = /\]\(\s*<?([^)\s>#]+\.[A-Za-z]\w*)#L(\d+)(?:C\d+)?>?\s*\)/g;
const URL_SCHEME = /^[A-Za-z][A-Za-z0-9+.-]*:/;

/** Start of the `//` comment on this line, or -1. A `//` inside a string literal or a URL (`http://`) does not count. */
export function lineCommentStart(line: string): number
{
    let inString = false;
    for (let i = 0; i < line.length; i++)
    {
        const c = line[i];
        if (inString)
        {
            if (c === '\\')
            {
                i++;
            }
            else if (c === '"')
            {
                inString = false;
            }
        }
        else if (c === '"')
        {
            inString = true;
        }
        else if (c === '/' && line[i + 1] === '/')
        {
            return i;
        }
    }
    return -1;
}

/** Relative paths inside the `//` comment of a C++ line (empty when the line has no comment). */
export function pathsInCppComment(line: string): PathLink[]
{
    const found: PathLink[] = [];
    const from = lineCommentStart(line);
    if (from < 0)
    {
        return found;
    }
    const comment = line.slice(from);
    for (const m of comment.matchAll(PATH_PATTERN))
    {
        const before = comment.slice(0, m.index);
        const after = comment[m.index + m[0].length];
        if (/[A-Za-z][A-Za-z0-9+.-]*:\/*$/.test(before) || after === '/' || after === ':')
        {
            continue; // part of a URL (https://host/a.md) or of a longer token
        }
        found.push({ start: from + m.index, end: from + m.index + m[0].length, path: m[1], line: m[2] === undefined ? undefined : Number(m[2]) });
    }
    return found;
}

/** Markdown links `](path#L40)` to a file with a line fragment (links without a fragment are the built-in Markdown support's job). */
export function lineLinksInMarkdown(line: string): PathLink[]
{
    const found: PathLink[] = [];
    for (const m of line.matchAll(MARKDOWN_LINE_LINK))
    {
        if (URL_SCHEME.test(m[1]))
        {
            continue; // http:, https:, vscode:, ...
        }
        const start = m.index + m[0].indexOf(m[1]);
        found.push({ start: start, end: start + m[1].length + '#L'.length + m[2].length, path: m[1], line: Number(m[2]) });
    }
    return found;
}

/** Files a relative path may mean, best first: relative to the document's folder, then to the workspace folder (guides are cited from the repository root). */
export function candidateFiles(documentFolder: string, workspaceFolder: string | undefined, relative: string): string[]
{
    const candidates = [joinNormalized(documentFolder, relative)];
    if (workspaceFolder !== undefined && !relative.startsWith('.'))
    {
        candidates.push(joinNormalized(workspaceFolder, relative));
    }
    return candidates;
}

/** `folder/relative` with `.` and `..` segments resolved; the separator of `folder` is kept. */
function joinNormalized(folder: string, relative: string): string
{
    const separator = folder.includes('\\') ? '\\' : '/';
    const parts = folder.split(/[\\/]/);
    for (const part of relative.split('/'))
    {
        if (part === '..')
        {
            if (parts.length > 1)
            {
                parts.pop();
            }
        }
        else if (part !== '.' && part !== '')
        {
            parts.push(part);
        }
    }
    return parts.join(separator);
}
