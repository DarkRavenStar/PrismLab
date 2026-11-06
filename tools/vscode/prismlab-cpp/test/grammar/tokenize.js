// tokenize.js - run with the installed VS Code as Node (ELECTRON_RUN_AS_NODE=1): tokenizes stdin with the cpp grammar plus
// this extension's injection grammar and prints [{ line, tokens: [{ text, scopes }] }] as JSON.
// argv: <vscode app folder (resources/app)> <extension folder>
const fs = require('fs');
const path = require('path');
const [appDir, extDir] = process.argv.slice(2);
const modules = path.join(appDir, 'node_modules.asar');
const textmate = require(path.join(modules, 'vscode-textmate'));
const oniguruma = require(path.join(modules, 'vscode-oniguruma'));
const wasm = fs.readFileSync(path.join(modules, 'vscode-oniguruma', 'release', 'onig.wasm')).buffer;
const grammarFiles = {
    'source.cpp': path.join(appDir, 'extensions', 'cpp', 'syntaxes', 'cpp.tmLanguage.json'),
    'prismlab.meta-tag.injection': path.join(extDir, 'syntaxes', 'meta-tag.injection.json'),
    'prismlab.call-name.injection': path.join(extDir, 'syntaxes', 'call-name.injection.json'),
};
const registry = new textmate.Registry({
    onigLib: oniguruma.loadWASM(wasm).then(() => ({
        createOnigScanner: (patterns) => new oniguruma.OnigScanner(patterns),
        createOnigString: (s) => new oniguruma.OnigString(s),
    })),
    loadGrammar: async (scope) => (grammarFiles[scope] ? textmate.parseRawGrammar(fs.readFileSync(grammarFiles[scope], 'utf8'), grammarFiles[scope]) : null),
    getInjections: (scope) => (scope === 'source.cpp' ? ['prismlab.meta-tag.injection', 'prismlab.call-name.injection'] : undefined),
});
(async () => {
    const grammar = await registry.loadGrammar('source.cpp');
    const out = [];
    let state = textmate.INITIAL;
    for (const line of fs.readFileSync(0, 'utf8').split(/\r?\n/)) {
        const r = grammar.tokenizeLine(line, state);
        out.push({ line, tokens: r.tokens.map((t) => ({ text: line.slice(t.startIndex, t.endIndex), scopes: t.scopes })) });
        state = r.ruleStack;
    }
    console.log(JSON.stringify(out));
})();
