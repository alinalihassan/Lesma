import client from '@/playground/services/api/singleton'
import type { DispatchFn, StateProvider } from '@/playground/store/helpers'
import { newProgramFinishAction, newProgramStartAction, newProgramWriteAction } from '@/playground/store/actions/build'
import { newErrorAction } from '@/playground/store/actions/ui'

import type { Dispatcher } from './utils'

/**
 * Compiles and runs the current workspace in the page (see `LocalClient`).
 */
export const runFileDispatcher: Dispatcher = async (dispatch: DispatchFn, getState: StateProvider) => {
  const { workspace, settings } = getState()
  const { files } = workspace
  if (!files) {
    return
  }

  const debug: string[] = []
  if (settings.compilerDebugLexer) debug.push('lexer')
  if (settings.compilerDebugAst) debug.push('ast')
  if (settings.compilerDebugIr) debug.push('ir')

  const runOptions =
    debug.length > 0 || settings.compilerTimer
      ? {
          ...(debug.length > 0 ? { debug } : {}),
          ...(settings.compilerTimer ? { timer: true as const } : {}),
        }
      : undefined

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
