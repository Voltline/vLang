// Load src/extension.js against a stand-in for the vscode API and check how it starts the
// language server and formats through vlangfmt. Run from editors/vscode after building vlangc.
'use strict';

const assert = require('assert');
const Module = require('module');
const path = require('path');

const repo = path.join(__dirname, '..', '..', '..');
const settings = { compilerPath: path.join(repo, 'vlangc'), includePaths: ['${workspaceFolder}/lib'], formatterPath: '' };
const registered = { commands: {}, formatters: [] };
const started = [];

class Range { constructor(a, b) { this.start = a; this.end = b; } }
const vscode = {
    workspace: {
        workspaceFolders: [{ uri: { fsPath: '/work/project' } }],
        getConfiguration: () => ({ get: key => settings[key] }),
        onDidChangeConfiguration: () => ({ dispose() {} }),
    },
    window: {
        createOutputChannel: () => ({ appendLine() {}, dispose() {} }),
        showErrorMessage: async msg => { throw new Error('unexpected error message: ' + msg); },
        showWarningMessage: msg => { throw new Error('unexpected warning: ' + msg); },
        terminals: [],
    },
    commands: { registerCommand: (name, fn) => { registered.commands[name] = fn; return { dispose() {} }; } },
    languages: {
        registerDocumentFormattingEditProvider: (selector, provider) => {
            registered.formatters.push([selector, provider]);
            return { dispose() {} };
        },
    },
    Range,
    TextEdit: { replace: (range, text) => ({ range, text }) },
};
class LanguageClient {
    constructor(id, name, server, options) { started.push({ id, server, options }); }
    async start() {}
    async stop() {}
    dispose() {}
}

const load = Module._load;
Module._load = function (request, ...rest) {
    if (request === 'vscode') return vscode;
    if (request === 'vscode-languageclient/node') return { LanguageClient };
    return load.call(this, request, ...rest);
};
const ext = require('../src/extension.js');

function doc(text) {
    return {
        getText: () => text,
        positionAt: offset => ({ offset }),
    };
}

(async () => {
    const subscriptions = [];
    await ext.activate({ subscriptions });
    assert.deepStrictEqual(Object.keys(registered.commands).sort(), ['vlang.restartServer', 'vlang.runFile', 'vlang.testFile']);
    assert.strictEqual(started.length, 1);
    const run = started[0].server.run;
    assert.strictEqual(run.command, settings.compilerPath);
    assert.deepStrictEqual(run.args, ['lsp', '-I', '/work/project', '-I', '/work/project/lib']);
    assert.deepStrictEqual(started[0].options.documentSelector.map(s => s.language), ['vlang', 'vsl']);

    // vlangfmt next to vlangc: messy input gets one whole-document edit, formatted input none
    const [selector, provider] = registered.formatters[0];
    assert.strictEqual(selector.language, 'vlang');
    const edits = provider.provideDocumentFormattingEdits(doc('func main(){\nlet x=1;\n  println( x );\n}\n'));
    assert.strictEqual(edits.length, 1);
    assert.strictEqual(edits[0].text, 'func main() {\n    let x = 1;\n    println(x);\n}\n');
    assert.deepStrictEqual(provider.provideDocumentFormattingEdits(doc(edits[0].text)), []);

    await registered.commands['vlang.restartServer']();
    assert.strictEqual(started.length, 2);
    console.log('extension ok');
})().catch(e => { console.error(e.stack || e); process.exit(1); });
