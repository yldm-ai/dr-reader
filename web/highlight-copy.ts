function pathTo(node: Node, root: Node): number[] | null {
  const path: number[] = [];
  while (node !== root) {
    const parent = node.parentNode;
    if (!parent) return null;
    path.unshift(Array.prototype.indexOf.call(parent.childNodes, node));
    node = parent;
  }
  return path;
}
function nodeAt(root: Node, path: number[]): Node | undefined {
  let node: Node | undefined = root;
  for (const index of path) node = node?.childNodes[index];
  return node;
}
/**
 * Serializing a document keeps its canvases but not their pixels: draws each source canvas into
 * the copy's canvas at the same position in document order. Chapters have none; the PDF turn stage
 * (pdf-view.ts) shows its pages as canvases. Same-origin frames, so the copy is not tainted.
 */
export function copyCanvases(source: Document, target: Document) {
  const from = source.querySelectorAll('canvas'), to = target.querySelectorAll('canvas');
  for (let index = 0; index < Math.min(from.length, to.length); index++) {
    const canvas = from[index], copy = to[index];
    if (!canvas.width || !canvas.height) continue;
    if (copy.width !== canvas.width) copy.width = canvas.width;
    if (copy.height !== canvas.height) copy.height = canvas.height;
    try { copy.getContext('2d')?.drawImage(canvas, 0, 0); } catch { /* A lost context leaves the copy blank. */ }
  }
}

/** Re-creates the live document's CSS highlights in a serialized copy of it. */
export function copyHighlights(source: Document, target: Document) {
  const from = source.defaultView?.CSS.highlights;
  const to = target.defaultView?.CSS.highlights;
  const HighlightClass = target.defaultView?.Highlight;
  if (!from || !to || !HighlightClass) return;
  for (const [name, highlight] of from) {
    const ranges: Range[] = [];
    for (const range of highlight) {
      const startPath = pathTo(range.startContainer, source.documentElement);
      const endPath = pathTo(range.endContainer, source.documentElement);
      if (!startPath || !endPath) continue;
      const start = nodeAt(target.documentElement, startPath), end = nodeAt(target.documentElement, endPath);
      if (!start || !end) continue;
      try {
        const clone = target.createRange();
        clone.setStart(start, range.startOffset); clone.setEnd(end, range.endOffset);
        ranges.push(clone);
      } catch { /* An EPUB parser repair may change a node path; keep the page usable. */ }
    }
    to.set(name, new HighlightClass(...ranges));
  }
}
