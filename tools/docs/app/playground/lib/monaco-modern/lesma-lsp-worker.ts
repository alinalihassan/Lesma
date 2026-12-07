/**
 * The page's side of the language server: `lesma lsp` runs in a worker
 * (`public/lesma/lsp-worker.mjs`, from `scripts/build-web.sh --install`) as part of the compiler
 * built for the web. One worker serves the page; each editor connection is a session of it.
 */

/** Where `scripts/build-web.sh --install` puts the compiler built for the web (under `public/`). */
const COMPILER_DIR = `${import.meta.env.BASE_URL}lesma/`

type FromWorker =
  | { type: 'message'; session: number; json: string }
  | { type: 'file'; id: number; text: string | null }
  | { type: 'unavailable'; reason: string }

export interface LspSession {
  /** Sends one JSON-RPC message; `files` replaces the workspace the server sees (text by path). */
  send(json: string, files?: Record<string, string>): void
  /** The text of a file on the server's disk (a stdlib module), or null. */
  readFile(path: string): Promise<string | null>
  /** Answers to this session's messages are dropped from now on. */
  close(): void
}

let worker: Worker | null = null
let unavailable = false
let nextId = 1
const sessions = new Map<number, (json: string) => void>()
const reads = new Map<number, (text: string | null) => void>()

function failReads(): void {
  for (const resolve of reads.values()) {
    resolve(null)
  }
  reads.clear()
}

function start(): Worker {
  // The worker script is small and may change with any build of the site: never from cache.
  const started = new Worker(`${COMPILER_DIR}lsp-worker.mjs?v=${Date.now()}`, { type: 'module' })
  started.addEventListener('message', ({ data }: MessageEvent<FromWorker>) => {
    if (data.type === 'message') {
      sessions.get(data.session)?.(data.json)
    } else if (data.type === 'file') {
      reads.get(data.id)?.(data.text)
      reads.delete(data.id)
    } else {
      // A site built without the compiler for the web: the editor works without the server.
      unavailable = true
      failReads()
      console.warn('[lesma-lsp] the language server could not be loaded:', data.reason)
    }
  })
  started.addEventListener('error', (event) => {
    unavailable = true
    failReads()
    console.warn('[lesma-lsp] the language server did not start:', event.message)
  })
  return started
}

/** Opens a connection to the language server; `onMessage` gets the server's JSON-RPC messages. */
export function openLspSession(onMessage: (json: string) => void): LspSession {
  const session = nextId++
  sessions.set(session, onMessage)
  return {
    send(json, files) {
      if (!unavailable && sessions.has(session)) {
        worker ??= start()
        worker.postMessage({ type: 'message', session, json, files })
      }
    },
    readFile(path) {
      if (unavailable) {
        return Promise.resolve(null)
      }
      worker ??= start()
      const id = nextId++
      return new Promise((resolve) => {
        reads.set(id, resolve)
        worker?.postMessage({ type: 'read', id, path })
      })
    },
    close() {
      sessions.delete(session)
    },
  }
}
