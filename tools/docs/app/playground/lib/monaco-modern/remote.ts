import type { EditorRemote } from '@/playground/lib/editor/props'

import type { editor } from 'modern-monaco/editor-core'

import type { MonacoApi } from './init-monaco'
import { workspaceFileUri } from './workspace-uri'

export class MonacoEditorRemote implements EditorRemote {
  constructor(
    private readonly monaco: MonacoApi,
    private readonly getEditor: () => editor.IStandaloneCodeEditor | null,
  ) {}

  /** Formats the open document through the language server (`lesma fmt`), as one undoable edit. */
  async formatDocument(path: string): Promise<void> {
    const ed = this.getEditor()
    const model = this.monaco.editor.getModel(this.monaco.Uri.parse(workspaceFileUri(path)))
    if (!ed || !model || ed.getModel() !== model) {
      return
    }
    // A no-op while the editor is read-only (a program is running).
    await ed.getAction('editor.action.formatDocument')?.run()
  }

  getDocumentText(path: string): string | null {
    return this.monaco.editor.getModel(this.monaco.Uri.parse(workspaceFileUri(path)))?.getValue() ?? null
  }

  invalidateDocument(_path: string): void {
    /* no-op: Monaco models follow Redux as source of truth */
  }

  forgetDocument(path: string): void {
    const uri = this.monaco.Uri.parse(workspaceFileUri(path))
    const model = this.monaco.editor.getModel(uri)
    if (model) {
      const ed = this.getEditor()
      if (ed?.getModel() === model) {
        ed.setModel(null)
      }
      model.dispose()
    }
  }

  focus(): void {
    this.getEditor()?.focus()
  }

  revealPosition(path: string, line: number, column: number): void {
    const uri = this.monaco.Uri.parse(workspaceFileUri(path))
    const model = this.monaco.editor.getModel(uri)
    const ed = this.getEditor()
    if (!model || !ed || ed.getModel() !== model) {
      return
    }
    const position = { lineNumber: line, column: column }
    ed.setPosition(position)
    ed.revealPositionInCenter(position)
    ed.focus()
  }

  dispose(): void {
    /* Editor owns lifecycle */
  }
}
