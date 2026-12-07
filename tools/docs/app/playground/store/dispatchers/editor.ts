import { getActiveEditor } from '@/playground/lib/editor/active-editor'

import type { Position } from '../state'
import type { Dispatcher } from './utils'
import { newCursorPositionAction } from '../actions/editor'
import { dispatchUpdateFile } from '../workspace/dispatchers/files'

export const newCursorPositionChangeDispatcher = (position: Position): Dispatcher => {
  return (dispatch) => {
    dispatch(newCursorPositionAction(position))
  }
}

/**
 * Copies the open document's text from the editor to the store, which otherwise receives it after a
 * debounce: what is run or shared is what is on screen.
 */
export const syncOpenDocumentDispatcher: Dispatcher = (dispatch, getState) => {
  const { selectedFile, files } = getState().workspace
  const text = selectedFile ? getActiveEditor()?.getDocumentText(selectedFile) : null
  if (selectedFile && text != null && files?.[selectedFile] !== text) {
    dispatchUpdateFile(selectedFile, text)(dispatch, getState)
  }
}

/** Formats the open document (`lesma fmt`, through the language server). */
export const formatFileDispatcher = async (...[dispatch, getState]: Parameters<Dispatcher>): Promise<void> => {
  const path = getState().workspace.selectedFile
  const editor = getActiveEditor()
  if (!path?.endsWith('.les') || !editor) {
    return
  }
  await editor.formatDocument(path)
  syncOpenDocumentDispatcher(dispatch, getState)
}
