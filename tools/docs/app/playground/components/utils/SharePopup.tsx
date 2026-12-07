import React, { useEffect, useRef, useState } from 'react'
import { DirectionalHint, TeachingBubble, TextField, type ITextField } from '@fluentui/react'

interface Props {
  url?: string | null
  /** A CSS selector for the button the popup points at. */
  target: string
  onDismiss: () => void
}

const copyText = async (text: string, field: ITextField | null): Promise<boolean> => {
  try {
    await navigator.clipboard.writeText(text)
    return true
  } catch {
    // No clipboard permission (Safari, once the click that made the link is over): select it instead.
    field?.focus()
    field?.select()
    return false
  }
}

/** What Share made: the link, copied to the clipboard where the browser allows it. */
export const SharePopup: React.FC<Props> = ({ url, target, onDismiss }) => {
  const field = useRef<ITextField>(null)
  const [copied, setCopied] = useState(false)

  useEffect(() => {
    setCopied(false)
    if (url) {
      void copyText(url, field.current).then(setCopied)
    }
  }, [url])

  if (!url) {
    return null
  }

  return (
    <TeachingBubble
      target={target}
      calloutProps={{
        directionalHint: DirectionalHint.bottomLeftEdge,
        // Monaco takes focus and scrolls, which would close the popup at once.
        preventDismissOnLostFocus: true,
        preventDismissOnScroll: true,
      }}
      isWide
      hasCloseButton
      headline={copied ? 'Link copied' : 'Share this code'}
      onDismiss={onDismiss}
      primaryButtonProps={{
        children: copied ? 'Copied' : 'Copy link',
        onClick: () => {
          void copyText(url, field.current).then(setCopied)
        },
      }}
    >
      <p style={{ marginTop: 0 }}>
        The link holds the code itself: anyone who opens it gets this workspace, and nothing is uploaded.
      </p>
      <TextField
        componentRef={field}
        readOnly
        value={url}
        ariaLabel="Link to this code"
        onFocus={(e) => e.currentTarget.select()}
      />
    </TeachingBubble>
  )
}
