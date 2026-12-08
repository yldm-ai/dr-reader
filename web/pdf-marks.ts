// Highlights, underlines and notes on PDF pages.
//
// A PDF annotation is stored like an EPUB one (engine/src/annotations.cpp): `chapter` is the page
// index, `href` is "page-N", and start/end are UTF-16 offsets into the page's text as pdf.js's text
// layer holds it. That text is defined here, once: the layer's text nodes in document order, with
// each <br> pdf.js adds after an end-of-line item (TextLayer #appendText, hasEOL) counted as "\n".
// It is the text of getTextContent({ includeMarkedContent: true, disableNormalization: true }), the
// parameters PDFViewer's TextLayerBuilder uses, so it does not depend on zoom, layout or the find
// controller splitting spans. Quotes with prefix and suffix re-anchor a mark if offsets drift
// (anchors.ts locateQuote), as for EPUB chapters.
//
// The transparent text layer sits over the rendered canvas, so marks cannot be text backgrounds
// there: they are blocks in their own layer between canvas and text, blended with `multiply` so
// the printed glyphs stay dark, the way pdf.js's own highlight editor draws over a page
// (pdf.js web/annotation_editor_layer_builder.css, .highlightEditor; drawn independently here).
import { locateQuote } from './anchors.ts';
import { paint } from './highlight-colors.ts';
import { fluentGlyph } from './icons.ts';
import { materialPaths } from './material-icons.ts';
import type { Annotation, TextAnchor } from './types.ts';

export interface PageTextEntry { node: Text | HTMLBRElement; start: number; end: number }
export interface PageTextIndex { entries: PageTextEntry[]; text: string }
/** One page's part of a selection: a passage can run over a page break, or across a spread. */
export interface PageAnchor { page: number; anchor: Required<TextAnchor> }
/** A box in page coordinates, as fractions of the page's width and height. */
export interface Box { left: number; top: number; right: number; bottom: number; ink?: number }

const QUOTE_LIMIT = 16000, CONTEXT = 32;

/** The page index (0-based) an element of the viewer belongs to, or -1. */
export function pageOf(node: Node | null): number {
  const element = node instanceof Element ? node : node?.parentElement;
  const page = element?.closest<HTMLElement>('.page[data-page-number]');
  return page ? Number(page.dataset.pageNumber) - 1 : -1;
}

export function pageTextIndex(layer: Element): PageTextIndex {
  const entries: PageTextEntry[] = [];
  let text = '';
  const walker = layer.ownerDocument.createTreeWalker(layer, NodeFilter.SHOW_TEXT | NodeFilter.SHOW_ELEMENT, {
    acceptNode(node) {
      if (node.nodeType === Node.TEXT_NODE) return NodeFilter.FILTER_ACCEPT;
      // pdf.js's selection helper holds no page text; line ends are entries of their own.
      if ((node as Element).classList.contains('endOfContent')) return NodeFilter.FILTER_REJECT;
      return node.nodeName === 'BR' ? NodeFilter.FILTER_ACCEPT : NodeFilter.FILTER_SKIP;
    },
  });
  for (let node = walker.nextNode(); node; node = walker.nextNode()) {
    const length = node.nodeName === 'BR' ? 1 : (node as Text).length;
    if (!length) continue;
    entries.push({ node: node as Text | HTMLBRElement, start: text.length, end: text.length + length });
    text += node.nodeName === 'BR' ? '\n' : (node as Text).data;
  }
  return { entries, text };
}

/** The text offset of a boundary point inside (or around) the indexed layer. */
export function offsetAt(index: PageTextIndex, container: Node, offset: number): number {
  if (container.nodeType === Node.TEXT_NODE) {
    const entry = index.entries.find(item => item.node === container);
    if (entry) return entry.start + Math.min(offset, entry.end - entry.start);
  }
  const point = container.ownerDocument!.createRange();
  point.setStart(container, offset);
  // Every entry starting before the point lies wholly before it (the point is not inside a text node).
  let result = 0;
  for (const entry of index.entries) {
    if (point.comparePoint(entry.node, 0) < 0) result = entry.end;
    else break;
  }
  return result;
}

export function rangeFromOffsets(index: PageTextIndex, start: number, end: number): Range | null {
  const first = index.entries.find(entry => entry.end > start);
  const last = index.entries.find(entry => entry.end >= end && entry.start < end);
  if (!first || !last || end <= start) return null;
  const range = first.node.ownerDocument!.createRange();
  if (first.node.nodeName === 'BR') range.setStartAfter(first.node);
  else range.setStart(first.node, Math.max(0, start - first.start));
  if (last.node.nodeName === 'BR') range.setEndBefore(last.node);
  else range.setEnd(last.node, end - last.start);
  return range.collapsed ? null : range;
}

/** Anchors for one page's text between two offsets, trimmed of surrounding white space. */
export function anchorFor(index: PageTextIndex, start: number, end: number): Required<TextAnchor> | null {
  const { text } = index;
  while (start < end && /\s/.test(text[start])) start++;
  while (end > start && /\s/.test(text[end - 1])) end--;
  if (end <= start || end - start > QUOTE_LIMIT) return null;
  return {
    start, end, quote: text.slice(start, end),
    prefix: text.slice(Math.max(0, start - CONTEXT), start),
    suffix: text.slice(end, end + CONTEXT),
  };
}

/**
 * The selection's text, page by page: each page whose text layer the range crosses gets the part
 * inside it. Pages without a text layer (scans, or not rendered yet) have nothing to anchor.
 */
export function pageAnchors(root: Element, range: Range): PageAnchor[] {
  const parts: PageAnchor[] = [];
  for (const layer of root.querySelectorAll<HTMLElement>('.page[data-page-number] .textLayer')) {
    if (!range.intersectsNode(layer)) continue;
    const page = pageOf(layer);
    const index = pageTextIndex(layer);
    if (!index.text) continue;
    const inside = (node: Node) => layer.contains(node);
    const start = inside(range.startContainer) ? offsetAt(index, range.startContainer, range.startOffset) : 0;
    const end = inside(range.endContainer) ? offsetAt(index, range.endContainer, range.endOffset) : index.text.length;
    const anchor = anchorFor(index, start, end);
    if (anchor && page >= 0) parts.push({ page, anchor });
  }
  return parts;
}

/** Where an annotation lies in a rendered page's text layer, if its passage is still found there. */
export function locate(index: PageTextIndex, annotation: Partial<TextAnchor>): Range | null {
  const found = locateQuote(index.text, annotation);
  return found ? rangeFromOffsets(index, found.start, found.end) : null;
}

/**
 * Line boxes covering a range, relative to `frame`. Text nodes are measured one by one (a range's
 * own rects also include whole selected elements), then glyph boxes on one line are merged, so
 * overlapping blocks do not darken each other under `multiply`.
 */
export function lineBoxes(range: Range, frame: DOMRect): Box[] {
  const rects: Box[] = [];
  const doc = range.startContainer.ownerDocument!;
  const walker = doc.createTreeWalker(range.commonAncestorContainer, NodeFilter.SHOW_TEXT);
  const nodes: Text[] = range.commonAncestorContainer.nodeType === Node.TEXT_NODE ? [range.commonAncestorContainer as Text] : [];
  for (let node = walker.nextNode(); node; node = walker.nextNode()) if (range.intersectsNode(node)) nodes.push(node as Text);
  for (const node of nodes) {
    const part = doc.createRange();
    part.setStart(node, node === range.startContainer ? range.startOffset : 0);
    part.setEnd(node, node === range.endContainer ? range.endOffset : node.length);
    if (part.collapsed) continue;
    // A text rect spans the fallback font's whole content area (for CJK fonts often ~1.3em, reaching
    // into the next line), while pdf.js sizes each span to 1em from the PDF font's ascent: baseline
    // minus ascent to baseline plus descent (TextLayer #appendText, `.textLayer { line-height: 1 }`).
    // The span's box is therefore the glyphs' real band; clamp the rect to it vertically.
    const element = node.parentElement;
    const span = element?.getBoundingClientRect();
    const below = element && span && span.height >= .5 ? inkBottom(element, part.toString()) : null;
    for (const rect of part.getClientRects()) {
      if (rect.width < .5 || rect.height < .5) continue;
      let top = rect.top, bottom = rect.bottom;
      if (span && span.height >= .5) {
        const clampedTop = Math.max(top, span.top), clampedBottom = Math.min(bottom, span.bottom);
        if (clampedBottom - clampedTop >= .5) { top = clampedTop; bottom = clampedBottom; }
      }
      // `below` is a fraction of pdf.js's span box (its baseline is placed in that box), not of the
      // text rect, whose height depends on the fallback face the characters happen to use.
      const ink = below === null || !span ? bottom : Math.min(span.bottom, span.top + below * span.height);
      rects.push({ left: rect.left - frame.left, top: top - frame.top, right: rect.right - frame.left, bottom: bottom - frame.top, ink: ink - frame.top });
    }
  }
  return mergeLines(rects);
}

let measurer: CanvasRenderingContext2D | null = null;
const inkCache = new Map<string, number>();

/**
 * Where a span's glyphs end, as a fraction of the span's height from its top. pdf.js puts the
 * baseline at ascent / (ascent + descent) of the span's font family's font box, measured on a
 * canvas (TextLayer #getAscent); the glyphs then reach the text's ink descent below it. Both are
 * measured the same way here, so an underline can sit just under the characters instead of at the
 * font box's bottom (which for CJK fonts leaves a visible gap). Null when the canvas cannot say.
 */
function inkBottom(span: HTMLElement, text: string): number | null {
  const style = getComputedStyle(span);
  // The language pdf.js measured with (pdf-view.ts sets it on the container; empty means none).
  const tagged = span.closest<HTMLElement>('[lang]'), lang = tagged?.lang ?? '';
  const key = `${style.fontFamily}\u0000${style.fontStyle}\u0000${style.fontWeight}\u0000${lang}\u0000${text}`;
  const cached = inkCache.get(key);
  if (cached !== undefined) return Number.isNaN(cached) ? null : cached;
  measurer ??= document.createElement('canvas').getContext('2d');
  let result = NaN;
  if (measurer) {
    const size = 100;
    const context = measurer as CanvasRenderingContext2D & { lang?: string };
    context.font = `${style.fontStyle} ${style.fontWeight} ${size}px ${style.fontFamily}`;
    // The baseline comes from the font box pdf.js used, so it is measured in pdf.js's language.
    context.lang = tagged ? lang : 'inherit';
    const font = context.measureText('');
    const ascent = font.fontBoundingBoxAscent, descent = Math.abs(font.fontBoundingBoxDescent);
    // How far the printed glyphs reach below it is a property of the book's own fonts, which the
    // generic fallback only approximates. The app's language (zh-CN) picks the CJK face whose
    // shapes match the printed characters; it was checked to leave the 1px default gap on real books.
    context.lang = document.documentElement.lang || 'inherit';
    const ink = context.measureText(text.trim() || text).actualBoundingBoxDescent;
    if (ascent > 0 && Number.isFinite(ink)) result = Math.min(1, Math.max(0, (ascent + Math.max(0, ink)) / (ascent + descent)));
  }
  if (inkCache.size > 2000) inkCache.clear();
  inkCache.set(key, result);
  return Number.isNaN(result) ? null : result;
}

export function mergeLines(rects: Box[]): Box[] {
  const lines: Box[] = [];
  for (const rect of [...rects].sort((a, b) => a.top - b.top || a.left - b.left)) {
    const height = rect.bottom - rect.top;
    const line = lines.find(item => {
      const overlap = Math.min(item.bottom, rect.bottom) - Math.max(item.top, rect.top);
      const gap = Math.max(item.left, rect.left) - Math.min(item.right, rect.right);
      return overlap > .5 * Math.min(height, item.bottom - item.top) && gap < .8 * Math.max(height, item.bottom - item.top);
    });
    if (!line) { lines.push({ ...rect }); continue; }
    line.left = Math.min(line.left, rect.left); line.right = Math.max(line.right, rect.right);
    line.top = Math.min(line.top, rect.top); line.bottom = Math.max(line.bottom, rect.bottom);
    if (rect.ink !== undefined) line.ink = Math.max(line.ink ?? rect.ink, rect.ink);
  }
  return lines;
}

/** Content of a note tip: the system's tip glyph, else the bundled Material Symbols bubble. */
function tipElement(id: string, ink: string): HTMLElement {
  const tip = document.createElement('span');
  tip.className = 'dr-pdf-note-tip';
  tip.dataset.id = id;
  tip.style.color = ink;
  const glyph = fluentGlyph('tip');
  if (glyph) {
    tip.textContent = String.fromCodePoint(glyph.code);
    tip.style.fontFamily = glyph.font === 'mdl2' ? '"Segoe MDL2 Assets"' : glyph.font === 'fluent' ? '"Segoe Fluent Icons"' : '"Segoe Fluent Icons","Segoe MDL2 Assets"';
  } else {
    const svg = `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 -960 960 960"><path d="${materialPaths.chat_bubble}"/></svg>`;
    tip.classList.add('dr-pdf-note-tip-svg');
    tip.style.setProperty('--tip-mask', `url("data:image/svg+xml,${encodeURIComponent(svg)}")`);
  }
  return tip;
}

/** The marks one rendered page shows; ranges are kept for menus, note previews and focusing. */
export interface PageMarks { layer: HTMLElement; ranges: Map<string, Range> }

/**
 * Draws a page's annotations into its marks layer (created between the canvas and the text
 * layer). Positions are fractions of the page, so zooming the page keeps them in place.
 */
export function paintPage(page: HTMLElement, annotations: readonly Annotation[]): PageMarks | null {
  const textLayer = page.querySelector<HTMLElement>('.textLayer');
  let layer = page.querySelector<HTMLElement>(':scope > .dr-pdf-marks');
  if (!textLayer || !annotations.length) { layer?.remove(); return null; }
  if (!layer) {
    layer = document.createElement('div');
    layer.className = 'dr-pdf-marks';
    layer.setAttribute('aria-hidden', 'true');
  }
  if (layer.nextElementSibling !== textLayer) textLayer.before(layer);
  const frame = page.getBoundingClientRect();
  const index = pageTextIndex(textLayer);
  const ranges = new Map<string, Range>();
  const blocks: HTMLElement[] = [];
  const percent = (value: number, size: number) => `${(100 * value / size).toFixed(4)}%`;
  for (const annotation of annotations) {
    const range = locate(index, annotation);
    if (!range) continue;
    ranges.set(annotation.id, range);
    const boxes = lineBoxes(range, frame);
    if (!boxes.length || !frame.width || !frame.height) continue;
    // Pages are not recoloured with the theme: marks use the light-paper colours on the page's white.
    const colors = paint(annotation.color, '#ffffff', false);
    // A note without a mark keeps invisible blocks, so its passage still finds the note on hover and click.
    for (const box of boxes) {
      const block = document.createElement('div');
      block.className = annotation.style === 'underline' ? 'dr-pdf-mark dr-pdf-underline'
        : annotation.style === 'note' ? 'dr-pdf-mark dr-pdf-hit' : 'dr-pdf-mark';
      block.dataset.id = annotation.id;
      block.style.left = percent(box.left, frame.width);
      block.style.width = percent(box.right - box.left, frame.width);
      if (annotation.style === 'underline') {
        // Just under the glyphs (the stylesheet's margin adds the --pdf-underline-gap setting), not at the font box's bottom.
        block.style.top = percent(box.ink ?? box.bottom, frame.height);
        block.dataset.lineTop = String(box.top / frame.height);
        block.style.background = colors.ink;
      } else {
        block.style.top = percent(box.top, frame.height);
        block.style.height = percent(box.bottom - box.top, frame.height);
        if (annotation.style !== 'note') block.style.background = colors.fill;
      }
      blocks.push(block);
    }
    if (annotation.note) {
      // At the passage's end, like the chapter frame's tips (annotations.ts placeTips).
      const end = boxes.reduce((last, box) => box.bottom > last.bottom + 1 || (Math.abs(box.bottom - last.bottom) <= 1 && box.right > last.right) ? box : last);
      const tip = tipElement(annotation.id, colors.ink);
      tip.style.left = percent(end.right, frame.width);
      tip.style.top = percent(end.top, frame.height);
      blocks.push(tip);
    }
  }
  layer.replaceChildren(...blocks);
  return { layer, ranges };
}
