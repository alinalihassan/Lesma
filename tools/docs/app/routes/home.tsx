import type { Route } from './+types/home';
import { HomeLayout } from 'fumadocs-ui/layouts/home';
import {
  ArrowRight,
  Blocks,
  BookOpen,
  Boxes,
  Cpu,
  Globe,
  Recycle,
  ShieldCheck,
  Split,
  Terminal,
  Wrench,
  type LucideIcon,
} from 'lucide-react';
import { useState } from 'react';
import { Link } from 'react-router';
import browserCollections from 'collections/browser';
import { useMDXComponents } from '@/components/mdx';
import { HomeSiteHeader } from '@/components/site-header';
import { cn } from '@/lib/cn';
import { baseOptions } from '@/lib/layout.shared';
import { githubRepoWebUrl, playgroundNavPath } from '@/lib/shared';

export function meta({}: Route.MetaArgs) {
  return [
    { title: 'Lesma: a compiled language that reads like a script' },
    {
      name: 'description',
      content:
        'Lesma is a statically typed, compiled programming language with classes, traits, generics and async/await. Try it in your browser or install the compiler.',
    },
  ];
}

/** The hero's programs: `content/home/<file>`, each a single runnable code block. */
const EXAMPLES = [
  { file: 'hello.mdx', label: 'Basics' },
  { file: 'classes.mdx', label: 'Classes and generics' },
  { file: 'enums.mdx', label: 'Enums and optionals' },
  { file: 'async.mdx', label: 'Async' },
] as const;

const exampleLoader = browserCollections.home.createClientLoader({
  id: 'home',
  component({ default: Mdx }) {
    return <Mdx components={useMDXComponents()} />;
  },
});

const FEATURES: { icon: LucideIcon; title: string; text: string }[] = [
  {
    icon: Cpu,
    title: 'Compiled to native code',
    text: 'Programs go through LLVM to machine code. `lesma run` starts a file in milliseconds; `lesma compile --release` gives you an optimized executable.',
  },
  {
    icon: ShieldCheck,
    title: 'Static types that stay out of the way',
    text: 'Types are checked before the program runs and inferred where they are obvious. A value that may be missing is a `T?` you have to check.',
  },
  {
    icon: Boxes,
    title: 'Classes, enums, traits and generics',
    text: 'Model data with classes and enums that carry values, share behaviour through traits, and write code once for many types.',
  },
  {
    icon: Recycle,
    title: 'Memory managed for you',
    text: 'Objects are reference counted and freed the moment nothing uses them: no garbage collector pauses, no manual free.',
  },
  {
    icon: Split,
    title: 'Async and threads built in',
    text: '`async` functions run as tasks on a pool of worker threads, `await` waits without holding one, and channels and mutexes share data safely.',
  },
  {
    icon: Globe,
    title: 'Runs in the browser',
    text: 'The same program compiles to WebAssembly. Every example on this site runs in your browser, compiler included, with no server.',
  },
];

const TRACKS: { icon: LucideIcon; title: string; text: string; href: string; links: [string, string][] }[] = [
  {
    icon: Terminal,
    title: 'Get started',
    text: 'Install the compiler and run your first program.',
    href: '/docs/getting-started/install',
    links: [
      ['Install', '/docs/getting-started/install'],
      ['Hello World', '/docs/getting-started/first-program'],
      ['A tour of Lesma', '/docs/getting-started/tour'],
    ],
  },
  {
    icon: BookOpen,
    title: 'The language',
    text: 'Every feature, one page each, with examples you can run.',
    href: '/docs/language/variables',
    links: [
      ['Types', '/docs/language/types'],
      ['Functions', '/docs/language/functions'],
      ['Classes', '/docs/language/classes'],
    ],
  },
  {
    icon: Blocks,
    title: 'Standard library',
    text: 'Strings, collections, files, JSON, math, time and tasks.',
    href: '/docs/guides/overview',
    links: [
      ['Strings', '/docs/guides/strings'],
      ['Lists and dicts', '/docs/guides/collections'],
      ['Async and threads', '/docs/guides/threads'],
    ],
  },
  {
    icon: Wrench,
    title: 'Tooling',
    text: 'The command line, projects, the editor and WebAssembly.',
    href: '/docs/tooling/cli',
    links: [
      ['CLI reference', '/docs/tooling/cli'],
      ['WebAssembly', '/docs/tooling/webassembly'],
      ['Editor support', '/docs/getting-started/editor-lsp'],
    ],
  },
];

/** Text with `code` spans. */
function Rich({ text }: { text: string }) {
  return (
    <>
      {text.split('`').map((part, index) =>
        index % 2 === 1 ? (
          <code key={index} className="bg-fd-muted rounded px-1 py-0.5 font-mono text-[0.85em] whitespace-nowrap">
            {part}
          </code>
        ) : (
          part
        ),
      )}
    </>
  );
}

function Examples() {
  const [selected, setSelected] = useState<(typeof EXAMPLES)[number]['file']>(EXAMPLES[0].file);
  return (
    <div className="min-w-0">
      <div className="mb-3 flex flex-wrap gap-1.5" role="tablist" aria-label="Example programs">
        {EXAMPLES.map(({ file, label }) => (
          <button
            key={file}
            type="button"
            role="tab"
            aria-selected={selected === file}
            onClick={() => setSelected(file)}
            className={cn(
              'rounded-full border px-3 py-1 text-xs font-medium transition-colors',
              selected === file
                ? 'border-fd-primary bg-fd-primary text-fd-primary-foreground'
                : 'text-fd-muted-foreground hover:text-fd-foreground bg-fd-background',
            )}
          >
            {label}
          </button>
        ))}
      </div>
      {/* The example's own margin is the docs'; here the tabs set the spacing. */}
      <div className="min-h-[22rem] [&_.lesma-example]:my-0" role="tabpanel">
        {exampleLoader.useContent(selected)}
      </div>
    </div>
  );
}

export default function Home() {
  return (
    <HomeLayout {...baseOptions()} slots={{ header: HomeSiteHeader }}>
      <div className="flex flex-1 flex-col">
        <section className="lesma-hero border-b">
          <div className="mx-auto grid max-w-[1200px] items-start gap-10 px-4 py-14 lg:grid-cols-[minmax(0,5fr)_minmax(0,6fr)] lg:gap-12 lg:py-20">
            <div className="flex flex-col gap-6 lg:pt-8">
              <h1 className="text-4xl font-bold tracking-tight text-balance md:text-5xl">
                A compiled language that reads like a script
              </h1>
              <p className="text-fd-muted-foreground max-w-xl text-lg text-pretty">
                Lesma is statically typed and compiles to native code, yet a program is a file you
                run: no main function, no build setup. Classes, traits, generics and async are part
                of the language.
              </p>
              <div className="flex flex-wrap items-center gap-3">
                <Link
                  className="bg-fd-primary text-fd-primary-foreground inline-flex items-center gap-2 rounded-full px-5 py-2.5 text-sm font-medium transition-opacity hover:opacity-90"
                  to="/docs/getting-started/install"
                >
                  Get started
                  <ArrowRight className="size-4" />
                </Link>
                <Link
                  className="bg-fd-background hover:bg-fd-accent inline-flex items-center gap-2 rounded-full border px-5 py-2.5 text-sm font-medium transition-colors"
                  to={playgroundNavPath}
                >
                  Open the playground
                </Link>
              </div>
              <p className="text-fd-muted-foreground text-sm">
                Runs on macOS and Linux, and in your browser: press Run on the example.
              </p>
            </div>
            <Examples />
          </div>
        </section>

        <div className="mx-auto w-full max-w-[1200px] space-y-20 px-4 py-16">
          <section aria-labelledby="why">
            <h2 id="why" className="mb-2 text-2xl font-semibold tracking-tight">
              What you get
            </h2>
            <p className="text-fd-muted-foreground mb-8 max-w-2xl">
              The convenience of a scripting language with the checks and speed of a compiled one.
            </p>
            <div className="grid gap-x-10 gap-y-8 sm:grid-cols-2 lg:grid-cols-3">
              {FEATURES.map(({ icon: Icon, title, text }) => (
                <div key={title} className="flex flex-col gap-2">
                  <div className="bg-fd-accent text-fd-primary mb-1 flex size-9 items-center justify-center rounded-lg">
                    <Icon className="size-5" />
                  </div>
                  <h3 className="font-semibold">{title}</h3>
                  <p className="text-fd-muted-foreground text-sm leading-relaxed">
                    <Rich text={text} />
                  </p>
                </div>
              ))}
            </div>
          </section>

          <section aria-labelledby="learn">
            <h2 id="learn" className="mb-2 text-2xl font-semibold tracking-tight">
              Documentation
            </h2>
            <p className="text-fd-muted-foreground mb-8 max-w-2xl">
              Every code example in the docs is a complete program with a Run button.
            </p>
            <div className="grid gap-4 sm:grid-cols-2 lg:grid-cols-4">
              {TRACKS.map(({ icon: Icon, title, text, href, links }) => (
                <div key={title} className="bg-fd-card flex flex-col rounded-xl border p-5">
                  <Icon className="text-fd-primary mb-3 size-5" />
                  <h3 className="font-semibold">
                    <Link to={href} className="hover:text-fd-primary transition-colors">
                      {title}
                    </Link>
                  </h3>
                  <p className="text-fd-muted-foreground mt-1 mb-4 text-sm">{text}</p>
                  <ul className="mt-auto space-y-1.5 text-sm">
                    {links.map(([label, to]) => (
                      <li key={to}>
                        <Link
                          to={to}
                          className="text-fd-primary inline-flex items-center gap-1 font-medium hover:underline"
                        >
                          {label}
                          <ArrowRight className="size-3.5" />
                        </Link>
                      </li>
                    ))}
                  </ul>
                </div>
              ))}
            </div>
          </section>

          <section className="bg-fd-card flex flex-col items-start justify-between gap-6 rounded-2xl border p-8 md:flex-row md:items-center">
            <div>
              <h2 className="text-xl font-semibold tracking-tight">Lesma is open source</h2>
              <p className="text-fd-muted-foreground mt-1 max-w-xl text-sm">
                The compiler, the standard library and this site live in one repository under the MIT
                license. Issues and pull requests are welcome.
              </p>
            </div>
            <a
              className="bg-fd-background hover:bg-fd-accent inline-flex shrink-0 items-center gap-2 rounded-full border px-5 py-2.5 text-sm font-medium transition-colors"
              href={githubRepoWebUrl}
              rel="noreferrer"
              target="_blank"
            >
              View on GitHub
              <ArrowRight className="size-4" />
            </a>
          </section>
        </div>
      </div>
    </HomeLayout>
  );
}
