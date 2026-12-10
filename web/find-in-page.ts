// Find in the open chapter (Ctrl F) and the landing flash after a whole-book search (Ctrl Shift F).
// Modelled on VS Code's find widget (microsoft/vscode, MIT: editor/contrib/find): every match gets a
// quiet fill, the current one a stronger steady fill; nothing blinks while finding. Only a jump from
// the book-wide results flashes its match, so the eye finds it on the new page.
//
// Marks are CSS Custom Highlights in the chapter frame, as annotations are (annotations.ts): they
// change no DOM, survive reflow, and page-turn copies repaint them (highlight-copy.ts). The flash is
// styled through an adopted stylesheet, which serializing the document leaves out, so a copy made
// mid-flash shows the page without it rather than a frozen frame of it.
import type { TextIndex } from './anchors.ts';

export interface Span { start: number; end: number }

/** Where a book-wide result sits: its match index in the chapter and the text before it. */
export interface SearchHit { query: string; occurrence?: number; before?: string }

/**
 * Lower-cases for matching, character by character so every offset (UTF-16) stays in place: a
 * character whose lower case is longer (e.g. "İ") is kept as it is, in text and query alike.
 * Per character also keeps context-free: a whole-string lower case turns a final Σ into ς.
 */
function folded(text: string): string {
  let result = '';
  for (const char of text) {
    const low = char.toLowerCase();
    result += low.length === char.length ? low : char;
  }
  return result;
}

/** Every non-overlapping match of `query` in `text`, ignoring case. */
export function findSpans(text: string, query: string, limit = 5000): Span[] {
  if (!query) return [];
  const haystack = folded(text), needle = folded(query);
  const spans: Span[] = [];
  for (let at = haystack.indexOf(needle); at >= 0 && spans.length < limit; at = haystack.indexOf(needle, at + needle.length))
    spans.push({ start: at, end: at + needle.length });
  return spans;
}

const squeeze = (text: string) => folded(text.replace(/\s+/g, ''));

/**
 * The match a book-wide result means. The engine's search text breaks blocks with newlines and keeps
 * the source whitespace, so the rendered text is compared without whitespace: the match whose
 * preceding text shares the longest tail with the result's wins; ties go to the nearest occurrence.
 */
export function pickSpan(text: string, spans: readonly Span[], hit: SearchHit): number {
  if (!spans.length) return -1;
  const before = squeeze(hit.before ?? '');
  const wanted = Math.min(spans.length - 1, Math.max(0, hit.occurrence ?? 0));
  let best = wanted, bestScore = -1;
  spans.forEach((span, index) => {
    let score = 0;
    if (before) {
      const lead = squeeze(text.slice(Math.max(0, span.start - before.length * 3 - 40), span.start));
      while (score < before.length && score < lead.length && lead[lead.length - 1 - score] === before[before.length - 1 - score]) score++;
    }
    if (score > bestScore || (score === bestScore && Math.abs(index - wanted) < Math.abs(best - wanted))) {
      best = index; bestScore = score;
    }
  });
  return best;
}

/** Ranges for spans of a text index, made lazily: a long chapter can hold thousands of matches. */
export function spanRange(doc: Document, index: TextIndex, span: Span): Range | null {
  // Binary search: the node holding the span's first and last characters.
  const nodeAt = (offset: number, end: boolean) => {
    let low = 0, high = index.nodes.length - 1;
    while (low <= high) {
      const middle = (low + high) >> 1, node = index.nodes[middle];
      if (end ? node.end < offset : node.end <= offset) low = middle + 1;
      else if (end ? node.start >= offset : node.start > offset) high = middle - 1;
      else return node;
    }
    return undefined;
  };
  const first = nodeAt(span.start, false), last = nodeAt(span.end, true);
  if (!first || !last) return null;
  try {
    const range = doc.createRange();
    range.setStart(first.node, span.start - first.start);
    range.setEnd(last.node, span.end - last.start);
    return range;
  } catch { return null; }
}

type Rgb = [number, number, number];
/** One warm amber for every paper, distinct from the yellow default annotation fill. */
function amber(dark: boolean): { rgb: Rgb; all: number; current: number; flash: number } {
  // The flash peaks lighter than the Ctrl F current fill: it draws the eye by moving, not by weight.
  return dark ? { rgb: [255, 176, 72], all: .2, current: .42, flash: .36 }
    : { rgb: [255, 146, 28], all: .2, current: .44, flash: .4 };
}
const rgba = ([r, g, b]: Rgb, alpha: number) => `rgba(${r}, ${g}, ${b}, ${alpha.toFixed(3)})`;

/** Highlight names; search paints above annotations (priority), so a found word inside a mark still shows. */
const ALL = 'dr-search-all', CURRENT = 'dr-search-current', FLASH = 'dr-search-flash';
const STYLE_ID = 'dr-search-style';

/**
 * The flash: three slow breaths, about 1.2 s apart (a quick blink reads as an alarm), that settle
 * into a steady mark held long enough to read, then fade out unhurried. Values are the share of
 * the flash colour's alpha over time (ms), eased with a cosine between keys.
 */
const FLASH_KEYS: [number, number][] = [
  [0, 0], [500, 1], [1100, .3], [1700, 1], [2300, .3], [2900, 1], [4600, .7], [5800, 0],
];
export const FLASH_DURATION = FLASH_KEYS.at(-1)![0];
export function flashLevel(time: number): number {
  if (time <= 0) return 0;
  for (let index = 1; index < FLASH_KEYS.length; index++) {
    const [t1, v1] = FLASH_KEYS[index];
    if (time > t1) continue;
    const [t0, v0] = FLASH_KEYS[index - 1];
    const ease = .5 - Math.cos(Math.PI * (time - t0) / (t1 - t0)) / 2;
    return v0 + (v1 - v0) * ease;
  }
  return 0;
}

export class SearchHighlights {
  readonly doc: Document;
  private flashSheet: CSSStyleSheet | null = null;
  private flashFrame = 0;
  private flashTimer: ReturnType<typeof setTimeout> | undefined;
  /** The paper the fills are made for (setTheme). */
  dark = false;

  constructor(doc: Document) { this.doc = doc; }

  private get view() { return this.doc.defaultView as (Window & typeof globalThis) | null; }

  /** Paper brightness decides the amber's strength; call again when the reading theme changes. */
  setTheme(dark: boolean): void {
    this.dark = dark;
    const style = this.doc.getElementById(STYLE_ID);
    if (style) style.textContent = this.css();
  }

  private css(): string {
    const { rgb, all, current } = amber(this.dark);
    return `::highlight(${ALL}){background-color:${rgba(rgb, all)}}\n::highlight(${CURRENT}){background-color:${rgba(rgb, current)}}`;
  }

  /** Every match and the current one; the steady marks of Ctrl F. */
  show(all: Range[], current: Range | null): void {
    const view = this.view;
    if (!view?.CSS?.highlights || !view.Highlight) return;
    let style = this.doc.getElementById(STYLE_ID);
    if (!style) {
      style = this.doc.createElement('style');
      style.id = STYLE_ID;
      this.doc.head.append(style);
    }
    const css = this.css();
    if (style.textContent !== css) style.textContent = css;
    const others = new view.Highlight(...all.filter(range => range !== current));
    others.priority = 10;
    view.CSS.highlights.set(ALL, others);
    const focus = new view.Highlight(...(current ? [current] : []));
    focus.priority = 11;
    view.CSS.highlights.set(CURRENT, focus);
  }

  /** Removes the steady marks; a running flash finishes on its own. */
  hide(): void {
    this.view?.CSS?.highlights?.delete(ALL);
    this.view?.CSS?.highlights?.delete(CURRENT);
    this.doc.getElementById(STYLE_ID)?.remove();
  }

  /** Pulses `range`, then fades it out. Without animations it holds still for a while instead. */
  flash(range: Range, animate: boolean): Promise<void> {
    this.stopFlash();
    const view = this.view;
    if (!view?.CSS?.highlights || !view.Highlight) return Promise.resolve();
    const highlight = new view.Highlight(range);
    highlight.priority = 12;
    view.CSS.highlights.set(FLASH, highlight);
    const sheet = this.flashSheet ??= this.adoptSheet();
    const { rgb, flash } = amber(this.dark);
    const paint = (level: number) => sheet?.replaceSync(`::highlight(${FLASH}){background-color:${rgba(rgb, flash * level)}}`);
    return new Promise(resolve => {
      const done = () => { this.stopFlash(); resolve(); };
      if (!animate) {
        paint(.85);
        this.flashTimer = setTimeout(done, 3000);
        return;
      }
      const start = view.performance.now();
      const step = () => {
        const time = view.performance.now() - start;
        if (time >= FLASH_DURATION) { done(); return; }
        paint(flashLevel(time));
        this.flashFrame = view.requestAnimationFrame(step);
      };
      paint(0);
      this.flashFrame = view.requestAnimationFrame(step);
      // Background windows throttle frames; the mark must still go away.
      this.flashTimer = setTimeout(done, FLASH_DURATION + 1500);
    });
  }

  stopFlash(): void {
    this.view?.cancelAnimationFrame(this.flashFrame);
    clearTimeout(this.flashTimer);
    this.flashFrame = 0;
    this.view?.CSS?.highlights?.delete(FLASH);
    this.flashSheet?.replaceSync('');
  }

  /** A stylesheet the document uses but does not serialize (see the note at the top). */
  private adoptSheet(): CSSStyleSheet | null {
    const view = this.view;
    try {
      const sheet = new view!.CSSStyleSheet();
      this.doc.adoptedStyleSheets = [...this.doc.adoptedStyleSheets, sheet];
      return sheet;
    } catch { return null; }
  }

  clear(): void {
    this.stopFlash();
    this.hide();
  }
}
