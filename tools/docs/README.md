# Lesma documentation site

Vite + React Router + **Fumadocs** for [lesma.dev](https://lesma.dev/).

The playground UI lives in this app at [`/playground`](./app/routes/playground.tsx) (same SPA as the docs, lazy-loaded). The **site header** (logo, Documentation, Playground, search, theme) is shared with the rest of the site via Fumadocs `HomeLayout` + [`HomeSiteHeader`](./app/components/site-header.tsx); the playground only adds its own **toolbar** (Run, Examples, Settings) and status bar.

### Shipping

The site is static: `bun run build` writes prerendered pages and the SPA to `build/client`, and the playground compiles and runs programs in the page with the compiler built for the web, which must be in `public/lesma/` (`scripts/build-web.sh --install` from the repository root; the directory is not checked in; the compiler is `lesma.wasm.gz`, which `compiler.mjs` unpacks). Programs need 64-bit WebAssembly memories (Chrome/Edge 133+, Firefox 134+; not Safari, where Run reports that). The editor's language server (hover, diagnostics while typing, completion) is that same compiler running `lesma lsp` in a worker (`public/lesma/lsp-worker.mjs`), so it needs no server either, and works in Safari.

## Commands

From `tools/docs`:

- `bun install` — installs dependencies and runs `fumadocs-mdx` (generates `.source/`).
- `bun run dev` — dev server on **port 5174**. Run and the editor's language server need `public/lesma/` (`scripts/build-web.sh --install`); nothing else has to run.
- `bun run build` — production client build under `build/client/` (prerendered HTML + SPA assets).
- `bun run types:check` — React Router typegen, MDX codegen, and `tsc`.
- `bun run examples:check` — compiles and runs every Lesma code block in `content/` with the compiler in `build/Debug` (or `LESMA=<path>`). Each block must be a complete program; mark the exceptions ```` ```les nocheck ````. Those are also the blocks that get a **Run** button on the site.
- `bun run deploy:cloudflare` — deploys `build/client` with [`wrangler.jsonc`](./wrangler.jsonc) (needs `wrangler login` or `CLOUDFLARE_API_TOKEN`). CI does this on every push to `main`.

## Cloudflare

[`wrangler.jsonc`](./wrangler.jsonc) deploys `build/client` as a Worker with only static assets (free plan; each file at most 25 MiB). [`.github/workflows/docs.yaml`](../../.github/workflows/docs.yaml) builds the compiler for the web and the site, deploys on every push to `main` (pushes to `dev` only build and check it), and uploads a preview version (`pr-<number>-lesma-docs.<subdomain>.workers.dev`) for pull requests that touch the site. It needs the repository secrets `CLOUDFLARE_API_TOKEN` (permission *Workers Scripts: Edit*) and `CLOUDFLARE_ACCOUNT_ID`; without them it only builds. It serves lesma.dev and www.lesma.dev (`routes` in `wrangler.jsonc`).

## Structure

- `app/` — React Router routes, layouts, search dialog.
- `content/docs/` — MDX documentation and `meta.json` sidebars.
- `public/` — static assets (favicon, logo).

## Editing on GitHub

“View options” / source links use paths under `tools/docs/content/docs/` in the Lesma repository.
