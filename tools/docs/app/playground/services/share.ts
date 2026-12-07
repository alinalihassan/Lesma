/**
 * Workspaces in links, as the TypeScript and Rust playgrounds do it: `/playground#code=<data>`,
 * where the data is the workspace's files (JSON, name to text), deflated and base64url-encoded.
 * Nothing is stored anywhere, and the fragment never reaches a server.
 */
const HASH_PREFIX = '#code='
/** A link opens at most this much text (a link is only data, but a tiny one can inflate to a lot). */
const MAX_TEXT = 4 << 20
const MAX_FILES = 64

/** Where the playground is, on this site (`/playground`, under the site's base path). */
export const playgroundUrl = (origin = location.origin) => new URL(`${import.meta.env.BASE_URL}playground`, origin)

const toBase64Url = (bytes: Uint8Array): string => {
  let binary = ''
  for (let i = 0; i < bytes.length; i += 0x8000) {
    binary += String.fromCharCode(...bytes.subarray(i, i + 0x8000))
  }
  return btoa(binary).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '')
}

const fromBase64Url = (text: string): Uint8Array => {
  const binary = atob(text.replace(/-/g, '+').replace(/_/g, '/'))
  return Uint8Array.from(binary, (c) => c.charCodeAt(0))
}

const deflate = async (text: string): Promise<Uint8Array> => {
  const stream = new Blob([text]).stream().pipeThrough(new CompressionStream('deflate-raw'))
  return new Uint8Array(await new Response(stream).arrayBuffer())
}

const inflate = async (bytes: Uint8Array): Promise<string> => {
  const reader = new Blob([bytes as BlobPart])
    .stream()
    .pipeThrough(new DecompressionStream('deflate-raw'))
    .pipeThrough(new TextDecoderStream())
    .getReader()
  let text = ''
  for (;;) {
    const { done, value } = await reader.read()
    if (done) {
      return text
    }
    text += value
    if (text.length > MAX_TEXT) {
      await reader.cancel()
      throw new Error('the code in the link is too large')
    }
  }
}

/** A file name a workspace can hold: a relative path without `.` or `..` segments. */
const isWorkspacePath = (name: string) =>
  name.length > 0 && name.length <= 255 && name.split('/').every((part) => part !== '' && part !== '.' && part !== '..')

/** The link that opens these files in the playground. */
export const shareUrl = async (files: Record<string, string>): Promise<string> => {
  const url = playgroundUrl()
  url.hash = `${HASH_PREFIX.slice(1)}${toBase64Url(await deflate(JSON.stringify(files)))}`
  return url.toString()
}

/** The encoded workspace in a link's fragment (`location.hash`), if it has one. */
export const sharedCodeInHash = (hash: string): string | null =>
  hash.startsWith(HASH_PREFIX) && hash.length > HASH_PREFIX.length ? hash.slice(HASH_PREFIX.length) : null

/** The files a link holds. Throws if the link is damaged (cut short, edited) or not a workspace. */
export const decodeSharedCode = async (encoded: string): Promise<Record<string, string>> => {
  let value: unknown
  try {
    value = JSON.parse(await inflate(fromBase64Url(encoded)))
  } catch (error) {
    throw new Error(`the link is damaged (was it cut short?): ${error instanceof Error ? error.message : error}`)
  }
  if (typeof value !== 'object' || value === null || Array.isArray(value)) {
    throw new Error('the link does not hold a workspace')
  }
  const entries = Object.entries(value)
  if (entries.length === 0 || entries.length > MAX_FILES) {
    throw new Error(`a shared workspace has between 1 and ${MAX_FILES} files`)
  }
  for (const [name, text] of entries) {
    if (!isWorkspacePath(name) || typeof text !== 'string') {
      throw new Error(`the link holds an invalid file: ${JSON.stringify(name)}`)
    }
  }
  return Object.fromEntries(entries) as Record<string, string>
}
