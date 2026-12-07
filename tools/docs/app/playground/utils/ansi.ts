import Anser from 'anser'

/** ESC (U+001B) or legacy Ctrl+[ — start of CSI / other terminal escapes. */
export function containsAnsiEscapes(text: string): boolean {
  return /[\u001b\x1b]/.test(text)
}

/**
 * SGR-colored HTML for the fallback output panel. Call only when {@link containsAnsiEscapes} is true.
 *
 * The text is escaped first: it is a program's output (or the compiler's, which prints paths such as
 * `/<lesma-stdlib>/base.les`), and a shared link's program could otherwise print markup into the page.
 */
export function ansiToPlaygroundHtml(text: string): string {
  if (!text) {
    return ''
  }
  return Anser.ansiToHtml(Anser.escapeForHtml(text), { use_classes: false })
}
