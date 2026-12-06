import type { RehypeCodeOptions } from 'fumadocs-core/mdx-plugins';
import { defineCollections, defineConfig, defineDocs } from 'fumadocs-mdx/config';

import { lesmaTextmateGrammar } from './lib/lesma-textmate-grammar';
import { rehypeRunnableExamples } from './lib/rehype-runnable-examples';

export const docs = defineDocs({
  dir: 'content/docs',
  docs: {
    postprocess: {
      includeProcessedMarkdown: true,
    },
  },
});

/** The programs shown on the home page (one code block per file), highlighted like the docs. */
export const home = defineCollections({
  type: 'doc',
  dir: 'content/home',
});

export default defineConfig({
  mdxOptions: {
    preset: 'fumadocs',
    // Before the highlighter, which replaces the code's text with colored spans.
    rehypePlugins: (plugins) => [rehypeRunnableExamples, ...plugins],
    rehypeCodeOptions: {
      engine: 'oniguruma',
      langAlias: {
        les: 'lesma',
      },
      langs: ['js', 'jsx', 'ts', 'tsx', lesmaTextmateGrammar],
    } as unknown as RehypeCodeOptions,
  },
});
