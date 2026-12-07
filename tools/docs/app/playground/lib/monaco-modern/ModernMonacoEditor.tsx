import React, { useCallback, useEffect, useRef, useState } from 'react'

import { initVimMode } from 'monaco-vim'

import { type DocumentState, type EditorPreferences, type MonacoEditorProps } from '@/playground/lib/editor/props'
import { CommandType, EventType } from '@/playground/lib/editor/types/events'
import { Syntax } from '@/playground/lib/editor/types/common'

import type { editor } from 'modern-monaco/editor-core'
import type { VimAdapterInstance } from 'monaco-vim'

import { stepFontSize, WHEEL_DELTA_PER_STEP } from '@/playground/lib/editor/zoom'

import { applyMonacoColorScheme, ensureMonaco, type MonacoApi } from './init-monaco'
import { LesmaMonacoLspBridge } from './lesma-lsp-bridge'
import { MonacoEditorRemote } from './remote'
import { workspaceFileUri } from './workspace-uri'

import classes from './ModernMonacoEditor.module.css'

function languageIdForPath(path: string): string {
  if (path.endsWith('.les')) {
    return 'lesma'
  }
  if (path.endsWith('.json')) {
    return 'json'
  }
  return 'plaintext'
}

function syntaxForPath(path: string): Syntax {
  if (path.endsWith('.les')) {
    return Syntax.Lesma
  }
  if (path.endsWith('.json')) {
    return Syntax.JSON
  }
  return Syntax.PlainText
}

function preferencesWithDefaults(p?: EditorPreferences): EditorPreferences {
  const base: EditorPreferences = {
    colorScheme: 'light',
    inputMode: 'default',
    tabSize: 4,
    fontSize: 14,
    fontFamily: 'Menlo, Monaco, "Courier New", monospace',
    showLineNumbers: true,
  }
  return { ...base, ...p }
}

/**
 * Playground code editor backed by [modern-monaco](https://github.com/esm-dev/modern-monaco) (Monaco + Shiki).
 */
export const ModernMonacoEditor: React.FC<MonacoEditorProps> = (props) => {
  const hostRef = useRef<HTMLDivElement>(null)
  /** Must gate document/LSP effects: they run before `ensureMonaco()` resolves on first paint. */
  const [monacoReady, setMonacoReady] = useState(false)
  const monacoRef = useRef<MonacoApi | null>(null)
  const editorRef = useRef<editor.IStandaloneCodeEditor | null>(null)
  const remoteRef = useRef<MonacoEditorRemote | null>(null)
  const lspRef = useRef<LesmaMonacoLspBridge | null>(null)
  const openPathRef = useRef<string | null>(null)
  const vimAdapterRef = useRef<VimAdapterInstance | null>(null)
  const propsRef = useRef(props)
  propsRef.current = props

  const disposeLsp = useCallback(() => {
    lspRef.current?.dispose()
    lspRef.current = null
  }, [])

  useEffect(() => {
    const host = hostRef.current
    if (!host) {
      return
    }

    // Ctrl/Cmd+scroll (and a trackpad pinch, which the browser reports as one) zooms the editor
    // instead of the page.
    let wheelDelta = 0
    // The size last asked for: the next step starts from it even before the new size comes back
    // through the props (a fast scroll sends several events at once).
    let requestedSize: number | null = null
    let requestedSizeTimer: ReturnType<typeof setTimeout> | undefined
    const onWheel = (event: WheelEvent) => {
      if (!(event.ctrlKey || event.metaKey) || event.deltaY === 0) {
        return
      }
      event.preventDefault()
      event.stopPropagation()
      wheelDelta += event.deltaMode === WheelEvent.DOM_DELTA_PIXEL ? event.deltaY : event.deltaY * WHEEL_DELTA_PER_STEP
      if (Math.abs(wheelDelta) < WHEEL_DELTA_PER_STEP) {
        return
      }
      const direction = wheelDelta < 0 ? 1 : -1
      wheelDelta = 0
      const current = requestedSize ?? preferencesWithDefaults(propsRef.current.preferences).fontSize
      const newSize = stepFontSize(current, direction)
      const remote = remoteRef.current
      if (newSize !== current && remote) {
        requestedSize = newSize
        clearTimeout(requestedSizeTimer)
        requestedSizeTimer = setTimeout(() => {
          requestedSize = null
        }, 500)
        propsRef.current.onCommand?.({ type: CommandType.EditorZoom, newSize }, remote)
      }
    }
    host.addEventListener('wheel', onWheel, { capture: true, passive: false })

    let cancelled = false
    // Monaco styles its widgets through the `monaco-editor` class (the theme's colors too).
    const overflowLayer = document.createElement('div')
    overflowLayer.className = `monaco-editor ${classes.gpgMonacoOverflowLayer}`
    document.body.appendChild(overflowLayer)

    void ensureMonaco().then((monaco) => {
      if (cancelled) {
        return
      }
      monacoRef.current = monaco

      const remote = new MonacoEditorRemote(monaco, () => editorRef.current)
      remoteRef.current = remote

      const ed = monaco.editor.create(host, {
        automaticLayout: true,
        model: null,
        minimap: { enabled: true },
        scrollBeyondLastLine: false,
        wordWrap: 'on',
        inlayHints: { enabled: 'on' },
        // Hovers, completion and signature help are laid out against the window and live in a
        // layer of their own above the page (`overflowLayer`): on the first lines they open over
        // the tab bar and the toolbar instead of being cut off by them.
        fixedOverflowWidgets: true,
        overflowWidgetsDomNode: overflowLayer,
        'semanticHighlighting.enabled': true,
      })
      editorRef.current = ed
      if (!cancelled) {
        setMonacoReady(true)
        requestAnimationFrame(() => {
          ed.layout()
        })
      }

      propsRef.current.onMount?.(remote)

      const prefs = preferencesWithDefaults(propsRef.current.preferences)
      applyMonacoColorScheme(monaco, prefs.colorScheme)
      ed.updateOptions({
        readOnly: Boolean(propsRef.current.readonly),
        tabSize: prefs.tabSize,
        insertSpaces: true,
        fontFamily: prefs.fontFamily,
        fontSize: prefs.fontSize,
        fontLigatures: prefs.fontLigatures ? 'on' : 'off',
        lineNumbers: prefs.inputMode === 'vim' && prefs.vimUseRelativeLineNumbers ? 'relative' : 'on',
        inlayHints: { enabled: 'on' },
        'semanticHighlighting.enabled': true,
      })

      ed.onDidChangeCursorPosition(() => {
        const p = propsRef.current
        const pos = ed.getPosition()
        if (!pos) {
          return
        }
        p.onEvent?.({
          type: EventType.CursorPositionChanged,
          position: { line: pos.lineNumber, column: pos.column },
        })
      })

      ed.onDidChangeModelContent(() => {
        const p = propsRef.current
        const model = ed.getModel()
        const path = openPathRef.current
        if (!model || !path) {
          return
        }
        const doc: DocumentState = {
          path,
          language: syntaxForPath(path),
          text: model.getValue(),
        }
        p.onChange?.(doc)
      })

      ed.onDidChangeModel(() => {
        lspRef.current?.onActiveModelChanged()
      })

      // The toolbar's commands, from the keyboard: Ctrl/Cmd+Enter runs, Ctrl/Cmd+S shares (instead
      // of saving the page). Format Document, Shift+Alt+F, is Monaco's own once the language
      // server provides formatting.
      const sendCommand = (type: CommandType.Run | CommandType.Share) => {
        const model = ed.getModel()
        const path = openPathRef.current
        const remote = remoteRef.current
        if (model && path && remote) {
          propsRef.current.onCommand?.(
            { type, doc: { path, language: syntaxForPath(path), text: model.getValue() } },
            remote,
          )
        }
      }
      ed.addAction({
        id: 'lesma.run',
        label: 'Run Program',
        keybindings: [monaco.KeyMod.CtrlCmd | monaco.KeyCode.Enter],
        contextMenuGroupId: 'navigation',
        contextMenuOrder: 0,
        run: () => sendCommand(CommandType.Run),
      })
      ed.addAction({
        id: 'lesma.share',
        label: 'Share a Link to This Code',
        keybindings: [monaco.KeyMod.CtrlCmd | monaco.KeyCode.KeyS],
        run: () => sendCommand(CommandType.Share),
      })
    })

    return () => {
      cancelled = true
      host.removeEventListener('wheel', onWheel, { capture: true })
      clearTimeout(requestedSizeTimer)
      setMonacoReady(false)
      disposeLsp()
      vimAdapterRef.current?.dispose()
      vimAdapterRef.current = null
      propsRef.current.onUnmount?.()
      editorRef.current?.dispose()
      editorRef.current = null
      overflowLayer.remove()
      monacoRef.current = null
      remoteRef.current = null
      openPathRef.current = null
    }
  }, [disposeLsp])

  /* Workspace reset: drop virtual files + LSP (content reloads on next open). */
  useEffect(() => {
    const monaco = monacoRef.current
    if (!monaco) {
      return
    }
    disposeLsp()
    for (const m of monaco.editor.getModels()) {
      if (m.uri.toString().startsWith('file:///workspace/')) {
        m.dispose()
      }
    }
    openPathRef.current = null
    editorRef.current?.setModel(null)
  }, [props.workspaceKey, disposeLsp])

  /* Theme / chrome */
  useEffect(() => {
    const monaco = monacoRef.current
    const ed = editorRef.current
    if (!monaco || !ed || !monacoReady) {
      return
    }
    const prefs = preferencesWithDefaults(props.preferences)
    applyMonacoColorScheme(monaco, prefs.colorScheme)
    ed.updateOptions({
      readOnly: Boolean(props.readonly),
      tabSize: prefs.tabSize,
      insertSpaces: true,
      fontFamily: prefs.fontFamily,
      fontSize: prefs.fontSize,
      fontLigatures: prefs.fontLigatures ? 'on' : 'off',
      lineNumbers: prefs.inputMode === 'vim' && prefs.vimUseRelativeLineNumbers ? 'relative' : 'on',
      inlayHints: { enabled: 'on' },
      'semanticHighlighting.enabled': true,
    })
    ed.layout()
  }, [props.preferences, props.readonly, monacoReady])

  /* Vim keybindings (monaco-vim); status UI uses Redux via VimModeChanged / InputModeChanged. */
  useEffect(() => {
    const ed = editorRef.current
    if (!ed || !monacoReady) {
      return
    }

    const inputMode = preferencesWithDefaults(propsRef.current.preferences).inputMode

    if (inputMode !== 'vim') {
      if (vimAdapterRef.current) {
        vimAdapterRef.current.dispose()
        vimAdapterRef.current = null
        propsRef.current.onEvent?.({ type: EventType.InputModeChanged, mode: 'default', prevMode: 'vim' })
      }
      return
    }

    if (vimAdapterRef.current) {
      return
    }

    /* monaco-vim types against `monaco-editor`; modern-monaco provides a compatible editor instance. */
    const vim = initVimMode(ed as never, null)
    const onVimModeChange = (ev: { mode: string; subMode?: string }) => {
      propsRef.current.onEvent?.({
        type: EventType.VimModeChanged,
        mode: ev.mode,
        subMode: ev.subMode,
      })
    }
    vim.on('vim-mode-change', onVimModeChange)
    vimAdapterRef.current = vim

    propsRef.current.onEvent?.({
      type: EventType.InputModeChanged,
      mode: 'vim',
      prevMode: 'default',
    })

    return () => {
      if (vimAdapterRef.current !== vim) {
        return
      }
      vim.dispose()
      vimAdapterRef.current = null
      propsRef.current.onEvent?.({ type: EventType.InputModeChanged, mode: 'default', prevMode: 'vim' })
    }
  }, [monacoReady, preferencesWithDefaults(props.preferences).inputMode])

  /**
   * Open document + LSP: drive only from path / workspace generation.
   * Do not depend on `content` here — Redux updates content every keystroke and would reconnect LSP each time.
   */
  useEffect(() => {
    const monaco = monacoRef.current
    const ed = editorRef.current
    if (!monaco || !ed || !monacoReady) {
      return
    }

    const doc = props.value
    if (!doc) {
      disposeLsp()
      ed.setModel(null)
      openPathRef.current = null
      return
    }

    const { path, content } = doc
    const uri = monaco.Uri.parse(workspaceFileUri(path))
    const lang = languageIdForPath(path)

    const prevPath = openPathRef.current
    const pathChanged = prevPath !== path

    let model = monaco.editor.getModel(uri)
    if (!model) {
      model = monaco.editor.createModel(content, lang, uri)
    } else if (pathChanged && model.getValue() !== content) {
      model.setValue(content)
    }

    ed.setModel(model)
    openPathRef.current = path

    disposeLsp()
    if (path.endsWith('.les')) {
      const bridge = new LesmaMonacoLspBridge(
        monaco,
        () => ed.getModel(),
        () => propsRef.current.files ?? {},
        (workspacePath, diagnostics) => {
          propsRef.current.onDiagnostics?.(workspacePath, diagnostics)
        },
      )
      lspRef.current = bridge
      bridge.start()
      bridge.onActiveModelChanged()
    }

    ed.focus()
    requestAnimationFrame(() => {
      ed.layout()
    })
  }, [props.value?.path, props.workspaceKey, disposeLsp, monacoReady])

  const prefs = preferencesWithDefaults(props.preferences)

  return (
    <div
      ref={hostRef}
      className={classes.gpgMonacoHost}
      data-theme={prefs.colorScheme}
      data-font-ligatures={prefs.fontLigatures ? 'true' : 'false'}
    />
  )
}
