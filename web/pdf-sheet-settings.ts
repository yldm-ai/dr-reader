// 阅读设置 → 本书页面尺寸: the open PDF's page sheet (pdf-sheet.ts). Shown for PDFs only; every
// change is the book's own, saved with it and applied by reopening the pages where they are.
import { SelectControl } from './select-control.ts';
import { ColorPicker } from './color-picker.ts';
import { DEFAULT_SHEET, mmFromPoints, pointsFromMm, sheetSetting, sizeLabel } from './pdf-sheet.ts';
import type { PageSize } from './pdf-sheet.ts';
import type { PdfSheet } from './types.ts';

/** Fill colours offered first; any other comes from the colour picker. */
const FILLS: readonly (readonly [color: string, name: string])[] = [
  ['#ffffff', '白色'], ['#f4ecd8', '米黄'], ['#e6e6e6', '浅灰'], ['#000000', '黑色'],
];
/** PDF's own page size limits, 36 to 14 400 points, in whole millimetres. */
const MIN_MM = 13, MAX_MM = 5080;
const CUSTOM = 'custom';

export const pdfSheetSection = `<section id="pdf-sheet-settings" hidden><h3>本书页面尺寸</h3>`
  + `<label class="setting-row checkbox-row"><span>统一页面尺寸<small>每页放在同样大小的纸面上居中：不够的地方补色，多出的部分裁掉。只对这本 PDF 生效</small></span><input id="pdf-sheet-enabled" type="checkbox"></label>`
  + `<div class="setting-row select-row"><span id="pdf-sheet-size-label">页面尺寸</span><select id="pdf-sheet-size" aria-labelledby="pdf-sheet-size-label"></select></div>`
  + `<div id="pdf-sheet-custom" class="setting-row pdf-sheet-custom" hidden><span id="pdf-sheet-custom-label">自定义尺寸</span><span class="pdf-sheet-dimensions" role="group" aria-labelledby="pdf-sheet-custom-label">`
  + `<input id="pdf-sheet-width" class="range-number" type="number" min="${MIN_MM}" max="${MAX_MM}" step="1" aria-label="宽度（毫米）"><span class="pdf-sheet-times" aria-hidden="true">×</span>`
  + `<input id="pdf-sheet-height" class="range-number" type="number" min="${MIN_MM}" max="${MAX_MM}" step="1" aria-label="高度（毫米）"><span class="range-unit">mm</span></span></div>`
  + `<div class="setting-row pdf-sheet-color-row"><span id="pdf-sheet-color-label">补齐颜色</span><div class="pdf-sheet-colors" role="radiogroup" aria-labelledby="pdf-sheet-color-label">`
  + FILLS.map(([color, name]) => `<button type="button" class="pdf-sheet-swatch" role="radio" aria-checked="false" data-sheet-color="${color}" title="${name}" aria-label="${name}" style="background-color:${color}"></button>`).join('')
  + `<button type="button" id="pdf-sheet-color" class="pdf-sheet-swatch pdf-sheet-pick" role="radio" aria-checked="false" title="其他颜色" aria-label="其他颜色"></button></div></div>`
  + `<p class="setting-note">默认使用本书最大的页面尺寸。扫描版每页大小略有不同时，统一后翻页不再忽大忽小。</p></section>`;

export class PdfSheetSettings {
  /** A change the reader saves with the book and applies. */
  onChange?: (sheet: PdfSheet) => void;
  private sizes: PageSize[] = [];
  private setting: PdfSheet = DEFAULT_SHEET;
  /** 自定义 picked, before its size has been entered. */
  private custom = false;
  private sizeControl?: SelectControl;
  private picker?: ColorPicker;

  private element<T extends HTMLElement>(id: string): T { return document.getElementById(id) as T; }

  /** Shows the section for a PDF: its page sizes, largest first, and its saved setting. */
  show(sizes: readonly PageSize[], saved: Partial<PdfSheet> | undefined): void {
    if (!this.element('pdf-sheet-settings')) return;
    this.bind();
    this.sizes = [...sizes];
    this.setting = sheetSetting(saved);
    this.custom = false;
    this.element('pdf-sheet-settings').hidden = false;
    this.render();
  }

  hide(): void {
    const section = this.element('pdf-sheet-settings');
    if (section) section.hidden = true;
  }

  private bind(): void {
    if (this.sizeControl) return;
    this.sizeControl = new SelectControl(this.element<HTMLSelectElement>('pdf-sheet-size'));
    this.element<HTMLInputElement>('pdf-sheet-enabled').onchange = event =>
      this.commit({ enabled: (event.target as HTMLInputElement).checked });
    this.element<HTMLSelectElement>('pdf-sheet-size').addEventListener('change', event => {
      const value = (event.target as HTMLSelectElement).value;
      if (value === CUSTOM) {
        // The fields start at the sheet in use; the size changes once one is entered.
        this.custom = true;
        this.render();
        this.element<HTMLInputElement>('pdf-sheet-width').focus();
        return;
      }
      this.custom = false;
      const index = Number(value);
      // The largest stays "the largest", should the book's pages be read differently later.
      this.commit({ size: index === 0 ? null : { width: this.sizes[index].width, height: this.sizes[index].height } });
    });
    for (const id of ['pdf-sheet-width', 'pdf-sheet-height'])
      this.element<HTMLInputElement>(id).addEventListener('change', () => this.commitCustom());
    for (const swatch of document.querySelectorAll<HTMLButtonElement>('[data-sheet-color]'))
      swatch.onclick = () => this.commit({ color: swatch.dataset.sheetColor! });
    // Any other colour, in the reader's own picker (as for highlight colours).
    const pick = this.element<HTMLButtonElement>('pdf-sheet-color');
    pick.onclick = () => {
      this.picker ??= new ColorPicker();
      this.picker.open(pick, this.setting.color, color => this.commit({ color: color.toLowerCase() }));
    };
  }

  private commitCustom(): void {
    const width = this.element<HTMLInputElement>('pdf-sheet-width'), height = this.element<HTMLInputElement>('pdf-sheet-height');
    const value = (field: HTMLInputElement) => {
      const mm = Math.round(Number(field.value));
      return Number.isFinite(mm) && field.value !== '' ? Math.min(MAX_MM, Math.max(MIN_MM, mm)) : null;
    };
    const w = value(width), h = value(height);
    if (w === null || h === null) return;
    width.value = String(w);
    height.value = String(h);
    this.custom = true;
    this.commit({ size: { width: Math.round(pointsFromMm(w) * 100) / 100, height: Math.round(pointsFromMm(h) * 100) / 100 } });
  }

  private commit(patch: Partial<PdfSheet>): void {
    this.setting = { ...this.setting, ...patch };
    this.render();
    this.onChange?.(this.setting);
  }

  /** The listed size a saved one is (within half a point), or -1. */
  private listed(size: PdfSheet['size']): number {
    if (!size) return 0;
    return this.sizes.findIndex(item => Math.abs(item.width - size.width) < .5 && Math.abs(item.height - size.height) < .5);
  }

  private render(): void {
    const { enabled, size, color } = this.setting;
    const listed = this.listed(size);
    const custom = this.custom || listed < 0;
    const select = this.element<HTMLSelectElement>('pdf-sheet-size');
    this.sizeControl!.setChoices([
      ...this.sizes.map((item, index) => ({ value: String(index), label: `${sizeLabel(item)} · ${item.pages} 页${index === 0 ? '（最大）' : ''}` })),
      { value: CUSTOM, label: '自定义…' },
    ]);
    select.value = custom ? CUSTOM : String(listed);
    this.sizeControl!.sync();
    this.element<HTMLInputElement>('pdf-sheet-enabled').checked = enabled;
    this.sizeControl!.button.disabled = !enabled;
    this.element('pdf-sheet-custom').hidden = !custom;
    const shown = size ?? this.sizes[0];
    for (const [id, points] of [['pdf-sheet-width', shown?.width], ['pdf-sheet-height', shown?.height]] as const) {
      const field = this.element<HTMLInputElement>(id);
      field.disabled = !enabled;
      if (document.activeElement !== field && points) field.value = String(Math.round(mmFromPoints(points)));
    }
    let preset = false;
    for (const swatch of document.querySelectorAll<HTMLButtonElement>('[data-sheet-color]')) {
      const on = swatch.dataset.sheetColor === color;
      preset ||= on;
      swatch.setAttribute('aria-checked', String(on));
      swatch.disabled = !enabled;
    }
    const pick = this.element<HTMLButtonElement>('pdf-sheet-color');
    pick.disabled = !enabled;
    pick.setAttribute('aria-checked', String(!preset));
    pick.title = preset ? '其他颜色' : `其他颜色（当前 ${color}）`;
    pick.style.backgroundColor = preset ? '' : color;
  }
}
