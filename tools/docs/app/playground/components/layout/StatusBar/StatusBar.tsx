import React, { useCallback, useMemo } from 'react'
import { clsx } from 'clsx'
import { DiagnosticSeverity, type Diagnostic } from 'vscode-languageserver-protocol'
import { VscDebugAlt } from 'react-icons/vsc'
import { useDispatch, useSelector } from 'react-redux'
import { dispatchPanelLayoutChange, newUIStateChangeAction, type DispatchFn, type State } from '@/playground/store'

import { EllipsisText } from '@/playground/components/utils/EllipsisText'
import { StatusBarItem, StatusBarItemCounter } from '@/playground/components/layout/StatusBar/StatusBarItem'
import { VimStatusBarItem } from './VimStatusBarItem'
import { EditorZoomControls } from './EditorZoomControls'

import styles from './StatusBar.module.css'

interface StateProps {
  loading?: boolean
  running?: boolean
  lastError?: string | null
  markers?: Record<string, Diagnostic[] | null>
}

const countMarkers = (markers?: StateProps['markers']) => {
  if (!markers) {
    return {
      errors: 0,
      warnings: 0,
    }
  }

  return Object.values(markers)
    .filter((v) => v?.length)
    .map(getMarkerCounters)
    .reduce(
      (acc, { errors, warnings }) => ({
        errors: acc.errors + errors,
        warnings: acc.warnings + warnings,
      }),
      { errors: 0, warnings: 0 },
    )
}

const getMarkerCounters = (markers?: Diagnostic[] | null) => {
  let errors = 0
  let warnings = 0
  if (!markers?.length) {
    return { errors, warnings }
  }

  for (const marker of markers) {
    switch (marker.severity) {
      case DiagnosticSeverity.Warning:
        warnings++
        break
      case DiagnosticSeverity.Error:
        errors++
        break
      default:
        break
    }
  }

  return { errors, warnings }
}

const getStatusItem = ({ loading, running, lastError }: StateProps) => {
  if (loading) {
    return (
      <StatusBarItem icon="Build">
        <EllipsisText>Loading</EllipsisText>
      </StatusBarItem>
    )
  }

  if (running) {
    return (
      <StatusBarItem icon={VscDebugAlt}>
        <EllipsisText>Running program</EllipsisText>
      </StatusBarItem>
    )
  }

  if (lastError) {
    return (
      <StatusBarItem icon="NotExecuted" disabled>
        Build failed
      </StatusBarItem>
    )
  }
  return null
}

export const StatusBar: React.FC = () => {
  const dispatch = useDispatch<DispatchFn>()
  const status = useSelector(({ status }: State) => status)
  const snippetLoading = useSelector(({ workspace }: State) => workspace.snippet?.loading)
  const tabSize = useSelector(({ monaco }: State) => monaco.tabSize)
  const loading = Boolean(status?.loading || snippetLoading)
  const running = status?.running
  const lastError = status?.lastError
  const markers = status?.markers
  const cursorPosition = status?.cursorPosition
  const line = cursorPosition?.line ?? 1
  const column = cursorPosition?.column ?? 1

  const { warnings, errors } = useMemo(() => countMarkers(markers), [markers])

  const showProblemsPanel = useCallback(() => {
    dispatch(dispatchPanelLayoutChange({ collapsed: false }))
    dispatch(newUIStateChangeAction({ inspectorTab: 'problems' }))
    requestAnimationFrame(() => {
      document.querySelector('.InspectorPanel')?.scrollIntoView({ behavior: 'smooth', block: 'nearest' })
    })
  }, [dispatch])

  return (
    <>
      <div
        className={clsx(styles.StatusBar, {
          [styles['StatusBar--busy']]: loading || running,
        })}
      >
        <div className={styles['StatusBar__side-left']}>
          <StatusBarItem
            icon="ErrorBadge"
            button
            title="Problems: errors (click to open Problems panel)"
            onClick={errors > 0 ? showProblemsPanel : undefined}
            disabled={errors === 0}
          >
            <StatusBarItemCounter label="Error" value={errors} />
          </StatusBarItem>
          {warnings > 0 ? (
            <StatusBarItem
              icon="Warning"
              button
              title="Problems: warnings (click to open Problems panel)"
              onClick={showProblemsPanel}
            >
              <StatusBarItemCounter label="Warning" value={warnings} />
            </StatusBarItem>
          ) : null}
          <VimStatusBarItem />
          {getStatusItem({
            loading,
            running,
            lastError,
          })}
        </div>
        <div className={styles['StatusBar__side-right']}>
          <EditorZoomControls />
          <StatusBarItem>
            Ln {line}, Col {column}
          </StatusBarItem>
          <StatusBarItem mobileHidden>Tab Size: {tabSize}</StatusBarItem>
        </div>
      </div>
    </>
  )
}
