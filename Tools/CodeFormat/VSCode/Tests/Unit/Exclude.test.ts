// Unit tests for the `Exclude:` key of .codeformat: parsing, path matching and a third-party .clang-format lookup.
import * as assert from 'assert';
import * as fs from 'fs';
import * as os from 'os';
import * as path from 'path';
import { test } from 'node:test';
import { excludedFolder, isExcluded, ownClangFormat, parseExclude } from '../../Source/Exclude';

const ROOT = path.join(os.tmpdir(), 'codeformat-exclude-root');
const EXCLUDES = ['ThirdParty', 'build', 'Golden', 'Malformed'];

test('parseExclude reads a quoted flow list, comments and a bare scalar', () =>
{
    assert.deepStrictEqual(parseExclude('Version: 1\nExclude: [ "ThirdParty", "build", "Golden", "Malformed" ]\n'), EXCLUDES);
    assert.deepStrictEqual(parseExclude('Exclude: [ "A/B", \'C\' ]  # note, with a comma\r\nTabWidth: 4\r\n'), ['A/B', 'C']);
    assert.deepStrictEqual(parseExclude('Exclude: ThirdParty\n'), ['ThirdParty']);
    assert.deepStrictEqual(parseExclude('# Exclude: [ "x" ]\nVersion: 1\n'), []);
    assert.deepStrictEqual(parseExclude('Exclude: []\n'), []);
});

test('ThirdParty/foo/bar.cpp is excluded, Source/Render/Foo.cpp is included', () =>
{
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'ThirdParty', 'foo', 'bar.cpp'), EXCLUDES), true);
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'Source', 'Render', 'Foo.cpp'), EXCLUDES), false);
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'Source', 'ThirdParty', 'x.cpp'), EXCLUDES), true);
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'Source', 'ThirdPartyX', 'x.cpp'), EXCLUDES), false);
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'Tests', 'Golden', 'a.in.cpp'), EXCLUDES), true);
    assert.strictEqual(isExcluded(ROOT, path.join(os.tmpdir(), 'elsewhere', 'ThirdParty', 'a.cpp'), EXCLUDES), false); // outside the project
    assert.strictEqual(isExcluded(ROOT, path.join(ROOT, 'Tests', 'Render', 'Golden', 'a.cpp'), ['Tests/Golden']), false); // contiguous run
});

test('excludedFolder names the folder that excludes the file', () =>
{
    assert.strictEqual(
        excludedFolder(ROOT, path.join(ROOT, 'Source', 'ThirdParty', 'foo', 'bar.cpp'), EXCLUDES),
        path.join(ROOT, 'Source', 'ThirdParty')
    );
    assert.strictEqual(excludedFolder(ROOT, path.join(ROOT, 'Source', 'Foo.cpp'), EXCLUDES), undefined);
});

test('ownClangFormat finds a .clang-format only below the excluded folder', () =>
{
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'codeformat-own-'));
    try
    {
        const excluded = path.join(dir, 'ThirdParty');
        const lib = path.join(excluded, 'lib', 'src');
        fs.mkdirSync(lib, { recursive: true });
        fs.writeFileSync(path.join(excluded, '.clang-format'), 'BasedOnStyle: LLVM\n'); // the folder itself does not count
        const file = path.join(lib, 'a.cpp');
        assert.strictEqual(ownClangFormat(excluded, file), undefined);
        fs.writeFileSync(path.join(excluded, 'lib', '.clang-format'), 'BasedOnStyle: Google\n');
        assert.strictEqual(ownClangFormat(excluded, file), path.join(excluded, 'lib', '.clang-format'));
    }
    finally
    {
        fs.rmSync(dir, { recursive: true, force: true });
    }
});
