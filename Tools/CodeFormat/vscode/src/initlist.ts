// initlist.ts - everything about braced initializer lists that needs only text: parsing the elements, finding the list
// around a cursor, guessing the written type, and planning a safe sort. No dependency on vscode.

import { Token, matchBrackets, scan } from './cppscan';

export interface Element
{
    first: number; // first / last token index of the element proper (comments in between are inside)
    last: number;
    comma: number; // token index of the following ',' or -1
    lead: number; // token index where the element starts including own-line comments above it
    trailing: number; // same-line comment after the element (and its comma) or -1
    name: string | undefined; // designator name for `.name = v` / `.name{v}`
    innerComment: boolean; // a comment sits between the value and its comma: sorting refuses
}

export interface ListInfo
{
    open: number;
    close: number; // token index of '}' or tokens.length when the brace is not closed yet
    elements: Element[];
}

export interface Parsed
{
    text: string;
    tokens: Token[];
    match: number[];
}

export function parse(text: string): Parsed
{
    const tokens = scan(text);
    return { text, tokens, match: matchBrackets(tokens) };
}

const isPunct = (t: Token | undefined, s: string) => t !== undefined && t.kind === 'punctuation' && t.text === s;

export function parseList(p: Parsed, open: number): ListInfo
{
    const { tokens } = p;
    const close = p.match[open] >= 0 ? p.match[open] : tokens.length;
    const elements: Element[] = [];
    let depth = 0;
    let cur: { first: number; last: number } | undefined;
    const finish = (comma: number) =>
    {
        if (cur !== undefined)
        {
            elements.push({ first: cur.first, last: cur.last, comma, lead: cur.first, trailing: -1, name: undefined, innerComment: false });
            cur = undefined;
        }
    };
    for (let i = open + 1; i < close; i++)
    {
        const t = tokens[i];
        if (t.kind === 'comment')
        {
            continue;
        }
        if (t.kind === 'punctuation' && (t.text === '(' || t.text === '[' || t.text === '{'))
        {
            depth++;
        }
        else if (t.kind === 'punctuation' && (t.text === ')' || t.text === ']' || t.text === '}'))
        {
            depth--;
        }
        else if (depth === 0 && isPunct(t, ','))
        {
            finish(i);
            continue;
        }
        if (cur === undefined)
        {
            cur = { first: i, last: i };
        }
        cur.last = i;
    }
    finish(-1);
    attachComments(p, open, close, elements);
    for (const e of elements)
    {
        const a = tokens[e.first];
        const b = tokens[e.first + 1];
        const c = tokens[e.first + 2];
        // Skip comments between the designator tokens: `. name =` written with comments is not supported (not designated).
        if (isPunct(a, '.') && b !== undefined && b.kind === 'identifier' && (isPunct(c, '=') || isPunct(c, '{')))
        {
            e.name = b.text;
        }
    }
    return { open, close, elements };
}

function attachComments(p: Parsed, open: number, close: number, elements: Element[]): void
{
    const { tokens, text } = p;
    for (let k = 0; k < elements.length; k++)
    {
        const e = elements[k];
        const after = e.comma >= 0 ? e.comma : e.last;
        // comments between the value and its comma
        if (e.comma >= 0 && e.comma > e.last + 1)
        {
            e.innerComment = true;
        }
        const nextFirst = k + 1 < elements.length ? elements[k + 1].first : close;
        let first = true;
        for (let i = after + 1; i < nextFirst; i++)
        {
            const t = tokens[i];
            if (t.kind !== 'comment')
            {
                continue;
            }
            const sameLine = !text.slice(tokens[after].end, t.start).includes('\n');
            if (first && sameLine)
            {
                e.trailing = i;
            }
            else if (k + 1 < elements.length)
            {
                const nx = elements[k + 1];
                nx.lead = Math.min(nx.lead, i);
            }
            first = false;
        }
    }
}

/** Index of the innermost open brace that encloses `offset` (a '{' before it that is not closed before it), or -1. */
export function enclosingBrace(p: Parsed, offset: number): number
{
    const stack: number[] = [];
    for (let i = 0; i < p.tokens.length && p.tokens[i].start < offset; i++)
    {
        const t = p.tokens[i];
        if (t.kind !== 'punctuation')
        {
            continue;
        }
        if (t.text === '(' || t.text === '[' || t.text === '{')
        {
            stack.push(i);
        }
        else if ((t.text === ')' || t.text === ']' || t.text === '}') && stack.length > 0)
        {
            stack.pop();
        }
    }
    const top = stack.length > 0 ? stack[stack.length - 1] : -1;
    return top >= 0 && p.tokens[top].text === '{' ? top : -1;
}

const NOT_TYPE_WORDS = new Set(['return', 'new', 'else', 'do', 'case', 'throw', 'co_return', 'co_yield', 'if', 'while', 'for', 'switch', 'sizeof']);
const TYPE_PREFIX_WORDS = new Set(['const', 'volatile', 'struct', 'class', 'union', 'enum', 'typename', 'constexpr', 'static', 'inline', 'extern']);

function prevSignificant(tokens: Token[], i: number): number
{
    let j = i - 1;
    while (j >= 0 && tokens[j].kind === 'comment')
    {
        j--;
    }
    return j;
}

/** Walks back over `ns::Name<args>::Inner` ending at token q and returns [startIndex] or -1. */
function chainStart(tokens: Token[], q: number): number
{
    let j = q;
    for (;;)
    {
        if (isPunct(tokens[j], '>'))
        {
            let depth = 0;
            while (j >= 0)
            {
                if (isPunct(tokens[j], '>'))
                {
                    depth++;
                }
                else if (isPunct(tokens[j], '<'))
                {
                    depth--;
                    if (depth === 0)
                    {
                        break;
                    }
                }
                j--;
            }
            j--;
            if (j < 0)
            {
                return -1;
            }
        }
        if (tokens[j]?.kind !== 'identifier')
        {
            return -1;
        }
        const colon = j >= 2 && isPunct(tokens[j - 1], ':') && isPunct(tokens[j - 2], ':');
        if (colon)
        {
            j -= 3;
            if (j >= 0 && (tokens[j].kind === 'identifier' || isPunct(tokens[j], '>')))
            {
                continue;
            }
            return j + 3; // leading `::Name`
        }
        return j;
    }
}

/** The type written before the '{' of an initializer (`T x = {`, `T x{`, `T{`, `ns::T<A>{`), or undefined. */
export function typeBefore(p: Parsed, open: number): string | undefined
{
    const { tokens, text } = p;
    let q = prevSignificant(tokens, open);
    if (q < 0)
    {
        return undefined;
    }
    if (isPunct(tokens[q], '='))
    {
        q = prevSignificant(tokens, q);
        if (tokens[q]?.kind !== 'identifier')
        {
            return undefined; // `x[2] = {`, `a.b = {`: not a declaration we understand
        }
        q = prevSignificant(tokens, q);
    }
    else if (tokens[q]?.kind === 'identifier' && !NOT_TYPE_WORDS.has(tokens[q].text))
    {
        const before = prevSignificant(tokens, q);
        const declaration = before >= 0 && !(isPunct(tokens[before], ':') && isPunct(tokens[before - 1], ':')) &&
            ((tokens[before].kind === 'identifier' && !NOT_TYPE_WORDS.has(tokens[before].text) && !TYPE_PREFIX_WORDS.has(tokens[before].text)) ||
                isPunct(tokens[before], '>'));
        if (declaration)
        {
            q = before; // `Type name{`
        }
    }
    else if (!isPunct(tokens[q], '>'))
    {
        return undefined;
    }
    if (q < 0)
    {
        return undefined;
    }
    const start = chainStart(tokens, q);
    if (start < 0)
    {
        return undefined;
    }
    let s = tokens[start].start;
    let words = text.slice(s, tokens[q].end).replace(/\s+/g, ' ');
    words = words.replace(/^(?:(?:const|volatile|struct|class|union|typename)\s+)+/, '');
    if (words === 'auto' || words === 'decltype' || words.length === 0 || NOT_TYPE_WORDS.has(words))
    {
        return undefined;
    }
    return words;
}

// -- sort ---------------------------------------------------------------------------------------------------------------

export interface SortEdit
{
    start: number;
    end: number;
    newText: string;
}

export type SortPlan = { kind: 'sorted' } | { kind: 'edit'; edit: SortEdit } | { kind: 'refused'; reason: string };

const PURE_CALLS = new Set(['sizeof', 'alignof', 'decltype', 'noexcept', 'static_cast', 'const_cast', 'reinterpret_cast', 'dynamic_cast',
    'bit_cast', 'int', 'unsigned', 'float', 'double', 'char', 'short', 'long', 'bool', 'u8', 'u16', 'u32', 'u64', 'i8', 'i16', 'i32', 'i64', 'f32', 'f64']);
const EFFECT_WORDS = new Set(['new', 'delete', 'throw', 'co_await', 'co_yield']);

/** True when evaluating the element may have a side effect or depend on one (calls, assignment, ++/--). */
export function mayHaveSideEffects(p: Parsed, e: Element): boolean
{
    const { tokens } = p;
    let i = e.first + 3; // after `.name =` or `.name {`
    if (isPunct(tokens[e.first + 2], '{'))
    {
        i = e.first + 2;
    }
    for (; i <= e.last; i++)
    {
        const t = tokens[i];
        const next = tokens[i + 1];
        const prev = tokens[i - 1];
        if (t.kind === 'identifier' && EFFECT_WORDS.has(t.text))
        {
            return true;
        }
        if (t.kind === 'identifier' && isPunct(next, '(') && !PURE_CALLS.has(t.text))
        {
            return true;
        }
        if (isPunct(t, '+') && isPunct(next, '+') && next.start === t.end)
        {
            return true;
        }
        if (isPunct(t, '-') && isPunct(next, '-') && next.start === t.end)
        {
            return true;
        }
        const nestedDesignator = isPunct(tokens[i - 2], '.') && prev !== undefined && prev.kind === 'identifier';
        if (isPunct(t, '=') && !nestedDesignator && !isPunct(next, '=') && !(prev !== undefined && prev.kind === 'punctuation' && '=!<>'.includes(prev.text) && prev.end === t.start))
        {
            return true;
        }
    }
    return false;
}

/**
 * Plans the reordering of the designated list opened at token `open` into `order` (field names in declaration order).
 * Refuses (fail closed) on positional elements, unknown or repeated fields, comments between value and comma, and when
 * the relative order of two elements with side effects would change.
 */
export function planSort(p: Parsed, open: number, order: string[]): SortPlan
{
    const list = parseList(p, open);
    const { tokens, text } = p;
    const els = list.elements;
    if (els.length < 2)
    {
        return { kind: 'sorted' };
    }
    const index = new Map(order.map((n, i) => [n, i] as const));
    const seen = new Set<string>();
    for (const e of els)
    {
        if (e.name === undefined)
        {
            return { kind: 'refused', reason: 'an element is not a designated initializer' };
        }
        if (!index.has(e.name))
        {
            return { kind: 'refused', reason: `unknown field '${e.name}'` };
        }
        if (seen.has(e.name))
        {
            return { kind: 'refused', reason: `field '${e.name}' is initialized twice` };
        }
        if (e.innerComment)
        {
            return { kind: 'refused', reason: 'a comment sits between a value and its comma' };
        }
        seen.add(e.name);
    }
    const perm = els.map((_, i) => i).sort((a, b) => (index.get(els[a].name as string) as number) - (index.get(els[b].name as string) as number));
    if (perm.every((v, i) => v === i))
    {
        return { kind: 'sorted' };
    }
    const effects = els.map((e) => mayHaveSideEffects(p, e));
    const effectOrder = perm.filter((i) => effects[i]);
    if (effectOrder.some((v, i) => i > 0 && effectOrder[i - 1] > v))
    {
        return { kind: 'refused', reason: 'reordering would change the order of initializers with side effects' };
    }
    // Chunks: [lead .. trailing/comma/last], with the comma normalised.
    const lastHadComma = els[els.length - 1].comma >= 0;
    const spanStart = (e: Element) => tokens[e.lead].start;
    const spanEnd = (e: Element) =>
    {
        if (e.trailing >= 0)
        {
            return tokens[e.trailing].end;
        }
        return e.comma >= 0 ? tokens[e.comma].end : tokens[e.last].end;
    };
    const chunk = (e: Element, isLast: boolean) =>
    {
        const core = text.slice(spanStart(e), tokens[e.last].end);
        const comma = isLast ? (lastHadComma ? ',' : '') : ',';
        const rest = e.trailing >= 0 ? text.slice(e.comma >= 0 ? tokens[e.comma].end : tokens[e.last].end, tokens[e.trailing].end) : '';
        return core + comma + rest;
    };
    // A `//` comment ends only at a line break. The gaps keep their positions, so an element that carries one must land before a
    // gap that holds a newline; otherwise the next element, or the closing brace, is swallowed by the comment.
    const closeStart = list.close < tokens.length ? tokens[list.close].start : text.length;
    for (let k = 0; k < perm.length; k++)
    {
        const trailing = els[perm[k]].trailing;
        if (trailing < 0 || !tokens[trailing].text.startsWith('//'))
        {
            continue;
        }
        const gap = k + 1 < perm.length ? text.slice(spanEnd(els[k]), spanStart(els[k + 1])) : text.slice(spanEnd(els[els.length - 1]), closeStart);
        if (!gap.includes('\n'))
        {
            return { kind: 'refused', reason: 'a // comment would end up in front of code on its line' };
        }
    }
    let out = '';
    for (let k = 0; k < perm.length; k++)
    {
        out += chunk(els[perm[k]], k === perm.length - 1);
        if (k + 1 < perm.length)
        {
            out += text.slice(spanEnd(els[k]), spanStart(els[k + 1])); // original gap k keeps the layout
        }
    }
    return { kind: 'edit', edit: { start: spanStart(els[0]), end: spanEnd(els[els.length - 1]), newText: out } };
}

/** Every '{' that starts a list of only designated elements (at least one), in token order. */
export function designatedLists(p: Parsed): number[]
{
    const result: number[] = [];
    p.tokens.forEach((t, i) =>
    {
        if (t.kind === 'punctuation' && t.text === '{' && p.match[i] >= 0)
        {
            const list = parseList(p, i);
            if (list.elements.length > 0 && list.elements.every((e) => e.name !== undefined))
            {
                result.push(i);
            }
        }
    });
    return result;
}
