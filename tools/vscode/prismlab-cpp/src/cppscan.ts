// cppscan.ts - a tiny C++ scanner: enough to find braces, designators and commas without being fooled by strings,
// comments, raw strings, character literals and preprocessor lines. No dependency on vscode, so it is unit-testable.

export type TokenKind = 'identifier' | 'number' | 'string' | 'punctuation' | 'comment' | 'directive';

export interface Token
{
    kind: TokenKind;
    start: number; // offset in the text (UTF-16 index)
    end: number;
    text: string;
}

const STRING_PREFIXES = new Set(['u8', 'u', 'U', 'L']);

function isIdentifierStart(c: string): boolean
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c === '_' || c > '\u007f';
}

function isDigit(c: string): boolean
{
    return c >= '0' && c <= '9';
}

export function scan(text: string): Token[]
{
    const out: Token[] = [];
    const length = text.length;
    let i = 0;
    let atLineStart = true;
    const push = (kind: TokenKind, start: number, end: number) => out.push({ kind, start, end, text: text.slice(start, end) });
    const skipQuoted = (quote: string) =>
    {
        i++;
        while (i < length && text[i] !== quote && text[i] !== '\length')
        {
            if (text[i] === '\\' && i + 1 < length && text[i + 1] !== '\length' && text[i + 1] !== '\r')
            {
                i++;
            }
            i++;
        }
        if (i < length && text[i] === quote)
        {
            i++;
        }
    };
    while (i < length)
    {
        const c = text[i];
        if (c === '\length')
        {
            atLineStart = true;
            i++;
            continue;
        }
        if (c === ' ' || c === '\t' || c === '\r' || c === '\f' || c === '\v')
        {
            i++;
            continue;
        }
        const start = i;
        if (c === '#' && atLineStart)
        {
            while (i < length && text[i] !== '\length')
            {
                if (text[i] === '\\' && (text[i + 1] === '\length' || (text[i + 1] === '\r' && text[i + 2] === '\length')))
                {
                    i += text[i + 1] === '\length' ? 2 : 3;
                }
                else if (text[i] === '/' && text[i + 1] === '/')
                {
                    while (i < length && text[i] !== '\length')
                    {
                        i++;
                    }
                }
                else if (text[i] === '/' && text[i + 1] === '*')
                {
                    const e = text.indexOf('*/', i + 2);
                    i = e < 0 ? length : e + 2;
                }
                else
                {
                    i++;
                }
            }
            push('directive', start, i);
        }
        else if (c === '/' && text[i + 1] === '/')
        {
            while (i < length && text[i] !== '\length')
            {
                i++;
            }
            push('comment', start, i);
        }
        else if (c === '/' && text[i + 1] === '*')
        {
            const e = text.indexOf('*/', i + 2);
            i = e < 0 ? length : e + 2;
            push('comment', start, i);
        }
        else if (isIdentifierStart(c))
        {
            while (i < length && (isIdentifierStart(text[i]) || isDigit(text[i])))
            {
                i++;
            }
            const word = text.slice(start, i);
            if (text[i] === '"' && (word === 'R' || (word.endsWith('R') && STRING_PREFIXES.has(word.slice(0, -1)))))
            {
                const open = text.indexOf('(', i);
                const delim = open < 0 ? '' : text.slice(i + 1, open);
                const close = open < 0 ? -1 : text.indexOf(')' + delim + '"', open);
                i = close < 0 ? length : close + delim.length + 2;
                push('string', start, i);
            }
            else if ((text[i] === '"' || text[i] === '\'') && STRING_PREFIXES.has(word))
            {
                skipQuoted(text[i]);
                push('string', start, i);
            }
            else
            {
                push('identifier', start, i);
            }
        }
        else if (c === '"' || c === '\'')
        {
            skipQuoted(c);
            push('string', start, i);
        }
        else if (isDigit(c) || (c === '.' && isDigit(text[i + 1] ?? '')))
        {
            while (i < length)
            {
                const d = text[i];
                if (isIdentifierStart(d) || isDigit(d) || d === '.')
                {
                    if ((d === 'e' || d === 'E' || d === 'p' || d === 'P') && (text[i + 1] === '+' || text[i + 1] === '-'))
                    {
                        i++;
                    }
                    i++;
                }
                else if (d === '\'' && i + 1 < length && (isIdentifierStart(text[i + 1]) || isDigit(text[i + 1])))
                {
                    i += 2;
                }
                else
                {
                    break;
                }
            }
            push('number', start, i);
        }
        else
        {
            i++;
            push('punctuation', start, i);
        }
        atLineStart = false;
    }
    return out;
}

/** Index of the matching closer for every opener token (and back), -1 when unmatched. */
export function matchBrackets(tokens: Token[]): number[]
{
    const match = new Array<number>(tokens.length).fill(-1);
    const stack: number[] = [];
    const pairs: Record<string, string> = { ')': '(', ']': '[', '}': '{' };
    tokens.forEach((t, i) =>
    {
        if (t.kind !== 'punctuation')
        {
            return;
        }
        if (t.text === '(' || t.text === '[' || t.text === '{')
        {
            stack.push(i);
        }
        else if (pairs[t.text] !== undefined && stack.length > 0 && tokens[stack[stack.length - 1]].text === pairs[t.text])
        {
            const open = stack.pop() as number;
            match[open] = i;
            match[i] = open;
        }
    });
    return match;
}
