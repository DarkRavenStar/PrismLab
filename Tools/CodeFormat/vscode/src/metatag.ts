// metatag.ts - reading `//[[meta::tag[.Field = value, .Other(1, 2)]]]` comment lines (no vscode dependency).
// Shapes seen in the design: payload in [] or (), elements `.Name = value`, `.Name(args)`, `name = value`.

export interface TagContext
{
    tag: string; // the last word of the kind, e.g. "property" for meta::property
    namespace: string; // the kind's namespace without the trailing ::, e.g. "meta" or "game"; empty when the kind has none
    prefix: string; // the field name typed so far (without the dot)
    prefixStart: number; // column where the prefix starts
    used: string[]; // fields already written in this tag
}

const TAG_START = /^\s*\/\/\s*\[\[\s*((?:\w+::)*)(\w+)\s*([[(])/;
const TAG_WORD = /^\s*\/\/\s*\[\[\s*((?:\w+::)*)(\w+)/;

/** Splits `text` at depth-0 commas, ignoring strings and nested brackets. */
function splitElements(text: string): string[]
{
    const elements: string[] = [];
    let depth = 0;
    let quote = '';
    let current = '';
    for (let i = 0; i < text.length; i++)
    {
        const c = text[i];
        if (quote !== '')
        {
            current += c;
            if (c === '\\')
            {
                current += text[++i] ?? '';
            }
            else if (c === quote)
            {
                quote = '';
            }
            continue;
        }
        if (c === '"' || c === '\'')
        {
            quote = c;
        }
        else if (c === '(' || c === '[' || c === '{')
        {
            depth++;
        }
        else if (c === ')' || c === ']' || c === '}')
        {
            depth--;
        }
        if (c === ',' && depth === 0)
        {
            elements.push(current);
            current = '';
        }
        else
        {
            current += c;
        }
    }
    elements.push(current);
    return elements;
}

/** The tag a field-name completion at `character` of `line` belongs to; undefined outside a tag payload or inside a value. */
export function tagContextAt(line: string, character: number): TagContext | undefined
{
    const m = TAG_START.exec(line);
    if (m === null)
    {
        return undefined;
    }
    const payloadStart = m[0].length;
    if (character < payloadStart)
    {
        return undefined;
    }
    const elements = splitElements(line.slice(payloadStart, character));
    const last = elements[elements.length - 1];
    const typed = /^(\s*)\.?(\w*)$/.exec(last);
    if (typed === null)
    {
        return undefined; // after the name: a value or an argument list
    }
    const used = elements.slice(0, -1).map((e) => /^\s*\.?(\w+)/.exec(e)?.[1]).filter((n): n is string => n !== undefined);
    return { tag: m[2], namespace: m[1].replace(/::$/, ''), prefix: typed[2], prefixStart: character - typed[2].length, used };
}

/** The tag and the field name under `character`, for hover; undefined when the word is not a field of a tag. */
export function tagFieldAt(line: string, character: number): { tag: string; namespace: string; field: string; start: number; end: number } | undefined
{
    const m = TAG_WORD.exec(line);
    if (m === null)
    {
        return undefined;
    }
    const word = /\w+/g;
    for (let w = word.exec(line); w !== null; w = word.exec(line))
    {
        const start = w.index;
        const end = start + w[0].length;
        if (character < start || character > end || start < m[0].length)
        {
            continue;
        }
        const before = line.slice(0, start).trimEnd();
        const after = line.slice(end).trimStart();
        if (before.endsWith('.') || /^[=(]/.test(after))
        {
            return { tag: m[2], namespace: m[1].replace(/::$/, ''), field: w[0], start, end };
        }
    }
    return undefined;
}

/** PascalCase of a tag word: property -> Property, editor_only -> EditorOnly. */
export function structNameForTag(tag: string): string
{
    return tag.split('_').map((p) => p.charAt(0).toUpperCase() + p.slice(1)).join('');
}

/** Removes `[[meta::...]]` tags from hover text (clangd joins the comment lines above a declaration into the doc text). */
export function stripTags(text: string): string
{
    return text.replace(/\[\[(?:\w+::)+\w+.*?\]\]\]?(?:[ \t]+|$|(?=\n))/g, '').replace(/[ \t]+\n/g, '\n').replace(/\n{3,}/g, '\n\n');
}
