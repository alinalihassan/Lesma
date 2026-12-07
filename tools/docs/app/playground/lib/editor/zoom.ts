export const FONT_MIN = 8
export const FONT_MAX = 40

/** The editor's font size one step larger (`direction` 1) or smaller (-1), within bounds. */
export const stepFontSize = (current: number, direction: number): number =>
  Math.min(FONT_MAX, Math.max(FONT_MIN, Math.round(current) + Math.sign(direction)))

/** Scrolling this far with Ctrl/Cmd held is one step: a mouse wheel's notch, or a bit of a trackpad pinch. */
export const WHEEL_DELTA_PER_STEP = 40
