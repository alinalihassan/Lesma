// The playground's language server, in the page: a module worker that runs `lesma lsp` from the
// compiler built for the web (compiler.mjs, `startLanguageServer`). Served from the same
// directory as the compiler's files, beside playground-worker.mjs; a worker of its own, so the
// editor is answered while a program runs.
//
//   to the worker:   { type: 'message', session, json, files? }   one JSON-RPC message; `files`
//                      (text by path) replaces the workspace the server sees under /workspace
//                    { type: 'read', id, path }                   a file on the server's disk
//   from the worker: { type: 'message', session, json }           each answer or notification,
//                      with the session of the message that caused it
//                    { type: 'file', id, text }                   text, or null if there is none
//                    { type: 'unavailable', reason }              the compiler could not be loaded
//
// A session is whatever the page says it is (one per editor connection): the server is shared.
// If the server fails, the request that hit it gets an error and the next message starts a new
// one, which is told again what the old one knew (`initialize`, the open documents).
const version = new URL(import.meta.url).search;
const module = import(`./compiler.mjs${version}`);

const WORKSPACE = '/workspace';

let compiler;
let server;
/** The session whose message is being handled: null while a new server is brought up to date. */
let currentSession = null;
let files = {};
let initialize;
/** `textDocument/didOpen` params of the open documents, by URI, kept current. */
const openDocuments = new Map();

const notification = (method, params) => JSON.stringify({ jsonrpc: '2.0', method, params });

async function start() {
  compiler ??= await (await module).loadCompiler();
  const started = await compiler.startLanguageServer((json) => {
    if (currentSession !== null) {
      self.postMessage({ type: 'message', session: currentSession, json });
    }
  });
  started.setFiles(WORKSPACE, files);
  if (initialize) {
    started.send(initialize);
    started.send(notification('initialized', {}));
    for (const textDocument of openDocuments.values()) {
      started.send(notification('textDocument/didOpen', { textDocument }));
    }
  }
  return started;
}

/** What a new server must be told: taken from the messages as they pass. */
function remember(json, message) {
  const document = message.params?.textDocument;
  if (message.method === 'initialize') {
    initialize = json;
  } else if (message.method === 'textDocument/didOpen') {
    openDocuments.set(document.uri, { ...document });
  } else if (message.method === 'textDocument/didChange') {
    const open = openDocuments.get(document.uri);
    const text = message.params.contentChanges?.find((change) => change.range === undefined)?.text;
    if (open && text !== undefined) {
      open.text = text;
      open.version = document.version;
    }
  } else if (message.method === 'textDocument/didClose') {
    openDocuments.delete(document.uri);
  }
}

async function handle(data) {
  if (data.type === 'read') {
    server ??= await start();
    self.postMessage({ type: 'file', id: data.id, text: server.readFile(data.path) });
    return;
  }
  const message = JSON.parse(data.json);
  if (data.files) {
    files = data.files;
    server?.setFiles(WORKSPACE, files);
  }
  server ??= await start();
  try {
    currentSession = data.session;
    server.send(data.json);
  } catch (error) {
    server = undefined;
    if (message.id !== undefined) {
      const failure = { code: -32603, message: `The language server stopped: ${error?.message ?? error}` };
      self.postMessage({
        type: 'message',
        session: data.session,
        json: JSON.stringify({ jsonrpc: '2.0', id: message.id, error: failure }),
      });
    }
  } finally {
    currentSession = null;
  }
  remember(data.json, message);
}

// One at a time, in order: the first message waits for the compiler to load.
let queue = Promise.resolve();
let unavailable = false;
self.onmessage = ({ data }) => {
  queue = queue.then(async () => {
    if (unavailable) {
      return;
    }
    try {
      await handle(data);
    } catch (error) {
      // Only loading the compiler or starting the server gets here.
      unavailable = true;
      self.postMessage({ type: 'unavailable', reason: String(error?.message ?? error) });
    }
  });
};
