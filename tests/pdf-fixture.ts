/**
 * Page sizes of a scanned book (points): scans of facing pages came out 883 and 897 high, with one
 * letter-size page among them, as in a 1996 essay collection a reader reported turning through.
 */
export const SCANNED_SIZES: [number, number][] = [
  [595, 883], [595, 883], [595, 897], [595, 883], [595, 897], [595, 883], [612, 792], [595, 897], [595, 883], [595, 897],
];

// A small original PDF for the PDF reader tests: three letter-size pages of Helvetica text and a
// two-entry outline (page 1 and page 3), or one page of text per size in `sizes`. Written by hand so
// the fixture needs no PDF library.
export function fixturePdf(sizes?: [number, number][]): Buffer {
  const pages = sizes ? sizes.map((_, i) => [`Page ${i + 1} scan`, `A page of ${sizes[i].join(' by ')} points.`]) : [
    ['Page one alpha', 'The quiet morning starts the book.'],
    ['Page two bravo', 'A second page continues the walk.'],
    ['Page three charlie', 'The last page ends with a lantern.'],
  ];
  const objects: string[] = [];
  /** Adds an object and returns its number (1-based). */
  const add = (body: string) => objects.push(body);
  const catalog = add(''), pageTree = add(''), font = add('<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>');
  const pageIds: number[] = [];
  for (const [index, lines] of pages.entries()) {
    const [width, height] = sizes?.[index] ?? [612, 792];
    const stream = `BT /F1 24 Tf 72 ${height - 92} Td (${lines[0]}) Tj 0 -40 Td /F1 14 Tf (${lines[1]}) Tj ET`;
    const content = add(`<< /Length ${stream.length} >>\nstream\n${stream}\nendstream`);
    pageIds.push(add(`<< /Type /Page /Parent ${pageTree} 0 R /MediaBox [0 0 ${width} ${height}] /Contents ${content} 0 R /Resources << /Font << /F1 ${font} 0 R >> >> >>`));
  }
  const outlines = add(''), first = add(''), last = add('');
  objects[outlines - 1] = `<< /Type /Outlines /First ${first} 0 R /Last ${last} 0 R /Count 2 >>`;
  objects[first - 1] = `<< /Title (Opening) /Parent ${outlines} 0 R /Next ${last} 0 R /Dest [${pageIds[0]} 0 R /Fit] >>`;
  objects[last - 1] = `<< /Title (Lantern) /Parent ${outlines} 0 R /Prev ${first} 0 R /Dest [${pageIds[2]} 0 R /Fit] >>`;
  objects[catalog - 1] = `<< /Type /Catalog /Pages ${pageTree} 0 R /Outlines ${outlines} 0 R >>`;
  objects[pageTree - 1] = `<< /Type /Pages /Kids [${pageIds.map(id => `${id} 0 R`).join(' ')}] /Count ${pageIds.length} >>`;
  const info = add('<< /Author (Fixture Writer) >>');
  let pdf = '%PDF-1.4\n';
  const offsets: number[] = [];
  objects.forEach((body, index) => { offsets.push(pdf.length); pdf += `${index + 1} 0 obj\n${body}\nendobj\n`; });
  const xref = pdf.length;
  pdf += `xref\n0 ${objects.length + 1}\n0000000000 65535 f \n${offsets.map(offset => `${String(offset).padStart(10, '0')} 00000 n \n`).join('')}`;
  pdf += `trailer\n<< /Size ${objects.length + 1} /Root ${catalog} 0 R /Info ${info} 0 R >>\nstartxref\n${xref}\n%%EOF\n`;
  return Buffer.from(pdf, 'latin1');
}
