// LayoutTokens.ts - semantic tokens for the layouts of the shared C++ style that a line-based TextMate grammar cannot colour:
//   Name            a call or declaration whose '(' stands alone on the next line: Name is a function;
//   (                in a declaration the parameters below get type and parameter colours, as they would on one line.
//   std::tuple      a template whose '<' stands alone on the next line: tuple is a type.
//   <
// The grammar only sees one line at a time, so it colours Name as a variable and the parameter types as variables; this
// scan looks at the next code line. Pure text in, token list out: no dependency on vscode, so it is unit-testable.

import { scan, Token } from './CppScan';

export type LayoutTokenType = 'function' | 'type' | 'parameter' | 'namespace';

export interface LayoutToken
{
    line: number; // 0-based
    character: number; // 0-based UTF-16 column
    length: number;
    type: LayoutTokenType;
    declaration: boolean;
}

// Words that end a line before a '(' line without being a function name (control statements, operators spelled as words).
const NOT_A_NAME = new Set([
    'if', 'for', 'while', 'switch', 'catch', 'return', 'sizeof', 'alignof', 'decltype', 'noexcept', 'requires', 'co_await',
    'co_yield', 'co_return', 'throw', 'new', 'delete', 'operator', 'and', 'or', 'not', 'static_assert', 'alignas',
]);

// Words that are part of a type or a declaration, never a parameter type to colour as a user type.
const TYPE_KEYWORDS = new Set([
    'const', 'volatile', 'constexpr', 'consteval', 'constinit', 'static', 'inline', 'extern', 'virtual', 'explicit', 'friend',
    'mutable', 'typename', 'template', 'struct', 'class', 'enum', 'union', 'unsigned', 'signed', 'short', 'long', 'int',
    'char', 'char8_t', 'char16_t', 'char32_t', 'wchar_t', 'bool', 'float', 'double', 'void', 'auto', 'register',
    'thread_local', 'noexcept', 'override', 'final',
]);

interface Located extends Token
{
    line: number;
    character: number;
}

function locate(text: string): Located[]
{
    const lineStarts = [0];
    for (let i = 0; i < text.length; i++)
    {
        if (text[i] === '\n')
        {
            lineStarts.push(i + 1);
        }
    }
    let line = 0;
    return scan(text).map((t) =>
    {
        while (line + 1 < lineStarts.length && lineStarts[line + 1] <= t.start)
        {
            line++;
        }
        return { ...t, line, character: t.start - lineStarts[line] };
    });
}

// Code tokens only: comments and preprocessor lines never take part.
function codeTokens(text: string): Located[]
{
    return locate(text).filter((t) => t.kind !== 'comment' && t.kind !== 'directive');
}

// The tokens of each line, keyed by line number.
function byLine(tokens: Located[]): Map<number, Located[]>
{
    const lines = new Map<number, Located[]>();
    for (const t of tokens)
    {
        const row = lines.get(t.line);
        if (row === undefined)
        {
            lines.set(t.line, [t]);
        }
        else
        {
            row.push(t);
        }
    }
    return lines;
}

// A line that holds only the given bracket (the own-line layout).
function isAlone(row: Located[] | undefined, bracket: string): boolean
{
    return row !== undefined && row.length === 1 && row[0].kind === 'punctuation' && row[0].text === bracket;
}

// Is `name` (the last token of its line) declared rather than called? A declaration starts with a type: there is at least one
// word before the name on its statement's line, and nothing that only an expression has (= return . -> ( , ? :).
function isDeclaration(row: Located[], nameIndex: number): boolean
{
    let words = 0;
    for (let k = 0; k < nameIndex; k++)
    {
        const t = row[k];
        if (t.kind === 'identifier')
        {
            if (t.text === 'return' || t.text === 'co_return')
            {
                return false;
            }
            if (!(row[k + 1]?.text === ':' && row[k + 2]?.text === ':'))
            {
                words++; // a qualifier (std:: in std::sort) is part of the name, not a type before it
            }
        }
        else if (t.kind === 'punctuation' && ['=', '.', '(', ',', '?', ';', '{', '}'].includes(t.text))
        {
            return false;
        }
        else if (t.kind === 'punctuation' && t.text === '-' && row[k + 1]?.text === '>')
        {
            return false;
        }
    }
    return words > 0;
}

// The tokens from the line after an own-line '(' up to its matching ')'.
function parameterTokens(tokens: Located[], openIndex: number): Located[]
{
    const out: Located[] = [];
    let depth = 0;
    for (let k = openIndex + 1; k < tokens.length; k++)
    {
        const t = tokens[k];
        if (t.kind === 'punctuation' && (t.text === '(' || t.text === '[' || t.text === '{'))
        {
            depth++;
        }
        else if (t.kind === 'punctuation' && (t.text === ')' || t.text === ']' || t.text === '}'))
        {
            if (depth === 0)
            {
                break;
            }
            depth--;
        }
        out.push(t);
    }
    return out;
}

// One parameter: the words before its name are its type (a word followed by :: is a namespace or class qualifier); the last
// word before '=' (or before the end) is the name. A default value is left to the grammar.
function colourParameter(parameter: Located[], out: LayoutToken[]): void
{
    const equals = parameter.findIndex((t) => t.kind === 'punctuation' && t.text === '=');
    const head = equals < 0 ? parameter : parameter.slice(0, equals);
    const words = head.filter((t) => t.kind === 'identifier');
    if (words.length < 2)
    {
        return; // a lone word is a type with no name (unnamed parameter) or not a parameter at all: leave it
    }
    const name = words[words.length - 1];
    const n = head.indexOf(name);
    if (head[n - 1]?.text === ':' && head[n - 2]?.text === ':')
    {
        return; // the last word is qualified (std::size_t): an unnamed parameter, so no word is a name
    }
    out.push({ line: name.line, character: name.character, length: name.text.length, type: 'parameter', declaration: true });
    for (const w of words.slice(0, -1))
    {
        if (TYPE_KEYWORDS.has(w.text))
        {
            continue;
        }
        const i = head.indexOf(w);
        const qualifier = head[i + 1]?.text === ':' && head[i + 2]?.text === ':';
        out.push({ line: w.line, character: w.character, length: w.text.length, type: qualifier ? 'namespace' : 'type', declaration: false });
    }
}

// Splits the tokens of a parameter list at the commas of its top level (commas inside <>, (), [] and {} stay).
function splitParameters(tokens: Located[]): Located[][]
{
    const parts: Located[][] = [[]];
    let depth = 0;
    for (const t of tokens)
    {
        if (t.kind === 'punctuation' && ['<', '(', '[', '{'].includes(t.text))
        {
            depth++;
        }
        else if (t.kind === 'punctuation' && ['>', ')', ']', '}'].includes(t.text))
        {
            depth = Math.max(0, depth - 1);
        }
        if (depth === 0 && t.kind === 'punctuation' && t.text === ',')
        {
            parts.push([]);
            continue;
        }
        parts[parts.length - 1].push(t);
    }
    return parts.filter((p) => p.length > 0);
}

export function layoutTokens(text: string): LayoutToken[]
{
    const tokens = codeTokens(text);
    const lines = byLine(tokens);
    const order = [...lines.keys()];
    const out: LayoutToken[] = [];
    for (let r = 1; r < order.length; r++)
    {
        const here = lines.get(order[r]);
        const bracket = isAlone(here, '(') ? '(' : isAlone(here, '<') ? '<' : undefined;
        if (bracket === undefined)
        {
            continue;
        }
        const previous = lines.get(order[r - 1]) ?? [];
        const last = previous[previous.length - 1];
        if (last === undefined || last.kind !== 'identifier' || NOT_A_NAME.has(last.text) || TYPE_KEYWORDS.has(last.text))
        {
            continue;
        }
        if (bracket === '<')
        {
            out.push({ line: last.line, character: last.character, length: last.text.length, type: 'type', declaration: false });
            continue;
        }
        const declaration = isDeclaration(previous, previous.length - 1);
        out.push({ line: last.line, character: last.character, length: last.text.length, type: 'function', declaration });
        if (declaration)
        {
            const open = tokens.indexOf(here![0]);
            for (const parameter of splitParameters(parameterTokens(tokens, open)))
            {
                colourParameter(parameter, out);
            }
        }
    }
    return out.sort((a, b) => a.line - b.line || a.character - b.character);
}
