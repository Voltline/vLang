// vLang for VS Code: starts `vlangc lsp` for .vl and .vsl files, formats with vlangfmt, and runs files.
'use strict';

const vscode = require('vscode');
const path = require('path');
const fs = require('fs');
const cp = require('child_process');

let client = null;
let output = null;

function config() {
    return vscode.workspace.getConfiguration('vlang');
}

function expand(value) {
    const folder = vscode.workspace.workspaceFolders && vscode.workspace.workspaceFolders[0];
    return value.replace(/\$\{workspaceFolder\}/g, folder ? folder.uri.fsPath : '')
                .replace(/^~(?=$|\/)/, process.env.HOME || '~');
}

// A command name is looked up on PATH; anything with a slash is a path
function onPath(command) {
    if (command.includes('/') || command.includes('\\')) return fs.existsSync(command) ? command : null;
    for (const dir of (process.env.PATH || '').split(path.delimiter)) {
        const full = path.join(dir, command);
        if (dir && fs.existsSync(full)) return full;
    }
    return null;
}

function compilerPath() {
    return expand(config().get('compilerPath') || 'vlangc');
}

function formatterPath() {
    const configured = config().get('formatterPath');
    if (configured) return expand(configured);
    const compiler = onPath(compilerPath());
    if (compiler) {
        const sibling = path.join(path.dirname(compiler), 'vlangfmt');
        if (fs.existsSync(sibling)) return sibling;
    }
    return 'vlangfmt';
}

function serverArgs() {
    const args = ['lsp'];
    for (const folder of vscode.workspace.workspaceFolders || []) args.push('-I', folder.uri.fsPath);
    for (const dir of config().get('includePaths') || []) args.push('-I', expand(dir));
    return args;
}

async function startClient(context) {
    const command = compilerPath();
    if (!onPath(command)) {
        const choice = await vscode.window.showErrorMessage(
            `vLang: cannot find "${command}". Set vlang.compilerPath to the vlangc binary.`, 'Open Settings');
        if (choice) vscode.commands.executeCommand('workbench.action.openSettings', 'vlang.compilerPath');
        return;
    }
    const { LanguageClient } = require('vscode-languageclient/node');
    const run = { command, args: serverArgs() };
    client = new LanguageClient('vlang', 'vLang', { run, debug: run }, {
        documentSelector: [{ scheme: 'file', language: 'vlang' }, { scheme: 'file', language: 'vsl' }],
        outputChannel: output,
        traceOutputChannel: output,
    });
    await client.start();
    context.subscriptions.push(client);
}

async function stopClient() {
    if (!client) return;
    const c = client;
    client = null;
    try { await c.stop(); } catch (e) { /* the server may already be gone */ }
}

// vlangfmt reads standard input and writes the formatted text; when it fails the text stays as it is
function formatDocument(document) {
    const result = cp.spawnSync(formatterPath(), [], { input: document.getText(), encoding: 'utf8', timeout: 10000 });
    if (result.error) {
        vscode.window.showWarningMessage(`vLang: cannot run vlangfmt (${result.error.message}). Set vlang.formatterPath.`);
        return [];
    }
    if (result.status !== 0) {
        if (result.stderr) output.appendLine(result.stderr.trim());
        return [];
    }
    if (result.stdout === document.getText()) return [];
    const all = new vscode.Range(document.positionAt(0), document.positionAt(document.getText().length));
    return [vscode.TextEdit.replace(all, result.stdout)];
}

function runInTerminal(subcommand) {
    const editor = vscode.window.activeTextEditor;
    if (!editor || editor.document.languageId !== 'vlang') {
        vscode.window.showInformationMessage('vLang: open a .vl file first.');
        return;
    }
    const file = editor.document.fileName;
    editor.document.save().then(() => {
        let terminal = vscode.window.terminals.find(t => t.name === 'vLang');
        if (!terminal) terminal = vscode.window.createTerminal('vLang');
        terminal.show(true);
        const quote = s => `"${s.replace(/(["\\$`])/g, '\\$1')}"`;
        terminal.sendText(`${quote(compilerPath())} ${subcommand} ${quote(file)}`);
    });
}

async function activate(context) {
    output = vscode.window.createOutputChannel('vLang');
    context.subscriptions.push(output);
    context.subscriptions.push(
        vscode.languages.registerDocumentFormattingEditProvider({ language: 'vlang' }, { provideDocumentFormattingEdits: formatDocument }),
        vscode.commands.registerCommand('vlang.restartServer', async () => {
            await stopClient();
            await startClient(context);
        }),
        vscode.commands.registerCommand('vlang.runFile', () => runInTerminal('run')),
        vscode.commands.registerCommand('vlang.testFile', () => runInTerminal('test')),
        vscode.workspace.onDidChangeConfiguration(async event => {
            if (event.affectsConfiguration('vlang.compilerPath') || event.affectsConfiguration('vlang.includePaths')) {
                await stopClient();
                await startClient(context);
            }
        }),
    );
    await startClient(context);
}

function deactivate() {
    return stopClient();
}

module.exports = { activate, deactivate, serverArgs, formatDocument };
