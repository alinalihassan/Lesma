import { EvalEventKind, type EvalEvent, type RunResponse } from './models/run'
import type { IAPIClient, RunEventListener, RunRequestOptions } from './interface'

/** Where `scripts/build-web.sh --install` puts the compiler built for the web (under `public/`). */
const COMPILER_DIR = `${import.meta.env.BASE_URL}lesma/`
/** A program that runs longer is stopped: nothing else can interrupt a loop that never ends. */
const RUN_TIMEOUT_MS = 30_000

type WorkerMessage =
  | { id: number; type: 'output'; kind: 'stdout' | 'stderr'; text: string }
  | { id: number; type: 'done'; exitCode: number }
  | { id: number; type: 'unavailable'; reason: string }

/**
 * Programs are built for 64-bit WebAssembly memories (`lesma compile --target wasm`), which
 * Safari does not have yet.
 */
function supportsPrograms(): boolean {
  try {
    // `address: 'i64'` is rejected (or ignored: the buffer check) where memory64 is missing.
    const memory = new WebAssembly.Memory({ initial: 1n, address: 'i64' } as unknown as WebAssembly.MemoryDescriptor)
    return memory.buffer.byteLength === 65536
  } catch {
    return false
  }
}

/**
 * Compiles and runs the workspace in the page: the compiler (LLVM included) is a WebAssembly
 * module in a worker (`public/lesma/playground-worker.mjs`), and so is the program it produces.
 * No server is involved.
 */
export class LocalClient implements IAPIClient {
  private worker: Worker | null = null
  private nextId = 1

  async run(
    files: Record<string, string>,
    options?: RunRequestOptions,
    onEvent?: RunEventListener,
  ): Promise<RunResponse> {
    if (!supportsPrograms()) {
      throw new Error(
        'This browser cannot run Lesma programs: they need 64-bit WebAssembly memories (Chrome or Edge 133+, Firefox 134+).',
      )
    }
    const worker = this.worker ?? this.start()
    const id = this.nextId++
    const events: EvalEvent[] = []
    const emit = (kind: EvalEventKind, text: string) => {
      const event: EvalEvent = { Message: text, Kind: kind, Delay: 0 }
      events.push(event)
      onEvent?.(event)
    }

    return await new Promise<RunResponse>((resolve, reject) => {
      const stop = () => {
        clearTimeout(timer)
        worker.removeEventListener('message', onMessage)
        worker.removeEventListener('error', onError)
      }
      // The only way to end a program that does not finish; the next run starts a new worker.
      const timer = setTimeout(() => {
        stop()
        this.restart()
        emit(EvalEventKind.Stderr, `\nStopped: the program ran for more than ${RUN_TIMEOUT_MS / 1000} seconds\n`)
        resolve({ events })
      }, RUN_TIMEOUT_MS)
      const onMessage = ({ data }: MessageEvent<WorkerMessage>) => {
        if (data.id !== id) {
          return
        }
        if (data.type === 'output') {
          emit(data.kind === 'stderr' ? EvalEventKind.Stderr : EvalEventKind.Stdout, data.text)
        } else if (data.type === 'done') {
          stop()
          resolve({ events })
        } else {
          stop()
          this.restart()
          reject(new Error(`The compiler could not be loaded: ${data.reason}`))
        }
      }
      const onError = (event: ErrorEvent) => {
        stop()
        this.restart()
        reject(new Error(`The compiler could not be loaded: ${event.message || 'its worker did not start'}`))
      }
      worker.addEventListener('message', onMessage)
      worker.addEventListener('error', onError)
      worker.postMessage({
        id,
        type: 'run',
        files,
        debug: options?.debug,
        timer: options?.timer,
        release: options?.release,
      })
    })
  }

  /**
   * Starts the worker and has it load the compiler (about 10 MB, then kept by the browser's
   * cache), so the first run is as quick as the following ones. Does nothing once a worker is up.
   */
  warmUp(): void {
    if (this.worker !== null || typeof Worker === 'undefined' || !supportsPrograms()) {
      return
    }
    this.start().postMessage({ type: 'warm' })
  }

  private start(): Worker {
    // The worker script is small and may change with any build of the site: never from cache.
    this.worker = new Worker(`${COMPILER_DIR}playground-worker.mjs?v=${Date.now()}`, { type: 'module' })
    return this.worker
  }

  private restart() {
    this.worker?.terminate()
    this.worker = null
  }
}
