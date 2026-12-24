// Tools/CodeFormat/VSCode/Source/ProjectLint.ts
// The report of a project lint program (PrismLabLint --file <path>): one "path:line: message" per finding.
// Pure parsing, so it is tested without VS Code; Extension.ts runs the program and turns the findings into diagnostics.

export interface LintFinding
{
    path: string;
    line: number; // 1-based
    message: string;
}

const FINDING = /^([^:\s][^:]*):(\d+): (.*)$/;

// The findings of one report, in order; lines that are not findings (the per-rule summary) are skipped.
export function parseLintReport(report: string): LintFinding[]
{
    const found: LintFinding[] = [];
    for (const raw of report.split(/\r?\n/))
    {
        const match = FINDING.exec(raw);
        if (match !== null)
        {
            found.push({ path: match[1].replace(/\\/g, '/'), line: Number(match[2]), message: match[3] });
        }
    }
    return found;
}

// A finding names a path relative to the repository root; true when it is the saved file (compared with forward slashes).
export function isFindingOfFile(finding: LintFinding, root: string, file: string): boolean
{
    const own = file.replace(/\\/g, '/');
    const base = root.replace(/\\/g, '/').replace(/\/$/, '');
    const relative = own.startsWith(base + '/') ? own.slice(base.length + 1) : own;
    return finding.path === relative;
}
