/**
 * A third-party stylesheet confined to one part of the page. pdf.js's pdf_viewer.css is written
 * for a page of its own: it styles `.sidebar`, `dialog` and `button.hasPopupMenu` and sets
 * `color-scheme: light dark` on :root. Loaded as is, with the first PDF, it restyled the library's
 * `.sidebar` (a white or dark box instead of the theme's colours) until the app restarted.
 *
 * Inside `@scope (root)` every rule only matches within `root`, without changing its specificity;
 * the sheet's :root variables move to the scope root, whose colour scheme stays the app's.
 */
export function scopeStylesheet(css: string, root: string): string {
  const body = css.replace(/^\s*@charset[^;]*;/i, '').replace(/:root\b/g, ':scope');
  return `@scope (${root}) {\n${body}\n:scope { color-scheme: inherit; }\n}\n`;
}

/** Adds a scoped stylesheet once; `id` names its <style> element. */
export function installScopedStylesheet(id: string, css: string, root: string): void {
  if (document.getElementById(id)) return;
  const style = document.createElement('style');
  style.id = id;
  style.textContent = scopeStylesheet(css, root);
  document.head.append(style);
}
