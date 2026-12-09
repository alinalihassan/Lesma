import type { EvalEvent, RunResponse } from './models/run'

export type RunRequestOptions = {
  /** Lesma `-d` flags: lexer, ast, ir (matches CLI). */
  debug?: string[]
  /** Lesma `-t` / `--timer` (compiler timing output on stderr). */
  timer?: boolean
  /** `--release`: optimize (slower to compile, faster to run). */
  release?: boolean
}

/** Called with each piece of output as the program produces it (the response lists them all). */
export type RunEventListener = (event: EvalEvent) => void

export interface IAPIClient {
  run: (
    files: Record<string, string>,
    options?: RunRequestOptions,
    onEvent?: RunEventListener,
  ) => Promise<RunResponse>
  /** Load the compiler now: call when a run is likely soon, so it does not wait for that. */
  warmUp: () => void
}
