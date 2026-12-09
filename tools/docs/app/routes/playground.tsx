import { lazy, Suspense, useEffect, useState } from 'react';
import { LoaderCircle } from 'lucide-react';
import type { Route } from './+types/playground';
import { HomeLayout } from 'fumadocs-ui/layouts/home';
import { HomeSiteHeader } from '@/components/site-header';
import { baseOptions } from '@/lib/layout.shared';
import client from '@/playground/services/api/singleton';

const PlaygroundRoot = lazy(async () => {
  const { disableIndexedDbIfBroken } = await import('@/lib/indexed-db-preflight');
  await disableIndexedDbIfBroken();
  const m = await import('@/playground/PlaygroundRoot');
  return { default: m.PlaygroundRoot };
});

export function meta({}: Route.MetaArgs) {
  return [{ title: 'Playground — Lesma' }];
}

/** Shown while the playground's code loads: its toolbar's shape, so the page does not jump when it appears. */
function PlaygroundPlaceholder() {
  return (
    <div role="status" aria-live="polite" className="flex flex-1 flex-col">
      <div className="flex h-11 shrink-0 items-center gap-3 px-2" aria-hidden>
        {['w-12', 'w-16', 'w-20', 'w-[4.5rem]'].map((width) => (
          <div key={width} className={`bg-fd-muted h-4 animate-pulse rounded ${width}`} />
        ))}
      </div>
      <div className="text-fd-muted-foreground flex flex-1 flex-col items-center justify-center gap-3 text-sm">
        <LoaderCircle className="text-fd-primary size-6 animate-spin" aria-hidden />
        Loading playground…
      </div>
    </div>
  );
}

export default function PlaygroundRoute() {
  // The playground only works in a browser (Monaco, workers, localStorage; Fluent UI does not even
  // load under Node): the server renders the placeholder, and the playground is loaded once the
  // page has hydrated.
  const [inBrowser, setInBrowser] = useState(false);
  useEffect(() => setInBrowser(true), []);
  // Whoever opens the playground is about to run something: load the compiler meanwhile.
  useEffect(() => client.warmUp(), []);

  return (
    <HomeLayout {...baseOptions()} slots={{ header: HomeSiteHeader }}>
      {/* `relative` so playground `.Playground { position: absolute }` is contained here, not the viewport (which hid the site header). */}
      <div className="relative flex h-[calc(100vh-3.5rem)] min-h-0 w-full flex-1 flex-col">
        {inBrowser ? (
          <Suspense fallback={<PlaygroundPlaceholder />}>
            <PlaygroundRoot />
          </Suspense>
        ) : (
          <PlaygroundPlaceholder />
        )}
      </div>
    </HomeLayout>
  );
}
