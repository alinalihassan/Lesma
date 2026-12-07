import React, { useCallback, useState } from 'react'
import { CommandBar, type ICommandBarItemProps, useTheme } from '@fluentui/react'
import { useDispatch, useSelector } from 'react-redux'

import type { Snippet } from '@/playground/services/examples/client'
import { ConnectedSettingsModal, type SettingsChanges } from '@/playground/components/features/settings/SettingsModal'
import { ExamplesModal } from '@/playground/components/features/examples/ExamplesModal/ExamplesModal'
import { dispatchTerminalSettingsChange } from '@/playground/store/terminal/dispatchers'
import { SharePopup } from '@/playground/components/utils/SharePopup'
import { dispatchLoadSnippetFromSource, dispatchShareWorkspace } from '@/playground/store/workspace/dispatchers/snippet'
import {
  newMonacoParamsChangeDispatcher,
  newSettingsChangeDispatcher,
  newUIStateChangeAction,
  formatFileDispatcher,
  runFileDispatcher,
  type Dispatcher,
  type State,
} from '@/playground/store'
import { getActiveEditor } from '@/playground/lib/editor/active-editor'

import { isEmbeddedInParentFrame } from '@/playground/utils/embedding'

import './Header.css'

const isMac = typeof navigator !== 'undefined' && /Mac|iPhone|iPad/.test(navigator.userAgent)
const RUN_SHORTCUT = isMac ? '⌘Enter' : 'Ctrl+Enter'
const FORMAT_SHORTCUT = isMac ? '⇧⌥F' : 'Shift+Alt+F'
const SHARE_SHORTCUT = isMac ? '⌘S' : 'Ctrl+S'
/** The Share button's class, which its popup points at. */
const SHARE_BUTTON_CLASS = 'header__share'

export const Header: React.FC = () => {
  const dispatch = useDispatch()
  const theme = useTheme()
  const [showSettings, setShowSettings] = useState(false)
  const [showExamples, setShowExamples] = useState(false)

  const isDisabled = useSelector(({ status }: State) => Boolean(status?.loading || status?.running))
  const workspaceGeneration = useSelector((s: State) => s.workspace.generation)
  const release = useSelector((s: State) => s.settings.release)
  const sharedUrl = useSelector((s: State) => s.ui?.shareUrl)
  const canFormat = useSelector((s: State) => Boolean(s.workspace.selectedFile?.endsWith('.les')))
  const commandBarStateKey = isDisabled ? 'disabled' : 'enabled'

  const applySettingsChanges = useCallback(
    (changes: SettingsChanges) => {
      if (changes.monaco) {
        dispatch(newMonacoParamsChangeDispatcher(changes.monaco))
      }

      if (changes.settings) {
        dispatch(newSettingsChangeDispatcher(changes.settings))
      }

      if (changes.terminal) {
        dispatch(dispatchTerminalSettingsChange(changes.terminal))
      }
    },
    [dispatch],
  )

  const onSettingsDismiss = useCallback(() => {
    setShowSettings(false)
  }, [])

  const onSnippetSelected = useCallback(
    (snippet: Snippet) => {
      setShowExamples(false)
      if (snippet.source) {
        dispatch(dispatchLoadSnippetFromSource(snippet.source))
      }
    },
    [dispatch],
  )

  const menuItems: ICommandBarItemProps[] = [
    {
      key: 'run',
      cacheKey: `run-${commandBarStateKey}`,
      text: 'Run',
      ariaLabel: `Run program (${RUN_SHORTCUT})`,
      title: `Run program (${RUN_SHORTCUT})`,
      iconProps: { iconName: 'IoMdPlay' },
      disabled: isDisabled,
      buttonStyles: {
        icon: {
          color: theme.palette.green,
        },
      },
      onClick: () => {
        dispatch(runFileDispatcher)
      },
    },
    {
      key: 'format',
      cacheKey: `format-${commandBarStateKey}-${canFormat}`,
      text: 'Format',
      ariaLabel: `Format with lesma fmt (${FORMAT_SHORTCUT})`,
      title: `Format with lesma fmt (${FORMAT_SHORTCUT})`,
      iconProps: { iconName: 'Code' },
      disabled: isDisabled || !canFormat,
      onClick: () => {
        dispatch(async (...args: Parameters<Dispatcher>) => {
          await formatFileDispatcher(...args)
          getActiveEditor()?.focus()
        })
      },
    },
    {
      key: 'share',
      cacheKey: `share-${commandBarStateKey}`,
      text: 'Share',
      className: SHARE_BUTTON_CLASS,
      ariaLabel: `Share a link to this code (${SHARE_SHORTCUT})`,
      title: `Share a link to this code (${SHARE_SHORTCUT})`,
      iconProps: { iconName: 'Share' },
      disabled: isDisabled,
      onClick: () => {
        dispatch(dispatchShareWorkspace())
      },
    },
    {
      key: 'explore',
      cacheKey: `explore-${commandBarStateKey}`,
      text: 'Examples',
      iconProps: {
        iconName: 'TestExploreSolid',
      },
      disabled: isDisabled,
      onClick: () => {
        setShowExamples(true)
      },
    },
    {
      key: 'settings',
      cacheKey: `settings-${commandBarStateKey}`,
      text: 'Settings',
      ariaLabel: 'Settings',
      iconProps: { iconName: 'Settings' },
      disabled: isDisabled,
      onClick: () => {
        setShowSettings(true)
      },
    },
  ]

  const setRelease = (value: boolean) => {
    dispatch(newSettingsChangeDispatcher({ release: value }))
  }
  const farItems: ICommandBarItemProps[] = [
    {
      key: 'profile',
      cacheKey: `profile-${commandBarStateKey}-${release}`,
      text: release ? 'Release' : 'Debug',
      ariaLabel: `Build profile: ${release ? 'release' : 'debug'}`,
      title: 'Build profile',
      iconProps: { iconName: release ? 'Rocket' : 'Bug' },
      disabled: isDisabled,
      subMenuProps: {
        items: [
          {
            key: 'debug',
            text: 'Debug',
            secondaryText: 'Compiles fastest',
            canCheck: true,
            checked: !release,
            onClick: () => setRelease(false),
          },
          {
            key: 'release',
            text: 'Release',
            secondaryText: 'Optimized, --release',
            canCheck: true,
            checked: release,
            onClick: () => setRelease(true),
          },
        ],
      },
    },
  ]

  const embedded = isEmbeddedInParentFrame()

  return (
    <header
      className="header"
      style={{
        backgroundColor: theme.palette.white,
        ...(embedded ? { position: 'relative' as const, top: 0 } : {}),
      }}
    >
      <CommandBar
        key={`pg-cmd-${workspaceGeneration}-${commandBarStateKey}-${release}`}
        className="header__commandBar"
        // Fluent insets the bar (24px on the left): Run lines up with the file tabs instead.
        styles={{ root: { padding: 0 } }}
        items={menuItems}
        farItems={farItems}
        ariaLabel="CodeEditor menu"
      />
      <SharePopup
        url={sharedUrl}
        target={`.${SHARE_BUTTON_CLASS}`}
        onDismiss={() => dispatch(newUIStateChangeAction({ shareUrl: null }))}
      />
      <ConnectedSettingsModal
        onApplyChanges={applySettingsChanges}
        onDismiss={onSettingsDismiss}
        isOpen={showSettings}
      />
      <ExamplesModal
        isOpen={showExamples}
        onDismiss={() => setShowExamples(false)}
        onSelect={(s) => onSnippetSelected(s)}
      />
    </header>
  )
}
