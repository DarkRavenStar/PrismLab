// reorder.ts - rewrites every designated initializer in a text into declaration order (codemod core).
// No dependency on vscode: the command line (cli.ts) and tests use it directly.

import { designatedLists, parse, Parsed, planSort } from './initlist';
import { FieldInfo } from './resolver';

export interface Refusal
{
    line: number; // 1-based line of the '{'
    type: string | undefined;
    reason: string;
}

export interface ReorderResult
{
    text: string;
    sorted: number;
    refused: Refusal[];
}

export type FieldSource = (text: string, parsed: Parsed, open: number) => Promise<FieldInfo | undefined>;

const MAX_PASSES = 200;

/**
 * The text of a file's bytes, or undefined when they are not valid UTF-8. Reading invalid bytes as UTF-8 turns each into U+FFFD, and
 * writing the text back would replace the original bytes (a Latin-1 comment, say) for good; the round trip tells the two apart.
 */
export function decodeUtf8Exact(bytes: Buffer): string | undefined
{
    const text = bytes.toString('utf8');
    return Buffer.from(text, 'utf8').equals(bytes) ? text : undefined;
}

const lineOf = (text: string, offset: number) => text.slice(0, offset).split('\n').length;

/** True when the compiler-spelled `typeName` is the struct the user named (exact, or the name written without leading namespaces). */
export function sameType(typeName: string, wanted: string): boolean
{
    return typeName === wanted || typeName.endsWith('::' + wanted);
}

/**
 * Sorts every designated list the field source can resolve (and, with `only`, only lists of that type).
 * Lists that cannot be resolved are left alone and silent; lists that could be sorted but are unsafe are reported.
 */
export async function reorderText(text: string, fields: FieldSource, only?: string): Promise<ReorderResult>
{
    const skip = new Set<string>(); // lists already handled (sorted, unsafe or unresolvable), by their text
    const refused: Refusal[] = [];
    let sorted = 0;
    for (let pass = 0; pass < MAX_PASSES; pass++)
    {
        const p = parse(text);
        let changed = false;
        for (const open of designatedLists(p))
        {
            const key = text.slice(p.tokens[open].start, p.tokens[p.match[open]].end);
            if (skip.has(key))
            {
                continue;
            }
            skip.add(key);
            const info = await fields(text, p, open);
            if (info === undefined || (only !== undefined && !sameType(info.typeName, only)))
            {
                continue;
            }
            const plan = planSort(p, open, info.fields);
            if (plan.kind === 'refused')
            {
                refused.push({ line: lineOf(text, p.tokens[open].start), type: info.typeName, reason: plan.reason });
            }
            else if (plan.kind === 'edit')
            {
                text = text.slice(0, plan.edit.start) + plan.edit.newText + text.slice(plan.edit.end);
                sorted++;
                changed = true;
                break; // offsets moved: parse again
            }
        }
        if (!changed)
        {
            break;
        }
    }
    return { text, sorted, refused };
}
