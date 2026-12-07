import client from '@/playground/services/api/singleton'
import type { RunRequestOptions } from '@/playground/services/api/interface'
import type { DispatchFn, StateProvider } from '@/playground/store/helpers'
import { newProgramFinishAction, newProgramStartAction, newProgramWriteAction } from '@/playground/store/actions/build'
import { newErrorAction } from '@/playground/store/actions/ui'

import type { Dispatcher } from './utils'
import { formatFileDispatcher, syncOpenDocumentDispatcher } from './editor'

/** Set while a run formats the document, before the store shows it as running. */
let starting = false

/**
 * Compiles and runs the current workspace in the page (see `LocalClient`).
 */
export const runFileDispatcher: Dispatcher = async (dispatch: DispatchFn, getState: StateProvider) => {
  const { status } = getState()
  if (starting || status?.loading || status?.running) {
    return
  }
  starting = true
  try {
    if (getState().settings.autoFormat) {
      await formatFileDispatcher(dispatch, getState)
    }
  } finally {
    starting = false
  }
  syncOpenDocumentDispatcher(dispatch, getState)

  const { workspace, settings } = getState()
  const { files } = workspace
  if (!files) {
    return
  }

  const debug: string[] = []
  if (settings.compilerDebugLexer) debug.push('lexer')
  if (settings.compilerDebugAst) debug.push('ast')
  if (settings.compilerDebugIr) debug.push('ir')

  const runOptions: RunRequestOptions = {
    ...(debug.length > 0 ? { debug } : {}),
    ...(settings.compilerTimer ? { timer: true } : {}),
    ...(settings.release ? { release: true } : {}),
  }

  dispatch(newProgramStartAction())
  try {
    // Output is shown as it arrives (a program compiled in the page streams it).
    await client.run(files, runOptions, (ev) => dispatch(newProgramWriteAction(ev)))
  } catch (e) {
    dispatch(newErrorAction(e instanceof Error ? e.message : String(e)))
  } finally {
    dispatch(newProgramFinishAction())
  }
}
