// The Ctrl F find bar over the reading area, after VS Code's find widget: type to find in the open
// chapter, Enter / Shift Enter (or F3 / Shift F3) step through the matches with wrap-around, Esc
// closes. Every match keeps a quiet steady fill and the current one a stronger fill
// (find-in-page.ts). PDF books find through pdf.js's find controller instead, across the document.
import { textIndex } from './anchors.ts';
import type { TextIndex } from './anchors.ts';
import { $ } from './bridge.ts';
import { SearchHighlights, findSpans, spanRange } from './find-in-page.ts';
import type { Span } from './find-in-page.ts';

export interface FindHost {
  /** The chapter document being read; null for PDF books, while loading, or on the closing page. */
  document(): Document | null;
  /** Paged chapters lay out horizontally (a page is a viewport width), scrolled ones vertically. */
  paged(): boolean;
  dark(): boolean;
  /** Brings the range into view; nothing moves when it is already shown. */
  reveal(range: Range): void;
  /** Page-turn copies hold the marks: they are made again after a change. */
  marksChanged(): void;
  /** PDF find through pdf.js, when the book is a PDF. */
  pdf(): PdfFind | null;
  /** Gives the keyboard back to the page after the bar closes. */
  focusPage(): void;
}

export interface PdfFind {
  findText(query: string, again: boolean, previous: boolean): void;
  clearSearch(): void;
  /** Match count as pdf.js finds them page by page; `pending` until every page is searched. */
  onFindCount?: (current: number, total: number, pending: boolean) => void;
}

export class FindBar {
  private host: FindHost;
  private bar = $('find-bar');
  private input = $<HTMLInputElement>('find-input');
  private count = $('find-count');
  private doc: Document | null = null;
  private index: TextIndex | null = null;
  private spans: Span[] = [];
  private ranges = new Map<number, Range>();
  private current = -1;
  private highlights: SearchHighlights | null = null;
  private timer: ReturnType<typeof setTimeout> | undefined;

  constructor(host: FindHost) {
    this.host = host;
    this.input.addEventListener('input', () => {
      clearTimeout(this.timer);
      // Short pause: long chapters are searched once per burst of typing.
      this.timer = setTimeout(() => { this.timer = undefined; this.run(true); }, 90);
    });
    this.input.addEventListener('keydown', event => {
      const key = event.key.toLowerCase();
      if (event.key === 'Enter' || event.key === 'F3') {
        event.preventDefault();
        this.step(event.shiftKey ? -1 : 1);
      } else if (event.key === 'Escape') {
        event.preventDefault();
        event.stopPropagation();
        this.close();
      } else if (event.ctrlKey && key === 'f' && !event.shiftKey) {
        event.preventDefault();
        this.input.select();
      } else return;
      event.stopPropagation();
    });
    $('find-prev').onclick = () => this.step(-1);
    $('find-next').onclick = () => this.step(1);
    $('find-close').onclick = () => this.close();
    // The buttons act without taking the caret out of the field.
    this.bar.addEventListener('pointerdown', event => {
      if ((event.target as Element).closest('button')) event.preventDefault();
    });
  }

  get isOpen(): boolean { return !this.bar.hidden; }

  /** Opens (or refocuses) the bar; `seed` replaces the query, as VS Code seeds from the selection. */
  open(seed = ''): void {
    const wasOpen = this.isOpen;
    this.bar.hidden = false;
    this.bar.dataset.format = this.host.pdf() ? 'pdf' : 'chapter';
    this.input.placeholder = this.host.pdf() ? '在文档中查找' : '在本节中查找';
    if (seed && seed !== this.input.value) {
      this.input.value = seed;
      this.run(true);
    } else if (!wasOpen) this.run(false);
    this.input.focus();
    this.input.select();
  }

  /** `returnFocus`: hand the keyboard back to the page (not when the book itself is closing). */
  close(returnFocus = true): void {
    if (!this.isOpen) return;
    clearTimeout(this.timer);
    this.timer = undefined;
    this.bar.hidden = true;
    this.clearMarks();
    this.host.pdf()?.clearSearch();
    if (returnFocus) this.host.focusPage();
  }

  /** A new chapter (or the PDF) is on show: find again there, without moving the page. */
  refresh(): void {
    if (this.isOpen) this.run(false);
  }

  /** The reading theme changed the paper: the fills follow it. */
  retheme(): void {
    const dark = this.host.dark();
    if (!this.highlights || this.highlights.dark === dark) return;
    this.highlights.setTheme(dark);
    this.host.marksChanged();
  }

  /** F3 and the arrows: the next or previous match, wrapping around the chapter. */
  step(direction: 1 | -1): void {
    if (!this.isOpen) return;
    // Enter right after typing finds the new text first: its first match is the next one.
    if (this.timer !== undefined) {
      clearTimeout(this.timer);
      this.timer = undefined;
      this.run(true);
      return;
    }
    const pdf = this.host.pdf();
    if (pdf) {
      if (this.input.value) pdf.findText(this.input.value, true, direction < 0);
      return;
    }
    if (this.doc !== this.host.document() || this.highlights?.doc !== this.doc) this.run(false);
    if (!this.spans.length) return;
    const shown = this.current >= 0 && this.visible(this.current);
    // After paging away from the current match, the next one is counted from the page on show.
    const from = shown ? this.current + direction : this.firstShown(direction);
    this.select((from + this.spans.length) % this.spans.length, true);
  }

  private run(reveal: boolean): void {
    const query = this.input.value;
    const pdf = this.host.pdf();
    if (pdf) {
      this.clearMarks();
      pdf.onFindCount = (current, total, pending) => this.showCount(current, total, pending);
      this.showCount(0, 0, Boolean(query));
      if (query) pdf.findText(query, false, false);
      else pdf.clearSearch();
      return;
    }
    const doc = this.host.document();
    if (doc !== this.doc || !this.highlights || this.highlights.doc !== doc) {
      this.highlights?.clear();
      this.doc = doc;
      this.highlights = doc ? new SearchHighlights(doc) : null;
      this.highlights?.setTheme(this.host.dark());
    }
    this.index = doc?.body ? textIndex(doc) : null;
    this.spans = this.index && query ? findSpans(this.index.text, query) : [];
    this.ranges.clear();
    this.current = -1;
    if (!this.spans.length) {
      this.highlights?.hide();
      this.host.marksChanged();
      this.showCount(0, 0);
      return;
    }
    this.select(this.firstShown(1), reveal);
  }

  private select(index: number, reveal: boolean): void {
    this.current = index;
    const all = this.spans.map((_, at) => this.range(at)).filter((range): range is Range => Boolean(range));
    const current = this.range(index);
    this.highlights?.show(all, current);
    if (reveal && current && !this.visible(index)) this.host.reveal(current);
    this.host.marksChanged();
    this.showCount(index + 1, this.spans.length);
  }

  private range(index: number): Range | null {
    let range = this.ranges.get(index);
    if (!range && this.doc && this.index) {
      range = spanRange(this.doc, this.index, this.spans[index]) ?? undefined;
      if (range) this.ranges.set(index, range);
    }
    return range ?? null;
  }

  /** Where a match lies against the view: -1 before it, 0 in it, 1 after it. */
  private side(index: number): number {
    const view = this.doc?.defaultView;
    const rect = this.range(index)?.getBoundingClientRect();
    if (!view || !rect) return 1;
    const paged = this.host.paged();
    const start = paged ? rect.left : rect.top, end = paged ? rect.right : rect.bottom;
    const size = paged ? view.innerWidth : view.innerHeight;
    if (end <= 0) return -1;
    if (start >= size) return 1;
    return 0;
  }

  private visible(index: number): boolean { return this.side(index) === 0; }

  /**
   * The first match on show or after it (direction 1), or the last one on show or before it (-1).
   * Matches are in reading order, so a binary search measures only a few of them.
   */
  private firstShown(direction: 1 | -1): number {
    let low = 0, high = this.spans.length - 1, found = this.spans.length;
    while (low <= high) {
      const middle = (low + high) >> 1;
      if (this.side(middle) < 0) low = middle + 1;
      else { found = middle; high = middle - 1; }
    }
    if (direction > 0) return found % this.spans.length;
    // The last match not after the view.
    low = 0; high = this.spans.length - 1; let last = -1;
    while (low <= high) {
      const middle = (low + high) >> 1;
      if (this.side(middle) > 0) high = middle - 1;
      else { last = middle; low = middle + 1; }
    }
    return last < 0 ? this.spans.length - 1 : last;
  }

  /** `pending`: pdf.js is still reading pages, so no count yet rather than "no results". */
  private showCount(current: number, total: number, pending = false): void {
    const query = this.input.value;
    this.bar.toggleAttribute('data-empty', Boolean(query) && !total && !pending);
    this.count.textContent = !query || (pending && !total) ? '' : total ? `${Math.max(1, current)} / ${total}`
      : this.host.pdf() ? '无结果' : '本节无结果';
  }

  private clearMarks(): void {
    this.highlights?.hide();
    this.spans = [];
    this.ranges.clear();
    this.current = -1;
    this.host.marksChanged();
  }
}
