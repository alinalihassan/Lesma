import { ExternalLink, Loader2, Play, RotateCcw } from 'lucide-react';
import { type ReactNode, useCallback, useEffect, useRef, useState } from 'react';
import client from '@/playground/services/api/singleton';
import { EvalEventKind } from '@/playground/services/api/models/run';
import { shareUrl } from '@/playground/services/share';
import { cn } from '@/lib/cn';

type Chunk = { error: boolean; text: string };
type Run = { status: 'idle' | 'running' | 'done'; output: Chunk[]; milliseconds?: number };

/** The compiler colors its diagnostics for a terminal. */
const stripAnsi = (text: string) => text.replace(/\x1b\[[0-9;]*m/g, '');

/**
 * A code block with a Run button: the program is compiled and run in the page (the compiler is a
 * WebAssembly module, loaded when the pointer reaches a Run button) and its output appears under the code. Every
 * ```les block in the docs is wrapped in one (lib/rehype-runnable-examples.ts).
 */
export function RunnableExample({ code, children }: { code: string; children: ReactNode }) {
  const [run, setRun] = useState<Run>({ status: 'idle', output: [] });
  const current = useRef(0);
  // The link holds the code itself (services/share.ts), so it is made in the browser.
  const [playgroundLink, setPlaygroundLink] = useState<string | null>(null);
  useEffect(() => {
    let live = true;
    shareUrl({ 'main.les': code }).then(
      (url) => live && setPlaygroundLink(url),
      () => {},
    );
    return () => {
      live = false;
    };
  }, [code]);

  const start = useCallback(async () => {
    const id = ++current.current;
    const started = performance.now();
    const output: Chunk[] = [];
    setRun({ status: 'running', output });
    const add = (error: boolean, text: string) => {
      const last = output[output.length - 1];
      if (last && last.error === error) {
        last.text += text;
      } else {
        output.push({ error, text });
      }
      if (current.current === id) {
        setRun({ status: 'running', output: [...output] });
      }
    };
    try {
      await client.run({ 'main.les': code }, undefined, (event) =>
        add(event.Kind === EvalEventKind.Stderr, stripAnsi(event.Message)),
      );
    } catch (error) {
      add(true, `${error instanceof Error ? error.message : String(error)}\n`);
    }
    if (current.current === id) {
      setRun({ status: 'done', output: [...output], milliseconds: performance.now() - started });
    }
  }, [code]);

  const running = run.status === 'running';
  const empty = run.status === 'done' && run.output.every((chunk) => chunk.text.trim() === '');
  return (
    <div className="lesma-example not-prose my-6 overflow-hidden rounded-xl border bg-fd-card shadow-sm">
      <div className="lesma-example-code">{children}</div>
      <div className="flex items-center gap-3 border-t px-3 py-2">
        <button
          type="button"
          onClick={start}
          // The compiler is loaded while the pointer travels to the click.
          onPointerEnter={() => client.warmUp()}
          onFocus={() => client.warmUp()}
          disabled={running}
          className={cn(
            'inline-flex items-center gap-1.5 rounded-md px-2.5 py-1 text-xs font-medium transition-colors',
            'bg-fd-primary text-fd-primary-foreground hover:opacity-90 disabled:opacity-60',
          )}
        >
          {running ? (
            <Loader2 className="size-3.5 animate-spin" />
          ) : run.status === 'done' ? (
            <RotateCcw className="size-3.5" />
          ) : (
            <Play className="size-3.5 fill-current" />
          )}
          {running ? 'Running' : run.status === 'done' ? 'Run again' : 'Run'}
        </button>
        <span className="text-fd-muted-foreground text-xs" aria-live="polite">
          {running
            ? 'Compiling in your browser…'
            : run.milliseconds !== undefined
              ? `Finished in ${Math.max(1, Math.round(run.milliseconds))} ms`
              : 'Runs in your browser'}
        </span>
        {playgroundLink ? (
          <a
            href={playgroundLink}
            target="_blank"
            rel="noopener"
            className="text-fd-muted-foreground hover:text-fd-foreground ml-auto inline-flex items-center gap-1 text-xs transition-colors"
          >
            Open in Playground
            <ExternalLink className="size-3.5" aria-hidden />
          </a>
        ) : null}
      </div>
      {run.status !== 'idle' && (run.output.length > 0 || empty) ? (
        <pre
          className="max-h-80 overflow-auto border-t bg-fd-background px-4 py-3 font-mono text-[13px] leading-relaxed whitespace-pre-wrap"
          aria-label="Program output"
        >
          {empty ? <span className="text-fd-muted-foreground">(no output)</span> : null}
          {run.output.map((chunk, index) => (
            <span key={index} className={chunk.error ? 'text-red-600 dark:text-red-400' : undefined}>
              {chunk.text}
            </span>
          ))}
        </pre>
      ) : null}
    </div>
  );
}
