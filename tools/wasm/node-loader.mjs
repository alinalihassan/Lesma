// loadCompiler for Node: the distribution's files are read from a directory instead of fetched.
import fs from 'node:fs/promises';
import path from 'node:path';
import { pathToFileURL } from 'node:url';
import { loadCompiler } from './compiler.mjs';

/** @param {string} dist  the directory scripts/build-web.sh wrote (build/Web/dist) */
export function loadCompilerFrom(dist) {
  return loadCompiler({
    baseUrl: pathToFileURL(path.resolve(dist) + path.sep),
    read: async (name) => new Uint8Array(await fs.readFile(path.join(dist, name))),
  });
}
