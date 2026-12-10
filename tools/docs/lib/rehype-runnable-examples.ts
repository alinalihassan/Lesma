/**
 * Lesma code blocks are complete programs, so the site can run them: each ```les block is
 * wrapped in `<RunnableExample code="...">` (app/components/runnable-example.tsx), which adds a
 * Run button that compiles and runs the program in the page. A block marked ```les nocheck is
 * not a program on its own (one file of several, code that is wrong on purpose) and is left as
 * plain code; `scripts/check-examples.py` skips those too. A block marked ```les native is a
 * program that needs what only native programs have (directories): it gets no Run button either,
 * and the native check still runs it.
 *
 * A rehype plugin that runs before the highlighter, not a remark one: the Markdown that readers
 * copy and that `llms.txt` serves is taken from the remark tree and must stay plain code.
 */
type Node = {
  type: string
  tagName?: string
  value?: string
  properties?: { className?: string[] | string }
  data?: { meta?: string | null }
  children?: Node[]
  [key: string]: unknown
}

const SKIP = /\b(?:nocheck|native)\b/
const LANGUAGES = ['language-les', 'language-lesma']

const text = (node: Node): string => node.value ?? (node.children ?? []).map(text).join('')

export function rehypeRunnableExamples() {
  const visit = (node: Node) => {
    if (!node.children) {
      return
    }
    node.children = node.children.map((child) => {
      const code = child.tagName === 'pre' ? child.children?.find((c) => c.tagName === 'code') : undefined
      const classes = [code?.properties?.className ?? []].flat()
      if (!code || !classes.some((name) => LANGUAGES.includes(name))) {
        visit(child)
        return child
      }
      const meta = code.data?.meta
      if (meta && SKIP.test(meta)) {
        code.data = { ...code.data, meta: meta.replace(SKIP, '').trim() || null }
        return child
      }
      return {
        type: 'mdxJsxFlowElement',
        name: 'RunnableExample',
        attributes: [{ type: 'mdxJsxAttribute', name: 'code', value: text(code) }],
        children: [child],
      }
    })
  }
  return (tree: Node) => visit(tree)
}
