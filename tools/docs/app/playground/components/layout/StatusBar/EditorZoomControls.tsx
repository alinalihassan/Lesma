import React from 'react'
import { useDispatch, useSelector } from 'react-redux'
import { VscAdd, VscRemove } from 'react-icons/vsc'

import { defaultEditorPreferences } from '@/playground/lib/editor/props'
import { FONT_MAX, FONT_MIN, stepFontSize } from '@/playground/lib/editor/zoom'
import { defaultMonacoSettings } from '@/playground/services/config/monaco'
import { newMonacoParamsChangeDispatcher, type State } from '@/playground/store'

import { StatusBarItem } from './StatusBarItem'
import styles from './EditorZoomControls.module.css'

/** The editor's font size, with buttons to change it (Ctrl/Cmd+scroll in the editor does too). */
export const EditorZoomControls: React.FC = () => {
  const dispatch = useDispatch()
  const fontSize = useSelector(({ monaco }: State) => monaco.fontSize ?? defaultEditorPreferences.fontSize)
  const defaultSize = defaultMonacoSettings.fontSize ?? defaultEditorPreferences.fontSize
  const setFontSize = (size: number) => {
    dispatch(newMonacoParamsChangeDispatcher({ fontSize: size }))
  }

  return (
    <div className={styles.controls} role="group" aria-label="Editor zoom">
      <StatusBarItem
        button
        icon={VscRemove}
        iconOnly
        title="Zoom out (Ctrl/Cmd+scroll in the editor)"
        aria-label="Zoom out editor"
        disabled={fontSize <= FONT_MIN}
        onClick={() => setFontSize(stepFontSize(fontSize, -1))}
      />
      <StatusBarItem
        button
        title={`Reset the editor's font size to ${defaultSize} px`}
        aria-label={`Reset the editor's font size to ${defaultSize} px`}
        onClick={() => setFontSize(defaultSize)}
      >
        {fontSize} px
      </StatusBarItem>
      <StatusBarItem
        button
        icon={VscAdd}
        iconOnly
        title="Zoom in (Ctrl/Cmd+scroll in the editor)"
        aria-label="Zoom in editor"
        disabled={fontSize >= FONT_MAX}
        onClick={() => setFontSize(stepFontSize(fontSize, 1))}
      />
    </div>
  )
}
