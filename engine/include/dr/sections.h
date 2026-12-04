#pragma once
#include "dr/epub.h"
#include <optional>
#include <string>
#include <vector>
namespace dr
{
// One stored chapter file can hold several TOC sections (a collection converted with many stories
// per XHTML). SectionLocator maps a position in that file's text to the TOC entry owning it, with
// the same rule the reader uses to highlight the sidebar (web/toc-selection.ts tocSelectionIndex):
// the last anchor at or before the position wins, ties go to the deepest entry, and an entry
// without a fragment starts at the beginning of the file.
class SectionLocator
{
public:
    // `href` is the chapter's stored path; the file is read from `content / href`.
    static SectionLocator load(const fs::path &content, const std::string &href, const Json &toc);
    // Text in document order, every text node concatenated as the browser's text index does.
    const std::string &text() const { return text_; }
    // True when more than one TOC entry points into this file, i.e. positions matter.
    bool has_sections() const;
    // Title of the TOC entry owning a UTF-8 byte offset; empty when no TOC entry targets the file.
    std::string title_at(size_t offset) const;
    // Byte offset of an annotation: its stored UTF-16 offsets when the quote is still there,
    // otherwise the quote found by text with prefix/suffix as tie-breakers.
    std::optional<size_t> locate(const Json &annotation) const;
    // Byte offset for a fractional reading position (bookmarks store a layout ratio).
    size_t offset_at_ratio(double ratio) const;

private:
    struct Entry
    {
        std::string title, anchor;
        int depth = 0;
        std::optional<size_t> position; // unset: the anchor is not in the file
    };
    std::vector<Entry> entries_;
    std::string text_;
};
// Bumped when stored bookmark titles must be re-derived from their TOC section.
constexpr int bookmark_section_version = 1;
} // namespace dr
