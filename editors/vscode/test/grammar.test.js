// Tokenize vLang and VSL samples with the TextMate engine VS Code uses, and check the scopes of a few tokens.
'use strict';

const fs = require('fs');
const path = require('path');
const assert = require('assert');
const vsctm = require('vscode-textmate');
const oniguruma = require('vscode-oniguruma');

const root = path.join(__dirname, '..');
const wasm = fs.readFileSync(path.join(root, 'node_modules/vscode-oniguruma/release/onig.wasm')).buffer;
const onigLib = oniguruma.loadWASM(wasm).then(() => ({
    createOnigScanner: patterns => new oniguruma.OnigScanner(patterns),
    createOnigString: s => new oniguruma.OnigString(s),
}));
const files = { 'source.vlang': 'vlang.tmLanguage.json', 'source.vsl': 'vsl.tmLanguage.json' };
const registry = new vsctm.Registry({
    onigLib,
    loadGrammar: async scope => files[scope]
        ? vsctm.parseRawGrammar(fs.readFileSync(path.join(root, 'syntaxes', files[scope]), 'utf8'), files[scope])
        : null,
});

// Every token of the text as [text, scopes]
function tokens(grammar, text) {
    let stack = vsctm.INITIAL;
    const out = [];
    for (const line of text.split('\n')) {
        const r = grammar.tokenizeLine(line, stack);
        for (const t of r.tokens) out.push([line.slice(t.startIndex, t.endIndex), t.scopes]);
        stack = r.ruleStack;
    }
    return out;
}

function scopeOf(toks, text, nth = 0) {
    const found = toks.filter(([t]) => t === text);
    assert(found.length > nth, `token not found: ${JSON.stringify(text)}`);
    return found[nth][1].join(' ');
}

function expect(toks, text, scope, nth = 0) {
    const scopes = scopeOf(toks, text, nth);
    assert(scopes.includes(scope), `${JSON.stringify(text)}: expected ${scope}, got ${scopes}`);
}

(async () => {
    const vl = await registry.loadGrammar('source.vlang');
    const src = [
        'import std;',
        'import net.http as h;',
        '// a comment TODO',
        'class Counter extends Base {',
        '    pub let count: int;',
        '    func bump(by: int) -> int { return this.count + by; }',
        '}',
        'struct Pixel { let rgba: u32; }',
        '@packed',
        'func main() {',
        '    let v = simd<f32, 4>.splat(1.5);',
        '    let n = 0x1f + 0b101 + 42;',
        '    let s = "tab\\there";',
        '    println(f"total {n:08d} {{literal}} {v.sum()}");',
        '    if (n > 3 && true) { spawn { println(nil); }; }',
        '    std.parallel_for(0, n, 8) func(a: int, b: int) {};',
        '    let c = \'x\';',
        '    let t = async -> int { return await later(); };',
        '}',
    ].join('\n');
    const t = tokens(vl, src);
    expect(t, 'import', 'keyword.control.import');
    expect(t, 'std', 'entity.name.namespace');
    expect(t, 'as', 'keyword.control.import');
    expect(t, 'TODO', 'keyword.other.todo');
    expect(t, 'class', 'storage.type.vlang');
    expect(t, 'Counter', 'entity.name.type');
    expect(t, 'Base', 'entity.name.type');
    expect(t, 'pub', 'storage.modifier.vlang');
    expect(t, 'int', 'support.type.primitive.vlang');
    expect(t, 'bump', 'entity.name.function');
    expect(t, 'this', 'variable.language.this.vlang');
    expect(t, '@packed', 'entity.name.function.decorator');
    expect(t, 'simd', 'support.type.builtin.vlang');
    expect(t, '1.5', 'constant.numeric.float');
    expect(t, '0x1f', 'constant.numeric.hex');
    expect(t, '0b101', 'constant.numeric.binary');
    expect(t, '\\t', 'constant.character.escape');
    expect(t, 'println', 'support.function.builtin.vlang');
    expect(t, ':08d', 'constant.other.format-spec.vlang');
    expect(t, '{{', 'constant.character.escape.brace.vlang');
    expect(t, 'sum', 'entity.name.function.call.vlang');
    expect(t, 'spawn', 'keyword.control.vlang');
    expect(t, 'async', 'keyword.control.vlang');
    expect(t, 'await', 'keyword.control.vlang');
    expect(t, 'nil', 'constant.language.null.vlang');
    expect(t, 'parallel_for', 'entity.name.function.call.vlang');
    expect(t, "'x'", 'string.quoted.single.vlang');
    // Inside an f-string interpolation the expression is code, not string text
    assert(t.some(([x, sc]) => x === 'n' && sc.includes('meta.interpolation.vlang') && !sc.includes('constant.other.format-spec.vlang')),
           'f-string interpolation');
    // Every source in the test suite tokenizes and the brace stack returns to the top level
    const testDir = path.join(root, '..', '..', 'test');
    let count = 0;
    for (const f of fs.readdirSync(testDir).filter(f => f.endsWith('.vl') && !f.startsWith('error_'))) {
        let stack = vsctm.INITIAL;
        for (const line of fs.readFileSync(path.join(testDir, f), 'utf8').split('\n')) stack = vl.tokenizeLine(line, stack).ruleStack;
        assert.strictEqual(stack.depth, 1, `${f}: grammar did not return to the top level`);
        count++;
    }

    const vsl = await registry.loadGrammar('source.vsl');
    const s = tokens(vsl, '@vertex\nfunc vs(in pos: vec3) -> vec4 {\n    return vec4(pos.xyz, 1.0);\n}');
    expect(s, '@vertex', 'entity.name.function.decorator.vsl');
    expect(s, 'vs', 'entity.name.function');
    expect(s, 'vec4', 'support.type.vsl');
    expect(s, 'xyz', 'variable.other.swizzle.vsl');
    console.log(`grammar ok (${count} test sources)`);
})().catch(e => { console.error(e.message || e); process.exit(1); });
