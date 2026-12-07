#!/usr/bin/env node
// Checks the language server of the compiler built for the web, as the playground uses it
// (compiler.mjs, `startLanguageServer`): it starts, reports a mistake, sees the workspace's other
// files and answers hover and go-to-definition.
//
//   node tools/wasm/test-lsp.mjs [dist]     dist: build/Web/dist (scripts/build-web.sh)
import assert from 'node:assert/strict';
import { fileURLToPath } from 'node:url';
import { loadCompilerFrom } from './node-loader.mjs';

const dist = process.argv[2] ?? fileURLToPath(new URL('../../build/Web/dist', import.meta.url));
const compiler = await loadCompilerFrom(dist);

const received = [];
const server = await compiler.startLanguageServer((json) => received.push(JSON.parse(json)));
let nextId = 1;
/** Sends a request and returns its result: the server answers before `send` returns. */
const request = (method, params) => {
  const id = nextId++;
  server.send(JSON.stringify({ jsonrpc: '2.0', id, method, params }));
  const answer = received.find((message) => message.id === id);
  assert.ok(answer, `no answer to ${method}`);
  assert.equal(answer.error, undefined, `${method}: ${answer.error?.message}`);
  return answer.result;
};
const notify = (method, params) => server.send(JSON.stringify({ jsonrpc: '2.0', method, params }));
/** The diagnostics the server last published for a document. */
const diagnosticsOf = (uri) =>
  received.findLast(
    (message) => message.method === 'textDocument/publishDiagnostics' && message.params.uri === uri,
  )?.params.diagnostics;

const initialized = request('initialize', { processId: null, rootUri: 'file:///workspace', capabilities: {} });
// The playground's editor (Monaco) counts columns in UTF-16, the protocol's default.
assert.equal(initialized.capabilities.positionEncoding, 'utf-16');
notify('initialized', {});

const uri = 'file:///workspace/main.les';
const shapes = 'export func area(width: int, height: int) -> int {\n    return width * height\n}\n';
const main = 'import "shapes.les" as shapes\n\nlet total = shapes.area(2, 3)\nprint(total)\n';
server.setFiles('/workspace', { 'main.les': main, 'shapes.les': shapes });
notify('textDocument/didOpen', { textDocument: { uri, languageId: 'lesma', version: 1, text: main } });
assert.deepEqual(diagnosticsOf(uri), [], 'a correct program that imports a workspace file');

const position = { line: 2, character: 'let total = shapes.ar'.length };
const hover = request('textDocument/hover', { textDocument: { uri }, position });
assert.match(JSON.stringify(hover), /area/, 'hover on an imported function');
const definition = request('textDocument/definition', { textDocument: { uri }, position });
const target = Array.isArray(definition) ? definition[0] : definition;
assert.equal(target.uri, 'file:///workspace/shapes.les', 'definition in the imported file');

// A stdlib definition is a file on the server's disk, which the page can read to show it.
const printAt = { line: 3, character: 2 };
const printed = request('textDocument/definition', { textDocument: { uri }, position: printAt });
const prelude = (Array.isArray(printed) ? printed[0] : printed).uri;
assert.match(prelude, /base\.les$/);
assert.match(server.readFile(decodeURIComponent(new URL(prelude).pathname)), /func print/);

const wrong = main.replace('print(total)', 'print(totl)');
notify('textDocument/didChange', { textDocument: { uri, version: 2 }, contentChanges: [{ text: wrong }] });
assert.match(diagnosticsOf(uri)[0]?.message ?? '', /totl/, 'a mistake is reported');

// A call into another file with arguments it does not take is reported while typing too.
const mismatch = main.replace('area(2, 3)', 'area(2, "three")');
notify('textDocument/didChange', { textDocument: { uri, version: 3 }, contentChanges: [{ text: mismatch }] });
assert.match(diagnosticsOf(uri)[0]?.message ?? '', /does not take \(int, str\)/);

const tokens = request('textDocument/semanticTokens/full', { textDocument: { uri } });
assert.ok(tokens.data.length > 0, 'semantic tokens');
console.log('lesma lsp (web): ok');
