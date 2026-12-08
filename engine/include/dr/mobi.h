#pragma once
// Kindle (MOBI / PRC / AZW / AZW3) import. The reader is a C++ port of calibre's MOBI input
// (src/calibre/ebooks/mobi/reader/*.py, ebooks/mobi/huffcdic.py, ebooks/compression/palmdoc.c and
// ebooks/conversion/plugins/mobi_input.py; GPL-3.0, Kovid Goyal). Like calibre, the book is turned
// into an OEB package (XHTML, images, OPF and NCX); here that package is zipped as an EPUB and
// imported through import_epub, so splitting, entity handling and TOC cleanup are shared.
#include "dr/epub.h"
#include <cstdint>
#include <pugixml.hpp>
#include <string>
#include <string_view>
#include <vector>
namespace dr
{
// .mobi, .prc, .azw and .azw3, case-insensitive.
bool is_kindle_file(const fs::path &path);

// The OEB package produced from a Kindle file: path -> bytes, relative to the package root.
struct KindlePackage
{
    std::string format; // "MOBI" (MOBI 6, joint MOBI 6 + KF8) or "AZW3" (standalone KF8)
    std::string opf_path;
    std::vector<std::pair<std::string, std::string>> files;
    std::vector<std::string> warnings;
};
// Converts the Kindle book held in memory. Throws std::runtime_error with a Chinese message for
// DRM-protected, Topaz, KFX and damaged files. An untitled book gets `fallback_title`.
KindlePackage convert_kindle(std::string_view raw, std::string_view fallback_title = {});
// Converts the Kindle file into an EPUB package at `epub` (a new file).
KindlePackage write_kindle_epub(const fs::path &file, const fs::path &epub);
// Imports a Kindle file into a staging directory like import_epub; book.json gets format "MOBI"
// or "AZW3" and the original file's size. The original file is only read.
Json import_kindle(const fs::path &file, const fs::path &destination, const ImportLimits &limits = {});

// Building blocks, exposed for the regression tests.
// Ported from calibre src/calibre/ebooks/compression/palmdoc.c cpalmdoc_decompress.
std::string palmdoc_decompress(std::string_view input);
// Ported from calibre src/calibre/ebooks/mobi/huffcdic.py HuffReader.
class HuffcdicReader
{
  public:
    explicit HuffcdicReader(const std::vector<std::string_view> &records);
    std::string unpack(std::string_view data);

  private:
    struct Code
    {
        uint32_t codelen;
        bool term;
        uint64_t maxcode;
    };
    struct Phrase
    {
        std::string data;
        bool literal;
        bool busy = false;
    };
    Code dict1_[256]{};
    uint64_t mincode_[33]{}, maxcode_[33]{};
    std::vector<Phrase> dictionary_;
    int depth_ = 0;
    void load_cdic(std::string_view cdic);
};
// Ported from calibre src/calibre/ebooks/mobi/utils.py decint (forward).
std::pair<uint64_t, size_t> mobi_decint(std::string_view raw);
// Metadata of a Kindle file without converting it: title, authors, publisher, language,
// description, subjects, isbn, asin, cover offset, encryption, mobi version and KF8 type.
Json read_kindle_metadata(std::string_view raw);

// Lenient HTML parser used where calibre falls back to lxml / html5-parser for tag soup.
// Always yields <html><head/><body/></html>; named entities are decoded and invalid XML
// characters removed, so the result serializes to well-formed XHTML.
void parse_html_soup(std::string_view html, pugi::xml_document &document);
} // namespace dr
