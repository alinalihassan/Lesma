import type { DispatchFn, StateProvider } from '@/playground/store/helpers'
import { getSnippetFromSource, type SnippetSource } from '@/playground/services/examples/client'
import { decodeSharedCode, shareUrl, sharedCodeInHash } from '@/playground/services/share'
import { syncOpenDocumentDispatcher } from '@/playground/store/dispatchers/editor'
import { newUIStateChangeAction } from '@/playground/store/actions/ui'
import { newAddNotificationAction, newRemoveNotificationAction } from '@/playground/store/notifications/actions'
import { NotificationType } from '@/playground/store/notifications/state'
import { NotificationIDs } from '@/playground/store/notifications/predefined'
import { type SnippetLoadPayload, WorkspaceAction } from '../actions'
import { loadWorkspaceState } from '../config'
import { getDefaultWorkspaceState } from '../state'

let snippetFromSourceSeq = 0
let snippetFromSourceAbort: AbortController | null = null

/** The workspace's id while it is one a link opened (as an example's is its directory). */
const SHARED_SNIPPET_ID = 'shared'

/** Drops a shared link's code from the address bar once the page shows something else. */
const forgetSharedLink = () => {
  if (sharedCodeInHash(location.hash)) {
    history.replaceState(history.state, '', `${location.pathname}${location.search}`)
  }
}

/**
 * Opens the workspace a shared link holds (`#code=...`, see services/share.ts). Like an example,
 * it is not autosaved over the workspace the user had. Returns false if the link is damaged.
 */
export const dispatchLoadSharedWorkspace = (encoded: string) => async (dispatch: DispatchFn) => {
  ++snippetFromSourceSeq
  snippetFromSourceAbort?.abort()
  try {
    const files = await decodeSharedCode(encoded)
    dispatch<SnippetLoadPayload>({
      type: WorkspaceAction.SNIPPET_LOAD_FINISH,
      payload: { id: SHARED_SNIPPET_ID, error: null, files },
    })
    return true
  } catch (err) {
    forgetSharedLink()
    dispatch(
      newAddNotificationAction({
        id: 'SharedLinkError',
        type: NotificationType.Error,
        title: 'Could not open the shared code',
        description: err instanceof Error ? err.message : String(err),
        canDismiss: true,
      }),
    )
    return false
  }
}

/**
 * Dispatch snippet load from a predefined source (static example files).
 */
export const dispatchLoadSnippetFromSource = (source: SnippetSource) => async (dispatch: DispatchFn) => {
  const seq = ++snippetFromSourceSeq
  snippetFromSourceAbort?.abort()
  forgetSharedLink()
  snippetFromSourceAbort = new AbortController()
  const { signal } = snippetFromSourceAbort

  dispatch(newRemoveNotificationAction(NotificationIDs.SnippetLoadClear))
  dispatch({
    type: WorkspaceAction.SNIPPET_LOAD_START,
    payload: source.basePath,
  })

  try {
    const files = await getSnippetFromSource(source, signal)
    if (seq !== snippetFromSourceSeq) {
      return
    }
    dispatch<SnippetLoadPayload>({
      type: WorkspaceAction.SNIPPET_LOAD_FINISH,
      payload: {
        id: source.basePath,
        error: null,
        files,
      },
    })
  } catch (err: any) {
    if (seq !== snippetFromSourceSeq) {
      return
    }
    const message = err instanceof Error ? err.message : String(err)
    if (err?.name === 'AbortError') {
      return
    }
    dispatch<SnippetLoadPayload>({
      type: WorkspaceAction.SNIPPET_LOAD_FINISH,
      payload: {
        id: source.basePath,
        error: message,
      },
    })
  }
}

/** Makes a link to the workspace (Share): its popup shows it from `ui.shareUrl`. */
export const dispatchShareWorkspace = () => async (dispatch: DispatchFn, getState: StateProvider) => {
  syncOpenDocumentDispatcher(dispatch, getState)
  const { files } = getState().workspace
  if (!files || Object.keys(files).length === 0) {
    return
  }
  try {
    dispatch(newUIStateChangeAction({ shareUrl: await shareUrl(files) }))
  } catch (err) {
    dispatch(
      newAddNotificationAction({
        id: 'ShareError',
        type: NotificationType.Error,
        title: 'Could not make a link',
        description: err instanceof Error ? err.message : String(err),
        canDismiss: true,
      }),
    )
  }
}

/**
 * Initial workspace: a shared link's code, else the autosaved state (if enabled) or the default example.
 */
export const dispatchInitWorkspace = () => async (dispatch: DispatchFn, getState: StateProvider) => {
  const shared = sharedCodeInHash(location.hash)
  if (shared && (await dispatchLoadSharedWorkspace(shared)(dispatch))) {
    return
  }

  const {
    settings: { autoSave },
    workspace: { snippet },
  } = getState()

  const shouldAutosave = autoSave && !snippet?.id
  let payload = getDefaultWorkspaceState()
  if (shouldAutosave) {
    try {
      payload = loadWorkspaceState()
    } catch (err) {
      console.warn('playground: failed to load autosaved workspace', err)
    }
  }
  dispatch({
    type: WorkspaceAction.WORKSPACE_IMPORT,
    payload,
  })
}
