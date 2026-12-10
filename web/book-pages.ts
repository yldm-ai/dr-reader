/**
 * Whole-book page position. Paginating every chapter would mean laying out the whole book
 * again after each typography or window change, so chapters the reader has opened use their
 * exact page count under the current layout and the rest are estimated from their text length.
 */

/** Visible text characters of a chapter document, without markup, scripts, styles or spaces. */
export function chapterTextLength(html: string): number {
  return html
    .replace(/<(script|style)\b[\s\S]*?<\/\1>/gi, '')
    .replace(/<[^>]+>/g, '')
    .replace(/&(#\d+|#x[0-9a-f]+|[a-z]+);/gi, 'x')
    .replace(/\s+/g, '').length;
}

/**
 * Whole-book reading fraction with chapters weighted by their reading length (the engine's
 * book_progress, after calibre's read_book/iframe.pyj calculate_progress_frac): the weights
 * before the chapter plus its weight times the position, over all weights. A cover or copyright
 * file then weighs about a page instead of a whole chapter. Without weights for every chapter
 * (PDF pages, or before book.stats answers), each chapter counts the same.
 */
export function bookProgress(chars: readonly (number | undefined)[] | undefined, count: number,
  chapter: number, ratio: number): number {
  const equal = (chapter + ratio) / Math.max(1, count);
  if (!chars || chars.length < count) return equal;
  let before = 0, total = 0;
  for (let index = 0; index < count; index++) {
    const length = chars[index];
    if (length === undefined) return equal;
    if (index < chapter) before += length;
    total += length;
  }
  return total > 0 ? (before + (chars[chapter] ?? 0) * ratio) / total : equal;
}

/** The footer percentage: 100 % is kept for the end of the book, so content shows at most 99 %. */
export function progressLabel(progress: number): string {
  return `${progress >= 1 ? 100 : Math.min(99, Math.round(progress * 100))}%`;
}

/** The chapter and in-chapter ratio at a whole-book fraction: the inverse of bookProgress. */
export function progressPosition(chars: readonly (number | undefined)[] | undefined, count: number,
  fraction: number): { chapter: number; ratio: number } {
  fraction = Math.min(1, Math.max(0, fraction));
  const equal = () => {
    const value = fraction * count, chapter = Math.min(count, Math.floor(value));
    return { chapter, ratio: Math.min(1, value - chapter) };
  };
  if (!chars || chars.length < count) return equal();
  let total = 0;
  for (let index = 0; index < count; index++) {
    if (chars[index] === undefined) return equal();
    total += chars[index]!;
  }
  if (total <= 0) return equal();
  if (fraction >= 1) return { chapter: count, ratio: 0 };
  const target = fraction * total;
  let before = 0;
  for (let index = 0; index < count; index++) {
    const length = chars[index]!;
    if (length > 0 && target < before + length) return { chapter: index, ratio: (target - before) / length };
    before += length;
  }
  return { chapter: count - 1, ratio: 1 };
}

export interface BookPagesInput {
  /** Text length per chapter; undefined until that chapter has been read. */
  chars: (number | undefined)[];
  /** Exact page counts measured under the current layout, by chapter index. */
  exact: Map<number, number>;
  chapter: number;
  /** Zero-based page within the current chapter. */
  page: number;
  /** Characters per page derived from the page geometry, used before any chapter is measured. */
  fallbackPerPage: number;
}

export function bookPages({ chars, exact, chapter, page, fallbackPerPage }: BookPagesInput):
  { current: number; total: number; estimated: boolean } | null {
  if (!chars.length || chars.some(value => value === undefined)) return null;
  // Measured chapters of two or more pages give the density; covers and title pages would skew it.
  let measuredChars = 0, measuredPages = 0;
  for (const [index, pages] of exact) {
    const length = chars[index] ?? 0;
    if (pages >= 2 && length > 0) { measuredChars += length; measuredPages += pages; }
  }
  const perPage = Math.max(1, measuredPages ? measuredChars / measuredPages : fallbackPerPage);
  let total = 0, before = 0, estimated = false;
  chars.forEach((length, index) => {
    const known = exact.get(index);
    if (known === undefined) estimated = true;
    const pages = known ?? Math.max(1, Math.ceil((length ?? 0) / perPage));
    if (index < chapter) before += pages;
    total += pages;
  });
  return { current: Math.min(total, before + page + 1), total, estimated };
}
