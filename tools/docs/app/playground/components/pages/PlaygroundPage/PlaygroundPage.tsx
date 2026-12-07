import React, { lazy, useEffect, useLayoutEffect, useRef } from 'react'
import { useDispatch } from 'react-redux'

import { sharedCodeInHash } from '@/playground/services/share'
import { dispatchInitWorkspace, dispatchLoadSharedWorkspace } from '@/playground/store/workspace/dispatchers/snippet'
import { Header } from '@/playground/components/layout/Header/Header'
import { StatusBar } from '@/playground/components/layout/StatusBar/StatusBar'

import styles from './PlaygroundPage.module.css'
import { SuspenseBoundary } from '@/playground/components/elements/misc/SuspenseBoundary/SuspenseBoundary'

const LazyPlaygroundContent = lazy(async () => await import('./PlaygroundContainer'))

export const PlaygroundPage: React.FC = () => {
  const dispatch = useDispatch()
  const containerRef = useRef<HTMLDivElement>(null)
  useLayoutEffect(() => {
    dispatch(dispatchInitWorkspace())
  }, [dispatch])

  // A shared link pasted into the address bar of an open playground.
  useEffect(() => {
    const onHashChange = () => {
      const shared = sharedCodeInHash(location.hash)
      if (shared) {
        dispatch(dispatchLoadSharedWorkspace(shared))
      }
    }
    window.addEventListener('hashchange', onHashChange)
    return () => window.removeEventListener('hashchange', onHashChange)
  }, [dispatch])

  return (
    <div ref={containerRef} className={styles.Playground}>
      <Header />
      <SuspenseBoundary errorLabel="Failed to load workspace" preloaderText="Loading workspace...">
        <LazyPlaygroundContent parentRef={containerRef} />
      </SuspenseBoundary>
      <StatusBar />
    </div>
  )
}
