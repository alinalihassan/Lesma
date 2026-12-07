import type { EditorRemote } from './types/common'

let activeEditor: EditorRemote | null = null

/** The editor reports itself while it is on the page (`CodeEditorContainer`). */
export const setActiveEditor = (remote: EditorRemote | null) => {
  activeEditor = remote
}

/** The playground's editor, for code outside its React tree: the toolbar and the store's dispatchers. */
export const getActiveEditor = (): EditorRemote | null => activeEditor
