# Kindle test fixtures

Used by `tests/mobi_tests.cpp` (ctest `mobi`). calibre is not needed to run the tests.

- `lighthouse.epub`: a three-chapter book of original text written for these tests (Chinese and
  English, a nested TOC entry, `&nbsp;` / `&amp;` / `&lt;` entities, a figure and a cover image
  drawn with System.Drawing). It is the source of the files below.
- `lighthouse.azw3`: `ebook-convert lighthouse.epub lighthouse.azw3` (standalone KF8)
- `lighthouse-mobi6.mobi`: `ebook-convert lighthouse.epub lighthouse-mobi6.mobi --mobi-file-type old`
  (MOBI 6, PalmDOC compressed, inline TOC referenced from the guide)
- `lighthouse-joint.mobi`: `ebook-convert lighthouse.epub lighthouse-joint.mobi --mobi-file-type both`
  (MOBI 6 + KF8 joint file)

Generated with calibre 9.17 (`C:\Program Files\Calibre2\ebook-convert.exe`) with default options.
DRM, Topaz, KFX and damaged inputs are derived from these files in the test itself.
