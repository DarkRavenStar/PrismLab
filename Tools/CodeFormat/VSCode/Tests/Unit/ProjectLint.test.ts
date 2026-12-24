// Tools/CodeFormat/VSCode/Tests/Unit/ProjectLint.test.ts
// The report of a project lint program: findings are parsed, the summary lines are not.
import * as assert from 'node:assert';
import { test } from 'node:test';
import { isFindingOfFile, parseLintReport } from '../../Source/ProjectLint';

test('a report line path:line: message is a finding, a summary line is not', () =>
{
    const report = 'control nesting: deepest 1 (limit 3, 0 allowed deeper)\r\nSource/Core/A.cpp:12: else after return\nSource\\Core\\B.h:3: x: y\n';
    const found = parseLintReport(report);
    assert.deepStrictEqual(found.map((f) => [f.path, f.line, f.message]), [['Source/Core/A.cpp', 12, 'else after return'], ['Source/Core/B.h', 3, 'x: y']]);
});

test('a finding belongs to the saved file by its path from the repository root', () =>
{
    const finding = { path: 'Source/Core/A.cpp', line: 1, message: 'm' };
    assert.strictEqual(isFindingOfFile(finding, 'C:\\work\\proj', 'C:\\work\\proj\\Source\\Core\\A.cpp'), true);
    assert.strictEqual(isFindingOfFile(finding, 'C:/work/proj/', 'C:/work/proj/Source/Core/B.cpp'), false);
});
