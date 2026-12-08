// Kindle (MOBI 6 / KF8) reader, ported from calibre (GPL-3.0, Kovid Goyal) to C++:
//   src/calibre/ebooks/compression/palmdoc.c            -> palmdoc_decompress
//   src/calibre/ebooks/mobi/huffcdic.py                 -> HuffcdicReader
//   src/calibre/ebooks/mobi/reader/headers.py           -> Exth, BookHeader
//   src/calibre/ebooks/mobi/langcodes.py                -> mobi2iana
//   src/calibre/ebooks/mobi/utils.py                    -> mobi_decint, read_font_record, count_set_bits
//   src/calibre/ebooks/mobi/reader/index.py             -> read_index and helpers
//   src/calibre/ebooks/mobi/reader/ncx.py               -> read_ncx, build_toc
//   src/calibre/ebooks/mobi/reader/containers.py        -> Container, find_imgtype
//   src/calibre/ebooks/mobi/reader/mobi6.py             -> MobiReader
//   src/calibre/ebooks/mobi/reader/mobi8.py             -> Mobi8Reader
//   src/calibre/ebooks/mobi/reader/markup.py            -> expand_mobi8_markup
//   src/calibre/ebooks/conversion/plugins/mobi_input.py -> convert_kindle
// calibre writes the OEB package to disk and lets its pipeline parse the HTML with lxml /
// html5-parser; here the package is kept in memory, the markup goes through parse_html_soup and
// the OPF/NCX are written directly, then the whole package is zipped as an EPUB. Images are kept
// as stored (calibre re-encodes JPEGs and turns GIFs into PNGs; WebView2 shows both as they are).
#include "dr/mobi.h"
#include "dr/splitter.h"
#include "kindle_text.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <miniz.h>
#include <optional>
#include <random>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
namespace dr
{
namespace
{
using namespace kindle;
constexpr uint32_t NULL_INDEX = 0xFFFFFFFF;

// Truncated or inconsistent binary structures. calibre surfaces these as struct.error /
// IndexError; here they become one Chinese message at the API boundary.
struct Corrupt : std::runtime_error
{
    using std::runtime_error::runtime_error;
};
// Errors that a retry with calibre's try_extra_data_fix cannot fix.
struct Fatal : std::runtime_error
{
    using std::runtime_error::runtime_error;
};
uint8_t u8(std::string_view s, size_t at)
{
    if (at >= s.size())
        throw Corrupt("u8");
    return static_cast<uint8_t>(s[at]);
}
uint16_t be16(std::string_view s, size_t at)
{
    if (at + 2 > s.size() || at + 2 < at)
        throw Corrupt("be16");
    return static_cast<uint16_t>((u8(s, at) << 8) | u8(s, at + 1));
}
uint32_t be32(std::string_view s, size_t at)
{
    if (at + 4 > s.size() || at + 4 < at)
        throw Corrupt("be32");
    return (uint32_t(u8(s, at)) << 24) | (uint32_t(u8(s, at + 1)) << 16) | (uint32_t(u8(s, at + 2)) << 8) |
           uint32_t(u8(s, at + 3));
}
// Python slicing: s[a:b] clamps to the string and is empty when b <= a.
std::string_view slice(std::string_view s, size_t a, size_t b = std::string_view::npos)
{
    a = std::min(a, s.size());
    b = std::min(b, s.size());
    return b <= a ? std::string_view() : s.substr(a, b - a);
}
// str.find / rfind with Python's -1 for "not found", for the ports that compare positions.
int64_t pfind(std::string_view s, char c, size_t from = 0)
{
    const auto at = from > s.size() ? std::string_view::npos : s.find(c, from);
    return at == std::string_view::npos ? -1 : static_cast<int64_t>(at);
}
int64_t prfind(std::string_view s, char c, size_t end)
{
    const auto part = slice(s, 0, end);
    const auto at = part.rfind(c);
    return at == std::string_view::npos ? -1 : static_cast<int64_t>(at);
}
bool istarts(std::string_view s, size_t at, std::string_view prefix)
{
    if (at + prefix.size() > s.size())
        return false;
    for (size_t i = 0; i < prefix.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(s[at + i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
            return false;
    return true;
}
bool is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}
std::string replace_all(std::string s, std::string_view from, std::string_view to)
{
    if (from.empty())
        return s;
    std::string out;
    out.reserve(s.size());
    size_t at = 0;
    for (auto found = s.find(from); found != s.npos; found = s.find(from, at))
    {
        out.append(s, at, found - at);
        out += to;
        at = found + from.size();
    }
    out.append(s, at);
    return out;
}
std::string pad5(size_t value)
{
    auto s = std::to_string(value);
    return std::string(s.size() < 5 ? 5 - s.size() : 0, '0') + s;
}
std::string pad4(size_t value)
{
    auto s = std::to_string(value);
    return std::string(s.size() < 4 ? 4 - s.size() : 0, '0') + s;
}
// calibre uses uuid4(); a generator seeded from the book keeps re-imports identical.
std::string uuid4(std::mt19937_64 &random)
{
    std::uniform_int_distribution<int> hex(0, 15);
    std::string out;
    for (int i = 0; i < 32; ++i)
    {
        if (i == 8 || i == 12 || i == 16 || i == 20)
            out += '-';
        out += "0123456789abcdef"[i == 12 ? 4 : i == 16 ? 8 + hex(random) % 4 : hex(random)];
    }
    return out;
}
// int(text, 32) for Kindle base-32 references (digits 0-9 and A-V).
std::optional<uint64_t> base32(std::string_view text)
{
    if (text.empty() || text.size() > 12)
        return std::nullopt;
    uint64_t value = 0;
    for (char c : text)
    {
        const int u = std::toupper(static_cast<unsigned char>(c));
        const int d = u >= '0' && u <= '9' ? u - '0' : u >= 'A' && u <= 'V' ? u - 'A' + 10 : -1;
        if (d < 0)
            return std::nullopt;
        value = value * 32 + d;
    }
    return value;
}

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/utils/imghdr.py what (the formats MOBI books carry).
std::string image_type(std::string_view h)
{
    if (h.size() >= 10 && (h.substr(6, 4) == "JFIF" || h.substr(6, 4) == "Exif"))
        return "jpeg";
    if (h.starts_with("\xFF\xD8"))
        return "jpeg";
    if (h.starts_with("\x89PNG\r\n\x1A\n"))
        return "png";
    if (h.starts_with("GIF87a") || h.starts_with("GIF89a"))
        return "gif";
    if (h.starts_with("MM") || h.starts_with("II"))
        return "tiff";
    if (h.size() >= 12 && h.starts_with("RIFF") && h.substr(8, 4) == "WEBP")
        return "webp";
    if (h.starts_with("BM"))
        return "bmp";
    const auto head = slice(h, 0, 512);
    if (head.find("<svg") != head.npos)
        return "svg";
    return "";
}
std::string media_type(const std::string &path)
{
    const auto dot = path.rfind('.');
    const auto ext = lower(dot == path.npos ? "" : path.substr(dot + 1));
    static const std::unordered_map<std::string, std::string> types{
        {"html", "application/xhtml+xml"}, {"xhtml", "application/xhtml+xml"}, {"css", "text/css"},
        {"jpg", "image/jpeg"}, {"jpeg", "image/jpeg"}, {"png", "image/png"}, {"gif", "image/gif"},
        {"bmp", "image/bmp"}, {"webp", "image/webp"}, {"tiff", "image/tiff"}, {"svg", "image/svg+xml"},
        {"ttf", "application/x-font-truetype"}, {"otf", "application/vnd.ms-opentype"},
        {"ncx", "application/x-dtbncx+xml"}};
    const auto found = types.find(ext);
    return found == types.end() ? "application/octet-stream" : found->second;
}

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/langcodes.py IANA_MOBI and mobi2iana.
struct IanaMobi
{
    const char *code, *subcode;
    uint32_t lang, sub;
};
// Grouped as in calibre's dict, whose insertion order mobi2iana depends on.
constexpr IanaMobi iana_mobi[] = {
    {nullptr, nullptr, 0, 0}, {"af", nullptr, 54, 0}, {"ar", nullptr, 1, 0}, {"ar", "AE", 1, 56},
    {"ar", "BH", 1, 60}, {"ar", "DZ", 1, 20}, {"ar", "EG", 1, 12}, {"ar", "JO", 1, 44}, {"ar", "KW", 1, 52},
    {"ar", "LB", 1, 48}, {"ar", "MA", 1, 24}, {"ar", "OM", 1, 32}, {"ar", "QA", 1, 64}, {"ar", "SA", 1, 4},
    {"ar", "SY", 1, 40}, {"ar", "TN", 1, 28}, {"ar", "YE", 1, 36}, {"as", nullptr, 77, 0},
    {"az", nullptr, 44, 0}, {"be", nullptr, 35, 0}, {"bg", nullptr, 2, 0}, {"bn", nullptr, 69, 0},
    {"ca", nullptr, 3, 0}, {"cs", nullptr, 5, 0}, {"da", nullptr, 6, 0}, {"de", nullptr, 7, 0},
    {"de", "AT", 7, 12}, {"de", "CH", 7, 8}, {"de", "LI", 7, 20}, {"de", "LU", 7, 16}, {"el", nullptr, 8, 0},
    {"en", nullptr, 9, 0}, {"en", "AU", 9, 12}, {"en", "BZ", 9, 40}, {"en", "CA", 9, 16}, {"en", "GB", 9, 8},
    {"en", "IE", 9, 24}, {"en", "JM", 9, 32}, {"en", "NZ", 9, 20}, {"en", "PH", 9, 52}, {"en", "TT", 9, 44},
    {"en", "US", 9, 4}, {"en", "ZA", 9, 28}, {"en", "ZW", 9, 48}, {"es", nullptr, 10, 0},
    {"es", "AR", 10, 44}, {"es", "BO", 10, 64}, {"es", "CL", 10, 52}, {"es", "CO", 10, 36},
    {"es", "CR", 10, 20}, {"es", "DO", 10, 28}, {"es", "EC", 10, 48}, {"es", "ES", 10, 4},
    {"es", "GT", 10, 16}, {"es", "HN", 10, 72}, {"es", "MX", 10, 8}, {"es", "NI", 10, 76},
    {"es", "PA", 10, 24}, {"es", "PE", 10, 40}, {"es", "PR", 10, 80}, {"es", "PY", 10, 60},
    {"es", "SV", 10, 68}, {"es", "UY", 10, 56}, {"es", "VE", 10, 32}, {"et", nullptr, 37, 0},
    {"eu", nullptr, 45, 0}, {"fa", nullptr, 41, 0}, {"fi", nullptr, 11, 0}, {"fo", nullptr, 56, 0},
    {"fr", nullptr, 12, 0}, {"fr", "BE", 12, 8}, {"fr", "CA", 12, 12}, {"fr", "CH", 12, 16},
    {"fr", "FR", 12, 4}, {"fr", "LU", 12, 20}, {"fr", "MC", 12, 24}, {"gu", nullptr, 71, 0},
    {"he", nullptr, 13, 0}, {"hi", nullptr, 57, 0}, {"hr", nullptr, 26, 0}, {"hu", nullptr, 14, 0},
    {"hy", nullptr, 43, 0}, {"id", nullptr, 33, 0}, {"is", nullptr, 15, 0}, {"it", nullptr, 16, 0},
    {"it", "CH", 16, 8}, {"it", "IT", 16, 4}, {"ja", nullptr, 17, 0}, {"ka", nullptr, 55, 0},
    {"kk", nullptr, 63, 0}, {"kn", nullptr, 75, 0}, {"ko", nullptr, 18, 0}, {"kok", nullptr, 87, 0},
    {"lt", nullptr, 39, 0}, {"lv", nullptr, 38, 0}, {"mk", nullptr, 47, 0}, {"ml", nullptr, 76, 0},
    {"mr", nullptr, 78, 0}, {"ms", nullptr, 62, 0}, {"mt", nullptr, 58, 0}, {"ne", nullptr, 97, 0},
    {"nl", nullptr, 19, 0}, {"nl", "BE", 19, 8}, {"no", nullptr, 20, 0}, {"or", nullptr, 72, 0},
    {"pa", nullptr, 70, 0}, {"pl", nullptr, 21, 0}, {"pt", nullptr, 22, 0}, {"pt", "BR", 22, 4},
    {"pt", "PT", 22, 8}, {"rm", nullptr, 23, 0}, {"ro", nullptr, 24, 0}, {"ru", nullptr, 25, 0},
    {"sa", nullptr, 79, 0}, {"se", nullptr, 59, 0}, {"sk", nullptr, 27, 0}, {"sl", nullptr, 36, 0},
    {"sq", nullptr, 28, 0}, {"sr", nullptr, 26, 12}, {"sr", "RS", 26, 12}, {"st", nullptr, 48, 0},
    {"sv", nullptr, 29, 0}, {"sv", "FI", 29, 8}, {"sw", nullptr, 65, 0}, {"ta", nullptr, 73, 0},
    {"te", nullptr, 74, 0}, {"th", nullptr, 30, 0}, {"tn", nullptr, 50, 0}, {"tr", nullptr, 31, 0},
    {"ts", nullptr, 49, 0}, {"tt", nullptr, 68, 0}, {"uk", nullptr, 34, 0}, {"ur", nullptr, 32, 0},
    {"uz", nullptr, 67, 0}, {"uz", "UZ", 67, 8}, {"vi", nullptr, 42, 0}, {"wen", nullptr, 46, 0},
    {"xh", nullptr, 52, 0}, {"zh", nullptr, 4, 0}, {"zh", "CN", 4, 8}, {"zh", "HK", 4, 12},
    {"zh", "SG", 4, 16}, {"zh", "TW", 4, 4}, {"zu", nullptr, 53, 0}};
// Ported from calibre src/calibre/ebooks/mobi/langcodes.py mobi2iana, including its scan order.
std::string mobi2iana(uint32_t langcode, uint32_t sublangcode)
{
    std::optional<std::string> prefix;
    std::optional<std::string> suffix;
    bool suffix_none = false;
    const size_t count = std::size(iana_mobi);
    for (size_t at = 0; at < count;)
    {
        const char *code = iana_mobi[at].code;
        size_t end = at;
        while (end < count && ((iana_mobi[end].code == nullptr && code == nullptr) ||
                               (iana_mobi[end].code && code && std::strcmp(iana_mobi[end].code, code) == 0)))
            ++end;
        for (size_t i = at; i < end; ++i)
        {
            if (iana_mobi[i].lang == langcode)
                prefix = code ? std::optional<std::string>(code) : std::nullopt;
            if (iana_mobi[i].sub == sublangcode)
            {
                suffix = iana_mobi[i].subcode ? std::optional<std::string>(lower(iana_mobi[i].subcode)) : std::nullopt;
                suffix_none = !iana_mobi[i].subcode;
                break;
            }
        }
        if (prefix)
            break;
        at = end;
    }
    if (!prefix)
        return "und";
    if (!suffix || suffix_none)
        return *prefix;
    return *prefix + "-" + *suffix;
}

// Ported from calibre src/calibre/ebooks/metadata/__init__.py check_isbn.
std::string check_isbn(std::string_view raw)
{
    std::string isbn;
    for (char c : raw)
        if (std::isdigit(static_cast<unsigned char>(c)) || c == 'X' || c == 'x')
            isbn += char(std::toupper(static_cast<unsigned char>(c)));
    if (isbn.size() == 10)
    {
        int sum = 0;
        for (size_t i = 0; i < 9; ++i)
        {
            if (isbn[i] == 'X')
                return "";
            sum += (isbn[i] - '0') * int(i + 1);
        }
        const int check = sum % 11;
        return (check == 10 ? isbn[9] == 'X' : isbn[9] - '0' == check) ? isbn : "";
    }
    if (isbn.size() == 13)
    {
        if (isbn.find('X') != isbn.npos || !(isbn.starts_with("978") || isbn.starts_with("979")))
            return "";
        int sum = 0;
        for (size_t i = 0; i < 12; ++i)
            sum += (isbn[i] - '0') * (i % 2 ? 3 : 1);
        return (10 - sum % 10) % 10 == isbn[12] - '0' ? isbn : "";
    }
    return "";
}

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/reader/headers.py EXTHHeader.
struct Exth
{
    std::string title;
    std::vector<std::string> authors, tags;
    std::string publisher, comments, isbn, pubdate, producer, rights, language, asin, cdetype, ppd, pwm;
    std::optional<uint32_t> start_offset, kf8_header, cover_offset, thumbnail_offset;
    bool has_fake_cover = true;

    Exth(std::string_view raw, bool utf8, const std::string &book_title)
    {
        const uint32_t num_items = be32(raw, 8);
        raw = slice(raw, 12);
        size_t pos = 0;
        std::string long_title = book_title;
        const auto text = [&](std::string_view content) { return clean_ascii_chars(decode(content, utf8, Errors::replace)); };
        for (uint32_t left = num_items; left > 0; --left)
        {
            const uint32_t idx = be32(raw, pos), size = be32(raw, pos + 4);
            const auto content = slice(raw, pos + 8, pos + size);
            pos += size;
            if (size < 8)
                break; // calibre would loop on the same record forever
            if (idx >= 100 && idx < 200)
                process_metadata(idx, content, utf8, text);
            else if (idx == 203 && content.size() >= 4)
                has_fake_cover = be32(content, 0) != 0;
            else if (idx == 201 && content.size() >= 4)
            {
                const auto co = be32(content, 0);
                if (co < NULL_INDEX)
                    cover_offset = co;
            }
            else if (idx == 202 && content.size() >= 4)
                thumbnail_offset = be32(content, 0);
            else if (idx == 501)
            {
                cdetype = std::string(content);
                if (content == "EBSP")
                    tags.push_back("Sample Book");
            }
            else if (idx == 503) // Long title: Amazon treats it as the definitive title.
                long_title = text(content);
            else if (idx == 524)
                language = strip(decode(content, utf8, Errors::replace));
            else if (idx == 525)
                pwm = decode(content, utf8, Errors::replace);
            else if (idx == 527)
                ppd = decode(content, utf8, Errors::replace);
        }
        if (!long_title.empty())
            title = decode_references(clean_xml_chars(clean_ascii_chars(long_title)));
    }
    void process_metadata(uint32_t idx, std::string_view content, bool utf8,
                          const std::function<std::string(std::string_view)> &text)
    {
        if (idx == 100)
        {
            const auto au = strip(clean_xml_chars(strip(text(content))));
            // Amazon author names are usually "LN, FN": regex ([^,]+?)\s*,\s+([^,]+)$
            const auto comma = au.find(',');
            if (comma != au.npos && au.find(',', comma + 1) == au.npos && comma > 0 && comma + 1 < au.size() &&
                is_space(au[comma + 1]))
            {
                const auto last = strip(au.substr(0, comma)), first = strip(au.substr(comma + 1));
                if (!last.empty() && !first.empty())
                {
                    authors.push_back(first + " " + last);
                    return;
                }
            }
            if (!au.empty())
                authors.push_back(au);
        }
        else if (idx == 101)
        {
            publisher = clean_xml_chars(strip(text(content)));
            if (publisher == "Unknown")
                publisher.clear();
        }
        else if (idx == 103)
            comments = clean_xml_chars(strip(text(content)));
        else if (idx == 104)
        {
            const auto isbn13 = check_isbn(replace_all(strip(text(content)), "-", ""));
            if (!isbn13.empty())
                isbn = isbn13;
        }
        else if (idx == 105)
        {
            const auto all = clean_xml_chars(text(content));
            for (size_t start = 0; start <= all.size();)
            {
                const auto end = std::min(all.find(';', start), all.size());
                const auto tag = strip(all.substr(start, end - start));
                if (std::find(tags.begin(), tags.end(), tag) == tags.end())
                    tags.push_back(tag);
                start = end + 1;
            }
        }
        else if (idx == 106)
            pubdate = strip(text(content));
        else if (idx == 108)
            producer = clean_xml_chars(strip(text(content)));
        else if (idx == 109)
            rights = clean_xml_chars(strip(text(content)));
        else if (idx == 112)
        {
            const auto source = strip(decode(content, utf8, Errors::replace));
            if (lower(source).starts_with("urn:isbn:") && isbn.empty())
                isbn = check_isbn(source.substr(9));
        }
        else if (idx == 113)
        {
            bool ascii = std::all_of(content.begin(), content.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
            if (ascii)
                asin = std::string(content);
        }
        else if (idx == 116 && content.size() >= 4)
            start_offset = be32(content, 0);
        else if (idx == 121 && content.size() >= 4)
        {
            const auto k8 = be32(content, 0);
            if (k8 != NULL_INDEX)
                kf8_header = k8;
        }
    }
};

// Ported from calibre src/calibre/ebooks/mobi/reader/headers.py BookHeader.
struct BookHeader
{
    std::string compression;
    uint16_t records = 0, encryption_type = 0;
    uint32_t codepage = 1252;
    bool utf8 = false;
    uint16_t extra_flags = 0;
    std::string title;
    uint32_t length = 0, langid = 0, sublangid = 0, mobi_version = 1, exth_flag = 0;
    int64_t first_image_index = -1;
    std::optional<int64_t> kf8_first_image_index;
    std::optional<uint32_t> mobi6_records;
    std::optional<Exth> exth;
    bool ancient = false;
    uint32_t huff_offset = 0, huff_number = 0;
    uint32_t ncxidx = NULL_INDEX, skelidx = NULL_INDEX, dividx = NULL_INDEX, othidx = NULL_INDEX,
             datpidx = NULL_INDEX, fdstidx = NULL_INDEX, fdstcnt = 0;

    BookHeader(std::string_view raw, std::string_view ident, bool try_extra_data_fix)
    {
        compression = std::string(slice(raw, 0, 2));
        records = be16(raw, 8);
        encryption_type = be16(raw, 12);
        if (ident == "TEXTREAD")
            codepage = 1252;
        if (raw.size() <= 16)
        {
            ancient = true;
            title = "Unknown";
            return;
        }
        length = be32(raw, 20);
        codepage = be32(raw, 28);
        utf8 = codepage == 65001; // calibre: unknown codepages are read as cp1252
        constexpr uint32_t max_header_length = 500;
        if (ident == "TEXTREAD" || length < 0xE4 || length > max_header_length || (try_extra_data_fix && length == 0xE4))
            extra_flags = 0;
        else
            extra_flags = be16(raw, 0xF2);
        if (compression == "DH")
        {
            huff_offset = be32(raw, 0x70);
            huff_number = be32(raw, 0x74);
        }
        const uint32_t toff = be32(raw, 0x54), tlen = be32(raw, 0x58);
        const uint64_t tend = uint64_t(toff) + tlen;
        title = tend < raw.size() ? decode(slice(raw, toff, tend), utf8, Errors::replace) : "Unknown";
        const uint32_t langcode = be32(raw, 0x5C);
        langid = langcode & 0xFF;
        sublangid = (langcode >> 10) & 0xFF;
        mobi_version = be32(raw, 0x68);
        first_image_index = be32(raw, 0x6C);
        exth_flag = be32(raw, 0x80);
        if (exth_flag & 0x40)
        {
            try
            {
                exth.emplace(slice(raw, 16 + uint64_t(length)), utf8, title);
                if (exth->language.empty())
                    exth->language = mobi2iana(langid, sublangid);
            }
            catch (const Corrupt &)
            {
                exth.reset(); // calibre logs "Invalid EXTH header" and carries on
                exth_flag = 0;
            }
        }
        if (raw.size() >= 0xF8)
            ncxidx = be32(raw, 0xF4);
        // Ancient PRC files from Baen can have random values for mobi_version, so be conservative.
        if (mobi_version == 8 && raw.size() >= 0xF8 + 16)
        {
            dividx = be32(raw, 0xF8);
            skelidx = be32(raw, 0xFC);
            datpidx = be32(raw, 0x100);
            othidx = be32(raw, 0x104);
            fdstidx = be32(raw, 0xC0);
            fdstcnt = be32(raw, 0xC4);
            if (fdstcnt <= 1)
                fdstidx = NULL_INDEX;
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Palm database container, as read by calibre's MobiReader.__init__.
struct Pdb
{
    std::string_view raw;
    std::string ident, name;
    std::vector<std::string_view> sections;
};
Pdb read_pdb(std::string_view raw)
{
    if (raw.starts_with("TPZ"))
        throw Fatal("这是 Amazon Topaz 格式的电子书（.azw1 / .tpz），暂不支持导入");
    const char *kfx = "这是 Amazon KFX 格式的电子书，暂不支持导入；请使用 MOBI 或 AZW3 格式";
    if (raw.starts_with("\xEA" "DRMION" "\xEE"))
        throw Fatal(kfx);
    Pdb pdb;
    pdb.raw = raw;
    pdb.ident = std::string(slice(raw, 0x3C, 0x3C + 8));
    std::transform(pdb.ident.begin(), pdb.ident.end(), pdb.ident.begin(), [](unsigned char c) { return char(std::toupper(c)); });
    if (pdb.ident != "BOOKMOBI" && pdb.ident != "TEXTREAD")
    {
        // KFX containers start with "CONT"; checked only here since a PDB name may too.
        if (raw.starts_with("CONT"))
            throw Fatal(kfx);
        throw Fatal("不是有效的 MOBI / AZW3 电子书（可能是 KFX、Topaz 等暂不支持的 Kindle 格式）");
    }
    if (raw.size() < 78)
        throw Fatal("不是有效的 MOBI / AZW3 电子书");
    auto name = std::string(raw.substr(0, 32));
    name.erase(std::remove(name.begin(), name.end(), '\0'), name.end());
    pdb.name = name;
    const uint16_t count = be16(raw, 76);
    if (78 + size_t(count) * 8 > raw.size())
        throw Fatal("Kindle 文件已损坏：记录表不完整");
    std::vector<size_t> offsets;
    for (size_t i = 0; i < count; ++i)
        offsets.push_back(be32(raw, 78 + i * 8));
    for (size_t i = 0; i < count; ++i)
        pdb.sections.push_back(slice(raw, offsets[i], i + 1 == count ? raw.size() : offsets[i + 1]));
    return pdb;
}

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/reader/index.py.
struct IndexTable
{
    std::vector<std::pair<std::string, std::map<uint32_t, std::vector<uint64_t>>>> entries;
    std::unordered_map<std::string, size_t> positions;
    // OrderedDict assignment: a repeated key keeps its first position and takes the new value.
    void set(const std::string &key, std::map<uint32_t, std::vector<uint64_t>> value)
    {
        const auto found = positions.find(key);
        if (found != positions.end())
            entries[found->second].second = std::move(value);
        else
        {
            positions.emplace(key, entries.size());
            entries.emplace_back(key, std::move(value));
        }
    }
};
using Cncx = std::map<uint64_t, std::string>;
struct IndxHeader
{
    uint32_t start = 0, count = 0, code = 0, ncncx = 0, oentries = 0, ordt1 = 0, ordt2 = 0, tagx = 0;
    std::string ordt_map;
    static constexpr size_t end_pos = 4 * 46;
};
IndxHeader parse_indx_header(std::string_view data)
{
    if (!data.starts_with("INDX"))
        throw Corrupt("Not a valid INDX section");
    const auto field = [&](size_t i) { return be32(data, 4 + 4 * i); };
    be32(data, IndxHeader::end_pos - 4); // the whole fixed header must be present
    IndxHeader h;
    h.start = field(4);
    h.count = field(5);
    h.code = field(6);
    h.ncncx = field(12);
    h.oentries = field(41);
    h.ordt1 = field(42);
    h.ordt2 = field(43);
    h.tagx = field(44);
    if (h.ordt2 > 0 && slice(data, h.ordt2, h.ordt2 + 4) == "ORDT")
    {
        const auto raw = slice(data, h.ordt2 + 4, h.ordt2 + 4 + 2 * size_t(h.oentries));
        if (h.code == 65002)
        {
            // calibre's hack for EBCDIC-UTF ORDT records: every second byte as printable ASCII.
            h.ordt_map.assign(h.oentries, '?');
            for (size_t i = 0; i + 1 < raw.size() && i / 2 < h.oentries; i += 2)
            {
                const auto c = static_cast<unsigned char>(raw[i + 1]);
                h.ordt_map[i / 2] = c > 0x20 && c < 0x7F ? char(c) : '?';
            }
        }
        else
            h.ordt_map.assign(h.oentries, '?');
    }
    return h;
}
Cncx read_cncx(const std::vector<std::string_view> &records, bool utf8)
{
    Cncx cncx;
    uint64_t record_offset = 0;
    for (const auto raw : records)
    {
        size_t pos = 0;
        while (pos < raw.size())
        {
            const auto [length, consumed] = mobi_decint(raw.substr(pos));
            if (length > 0)
            {
                const auto bytes = slice(raw, pos + consumed, pos + consumed + length);
                try
                {
                    cncx[pos + record_offset] = decode(bytes, utf8, Errors::strict);
                }
                catch (const std::range_error &)
                {
                    cncx[pos + record_offset] = decode(bytes, utf8, Errors::replace);
                    pos = raw.size();
                }
            }
            pos += consumed + length;
        }
        record_offset += 0x10000;
    }
    return cncx;
}
struct TagX
{
    uint8_t tag, num_of_values, bitmask, eof;
};
std::pair<size_t, std::vector<TagX>> parse_tagx_section(std::string_view data)
{
    if (!data.starts_with("TAGX"))
        throw Corrupt("Not a valid TAGX section");
    const uint32_t first_entry_offset = be32(data, 4), control_byte_count = be32(data, 8);
    std::vector<TagX> tags;
    for (size_t i = 12; i < first_entry_offset; i += 4)
        tags.push_back({u8(data, i), u8(data, i + 1), u8(data, i + 2), u8(data, i + 3)});
    return {control_byte_count, tags};
}
int count_set_bits(uint32_t num)
{
    int ans = 0;
    for (; num; num >>= 1)
        ans += num & 1;
    return ans;
}
std::map<uint32_t, std::vector<uint64_t>> get_tag_map(size_t control_byte_count, const std::vector<TagX> &tagx,
                                                      std::string_view data)
{
    struct PTagX
    {
        uint8_t tag;
        std::optional<uint64_t> value_count, value_bytes;
        uint8_t num_of_values;
    };
    std::vector<PTagX> ptags;
    std::map<uint32_t, std::vector<uint64_t>> ans;
    auto control = slice(data, 0, control_byte_count);
    data = slice(data, control_byte_count);
    for (const auto &x : tagx)
    {
        if (x.eof == 0x01)
        {
            control = slice(control, 1);
            continue;
        }
        uint32_t value = u8(control, 0) & x.bitmask;
        if (!value)
            continue;
        PTagX p{x.tag, std::nullopt, std::nullopt, x.num_of_values};
        if (value == x.bitmask)
        {
            if (count_set_bits(x.bitmask) > 1)
            {
                const auto [bytes, consumed] = mobi_decint(data);
                p.value_bytes = bytes;
                data = slice(data, consumed);
            }
            else
                p.value_count = 1;
        }
        else
        {
            uint32_t mask = x.bitmask;
            while (mask && !(mask & 1))
            {
                mask >>= 1;
                value >>= 1;
            }
            p.value_count = value;
        }
        ptags.push_back(p);
    }
    for (const auto &x : ptags)
    {
        std::vector<uint64_t> values;
        if (x.value_count)
        {
            for (uint64_t i = 0; i < *x.value_count * x.num_of_values; ++i)
            {
                if (data.empty())
                    throw Corrupt("index values");
                const auto [value, consumed] = mobi_decint(data);
                data = slice(data, consumed);
                values.push_back(value);
            }
        }
        else
        {
            uint64_t total = 0;
            while (total < *x.value_bytes && !data.empty())
            {
                const auto [value, consumed] = mobi_decint(data);
                data = slice(data, consumed);
                total += consumed;
                values.push_back(value);
            }
        }
        ans[x.tag] = std::move(values);
    }
    return ans;
}
std::string decode_ident(std::string_view raw, bool utf8)
{
    std::string ident;
    try
    {
        ident = decode(raw, utf8, Errors::strict);
    }
    catch (const std::range_error &)
    {
        ident.clear();
    }
    if (ident.empty() || ident.find('\0') != ident.npos)
    {
        // Guide types with non ASCII values are sometimes UTF-16; calibre decodes with 'utf-16'
        // (no BOM: native little-endian).
        std::string wide;
        bool ok = raw.size() % 2 == 0;
        for (size_t i = 0; ok && i + 1 < raw.size(); i += 2)
        {
            const uint32_t unit = uint8_t(raw[i]) | (uint32_t(uint8_t(raw[i + 1])) << 8);
            if (unit >= 0xD800 && unit <= 0xDFFF)
                ok = false;
            else
                append_utf8(wide, unit);
        }
        if (ok)
            return wide;
        if (!ident.empty())
            return replace_all(ident, std::string_view("u\0", 2), "");
        return decode(raw, utf8, Errors::replace);
    }
    return ident;
}
void parse_index_record(IndexTable &table, std::string_view data, size_t control_byte_count,
                        const std::vector<TagX> &tags, bool utf8, const std::string &ordt_map)
{
    const auto header = parse_indx_header(data);
    const size_t idxt_pos = header.start;
    std::vector<size_t> positions;
    for (size_t j = 0; j < header.count; ++j)
        positions.push_back(be16(data, idxt_pos + 4 + 2 * j));
    positions.push_back(idxt_pos);
    for (size_t j = 0; j < header.count; ++j)
    {
        auto rec = slice(data, positions[j], positions[j + 1]);
        const size_t length = u8(rec, 0);
        const auto raw = slice(rec, 1, 1 + length);
        std::string ident;
        if (!ordt_map.empty())
        {
            for (char c : raw)
            {
                const auto b = static_cast<unsigned char>(c);
                if (b >= ordt_map.size())
                    throw Corrupt("ORDT");
                ident += ordt_map[b];
            }
        }
        else
            ident = decode_ident(raw, utf8);
        rec = slice(rec, length + 1);
        table.set(ident, get_tag_map(control_byte_count, tags, rec));
    }
}
std::pair<IndexTable, Cncx> read_index(const std::vector<std::string_view> &sections, size_t idx, bool utf8)
{
    IndexTable table;
    Cncx cncx;
    if (idx >= sections.size())
        throw Corrupt("index out of range");
    auto data = sections[idx];
    const auto header = parse_indx_header(data);
    if (header.ncncx > 0)
    {
        const size_t off = idx + header.count + 1;
        std::vector<std::string_view> records;
        for (size_t i = off; i < off + header.ncncx && i < sections.size(); ++i)
            records.push_back(sections[i]);
        cncx = read_cncx(records, utf8);
    }
    size_t tag_section_start = header.tagx;
    if (slice(data, tag_section_start, tag_section_start + 4) != "TAGX")
    {
        const auto tpos = data.find("TAGX", IndxHeader::end_pos);
        if (tpos != data.npos)
            tag_section_start = tpos;
    }
    const auto [control_byte_count, tags] = parse_tagx_section(slice(data, tag_section_start));
    for (size_t i = idx + 1; i < idx + 1 + header.count; ++i)
    {
        if (i >= sections.size())
            throw Corrupt("index record out of range");
        parse_index_record(table, sections[i], control_byte_count, tags, utf8, header.ordt_map);
    }
    return {std::move(table), std::move(cncx)};
}
const std::vector<uint64_t> &tag_values(const std::map<uint32_t, std::vector<uint64_t>> &map, uint32_t tag, size_t need)
{
    const auto found = map.find(tag);
    if (found == map.end() || found->second.size() < need)
        throw Corrupt("index entry is missing a tag");
    return found->second;
}

// ---------------------------------------------------------------------------------------------
// A table of contents node, like calibre's metadata.toc.TOC.
struct TocNode
{
    std::string title, href, fragment;
    std::vector<std::unique_ptr<TocNode>> children;
    TocNode *add(std::string h, std::string f, std::string t)
    {
        auto node = std::make_unique<TocNode>();
        node->href = std::move(h);
        node->fragment = std::move(f);
        node->title = std::move(t);
        children.push_back(std::move(node));
        return children.back().get();
    }
};

// Metadata for the generated OPF, like calibre's MetaInformation.
struct Metadata
{
    std::string title = "Unknown", publisher, comments, isbn, pubdate, rights, language, asin, ppd, pwm;
    std::vector<std::string> authors, tags;
};
Metadata metadata_from(const BookHeader &bh)
{
    Metadata mi;
    if (bh.exth)
    {
        const auto &e = *bh.exth;
        mi.title = e.title;
        mi.authors = e.authors;
        mi.tags = e.tags;
        mi.publisher = e.publisher;
        mi.comments = e.comments;
        mi.isbn = e.isbn;
        mi.pubdate = e.pubdate;
        mi.rights = e.rights;
        mi.language = e.language;
        mi.asin = e.asin;
        mi.ppd = e.ppd;
        mi.pwm = e.pwm;
    }
    else
        mi.title = bh.title;
    return mi;
}

struct Package
{
    std::map<std::string, std::string> files; // ordered path -> bytes
    std::vector<std::string> spine, warnings;
    std::vector<std::tuple<std::string, std::string, std::string>> guide; // type, title, href
    TocNode toc;
    Metadata mi;
    std::string cover; // package path of the cover image
};

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/reader/mobi6.py MobiReader (the parts shared with
// Mobi8Reader: header detection, DRM check and text extraction).
class MobiReader
{
  public:
    Pdb pdb;
    BookHeader bh;
    std::string kf8_type; // "", "standalone" or "joint"
    size_t kf8_boundary = 0;
    std::string mobi_html;
    std::set<size_t> processed_records;
    std::vector<std::string> warnings;

    MobiReader(std::string_view raw, bool try_extra_data_fix)
        : pdb(read_pdb(raw)), bh(header0(pdb, try_extra_data_fix))
    {
        mobi6_encryption_ = bh.encryption_type;
        const auto k8i = bh.exth ? bh.exth->kf8_header : std::nullopt;
        // calibre: mobi_version == 8 and hasattr(book_header, 'skelidx'); the attribute always
        // exists on a non-ancient header.
        if (bh.mobi_version == 8 && !bh.ancient)
            kf8_type = "standalone";
        else if (k8i && *k8i >= 1 && *k8i - 1 < pdb.sections.size() && pdb.sections[*k8i - 1] == "BOUNDARY")
        {
            try
            {
                if (*k8i >= pdb.sections.size())
                    throw Corrupt("KF8 header");
                BookHeader kf8(pdb.sections[*k8i], pdb.ident, false);
                kf8.kf8_first_image_index = kf8.first_image_index + *k8i;
                kf8.mobi6_records = bh.records;
                kf8.first_image_index = bh.first_image_index;
                if (kf8.compression == "DH")
                    kf8.huff_offset += *k8i;
                bh = std::move(kf8);
                kf8_type = "joint";
                kf8_boundary = *k8i - 1;
            }
            catch (const Corrupt &)
            {
            }
        }
    }
    void check_for_drm() const
    {
        // calibre checks the header in use (the KF8 one for joint files); the MOBI 6 header of a
        // joint file is checked too, so a book encrypted in either part is never half-read.
        if (bh.encryption_type != 0 || mobi6_encryption_ != 0)
        {
            const auto name = bh.exth && !bh.exth->title.empty() ? bh.exth->title : pdb.name;
            throw Fatal("《" + name + "》受 DRM 加密保护，无法导入。DR Reader 仅支持无 DRM 的 MOBI / AZW3 电子书");
        }
    }
    size_t sizeof_trailing_entries(std::string_view data)
    {
        const auto entry = [&](int64_t psize) -> std::optional<uint64_t> {
            uint32_t bitpos = 0;
            uint64_t result = 0;
            while (true)
            {
                if (psize <= 0 || psize > int64_t(data.size()))
                    return std::nullopt;
                const auto v = static_cast<uint8_t>(data[psize - 1]);
                result |= uint64_t(v & 0x7F) << bitpos;
                bitpos += 7;
                psize -= 1;
                if ((v & 0x80) || bitpos >= 28 || psize == 0)
                    return result;
            }
        };
        uint64_t num = 0;
        const int64_t size = int64_t(data.size());
        for (uint32_t flags = bh.extra_flags >> 1; flags; flags >>= 1)
            if (flags & 1)
            {
                const auto value = entry(size - int64_t(num));
                if (!value)
                {
                    warn_trailing();
                    return 0;
                }
                num += *value;
            }
        if (bh.extra_flags & 1)
        {
            const int64_t off = size - int64_t(num) - 1;
            num += off >= 0 && off < size ? (static_cast<uint8_t>(data[off]) & 0x3) + 1 : 1;
        }
        return static_cast<size_t>(std::min<uint64_t>(num, data.size()));
    }
    std::string_view text_section(size_t index)
    {
        const auto data = pdb.sections[index];
        return data.substr(0, data.size() - sizeof_trailing_entries(data));
    }
    void extract_text(size_t offset)
    {
        std::vector<std::string_view> sections;
        for (size_t i = offset; i < std::min<size_t>(size_t(bh.records) + offset, pdb.sections.size()); ++i)
            sections.push_back(text_section(i));
        for (size_t i = offset - 1; i < size_t(bh.records) + offset; ++i)
            processed_records.insert(i);
        mobi_html.clear();
        if (bh.compression == "DH")
        {
            std::vector<std::string_view> huffs;
            for (size_t i = bh.huff_offset; i < size_t(bh.huff_offset) + bh.huff_number; ++i)
            {
                if (i >= pdb.sections.size())
                    throw Corrupt("HUFF record");
                huffs.push_back(pdb.sections[i]);
                processed_records.insert(i);
            }
            HuffcdicReader huff(huffs);
            for (auto s : sections)
                mobi_html += huff.unpack(s);
        }
        else if (bh.compression == std::string_view("\0\2", 2))
            for (auto s : sections)
                mobi_html += palmdoc_decompress(s);
        else if (bh.compression == std::string_view("\0\1", 2))
            for (auto s : sections)
                mobi_html += s;
        else
            throw Fatal("不支持的 MOBI 压缩方式");
        if (!mobi_html.empty() && mobi_html.back() == '#')
            mobi_html.pop_back();
        if (bh.ancient && lower(slice(mobi_html, 0, 300)).find("<html") == std::string::npos)
            mobi_html = replace_all(mobi_html, "\r ", "\n\n ");
        mobi_html.erase(std::remove(mobi_html.begin(), mobi_html.end(), '\0'), mobi_html.end());
        if (!bh.utf8)
            mobi_html.erase(std::remove_if(mobi_html.begin(), mobi_html.end(), [](char c) { return c == '\x1e' || c == '\x02'; }),
                            mobi_html.end());
    }

  private:
    bool warned_ = false;
    uint16_t mobi6_encryption_ = 0;
    static BookHeader header0(const Pdb &pdb, bool fix)
    {
        if (pdb.sections.empty())
            throw Fatal("不是有效的 MOBI / AZW3 电子书");
        return BookHeader(pdb.sections[0], pdb.ident, fix);
    }
    void warn_trailing()
    {
        if (!warned_)
            warnings.push_back("MOBI 记录尾部数据已损坏，部分文字可能显示异常");
        warned_ = true;
    }
};

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/chardet.py strip_encoding_declarations (first 50 KB).
std::string strip_encoding_declarations(std::string raw)
{
    size_t limit = std::min<size_t>(raw.size(), 50 * 1024);
    while (limit < raw.size() && (static_cast<unsigned char>(raw[limit]) & 0xC0) == 0x80)
        ++limit;
    auto prefix = raw.substr(0, limit);
    static const std::regex patterns[] = {
        std::regex(R"(<\?[^<>]+encoding\s*=\s*['"](.*?)['"][^<>]*>)", std::regex::icase),
        std::regex(R"(<meta\s+charset=['"]([-_a-z0-9]+)['"][^<>]*>(?:\s*</meta>){0,1})", std::regex::icase),
        std::regex(R"(<meta\s+?[^<>]*?content\s*=\s*['"][^'"]*?charset=([-_a-z0-9]+)[^'"]*?['"][^<>]*>(?:\s*</meta>){0,1})",
                   std::regex::icase)};
    for (const auto &pattern : patterns)
        prefix = std::regex_replace(prefix, pattern, "");
    return prefix + raw.substr(limit);
}

// Parses markup into an XHTML document: strict XML first (KF8 parts normally are), the tag-soup
// parser otherwise, like calibre's parse_html (src/calibre/ebooks/oeb/parse_utils.py).
void parse_markup(const std::string &markup, pugi::xml_document &doc, bool try_xml)
{
    const auto clean = clean_xml_chars(xml_compatible_entities(markup));
    if (try_xml && doc.load_buffer(clean.data(), clean.size(), pugi::parse_default | pugi::parse_ws_pcdata) &&
        local_name(doc.document_element()) == "html" && child_named(doc.document_element(), "body"))
        return;
    parse_html_soup(clean, doc);
}
std::string serialize_xhtml(pugi::xml_document &doc)
{
    auto html = doc.document_element();
    html.remove_attribute("xmlns");
    html.prepend_attribute("xmlns").set_value("http://www.w3.org/1999/xhtml");
    std::string out = "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n";
    for (auto node : doc.children())
        if (node.type() == pugi::node_element)
            out += xml_string(node);
    return out;
}
std::string node_inner_text(pugi::xml_node node)
{
    std::string out;
    std::function<void(pugi::xml_node)> visit = [&](pugi::xml_node n) {
        if (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata)
            out += n.value();
        for (auto c : n.children())
            visit(c);
    };
    visit(node);
    return out;
}
void collect_elements(pugi::xml_node node, std::vector<pugi::xml_node> &out)
{
    for (auto c : node.children())
        if (c.type() == pugi::node_element)
        {
            out.push_back(c);
            collect_elements(c, out);
        }
}
pugi::xml_node next_element(pugi::xml_node node)
{
    for (auto n = node.next_sibling(); n; n = n.next_sibling())
        if (n.type() == pugi::node_element)
            return n;
    return {};
}
// lxml's tag.tail: the text right after the element.
std::string tail_text(pugi::xml_node node)
{
    auto n = node.next_sibling();
    return n && (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata) ? n.value() : "";
}
// lxml's tag.text: the text before the first child element.
std::string head_text(pugi::xml_node node)
{
    auto n = node.first_child();
    return n && (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata) ? n.value() : "";
}

// Ported from calibre src/calibre/ebooks/__init__.py unit_convert (UNIT_RE). nullopt where calibre
// returns the unconverted string.
std::optional<double> unit_convert(const std::string &value, double base, double font, double dpi)
{
    const auto number = [](const std::string &s) -> std::optional<double> {
        const auto t = strip(s);
        if (t.empty())
            return std::nullopt;
        char *end = nullptr;
        const double v = std::strtod(t.c_str(), &end);
        return end && *end == '\0' ? std::optional<double>(v) : std::nullopt;
    };
    if (auto v = number(value))
        return *v * 72.0 / dpi;
    static const std::regex unit_re(R"(^(-*[0-9]*[.]?[0-9]*)\s*(%|em|ex|en|px|mm|cm|in|pt|pc|rem|q)$)");
    std::smatch m;
    if (!std::regex_match(value, m, unit_re) || m.str(1).empty())
        return std::nullopt;
    const double v = number(m.str(1)).value_or(0);
    const auto unit = m.str(2);
    if (unit == "%")
        return v / 100.0 * base;
    if (unit == "px")
        return v * 72.0 / dpi;
    if (unit == "in")
        return v * 72.0;
    if (unit == "pt")
        return v;
    if (unit == "em")
        return v * font;
    if (unit == "ex" || unit == "en")
        return v * font * 0.5;
    if (unit == "pc")
        return v * 12.0;
    if (unit == "mm")
        return v * 2.8346456693;
    if (unit == "cm")
        return v * 28.346456693;
    if (unit == "rem")
        return v * 12;
    if (unit == "q")
        return v * 0.708661417325;
    return std::nullopt;
}

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/reader/mobi6.py MobiReader.extract_content and
// helpers, producing index.html, styles.css and images/ for a MOBI 6 book.
class Mobi6Converter
{
  public:
    Mobi6Converter(MobiReader &reader, Package &out) : mr_(reader), out_(out) {}
    void run()
    {
        mr_.check_for_drm();
        mr_.extract_text(1);
        auto processed = add_anchors(mr_.mobi_html);
        std::string html = decode(processed, mr_.bh.utf8, Errors::ignore);
        html = replace_all(html, "</</", "</");
        html = fix_unclosed_end_tags(html);
        html = replace_all(html, "\xEF\xBB\xBF", "");
        html = remove_prefixed_tags(html);
        html = strip_encoding_declarations(std::move(html));
        html = xml_compatible_entities(html);
        extract_images();
        html = replace_page_breaks(html);
        html = cleanup_html(html);
        html = clean_xml_chars(html);
        pugi::xml_document doc;
        parse_html_soup(html, doc);
        auto root = doc.document_element();
        remove_all(root, "script");
        auto head = child_named(root, "head");
        if (!child_named(head, "title"))
            head.prepend_child("title").append_child(pugi::node_pcdata).set_value(clean_xml_chars(clean_ascii_chars(mr_.bh.title)).c_str());
        auto link = head.insert_child_after("link", child_named(head, "title"));
        link.append_attribute("type").set_value("text/css");
        link.append_attribute("href").set_value("styles.css");
        link.append_attribute("rel").set_value("stylesheet");
        upshift_markup(root);
        std::vector<pugi::xml_node> guides, metadata;
        std::vector<pugi::xml_node> all;
        collect_elements(root, all);
        for (auto e : all)
        {
            if (std::string_view(e.name()) == "guide")
                guides.push_back(e);
            else if (std::string_view(e.name()) == "metadata")
                metadata.push_back(e);
        }
        Metadata mi = metadata_from(mr_.bh);
        if (!metadata.empty() && !mr_.bh.exth)
            read_embedded_metadata(metadata.front(), mi);
        std::vector<std::pair<std::string, std::string>> refs; // type, href
        std::vector<pugi::xml_node> references;
        if (!guides.empty())
            collect_elements(guides.front(), references);
        for (auto ref : references)
            if (std::string_view(ref.name()) == "reference" && ref.attribute("href"))
                {
                    const std::string href = std::string("index.html") + ref.attribute("href").value();
                    refs.emplace_back(ref.attribute("type").value(), href);
                    out_.guide.emplace_back(ref.attribute("type").value(), ref.attribute("title").value(), href);
                }
        for (auto e : guides)
            e.parent().remove_child(e);
        for (auto e : metadata)
            if (e.parent())
                e.parent().remove_child(e);
        out_.mi = mi;
        create_toc(root, refs);
        // Cover: EXTH 201 first, else the first image (calibre: images/00001.jpg when present).
        if (mr_.bh.exth && mr_.bh.exth->cover_offset)
        {
            const auto found = image_names_.find(*mr_.bh.exth->cover_offset + 1);
            if (found != image_names_.end())
                out_.cover = "images/" + found->second;
        }
        else if (!embedded_cover_.empty())
            out_.cover = embedded_cover_;
        else if (image_names_.contains(1))
            out_.cover = "images/" + image_names_.at(1);
        std::string css = base_css;
        for (const auto &[cls, rule] : css_rules_)
            css += "." + cls + " { " + rule + " }\n\n";
        out_.files["index.html"] = serialize_xhtml(doc);
        out_.files["styles.css"] = css;
        out_.spine.push_back("index.html");
    }

  private:
    static constexpr const char *base_css = "\nbody { text-align: justify }\n\nblockquote { margin: 0em 0em 0em 2em; }\n\n"
                                            "p { margin: 0em; text-indent: 1.5em }\n\n.bold { font-weight: bold }\n\n"
                                            ".italic { font-style: italic }\n\n.underline { text-decoration: underline }\n\n"
                                            ".mbp_pagebreak {\n    page-break-after: always; margin: 0; display: block\n}\n\n\n";
    MobiReader &mr_;
    Package &out_;
    std::map<size_t, std::string> image_names_;
    std::vector<std::pair<std::string, std::string>> css_rules_; // ordered like calibre's dict
    std::unordered_map<size_t, std::optional<double>> left_margins_, text_indents_;
    std::string embedded_cover_;

    static void remove_all(pugi::xml_node root, const char *name)
    {
        std::vector<pugi::xml_node> all;
        collect_elements(root, all);
        for (auto e : all)
            if (std::string_view(e.name()) == name && e.parent())
                e.parent().remove_child(e);
    }
    // MobiReader.add_anchors: an anchor (or a filepos-id attribute) at every filepos target.
    static std::string add_anchors(const std::string &html)
    {
        std::set<uint64_t> positions;
        // link_pattern: <[^<>]+filepos=['"]{0,1}(\d+)[^<>]*>  (case-insensitive)
        for (size_t at = html.find('<'); at != html.npos;)
        {
            const auto stop = html.find_first_of("<>", at + 1);
            if (stop == html.npos)
                break;
            if (html[stop] == '<')
            {
                at = stop;
                continue;
            }
            const std::string_view tag(html.data() + at, stop - at);
            std::optional<uint64_t> last;
            for (size_t k = 2; k + 8 <= tag.size(); ++k)
                if (istarts(tag, k, "filepos="))
                {
                    size_t d = k + 8;
                    if (d < tag.size() && (tag[d] == '"' || tag[d] == '\''))
                        ++d;
                    size_t e = d;
                    while (e < tag.size() && std::isdigit(static_cast<unsigned char>(tag[e])))
                        ++e;
                    if (e > d && e - d < 19)
                        last = std::stoull(std::string(tag.substr(d, e - d)));
                }
            if (last)
                positions.insert(*last);
            at = html.find('<', stop + 1);
        }
        std::string out;
        out.reserve(html.size() + positions.size() * 32);
        size_t pos = 0;
        for (const auto oend : positions)
        {
            if (oend == 0)
                continue;
            int64_t end = int64_t(std::min<uint64_t>(oend, html.size()));
            const int64_t l = pfind(html, '<', size_t(end)), r = pfind(html, '>', size_t(end));
            std::string anchor = "<a id=\"filepos" + std::to_string(oend) + "\"></a>";
            if (r > -1 && (r < l || l == end || l == -1))
            {
                const int64_t p = prfind(html, '<', size_t(end) + 1);
                const auto tag = slice(html, size_t(std::max<int64_t>(p, 0)), size_t(r) + 1);
                bool end_tag = false;
                if (p > -1)
                {
                    size_t k = size_t(p) + 1;
                    while (k < size_t(r) && is_space(html[k]))
                        ++k;
                    end_tag = k < size_t(r) && html[k] == '/';
                }
                if (int64_t(pos) < end && p > -1 && !end_tag && !tag.ends_with("/>"))
                {
                    anchor = " filepos-id=\"filepos" + std::to_string(oend) + "\"";
                    end = r;
                }
                else
                    end = r + 1;
            }
            // calibre would move `pos` backwards here when two targets share a tag, duplicating text.
            end = std::max<int64_t>(end, int64_t(pos));
            out.append(html, pos, size_t(end) - pos);
            out += anchor;
            pos = size_t(end);
        }
        out.append(html, pos);
        // Remove anchors placed inside entities: &([^;]*?)(<a id="filepos\d+"></a>)([^;]*);
        std::string fixed;
        fixed.reserve(out.size());
        size_t at = 0;
        while (at < out.size())
        {
            const auto amp = out.find('&', at);
            if (amp == out.npos)
                break;
            const auto semi = out.find(';', amp + 1);
            bool moved = false;
            if (semi != out.npos)
            {
                const auto a = out.find("<a id=\"filepos", amp + 1);
                if (a != out.npos && a < semi)
                {
                    size_t d = a + 14;
                    while (d < out.size() && std::isdigit(static_cast<unsigned char>(out[d])))
                        ++d;
                    if (d > a + 14 && out.compare(d, 6, "\"></a>") == 0 && d + 6 <= semi)
                    {
                        const size_t e = d + 6;
                        fixed.append(out, at, amp + 1 - at);
                        fixed.append(out, amp + 1, a - amp - 1);
                        fixed.append(out, e, semi - e);
                        fixed += ';';
                        fixed.append(out, a, e - a);
                        at = semi + 1;
                        moved = true;
                    }
                }
            }
            if (!moved)
            {
                fixed.append(out, at, amp + 1 - at);
                at = amp + 1;
            }
        }
        fixed.append(out, std::min(at, out.size()));
        return fixed;
    }
    // re.sub(r'</([a-zA-Z]+)<', r'</\1><', html)
    static std::string fix_unclosed_end_tags(const std::string &html)
    {
        std::string out;
        out.reserve(html.size());
        size_t i = 0;
        while (i < html.size())
        {
            if (html.compare(i, 2, "</") == 0)
            {
                size_t k = i + 2;
                while (k < html.size() && std::isalpha(static_cast<unsigned char>(html[k])))
                    ++k;
                if (k > i + 2 && k < html.size() && html[k] == '<')
                {
                    out.append(html, i, k - i);
                    out += "><";
                    i = k + 1;
                    continue;
                }
            }
            out += html[i++];
        }
        return out;
    }
    // re.sub(r'</{0,1}[a-zA-Z]+:\s+[^>]*>', '', html): tags such as <o: p> break the pipeline.
    static std::string remove_prefixed_tags(const std::string &html)
    {
        std::string out;
        out.reserve(html.size());
        size_t i = 0;
        while (i < html.size())
        {
            if (html[i] == '<')
            {
                size_t k = i + 1;
                if (k < html.size() && html[k] == '/')
                    ++k;
                const size_t name = k;
                while (k < html.size() && std::isalpha(static_cast<unsigned char>(html[k])))
                    ++k;
                if (k > name && k + 1 < html.size() && html[k] == ':' && is_space(html[k + 1]))
                {
                    const auto gt = html.find('>', k + 1);
                    if (gt != html.npos)
                    {
                        i = gt + 1;
                        continue;
                    }
                }
            }
            out += html[i++];
        }
        return out;
    }
    // MobiReader.PAGE_BREAK_PAT.sub(r'<div \1 class="mbp_pagebreak" />', html)
    static std::string replace_page_breaks(const std::string &html)
    {
        const auto skip_ws = [&](size_t k) {
            while (k < html.size() && is_space(html[k]))
                ++k;
            return k;
        };
        // <\s*/{0,1}\s*mbp:pagebreak  -> position after the name, or npos
        const auto open = [&](size_t i) -> size_t {
            if (i >= html.size() || html[i] != '<')
                return std::string::npos;
            size_t k = skip_ws(i + 1);
            if (k < html.size() && html[k] == '/')
                k = skip_ws(k + 1);
            return istarts(html, k, "mbp:pagebreak") ? k + 13 : std::string::npos;
        };
        std::string out;
        out.reserve(html.size());
        size_t i = 0;
        while (i < html.size())
        {
            auto k = open(i);
            if (k == std::string::npos)
            {
                out += html[i++];
                continue;
            }
            std::string attributes;
            if (k < html.size() && is_space(html[k]))
            {
                size_t a = k;
                while (a < html.size() && html[a] != '/' && html[a] != '>')
                    ++a;
                attributes = html.substr(k, a - k);
                k = a;
            }
            if (k < html.size() && html[k] == '/')
                ++k;
            k = skip_ws(k);
            if (k >= html.size() || html[k] != '>')
            {
                out += html[i++];
                continue;
            }
            k = skip_ws(k + 1);
            // (?:<\s*/{0,1}\s*mbp:pagebreak\s*/{0,1}\s*>)*
            while (true)
            {
                auto m = open(k);
                if (m == std::string::npos)
                    break;
                m = skip_ws(m);
                if (m < html.size() && html[m] == '/')
                    m = skip_ws(m + 1);
                if (m >= html.size() || html[m] != '>')
                    break;
                k = m + 1;
            }
            out += "<div " + attributes + " class=\"mbp_pagebreak\" />";
            i = k;
        }
        return out;
    }
    // MobiReader.cleanup_html
    std::string cleanup_html(std::string html) const
    {
        for (const char *unit : {"", "pt", "px", "ex", "em", "%"})
            html = replace_all(html, std::string("<div height=\"0") + unit + "\"></div>", "");
        if (mr_.bh.ancient && lower(slice(mr_.mobi_html, 0, 300)).find("<html") == std::string::npos)
            html = "<html><p>" + replace_all(html, "\n\n", "<p>") + "</html>";
        html = replace_all(html, "\r\n", "\n");
        html = replace_all(html, "> <", ">\n<");
        html = replace_all(html, "<mbp: ", "<mbp:");
        html = remove_tags(html, [](const std::string &h, size_t i) -> size_t { // <\?xml[^>]*>
            if (h.compare(i, 5, "<?xml") != 0)
                return 0;
            const auto gt = h.find('>', i);
            return gt == h.npos ? 0 : gt + 1 - i;
        });
        html = remove_tags(html, [](const std::string &h, size_t i) -> size_t { // <\s*(/?)\s*o:p[^>]*>
            size_t k = i + 1;
            while (k < h.size() && is_space(h[k]))
                ++k;
            if (k < h.size() && h[k] == '/')
                ++k;
            while (k < h.size() && is_space(h[k]))
                ++k;
            if (h.compare(k, 3, "o:p") != 0)
                return 0;
            const auto gt = h.find('>', k);
            return gt == h.npos ? 0 : gt + 1 - i;
        });
        html = swap_style_and_paragraph(html);
        // calibre counts '</body>' matches against a str, so every match lands in `htmls`.
        size_t closes = 0;
        for (const char *tag : {"</body>", "</html>"})
            for (auto at = html.find(tag); at != html.npos; at = html.find(tag, at + 1))
                ++closes;
        if (closes > 1)
            html = replace_all(html, "</html>", "");
        return html;
    }
    template <class Match> static std::string remove_tags(const std::string &html, Match match)
    {
        std::string out;
        out.reserve(html.size());
        for (size_t i = 0; i < html.size();)
        {
            const size_t length = html[i] == '<' ? match(html, i) : 0;
            if (length)
                i += length;
            else
                out += html[i++];
        }
        return out;
    }
    // The four "swap inline and block level elements" substitutions of cleanup_html.
    static std::string swap_style_and_paragraph(const std::string &h)
    {
        const auto ws = [&](size_t k) {
            while (k < h.size() && is_space(h[k]))
                ++k;
            return k;
        };
        // <(h\d+|i|b|u|em|small|big|strong|tt)> or the closing form, then \s*; returns the end.
        const auto style_tag = [&](size_t k, bool closing) -> size_t {
            if (k >= h.size() || h[k] != '<')
                return 0;
            size_t n = k + 1;
            if (closing)
            {
                if (n >= h.size() || h[n] != '/')
                    return 0;
                ++n;
            }
            size_t e = n;
            if (e < h.size() && (h[e] == 'h' || h[e] == 'H'))
            {
                size_t d = e + 1;
                while (d < h.size() && std::isdigit(static_cast<unsigned char>(h[d])))
                    ++d;
                if (d > e + 1 && d < h.size() && h[d] == '>')
                    return ws(d + 1);
            }
            for (const char *name : {"strong", "small", "big", "em", "tt", "i", "b", "u"})
            {
                const size_t len = std::strlen(name);
                if (istarts(h, e, name) && e + len < h.size() && h[e + len] == '>')
                    return ws(e + len + 1);
            }
            return 0;
        };
        // <p[^>]*> (or </p[^>]*>) -> end after '>'
        const auto para = [&](size_t k, bool closing) -> size_t {
            if (!istarts(h, k, closing ? "</p" : "<p"))
                return 0;
            const auto gt = h.find('>', k);
            return gt == h.npos ? 0 : gt + 1;
        };
        // <(blockquote|div)[^>]*> (or closing) then \s*
        const auto block = [&](size_t k, bool closing) -> size_t {
            const std::string prefix = closing ? "</" : "<";
            if (!istarts(h, k, prefix + "blockquote") && !istarts(h, k, prefix + "div"))
                return 0;
            const auto gt = h.find('>', k);
            return gt == h.npos ? 0 : ws(gt + 1);
        };
        std::string out;
        out.reserve(h.size());
        for (size_t i = 0; i < h.size();)
        {
            if (h[i] != '<')
            {
                out += h[i++];
                continue;
            }
            // (styletags){1,}(<p[^>]*>) -> para + styletags
            size_t k = i, count = 0;
            while (size_t e = style_tag(k, false))
            {
                k = e;
                ++count;
            }
            if (count)
                if (size_t e = para(k, false))
                {
                    out.append(h, k, e - k);
                    out.append(h, i, k - i);
                    i = e;
                    continue;
                }
            // (</p[^>]*>)\s*((</styletag>\s*){1,}) -> styletags + para
            if (size_t e = para(i, true))
            {
                size_t s = ws(e), m = s;
                count = 0;
                while (size_t f = style_tag(m, true))
                {
                    m = f;
                    ++count;
                }
                if (count)
                {
                    out.append(h, s, m - s);
                    out.append(h, i, e - i);
                    i = m;
                    continue;
                }
            }
            // ((</(blockquote|div)[^>]*>\s*){1,})(</p[^>]*>) -> para + blockquote
            k = i;
            count = 0;
            while (size_t e = block(k, true))
            {
                k = e;
                ++count;
            }
            if (count)
                if (size_t e = para(k, true))
                {
                    out.append(h, k, e - k);
                    out.append(h, i, k - i);
                    i = e;
                    continue;
                }
            // (<p[^>]*>)\s*((<(blockquote|div)[^>]*>\s*){1,}) -> blockquote + para
            if (size_t e = para(i, false))
            {
                size_t s = ws(e), m = s;
                count = 0;
                while (size_t f = block(m, false))
                {
                    m = f;
                    ++count;
                }
                if (count)
                {
                    out.append(h, s, m - s);
                    out.append(h, i, e - i);
                    i = m;
                    continue;
                }
            }
            out += h[i++];
        }
        return out;
    }
    // MobiReader.extract_images: every record from first_image_index that is not text.
    void extract_images()
    {
        size_t image_index = 0;
        int64_t start = mr_.bh.first_image_index;
        if (start > int64_t(mr_.pdb.sections.size()) || start < 0)
            start = 0; // BAEN PRC files have bad headers
        for (size_t i = size_t(start); i < mr_.pdb.sections.size(); ++i)
        {
            if (mr_.processed_records.contains(i))
                continue;
            mr_.processed_records.insert(i);
            const auto data = mr_.pdb.sections[i];
            ++image_index;
            const auto sig = slice(data, 0, 4);
            if (sig == "FLIS" || sig == "FCIS" || sig == "SRCS" || sig == "\xE9\x8E\r\n" || sig == "RESC" ||
                sig == "BOUN" || sig == "FDST" || sig == "DATP" || sig == "AUDI" || sig == "VIDE")
                continue;
            auto type = image_type(data);
            if (type != "jpeg" && type != "jpg" && type != "gif" && type != "png" && type != "bmp")
                continue;
            if (type == "jpeg")
                type = "jpg";
            const auto name = pad5(image_index) + "." + type;
            image_names_[image_index] = name;
            out_.files["images/" + name] = std::string(data);
        }
    }
    static std::string ensure_unit(std::string raw)
    {
        if (!raw.empty() && std::isdigit(static_cast<unsigned char>(raw.back())))
            raw += "px";
        return raw;
    }
    // MobiReader.upshift_markup: presentational attributes to CSS classes, recindex images,
    // filepos links and anchors.
    void upshift_markup(pugi::xml_node root)
    {
        static const std::map<std::string, std::string> size_map{{"xx-small", "0.5"}, {"x-small", "1"}, {"small", "2"},
                                                                 {"medium", "3"}, {"large", "4"}, {"x-large", "5"},
                                                                 {"xx-large", "6"}};
        static const std::set<std::string> block_tags{"h1", "h2", "h3", "h4", "h5", "h6", "div", "p"};
        const auto barename = [](const std::string &x) { return x.substr(x.rfind(':') == x.npos ? 0 : x.rfind(':') + 1); };
        {
            std::vector<pugi::xml_node> all;
            collect_elements(root, all);
            for (auto e : all)
                if (std::string_view(e.name()) == "ncx" && e.parent())
                    e.parent().remove_child(e);
        }
        std::vector<pugi::xml_node> elements{root};
        collect_elements(root, elements);
        std::vector<pugi::xml_node> svg_tags, forwardable, pagebreak_anchors;
        for (size_t i = 0; i < elements.size(); ++i)
        {
            auto tag = elements[i];
            std::string name = tag.name();
            if (tag != root)
                tag.remove_attribute("xmlns");
            for (auto a = tag.first_attribute(); a;)
            {
                auto next = a.next_attribute();
                if (std::string_view(a.name()).find(':') != std::string_view::npos)
                    tag.remove_attribute(a);
                a = next;
            }
            if (barename(name) == "svg")
                svg_tags.push_back(tag);
            static const std::set<std::string> semantic{"country-region", "place", "placetype", "placename", "state",
                                                        "city", "street", "address", "content", "form"};
            if (semantic.contains(barename(lower(name))))
            {
                tag.set_name(name == "content" || name == "form" ? "div" : "span");
                while (tag.first_attribute())
                    tag.remove_attribute(tag.first_attribute());
                continue;
            }
            std::vector<std::string> styles;
            const auto pop = [&](const char *key) -> std::optional<std::string> {
                auto a = tag.attribute(key);
                if (!a)
                    return std::nullopt;
                std::string v = a.value();
                tag.remove_attribute(a);
                return v;
            };
            static const std::regex digits(R"(\d+)");
            if (auto style = pop("style"))
            {
                const auto s = strip(*style);
                if (!s.empty())
                    styles.push_back(s);
            }
            if (auto h = pop("height"))
            {
                const auto height = strip(*h);
                if (!height.empty() && height.find_first_of("<>") == height.npos && std::regex_search(height, digits))
                {
                    if (name == "table" || name == "td" || name == "tr")
                    {
                    }
                    else if (name == "img")
                        tag.append_attribute("height").set_value(height.c_str());
                    else if (name == "div" && !tag.first_child() && strip(tail_text(tag)).empty())
                    {
                        // Paragraph spacer: a no-break space keeps renderers from dropping it.
                        tag.append_child(pugi::node_pcdata).set_value("\xC2\xA0");
                        styles.push_back("height: " + ensure_unit(height));
                    }
                    else
                        styles.push_back("margin-top: " + ensure_unit(height));
                }
            }
            if (auto w = pop("width"))
            {
                const auto width = strip(*w);
                if (!width.empty() && std::regex_search(width, digits))
                {
                    if (name == "table" || name == "td" || name == "tr")
                    {
                    }
                    else if (name == "img")
                        tag.append_attribute("width").set_value(width.c_str());
                    else
                    {
                        const auto ewidth = ensure_unit(width);
                        styles.push_back("text-indent: " + ewidth);
                        text_indents_[tag.hash_value()] = unit_convert(ewidth, 12, 500, 166);
                        if (width.starts_with('-'))
                        {
                            styles.push_back("margin-left: " + ensure_unit(width.substr(1)));
                            left_margins_[tag.hash_value()] = unit_convert(ewidth.substr(1), 12, 500, 166);
                        }
                    }
                }
            }
            if (auto a = pop("align"))
            {
                const auto align = lower(strip(*a));
                if (!align.empty())
                    styles.push_back(align == "baseline" ? "vertical-align: " + align : "text-align: " + align);
            }
            if (name == "hr")
            {
                if (mr_.bh.mobi_version == 1)
                {
                    tag.set_name("div");
                    styles.push_back("page-break-before: always");
                    styles.push_back("display: block");
                    styles.push_back("margin: 0");
                }
            }
            else if (name == "i" || name == "u" || name == "b")
            {
                tag.set_name("span");
                tag.remove_attribute("class");
                tag.append_attribute("class").set_value(name == "i" ? "italic" : name == "u" ? "underline" : "bold");
            }
            else if (name == "font")
            {
                const auto sz = lower(tag.attribute("size").value());
                char *end = nullptr;
                std::strtod(sz.c_str(), &end);
                const bool numeric = !sz.empty() && end && *end == '\0';
                if (!numeric && size_map.contains(sz))
                    tag.attribute("size").set_value(size_map.at(sz).c_str());
            }
            else if (name == "img")
            {
                std::optional<std::string> recindex;
                for (const char *attr : {"lowrecindex", "recindex", "hirecindex"})
                {
                    auto v = pop(attr);
                    if (v && !v->empty())
                        recindex = v;
                }
                if (recindex)
                {
                    const auto t = strip(*recindex);
                    char *end = nullptr;
                    const long long index = std::strtoll(t.c_str(), &end, 10);
                    if (!t.empty() && end && *end == '\0' && index >= 0)
                    {
                        const auto found = image_names_.find(size_t(index));
                        const auto src = "images/" + (found != image_names_.end() ? found->second : pad5(size_t(index)) + ".jpg");
                        tag.remove_attribute("src");
                        tag.append_attribute("src").set_value(src.c_str());
                    }
                }
                for (const char *attr : {"width", "height"})
                    if (auto a = tag.attribute(attr))
                    {
                        const auto val = lower(a.value());
                        if (val.ends_with("em"))
                        {
                            char *end = nullptr;
                            const auto number = val.substr(0, val.size() - 2);
                            double v = std::strtod(number.c_str(), &end);
                            if (!number.empty() && end && *end == '\0')
                            {
                                v *= 16 * (168.451 / 72); // Assume this was set using the Kindle profile
                                a.set_value((std::to_string(int(v)) + "px").c_str());
                            }
                            else
                                tag.remove_attribute(a);
                        }
                        else if (val.ends_with('%'))
                            tag.remove_attribute(a);
                    }
            }
            else if (name == "pre" && head_text(tag).empty())
                tag.set_name("div");
            if (std::string_view(tag.attribute("class").value()) == "mbp_pagebreak" && std::string_view(tag.name()) == "div" &&
                tag.attribute("filepos-id"))
                pagebreak_anchors.push_back(tag);
            if (auto c = pop("color"))
                styles.push_back("color: " + *c);
            if (auto c = pop("bgcolor"))
                styles.push_back("background-color: " + *c);
            if (auto id = pop("filepos-id"))
            {
                tag.remove_attribute("id");
                tag.append_attribute("id").set_value(id->c_str());
                if (auto n = tag.attribute("name"); n && *id != n.value())
                    n.set_value(id->c_str());
            }
            if (auto filepos = pop("filepos"))
            {
                const auto t = strip(*filepos);
                char *end = nullptr;
                const long long value = std::strtoll(t.c_str(), &end, 10);
                if (!t.empty() && end && *end == '\0')
                {
                    tag.remove_attribute("href");
                    tag.append_attribute("href").set_value(("#filepos" + std::to_string(value)).c_str());
                }
            }
            if (std::string_view(tag.name()) == "a" && std::string_view(tag.attribute("id").value()).starts_with("filepos") &&
                !tag.first_child() && strip(tail_text(tag)).empty())
                if (auto next = next_element(tag); next && block_tags.contains(next.name()))
                    forwardable.push_back(tag); // empty anchor right before a block: move the id
            if (!styles.empty())
            {
                std::string rule;
                for (const auto &s : styles)
                    rule += (rule.empty() ? "" : "; ") + s;
                std::string ncls;
                for (const auto &[sel, srule] : css_rules_)
                    if (srule == rule)
                    {
                        ncls = sel;
                        break;
                    }
                if (ncls.empty())
                {
                    ncls = "calibre_" + std::to_string(i);
                    css_rules_.emplace_back(ncls, rule);
                }
                std::string cls = tag.attribute("class").value();
                cls += (cls.empty() ? "" : " ") + ncls;
                tag.remove_attribute("class");
                tag.append_attribute("class").set_value(cls.c_str());
            }
        }
        for (auto svg : svg_tags)
        {
            auto parent = svg.parent();
            if (!parent)
                continue;
            std::vector<pugi::xml_node> images, all;
            collect_elements(svg, all);
            for (auto e : all)
                if (std::string_view(e.name()) == "img" && e.attribute("src"))
                    images.push_back(e);
            // lxml's parent.insert(index, img) for each image: they end up in reverse order.
            pugi::xml_node anchor = svg;
            for (auto img : images)
            {
                while (img.first_child())
                    img.remove_child(img.first_child());
                anchor = parent.insert_move_before(img, anchor);
            }
            parent.remove_child(svg);
        }
        for (auto tag : pagebreak_anchors)
        {
            const std::string anchor = tag.attribute("id").value();
            tag.remove_attribute("id");
            tag.remove_attribute("name");
            auto parent = tag.parent();
            auto after = tag;
            if (auto t = tag.next_sibling(); t && t.type() == pugi::node_pcdata)
                after = t; // lxml keeps the div's tail text before the new anchor
            auto a = parent.insert_child_after("a", after);
            a.append_attribute("id").set_value(anchor.c_str());
            if (auto next = next_element(a); next && block_tags.contains(next.name()))
                forwardable.push_back(a);
        }
        for (auto tag : forwardable)
        {
            auto block = next_element(tag);
            auto parent = tag.parent();
            if (!block || !parent)
                continue;
            if (block.attribute("id"))
                block.prepend_move(tag);
            else
            {
                block.append_attribute("id").set_value(tag.attribute("id").value());
                parent.remove_child(tag);
            }
        }
    }
    void read_embedded_metadata(pugi::xml_node metadata, Metadata &mi)
    {
        std::vector<pugi::xml_node> all;
        collect_elements(metadata, all);
        bool titled = false;
        for (auto e : all)
        {
            const auto name = local_name(e);
            const auto text = strip(node_inner_text(e));
            if (text.empty())
                continue;
            if (name == "title" && !titled)
            {
                mi.title = text;
                titled = true;
            }
            else if (name == "creator")
                mi.authors.push_back(text);
            else if (name == "publisher")
                mi.publisher = text;
            else if (name == "description")
                mi.comments = text;
            else if (name == "language")
                mi.language = text;
            else if (name == "subject")
                mi.tags.push_back(text);
        }
    }
    // MobiReader.get_left_whitespace
    double left_whitespace(pugi::xml_node tag) const
    {
        double ans = 0;
        for (auto parent = tag; parent && parent.type() == pugi::node_element; parent = parent.parent())
        {
            double lm = 0, ti = 0;
            const std::string_view name = parent.name();
            if (name == "p")
                ti = 1.5 * 500; // unit_convert('1.5em', 12, 500, 166)
            if (name == "blockquote")
                lm = 2 * 500; // unit_convert('2em', 12, 500, 166)
            if (auto f = left_margins_.find(parent.hash_value()); f != left_margins_.end())
                lm = f->second.value_or(0);
            if (auto f = text_indents_.find(parent.hash_value()); f != text_indents_.end())
                ti = f->second.value_or(0);
            ans += lm + ti;
        }
        return ans;
    }
    // MobiReader.create_opf (TOC part) and structure_toc.
    void create_toc(pugi::xml_node root, const std::vector<std::pair<std::string, std::string>> &refs)
    {
        std::string toc;
        for (const auto &[type, href] : refs)
            if (lower(type) == "toc")
                toc = href;
        if (toc.empty())
            return;
        const auto hash = toc.find('#');
        const auto fragment = hash == toc.npos ? std::string() : toc.substr(hash + 1);
        std::vector<pugi::xml_node> all;
        collect_elements(root, all);
        pugi::xml_node target;
        for (auto e : all)
            if (std::string_view(e.attribute("id").value()) == fragment)
                target = e;
        if (!target)
            return;
        struct Item
        {
            std::string href, fragment, text;
            int left_space;
        };
        std::vector<Item> items;
        bool reached = false, found = false;
        for (auto x : all)
        {
            if (x == target)
            {
                reached = true;
                continue;
            }
            if (reached && std::string_view(x.name()) == "a")
            {
                const std::string href = x.attribute("href").value();
                static const std::regex url(R"(^\w+://)");
                if (!href.empty() && !std::regex_search(href, url))
                {
                    std::string text;
                    std::function<void(pugi::xml_node)> texts = [&](pugi::xml_node n) {
                        if (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata)
                            text += (text.empty() ? "" : " ") + strip(n.value());
                        for (auto c : n.children())
                            texts(c);
                    };
                    texts(x);
                    items.push_back({toc.substr(0, hash), href.substr(1), decode_references(text), int(left_whitespace(x))});
                    found = true;
                }
            }
            if (reached && found && std::string_view(x.attribute("class").value()) == "mbp_pagebreak")
                break;
        }
        std::set<int> indent_vals;
        for (const auto &item : items)
            indent_vals.insert(item.left_space);
        if (indent_vals.size() > 6 || indent_vals.size() < 2)
        {
            for (const auto &item : items)
                out_.toc.add(item.href, item.fragment, item.text);
            return;
        }
        const std::vector<int> levels(indent_vals.begin(), indent_vals.end());
        std::vector<TocNode *> last_found(levels.size(), nullptr);
        for (const auto &item : items)
        {
            const size_t level = std::find(levels.begin(), levels.end(), item.left_space) - levels.begin();
            TocNode *parent = &out_.toc;
            for (size_t k = level; k-- > 0;)
                if (last_found[k])
                {
                    parent = last_found[k];
                    break;
                }
            last_found[level] = parent->add(item.href, item.fragment, item.text);
        }
    }
};

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/utils.py read_font_record.
struct FontRecord
{
    std::string data, ext = "failed", error;
    bool encrypted = false;
};
FontRecord read_font_record(std::string_view data, size_t extent = 1040)
{
    FontRecord ans;
    ans.data = std::string(data);
    uint32_t usize, flags, dstart, xor_len, xor_start;
    try
    {
        usize = be32(data, 4);
        flags = be32(data, 8);
        dstart = be32(data, 12);
        xor_len = be32(data, 16);
        xor_start = be32(data, 20);
    }
    catch (const Corrupt &)
    {
        ans.error = "Failed to read font record header fields";
        return ans;
    }
    std::string font(slice(data, dstart));
    if (flags & 0b10)
    {
        const auto key = slice(data, xor_start, size_t(xor_start) + xor_len);
        if (!key.empty())
        {
            extent = std::min(extent, font.size());
            for (size_t n = 0; n < extent; ++n)
                font[n] = char(font[n] ^ key[n % key.size()]);
        }
        ans.encrypted = true;
    }
    if (flags & 0b1)
    {
        std::string out(usize, '\0');
        mz_ulong length = usize;
        if (usize > 64u * 1024 * 1024 ||
            mz_uncompress(reinterpret_cast<unsigned char *>(out.data()), &length,
                          reinterpret_cast<const unsigned char *>(font.data()), mz_ulong(font.size())) != MZ_OK)
        {
            ans.error = "Failed to zlib decompress font data";
            return ans;
        }
        if (length != usize)
        {
            ans.error = "Uncompressed font size mismatch";
            return ans;
        }
        font = std::move(out);
    }
    const auto sig = slice(font, 0, 4);
    ans.ext = sig == std::string_view("\0\1\0\0", 4) || sig == "true" || sig == "ttcf" ? "ttf" : sig == "OTTO" ? "otf" : "dat";
    ans.data = std::move(font);
    return ans;
}

// The placeholder image calibre's AZW3 writer stores for missing images
// (src/calibre/ebooks/mobi/writer2/resources.py PLACEHOLDER_GIF).
const std::string_view placeholder_gif(
    "GIF89a\x01\x00\x01\x00\xf0\x00\x00\x00\x00\x00\xff\xff\xff!\xf9\x04\x01\x00\x00\x00\x00!\xfe "
    "calibre-placeholder-gif-for-azw3\x00,\x00\x00\x00\x00\x01\x00\x01\x00\x00\x02\x02" "D\x01\x00;",
    76);

// Ported from calibre src/calibre/ebooks/mobi/reader/containers.py Container.
struct Container
{
    bool is_image_container = false;
    size_t resource_index = 0;
    explicit Container(std::string_view data)
    {
        if (data.size() > 60 && data.substr(48, 4) == "EXTH")
        {
            const uint32_t length = be32(data, 52);
            size_t pos = 60;
            while (pos + 8 <= data.size() && pos < 60 + size_t(length) - 8)
            {
                const uint32_t idx = be32(data, pos);
                int64_t size = int64_t(be32(data, pos + 4));
                pos += 8;
                size -= 8;
                if (size < 0)
                    break;
                if (idx == 539)
                {
                    is_image_container = slice(data, pos, pos + size_t(size)) == "application/image";
                    break;
                }
                pos += size_t(size);
            }
        }
    }
    std::pair<std::string, std::string> load_image(std::string_view data)
    {
        ++resource_index;
        if (is_image_container)
        {
            const auto image = slice(data, 12);
            auto type = image_type(image);
            if (!type.empty())
                return {std::string(image), type};
        }
        return {};
    }
};

// ---------------------------------------------------------------------------------------------
// Ported from calibre src/calibre/ebooks/mobi/reader/mobi8.py Mobi8Reader and
// src/calibre/ebooks/mobi/reader/markup.py expand_mobi8_markup.
class Mobi8Converter
{
  public:
    Mobi8Converter(MobiReader &reader, Package &out) : mr_(reader), bh_(reader.bh), out_(out)
    {
        uint64_t seed = 14695981039346656037ull;
        for (char c : reader.pdb.raw)
            seed = (seed ^ static_cast<unsigned char>(c)) * 1099511628211ull;
        random_.seed(seed);
    }
    void run()
    {
        mr_.check_for_drm();
        aid_anchor_suffix_ = replace_all(uuid4(random_), "-", "");
        size_t offset = 1;
        if (mr_.kf8_type == "joint")
        {
            offset = mr_.kf8_boundary + 2;
            resource_offsets_.emplace_back(first_resource_index(bh_.first_image_index, bh_.mobi6_records.value_or(0), 1), offset - 2);
            resource_offsets_.emplace_back(first_resource_index(bh_.kf8_first_image_index.value_or(-1), bh_.records, offset),
                                           mr_.pdb.sections.size());
        }
        else
            resource_offsets_.emplace_back(first_resource_index(bh_.first_image_index, bh_.records, offset), mr_.pdb.sections.size());
        mr_.extract_text(offset);
        kf8_sections_.assign(mr_.pdb.sections.begin() + std::min(offset - 1, mr_.pdb.sections.size()), mr_.pdb.sections.end());
        cover_offset_ = bh_.exth ? bh_.exth->cover_offset : std::nullopt;
        read_indices();
        build_parts();
        create_guide();
        create_ncx();
        extract_resources();
        expand_text();
        write_opf();
    }

  private:
    struct Part
    {
        size_t num;
        std::string filename;
        uint64_t start, end;
    };
    struct Elem
    {
        uint64_t insert_pos;
        std::optional<std::string> toc_text;
        uint64_t file_number, sequence_number, start_pos, length;
    };
    struct File
    {
        size_t file_number;
        std::string name;
        uint64_t divtbl_count, start_position, length;
    };
    struct FlowInfo
    {
        std::string type, format, dir, fname;
    };
    struct GuideItem
    {
        std::string type, title;
        std::vector<uint64_t> pos_fid;
    };
    MobiReader &mr_;
    BookHeader &bh_;
    Package &out_;
    std::mt19937_64 random_;
    std::string aid_anchor_suffix_;
    std::vector<std::pair<size_t, size_t>> resource_offsets_;
    std::vector<std::string_view> kf8_sections_;
    std::optional<uint32_t> cover_offset_;
    std::set<std::string> linked_aids_;
    std::vector<std::pair<uint64_t, uint64_t>> flow_table_;
    std::vector<File> files_;
    std::vector<Elem> elems_;
    std::vector<GuideItem> guide_items_;
    std::vector<std::string> parts_, flows_;
    std::vector<Part> partinfo_;
    std::vector<FlowInfo> flowinfo_;
    std::vector<std::optional<std::string>> resource_map_;

    static size_t first_resource_index(int64_t first_image_index, uint64_t records, size_t first_text_record)
    {
        if (first_image_index == -1 || first_image_index == int64_t(NULL_INDEX) || first_image_index < 0)
            return size_t(records + first_text_record);
        return size_t(first_image_index);
    }
    void read_indices()
    {
        const bool utf8 = bh_.utf8;
        if (bh_.fdstidx != NULL_INDEX)
        {
            if (bh_.fdstidx >= kf8_sections_.size() || !kf8_sections_[bh_.fdstidx].starts_with("FDST"))
                throw Corrupt("KF8 does not have a valid FDST record");
            const auto header = kf8_sections_[bh_.fdstidx];
            const uint32_t sec_start = be32(header, 4), count = be32(header, 8);
            for (size_t i = 0; i < count; ++i)
                flow_table_.emplace_back(be32(header, sec_start + 8 * i), be32(header, sec_start + 8 * i + 4));
        }
        if (bh_.skelidx != NULL_INDEX)
        {
            const auto [table, cncx] = read_index(kf8_sections_, bh_.skelidx, utf8);
            for (size_t i = 0; i < table.entries.size(); ++i)
            {
                const auto &[text, tags] = table.entries[i];
                const auto &six = tag_values(tags, 6, 2);
                files_.push_back({i, text, tag_values(tags, 1, 1)[0], six[0], six[1]});
            }
        }
        if (bh_.dividx != NULL_INDEX)
        {
            const auto [table, cncx] = read_index(kf8_sections_, bh_.dividx, utf8);
            for (const auto &[text, tags] : table.entries)
            {
                const auto found = cncx.find(tag_values(tags, 2, 1)[0]);
                const auto &six = tag_values(tags, 6, 2);
                uint64_t insert = 0;
                try
                {
                    insert = std::stoull(text);
                }
                catch (const std::exception &)
                {
                    throw Corrupt("div table");
                }
                elems_.push_back({insert, found == cncx.end() ? std::nullopt : std::optional<std::string>(found->second),
                                  tag_values(tags, 3, 1)[0], tag_values(tags, 4, 1)[0], six[0], six[1]});
            }
        }
        if (bh_.othidx != NULL_INDEX)
        {
            const auto [table, cncx] = read_index(kf8_sections_, bh_.othidx, utf8);
            for (const auto &[type, tags] : table.entries)
            {
                const auto title = cncx.find(tag_values(tags, 1, 1)[0]);
                GuideItem item{type, title == cncx.end() ? "" : title->second, {}};
                if (const auto six = tags.find(6); six != tags.end())
                    item.pos_fid = six->second;
                guide_items_.push_back(item);
            }
        }
    }
    // locate_beg_end_of_tag: <[^>]*\said\s*=\s*['"]aid['"][^>]*>
    static std::pair<int64_t, int64_t> locate_beg_end_of_tag(std::string_view ml, std::string_view aid)
    {
        for (size_t lt = ml.find('<'); lt != ml.npos; lt = ml.find('<', lt + 1))
        {
            const auto gt = ml.find('>', lt);
            if (gt == ml.npos)
                break;
            const auto tag = ml.substr(lt, gt - lt); // without the '>'
            for (size_t k = 1; k + 3 < tag.size(); ++k)
                if (is_space(tag[k]) && istarts(tag, k + 1, "aid"))
                {
                    size_t v = k + 4;
                    while (v < tag.size() && is_space(tag[v]))
                        ++v;
                    if (v >= tag.size() || tag[v] != '=')
                        continue;
                    ++v;
                    while (v < tag.size() && is_space(tag[v]))
                        ++v;
                    const size_t close = v + 1 + aid.size();
                    if (v < tag.size() && (tag[v] == '"' || tag[v] == '\'') && istarts(tag, v + 1, aid) &&
                        close < tag.size() && (tag[close] == '"' || tag[close] == '\''))
                        return {int64_t(lt), pfind(ml, '>', lt + 1)};
                }
        }
        return {0, 0};
    }
    void build_parts()
    {
        const std::string &raw_ml = mr_.mobi_html;
        std::vector<std::pair<uint64_t, uint64_t>> ft = flow_table_;
        if (ft.empty())
            ft.emplace_back(0, raw_ml.size());
        for (const auto &[start, end] : ft)
            flows_.emplace_back(slice(raw_ml, size_t(start), size_t(end)));
        const std::string text = flows_[0];
        flows_[0].clear();
        size_t divptr = 0;
        for (const auto &file : files_)
        {
            uint64_t baseptr = file.start_position + file.length;
            std::string skeleton(slice(text, size_t(file.start_position), size_t(baseptr)));
            std::string filename, aidtext;
            for (uint64_t i = 0; i < file.divtbl_count; ++i)
            {
                if (divptr >= elems_.size())
                    throw Corrupt("div table");
                const auto &elem = elems_[divptr];
                if (i == 0)
                {
                    const std::string idtext = elem.toc_text.value_or("");
                    aidtext = idtext.size() > 14 ? idtext.substr(12, idtext.size() - 14) : "";
                    filename = "part" + pad4(size_t(elem.file_number)) + ".html";
                }
                const std::string part(slice(text, size_t(baseptr), size_t(baseptr + elem.length)));
                int64_t insertpos = int64_t(elem.insert_pos) - int64_t(file.start_position);
                const auto at = size_t(std::clamp<int64_t>(insertpos, 0, int64_t(skeleton.size())));
                const std::string_view head = std::string_view(skeleton).substr(0, at), tail = std::string_view(skeleton).substr(at);
                if (pfind(tail, '>') < pfind(tail, '<') || prfind(head, '>', head.size()) < prfind(head, '<', head.size()))
                {
                    // An incomplete tag in head or tail: badly formed KF8, calculate manually.
                    const auto [bp, ep] = locate_beg_end_of_tag(skeleton, aidtext);
                    if (bp != ep)
                        insertpos = ep + 1 + int64_t(elem.start_pos);
                }
                const auto insert = size_t(std::clamp<int64_t>(insertpos, 0, int64_t(skeleton.size())));
                skeleton.insert(insert, part);
                baseptr += elem.length;
                ++divptr;
            }
            if (file.divtbl_count < 1)
            {
                aidtext = uuid4(random_);
                filename = aidtext + ".html";
            }
            parts_.push_back(std::move(skeleton));
            partinfo_.push_back({file.file_number, filename, file.start_position, baseptr});
        }
        // The other flows: CSS, or SVG images (inlined when they use <image>).
        flowinfo_.push_back({});
        for (size_t j = 1; j < flows_.size(); ++j)
        {
            auto &flowpart = flows_[j];
            const auto nstr = pad4(j);
            FlowInfo info;
            const auto svg = lower(flowpart).find("<svg");
            if (svg != std::string::npos)
            {
                info.type = "svg";
                const auto from_svg = flowpart.substr(svg);
                const auto low = lower(from_svg);
                if (low.find("<image") != low.npos || low.find("<svg:image") != low.npos)
                {
                    info.format = "inline";
                    flowpart = from_svg;
                }
                else
                {
                    info.format = "file";
                    info.dir = "images";
                    info.fname = "svgimg" + nstr + ".svg";
                }
            }
            else if (flowpart.find("[CDATA[") != std::string::npos)
            {
                info.type = "css";
                flowpart = "<style type=\"text/css\">\n" + flowpart + "\n</style>\n";
                info.format = "inline";
            }
            else
            {
                info.type = "css";
                info.format = "file";
                info.dir = "styles";
                info.fname = nstr + ".css";
            }
            flowinfo_.push_back(info);
        }
    }
    const Part *file_info(uint64_t pos) const
    {
        for (const auto &part : partinfo_)
            if (pos >= part.start && pos < part.end)
                return &part;
        return nullptr;
    }
    // Mobi8Reader.get_id_tag: the closest id / name (or kindlegen aid) before pos.
    std::optional<std::string> get_id_tag(uint64_t pos)
    {
        const auto *fi = file_info(pos);
        if (!fi || fi->num >= parts_.size())
            return std::nullopt;
        const std::string_view textblock = parts_[fi->num];
        int64_t npos = int64_t(pos - fi->start);
        const int64_t pgt = pfind(textblock, '>', size_t(npos)), plt = pfind(textblock, '<', size_t(npos));
        if (plt == npos || pgt < plt)
            npos = pgt + 1;
        const auto block = slice(textblock, 0, size_t(std::max<int64_t>(npos, 0)));
        size_t end = block.size();
        while (true)
        {
            const int64_t gt = prfind(block, '>', end);
            if (gt == -1)
                break;
            const int64_t lt = prfind(block, '<', size_t(gt));
            if (lt == -1)
                break;
            const auto tag = block.substr(size_t(lt), size_t(gt - lt + 1));
            if (auto id = attribute_match(tag, {"id", "ID"}, false))
                return id;
            if (auto name = attribute_match(tag, {"name", "NAME"}, true))
                return name;
            if (auto aid = attribute_match(tag, {"aid", "AID"}, false))
            {
                linked_aids_.insert(*aid);
                return *aid + "-" + aid_anchor_suffix_;
            }
            end = size_t(lt);
        }
        return std::string(); // no tag found, link to start of file
    }
    // id_re / aid_re: <[^>]+\s(?:id|ID)\s*=\s*['"]([^'"]+)['"]  (match at the tag start, greedy)
    // name_re: <\s*a\s*\s(?:name|NAME)\s*=\s*['"]([^'"]+)['"]
    static std::optional<std::string> attribute_match(std::string_view tag, std::initializer_list<const char *> names,
                                                      bool anchor_only)
    {
        const auto value_at = [&](size_t k) -> std::optional<std::string> {
            while (k < tag.size() && is_space(tag[k]))
                ++k;
            if (k >= tag.size() || tag[k] != '=')
                return std::nullopt;
            ++k;
            while (k < tag.size() && is_space(tag[k]))
                ++k;
            if (k >= tag.size() || (tag[k] != '"' && tag[k] != '\''))
                return std::nullopt;
            size_t e = k + 1;
            while (e < tag.size() && tag[e] != '"' && tag[e] != '\'')
                ++e;
            if (e >= tag.size() || e == k + 1)
                return std::nullopt;
            return std::string(tag.substr(k + 1, e - k - 1));
        };
        if (anchor_only)
        {
            size_t k = 1;
            while (k < tag.size() && is_space(tag[k]))
                ++k;
            if (k >= tag.size() || tag[k] != 'a')
                return std::nullopt;
            ++k;
            const size_t ws = k;
            while (k < tag.size() && is_space(tag[k]))
                ++k;
            if (k == ws)
                return std::nullopt;
            for (const char *name : names)
                if (tag.substr(k).starts_with(name))
                    return value_at(k + std::strlen(name));
            return std::nullopt;
        }
        const auto first_gt = tag.find('>');
        const size_t limit = first_gt == tag.npos ? tag.size() : first_gt;
        for (size_t k = limit; k-- > 2;)
        {
            if (!is_space(tag[k]))
                continue;
            for (const char *name : names)
                if (tag.substr(k + 1).starts_with(name))
                    if (auto v = value_at(k + 1 + std::strlen(name)))
                        return v;
        }
        return std::nullopt;
    }
    std::optional<std::pair<std::string, std::string>> get_id_tag_by_pos_fid(uint64_t posfid, uint64_t offset)
    {
        if (posfid >= elems_.size())
            return std::nullopt;
        const uint64_t pos = elems_[posfid].insert_pos + offset;
        const auto *fi = file_info(pos);
        auto id = get_id_tag(pos);
        if (!fi || !id)
            return std::nullopt;
        return std::make_pair("text/" + fi->filename, *id);
    }
    void create_guide()
    {
        bool has_start = false;
        for (const auto &item : guide_items_)
        {
            if (item.pos_fid.size() != 2)
                continue;
            const auto target = get_id_tag_by_pos_fid(item.pos_fid[0], item.pos_fid[1]);
            if (!target)
                continue;
            auto href = target->first;
            if (!target->second.empty())
                href += "#" + decode(target->second, bh_.utf8, Errors::replace);
            if (item.title == "start" || item.type == "text")
                has_start = true;
            out_.guide.emplace_back(item.type, item.title, href);
        }
        const auto so = bh_.exth ? bh_.exth->start_offset : std::nullopt;
        if (so && *so != NULL_INDEX && !has_start)
            if (const auto *fi = file_info(*so))
            {
                auto href = "text/" + fi->filename;
                const auto id = get_id_tag(*so);
                if (id && !id->empty())
                    href += "#" + decode(*id, bh_.utf8, Errors::replace);
                out_.guide.emplace_back("text", "start", href);
            }
    }
    // Mobi8Reader.create_ncx with ncx.py read_ncx and build_toc.
    void create_ncx()
    {
        if (bh_.ncxidx == NULL_INDEX)
            return;
        struct Entry
        {
            int64_t num, hlvl = -1, parent = -1;
            std::optional<uint64_t> pos;
            std::vector<uint64_t> pos_fid;
            std::string text = "Unknown Text", href, idtag;
        };
        std::vector<Entry> entries;
        const auto [table, cncx] = read_index(kf8_sections_, bh_.ncxidx, bh_.utf8);
        for (size_t num = 0; num < table.entries.size(); ++num)
        {
            const auto &tags = table.entries[num].second;
            Entry entry;
            entry.num = int64_t(num);
            if (auto f = tags.find(1); f != tags.end() && !f->second.empty())
                entry.pos = f->second[0];
            if (auto f = tags.find(3); f != tags.end() && !f->second.empty())
                if (auto t = cncx.find(f->second[0]); t != cncx.end())
                    entry.text = t->second;
            if (auto f = tags.find(4); f != tags.end() && !f->second.empty())
                entry.hlvl = int64_t(f->second[0]);
            if (auto f = tags.find(6); f != tags.end())
                entry.pos_fid = f->second;
            if (auto f = tags.find(21); f != tags.end() && !f->second.empty())
                entry.parent = int64_t(f->second[0]);
            entries.push_back(entry);
        }
        std::vector<Entry> valid;
        for (auto &entry : entries)
        {
            if (entry.pos_fid.empty())
            {
                const auto *fi = entry.pos ? file_info(*entry.pos) : nullptr;
                const auto id = fi ? get_id_tag(*entry.pos) : std::nullopt;
                if (!fi || !id)
                    throw Corrupt("Index entry has invalid pos");
                entry.href = "text/" + fi->filename;
                entry.idtag = *id;
            }
            else
            {
                const auto target = entry.pos_fid.size() >= 2 ? get_id_tag_by_pos_fid(entry.pos_fid[0], entry.pos_fid[1]) : std::nullopt;
                if (!target)
                {
                    out_.warnings.push_back("目录项无效，已忽略：" + entry.text);
                    continue;
                }
                entry.href = target->first;
                entry.idtag = target->second;
            }
            entry.idtag = decode(entry.idtag, bh_.utf8, Errors::replace);
            valid.push_back(entry);
        }
        std::set<int64_t> levels;
        for (const auto &e : valid)
            levels.insert(e.hlvl);
        std::unordered_map<int64_t, TocNode *> num_map{{-1, &out_.toc}};
        for (const auto level : levels)
            for (const auto &item : valid)
                if (item.hlvl == level)
                {
                    const auto parent = num_map.find(item.parent);
                    TocNode *node = parent == num_map.end() ? &out_.toc : parent->second;
                    num_map[item.num] = node->add(item.href, item.idtag, decode_references(item.text));
                }
    }
    void extract_resources()
    {
        std::optional<Container> container;
        for (const auto &[start, end] : resource_offsets_)
        {
            for (size_t index = start; index < std::min(end, mr_.pdb.sections.size()); ++index)
            {
                const size_t fname_idx = index - start + 1;
                const auto data = mr_.pdb.sections[index];
                const auto typ = slice(data, 0, 4);
                std::optional<std::string> href;
                static const std::set<std::string_view> ignored{"FLIS", "FCIS", "SRCS", "\xE9\x8E\r\n", "BOUN", "FDST",
                                                                "DATP", "AUDI", "VIDE", "RESC", "CMET", "PAGE"};
                if (ignored.contains(typ))
                {
                }
                else if (typ == "FONT")
                {
                    const auto font = read_font_record(data);
                    href = "fonts/" + pad5(fname_idx) + "." + font.ext;
                    if (!font.error.empty())
                        out_.warnings.push_back("字体记录读取失败: " + font.error);
                    out_.files[*href] = font.data;
                }
                else if (typ == "CONT")
                {
                    if (data == "CONTBOUNDARY")
                    {
                        container.reset();
                        continue; // calibre appends nothing to resource_map here
                    }
                    container.emplace(data);
                }
                else if (typ == "CRES")
                {
                    if (container)
                    {
                        const auto [image, type] = container->load_image(data);
                        if (!type.empty())
                        {
                            href = "images/" + pad5(container->resource_index) + "." + type;
                            out_.files[*href] = image;
                        }
                    }
                }
                else if (typ == "\xA0\xA0\xA0\xA0" && data.size() == 4 && container)
                    ++container->resource_index;
                else if (!container)
                {
                    if (data != placeholder_gif)
                    {
                        auto type = image_type(data);
                        if (type.empty())
                            type = "unknown";
                        href = "images/" + pad5(fname_idx) + "." + type;
                        out_.files[*href] = std::string(data);
                    }
                }
                resource_map_.push_back(href);
            }
        }
    }
    std::optional<std::string> resource(uint64_t num) const
    {
        if (num == 0 || num - 1 >= resource_map_.size())
            return std::nullopt;
        return resource_map_[size_t(num - 1)];
    }
    // Applies `fn` to each tag (<[^>]*>) of `s`; returns the rebuilt string.
    template <class Fn> static std::string map_tags(const std::string &s, Fn fn)
    {
        std::string out;
        out.reserve(s.size());
        size_t at = 0;
        while (at < s.size())
        {
            const auto lt = s.find('<', at);
            if (lt == s.npos)
                break;
            const auto gt = s.find('>', lt);
            if (gt == s.npos)
                break;
            out.append(s, at, lt - at);
            out += fn(s.substr(lt, gt - lt + 1));
            at = gt + 1;
        }
        out.append(s, std::min(at, s.size()));
        return out;
    }
    // Replaces each `prefix` + base-32 number (+ `rest` chars up to a closing quote / paren).
    struct Ref
    {
        size_t begin, end;
        uint64_t number;
    };
    static std::vector<Ref> find_refs(const std::string &tag, std::string_view prefix, bool icase)
    {
        std::vector<Ref> refs;
        for (size_t k = 0; k + prefix.size() <= tag.size(); ++k)
        {
            const bool match = icase ? istarts(tag, k, prefix) : tag.compare(k, prefix.size(), prefix) == 0;
            if (!match)
                continue;
            size_t d = k + prefix.size(), e = d;
            while (e < tag.size() && (std::isdigit(static_cast<unsigned char>(tag[e])) || (tag[e] >= 'A' && tag[e] <= 'V') ||
                                      (icase && tag[e] >= 'a' && tag[e] <= 'v') || tag[e] == '|'))
                ++e;
            if (auto n = base32(std::string_view(tag).substr(d, e - d)))
                refs.push_back({k, e, *n});
            k = e > k ? e - 1 : k;
        }
        return refs;
    }
    std::string decode_part(const std::string &raw)
    {
        try
        {
            return decode(raw, bh_.utf8, Errors::strict);
        }
        catch (const std::range_error &)
        {
            out_.warnings.push_back("KF8 片段含有无效编码字节，已替换");
            return decode(raw, bh_.utf8, Errors::replace);
        }
    }
    // markup.py update_internal_links: kindle:pos:fid:XXXX:off:YYYYYYYYYY links.
    std::vector<std::string> update_internal_links()
    {
        std::vector<std::string> parts;
        for (const auto &part : parts_)
        {
            auto raw = map_tags(part, [&](std::string tag) {
                if (!istarts(tag, 0, "<a") || lower(tag).find("href=") == std::string::npos)
                    return tag;
                // ['"]kindle:pos:fid:([0-9|A-V]+):off:([0-9|A-V]+).*?["']
                for (size_t k = 0; k < tag.size(); ++k)
                {
                    if ((tag[k] != '"' && tag[k] != '\'') || tag.compare(k + 1, 16, "kindle:pos:fid:") != 0)
                        continue;
                    size_t d = k + 16, e = d;
                    while (e < tag.size() && (std::isdigit(static_cast<unsigned char>(tag[e])) || (tag[e] >= 'A' && tag[e] <= 'V') || tag[e] == '|'))
                        ++e;
                    if (tag.compare(e, 5, ":off:") != 0)
                        continue;
                    size_t o = e + 5, f = o;
                    while (f < tag.size() && (std::isdigit(static_cast<unsigned char>(tag[f])) || (tag[f] >= 'A' && tag[f] <= 'V') || tag[f] == '|'))
                        ++f;
                    const auto close = tag.find_first_of("\"'", f);
                    if (f == o || close == std::string::npos)
                        continue;
                    const auto posfid = base32(std::string_view(tag).substr(d, e - d));
                    const auto off = base32(std::string_view(tag).substr(o, f - o));
                    std::string replacement = "#";
                    if (posfid && off)
                        if (const auto target = get_id_tag_by_pos_fid(*posfid, *off))
                        {
                            const auto slash = target->first.rfind('/');
                            replacement = target->first.substr(slash + 1) + (target->second.empty() ? "" : "#" + target->second);
                            replacement = replace_all(replacement, "\"", "&quot;");
                        }
                    tag.replace(k, close + 1 - k, "\"" + replacement + "\"");
                    k += replacement.size() + 1;
                }
                return tag;
            });
            parts.push_back(decode_part(raw));
        }
        return parts;
    }
    // markup.py remove_kindlegen_markup
    void remove_kindlegen_markup(std::vector<std::string> &parts) const
    {
        for (auto &part : parts)
        {
            part = map_tags(part, [&](const std::string &tag) {
                std::string out;
                out.reserve(tag.size());
                for (size_t k = 0; k < tag.size();)
                {
                    // \s[ac]id\s*=['"]([^'"]*)['"] -> removed, or id="aid-suffix" when linked
                    if (is_space(tag[k]) && k + 3 < tag.size() && (tag[k + 1] == 'a' || tag[k + 1] == 'c') &&
                        tag.compare(k + 2, 2, "id") == 0)
                    {
                        size_t v = k + 4;
                        while (v < tag.size() && is_space(tag[v]))
                            ++v;
                        if (v + 1 < tag.size() && tag[v] == '=' && (tag[v + 1] == '"' || tag[v + 1] == '\''))
                        {
                            const auto close = tag.find_first_of("\"'", v + 2);
                            if (close != std::string::npos)
                            {
                                const auto aid = tag.substr(v + 2, close - v - 2);
                                if (linked_aids_.contains(aid))
                                    out += " id=\"" + aid + "-" + aid_anchor_suffix_ + "\"";
                                k = close + 1;
                                continue;
                            }
                        }
                    }
                    // \sdata-AmznPageBreak=['"]([^'"]*)['"] -> style="page-break-after:..."
                    if (is_space(tag[k]) && tag.compare(k + 1, 19, "data-AmznPageBreak=") == 0 && k + 20 < tag.size() &&
                        (tag[k + 20] == '"' || tag[k + 20] == '\''))
                    {
                        const auto close = tag.find_first_of("\"'", k + 21);
                        if (close != std::string::npos)
                        {
                            out += " style=\"page-break-after:" + tag.substr(k + 21, close - k - 21) + "\"";
                            k = close + 1;
                            continue;
                        }
                    }
                    out += tag[k++];
                }
                return out;
            });
        }
    }
    std::string flow_href(uint64_t num) const
    {
        const auto &fi = flowinfo_[size_t(num)];
        return "\"../" + fi.dir + "/" + fi.fname + "\"";
    }
    // Replaces kindle:flow references in the tags of `text`; inline flows replace the whole tag.
    std::string replace_flow_tags(const std::string &text, const std::vector<std::string> &flows)
    {
        return map_tags(text, [&](std::string tag) {
            // ['"]kindle:flow:([0-9|A-V]+)\?mime=([^'"]+)['"]
            for (size_t k = 0; k < tag.size(); ++k)
            {
                if ((tag[k] != '"' && tag[k] != '\'') || !istarts(tag, k + 1, "kindle:flow:"))
                    continue;
                size_t d = k + 13, e = d;
                while (e < tag.size() && (std::isalnum(static_cast<unsigned char>(tag[e])) || tag[e] == '|'))
                    ++e;
                if (!istarts(tag, e, "?mime="))
                    continue;
                const auto close = tag.find_first_of("\"'", e + 6);
                if (close == std::string::npos || close == e + 6)
                    continue;
                const auto num = base32(std::string_view(tag).substr(d, e - d));
                if (!num || *num >= flowinfo_.size())
                {
                    out_.warnings.push_back("忽略无效的 KF8 flow 引用");
                    return std::string();
                }
                if (flowinfo_[size_t(*num)].format == "inline")
                    return flows[size_t(*num)];
                const auto replacement = flow_href(*num);
                tag.replace(k, close + 1 - k, replacement);
                k += replacement.size() - 1;
            }
            return tag;
        });
    }
    // Replaces kindle:embed:XXXX in `tag` (from `k0`) by `"../href"`, keeping quote style when asked.
    std::string replace_embeds(std::string tag, bool keep_separators)
    {
        // [('"]kindle:embed:([0-9|A-V]+)[^')"]*[)'"]
        for (size_t k = 0; k < tag.size(); ++k)
        {
            if ((tag[k] != '"' && tag[k] != '\'' && tag[k] != '(') || tag.compare(k + 1, 13, "kindle:embed:") != 0)
                continue;
            size_t d = k + 14, e = d;
            while (e < tag.size() && (std::isdigit(static_cast<unsigned char>(tag[e])) || (tag[e] >= 'A' && tag[e] <= 'V') || tag[e] == '|'))
                ++e;
            const auto close = tag.find_first_of(")'\"", e);
            const auto num = base32(std::string_view(tag).substr(d, e - d));
            if (close == std::string::npos || !num)
                continue;
            const auto href = resource(*num);
            if (!href)
            {
                out_.warnings.push_back("引用的图片无法识别: " + std::to_string(*num));
                continue;
            }
            const auto replacement = keep_separators ? std::string(1, tag[k]) + "../" + *href + tag[close] : "\"../" + *href + "\"";
            tag.replace(k, close + 1 - k, replacement);
            k += replacement.size() - 1;
        }
        return tag;
    }
    // markup.py update_flow_links: images, fonts and CSS inside the non-text flows.
    std::vector<std::string> update_flow_links()
    {
        std::vector<std::string> flows;
        for (const auto &raw : flows_)
        {
            auto flow = decode_part(raw);
            // <img ...> / <svg:image ...> tags: ['"]kindle:embed:([0-9|A-V]+)[^'"]*['"]
            flow = map_tags(flow, [&](std::string tag) {
                if (!istarts(tag, 0, "<im") && !istarts(tag, 0, "<svg:image"))
                    return tag;
                for (size_t k = 0; k < tag.size(); ++k)
                {
                    if ((tag[k] != '"' && tag[k] != '\'') || !istarts(tag, k + 1, "kindle:embed:"))
                        continue;
                    size_t d = k + 14, e = d;
                    while (e < tag.size() && (std::isalnum(static_cast<unsigned char>(tag[e])) || tag[e] == '|'))
                        ++e;
                    const auto close = tag.find_first_of("'\"", e);
                    const auto num = base32(std::string_view(tag).substr(d, e - d));
                    const auto href = num ? resource(*num) : std::nullopt;
                    if (close == std::string::npos || !href)
                        continue;
                    const auto replacement = "\"../" + *href + "\"";
                    tag.replace(k, close + 1 - k, replacement);
                    k += replacement.size() - 1;
                }
                return tag;
            });
            // url(...) in CSS: images, fonts and other CSS flows.
            std::string out;
            size_t at = 0;
            while (true)
            {
                size_t u = std::string::npos;
                for (size_t k = at; k + 4 <= flow.size(); ++k)
                    if (istarts(flow, k, "url("))
                    {
                        u = k;
                        break;
                    }
                if (u == std::string::npos)
                    break;
                const auto close = flow.find(')', u + 4);
                if (close == std::string::npos)
                    break;
                out.append(flow, at, u - at);
                std::string tag = flow.substr(u, close - u + 1);
                for (size_t k = 0; k < tag.size(); ++k)
                {
                    if (!istarts(tag, k, "kindle:embed:"))
                        continue;
                    size_t d = k + 13, e = d;
                    while (e < tag.size() && (std::isalnum(static_cast<unsigned char>(tag[e])) || tag[e] == '|'))
                        ++e;
                    const auto num = base32(std::string_view(tag).substr(d, e - d));
                    if (!num)
                        continue;
                    size_t stop = e;
                    const bool image = istarts(tag, e, "?mime=image/");
                    if (image)
                        stop = tag.find(')', e); // [^\)]*
                    const auto href = resource(*num);
                    std::string replacement;
                    if (!href)
                    {
                        out_.warnings.push_back(std::string(image ? "引用的图片" : "引用的字体") + "无法识别: " + std::to_string(*num));
                        continue;
                    }
                    replacement = href->ends_with(".failed") ? "\"failed-" + *href + "\"" : "\"../" + *href + "\"";
                    tag.replace(k, stop - k, replacement);
                    k += replacement.size() - 1;
                }
                for (size_t k = 0; k < tag.size(); ++k)
                {
                    if (!istarts(tag, k, "kindle:flow:"))
                        continue;
                    size_t d = k + 12, e = d;
                    while (e < tag.size() && (std::isalnum(static_cast<unsigned char>(tag[e])) || tag[e] == '|'))
                        ++e;
                    const auto num = base32(std::string_view(tag).substr(d, e - d));
                    if (!num || *num >= flowinfo_.size() || !istarts(tag, e, "?mime=text/css"))
                        continue;
                    const auto stop = tag.find(')', e);
                    const auto replacement = flow_href(*num);
                    tag.replace(k, stop - k, replacement);
                    k += replacement.size() - 1;
                }
                out += tag;
                at = close + 1;
            }
            out.append(flow, std::min(at, flow.size()));
            flows.push_back(out);
        }
        // flow pattern not inside url()
        for (auto &flow : flows)
            flow = replace_flow_tags(flow, flows);
        return flows;
    }
    void expand_text()
    {
        auto parts = update_internal_links();
        remove_kindlegen_markup(parts);
        auto flows = update_flow_links();
        for (auto &part : parts)
            part = replace_flow_tags(part, flows); // insert_flows_into_markup
        for (auto &part : parts)
        {
            // insert_images_into_markup: <img ...> tags, then style attributes.
            part = map_tags(part, [&](std::string tag) {
                if (istarts(tag, 0, "<im"))
                    tag = replace_embeds(tag, false);
                else if (tag.size() > 1 && std::isalnum(static_cast<unsigned char>(tag[1])) && lower(tag).find("style") != std::string::npos &&
                         tag.find("kindle:embed") != std::string::npos)
                    tag = replace_embeds(tag, true);
                return tag;
            });
            // upshift_markup: SVG attribute case.
            part = map_tags(part, [](std::string tag) {
                if (istarts(tag, 0, "<svg"))
                {
                    tag = replace_all(tag, "preserveaspectratio", "preserveAspectRatio");
                    tag = replace_all(tag, "viewbox", "viewBox");
                }
                return tag;
            });
        }
        for (size_t i = 0; i < parts.size() && i < partinfo_.size(); ++i)
        {
            auto part = strip_encoding_declarations(parts[i]);
            pugi::xml_document doc;
            parse_markup(part, doc, true);
            const auto path = "text/" + partinfo_[i].filename;
            out_.files[path] = serialize_xhtml(doc);
            out_.spine.push_back(path);
        }
        for (size_t i = 0; i < flows.size() && i < flowinfo_.size(); ++i)
            if (flowinfo_[i].format == "file")
                out_.files[flowinfo_[i].dir + "/" + flowinfo_[i].fname] = flows[i];
    }
    // Mobi8Reader.read_inline_toc
    void read_inline_toc(const std::string &href, const std::string &frag)
    {
        const auto found = out_.files.find(href);
        if (found == out_.files.end())
            return;
        const auto base_href = href.substr(0, href.rfind('/') == std::string::npos ? 0 : href.rfind('/'));
        pugi::xml_document doc;
        parse_markup(found->second, doc, true);
        std::vector<pugi::xml_node> all;
        collect_elements(doc.document_element(), all);
        pugi::xml_node start = child_named(doc.document_element(), "body");
        bool reached = !start;
        if (!frag.empty())
            for (auto e : all)
                if (std::string_view(e.attribute("id").value()) == frag)
                {
                    start = e;
                    break;
                }
        struct Link
        {
            std::string text, href, frag;
            int depth;
        };
        std::vector<Link> links;
        std::set<std::tuple<std::string, std::string, std::string>> seen;
        for (auto e : all)
        {
            if (reached && local_name(e) == "a" && e.attribute("href") && *e.attribute("href").value())
            {
                std::string h = e.attribute("href").value(), f;
                if (const auto hash = h.find('#'); hash != std::string::npos)
                {
                    f = h.substr(hash + 1);
                    h = h.substr(0, hash);
                }
                h = base_href + "/" + h;
                const auto text = strip(node_inner_text(e));
                if (!seen.emplace(text, h, f).second)
                    continue;
                int depth = 0;
                for (auto p = e.parent(); p && p.type() == pugi::node_element; p = p.parent())
                    ++depth;
                links.push_back({text, h, f, depth});
            }
            else if (e == start)
                reached = true;
        }
        std::set<int> depths;
        for (const auto &l : links)
            depths.insert(l.depth);
        std::map<int, int> depth_map;
        for (int d : depths)
            depth_map.emplace(d, int(depth_map.size()));
        std::vector<TocNode *> chain{&out_.toc};
        std::optional<int> current;
        for (const auto &link : links)
        {
            const int depth = depth_map[link.depth];
            TocNode *parent = chain.back();
            if (!current)
            {
                current = 0;
                parent->add(link.href, link.frag, link.text);
            }
            else if (*current == depth)
                parent->add(link.href, link.frag, link.text);
            else if (*current < depth)
            {
                if (!parent->children.empty())
                    chain.push_back(parent->children.back().get());
                chain.back()->add(link.href, link.frag, link.text);
                ++*current;
            }
            else
            {
                for (int delta = *current - depth; delta > 0 && chain.size() > 1; --delta)
                    chain.pop_back();
                chain.back()->add(link.href, link.frag, link.text);
                current = depth;
            }
        }
    }
    void write_opf()
    {
        out_.mi = metadata_from(bh_);
        if (cover_offset_ && *cover_offset_ < resource_map_.size() && resource_map_[*cover_offset_])
            out_.cover = *resource_map_[*cover_offset_];
        if (out_.toc.children.size() < 2)
        {
            for (const auto &[type, title, href] : out_.guide)
                if (type == "toc")
                {
                    const auto hash = href.find('#');
                    TocNode saved;
                    saved.children.swap(out_.toc.children);
                    read_inline_toc(href.substr(0, hash), hash == std::string::npos ? "" : href.substr(hash + 1));
                    if (out_.toc.children.empty())
                        out_.toc.children.swap(saved.children);
                    break;
                }
        }
    }
};

// ---------------------------------------------------------------------------------------------
// The OPF and NCX for the package (calibre's OPFCreator.render, reduced to what import_epub reads).
std::string build_opf(const Package &pkg, const std::string &uid)
{
    pugi::xml_document doc;
    auto decl = doc.append_child(pugi::node_declaration);
    decl.append_attribute("version").set_value("1.0");
    decl.append_attribute("encoding").set_value("utf-8");
    auto package = doc.append_child("package");
    package.append_attribute("xmlns").set_value("http://www.idpf.org/2007/opf");
    package.append_attribute("version").set_value("2.0");
    package.append_attribute("unique-identifier").set_value("uid");
    auto metadata = package.append_child("metadata");
    metadata.append_attribute("xmlns:dc").set_value("http://purl.org/dc/elements/1.1/");
    metadata.append_attribute("xmlns:opf").set_value("http://www.idpf.org/2007/opf");
    const auto dc = [&](const char *name, const std::string &value) {
        auto node = metadata.append_child(name);
        node.append_child(pugi::node_pcdata).set_value(clean_xml_chars(value).c_str());
        return node;
    };
    dc("dc:title", pkg.mi.title);
    for (const auto &author : pkg.mi.authors)
        if (!author.empty() && author != "Unknown")
            dc("dc:creator", author).append_attribute("opf:role").set_value("aut");
    if (!pkg.mi.publisher.empty())
        dc("dc:publisher", pkg.mi.publisher);
    if (!pkg.mi.language.empty() && pkg.mi.language != "und")
        dc("dc:language", pkg.mi.language);
    if (!pkg.mi.comments.empty())
        dc("dc:description", pkg.mi.comments);
    for (const auto &tag : pkg.mi.tags)
        if (!tag.empty())
            dc("dc:subject", tag);
    if (!pkg.mi.pubdate.empty())
        dc("dc:date", pkg.mi.pubdate);
    if (!pkg.mi.rights.empty())
        dc("dc:rights", pkg.mi.rights);
    auto id = dc("dc:identifier", uid);
    id.append_attribute("id").set_value("uid");
    id.append_attribute("opf:scheme").set_value("uuid");
    if (!pkg.mi.isbn.empty())
        dc("dc:identifier", pkg.mi.isbn).append_attribute("opf:scheme").set_value("ISBN");
    if (!pkg.mi.asin.empty())
        dc("dc:identifier", pkg.mi.asin).append_attribute("opf:scheme").set_value("MOBI-ASIN");
    if (!pkg.mi.pwm.empty())
    {
        auto meta = metadata.append_child("meta");
        meta.append_attribute("name").set_value("primary-writing-mode");
        meta.append_attribute("content").set_value(pkg.mi.pwm.c_str());
    }
    auto manifest = package.append_child("manifest");
    std::map<std::string, std::string> ids;
    size_t n = 0;
    for (const auto &[path, data] : pkg.files)
    {
        const auto item_id = "item" + std::to_string(++n);
        ids[path] = item_id;
        auto item = manifest.append_child("item");
        item.append_attribute("id").set_value(item_id.c_str());
        item.append_attribute("href").set_value(url_encode(path).c_str());
        item.append_attribute("media-type").set_value(media_type(path).c_str());
        if (path == pkg.cover)
            item.append_attribute("properties").set_value("cover-image");
    }
    auto ncx = manifest.append_child("item");
    ncx.append_attribute("id").set_value("ncx");
    ncx.append_attribute("href").set_value("toc.ncx");
    ncx.append_attribute("media-type").set_value("application/x-dtbncx+xml");
    if (!pkg.cover.empty() && ids.contains(pkg.cover))
    {
        auto meta = metadata.append_child("meta");
        meta.append_attribute("name").set_value("cover");
        meta.append_attribute("content").set_value(ids[pkg.cover].c_str());
    }
    auto spine = package.append_child("spine");
    spine.append_attribute("toc").set_value("ncx");
    if (pkg.mi.ppd == "ltr" || pkg.mi.ppd == "rtl")
        spine.append_attribute("page-progression-direction").set_value(pkg.mi.ppd.c_str());
    for (const auto &path : pkg.spine)
        if (ids.contains(path))
            spine.append_child("itemref").append_attribute("idref").set_value(ids[path].c_str());
    if (!pkg.guide.empty())
    {
        auto guide = package.append_child("guide");
        for (const auto &[type, title, href] : pkg.guide)
        {
            auto ref = guide.append_child("reference");
            ref.append_attribute("type").set_value(type.c_str());
            ref.append_attribute("title").set_value(clean_xml_chars(title).c_str());
            ref.append_attribute("href").set_value(href.c_str());
        }
    }
    std::ostringstream out;
    doc.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
    return out.str();
}
std::string build_ncx(const Package &pkg, const std::string &uid)
{
    pugi::xml_document doc;
    auto decl = doc.append_child(pugi::node_declaration);
    decl.append_attribute("version").set_value("1.0");
    decl.append_attribute("encoding").set_value("utf-8");
    auto ncx = doc.append_child("ncx");
    ncx.append_attribute("xmlns").set_value("http://www.daisy.org/z3986/2005/ncx/");
    ncx.append_attribute("version").set_value("2005-1");
    auto head = ncx.append_child("head");
    auto meta = head.append_child("meta");
    meta.append_attribute("name").set_value("dtb:uid");
    meta.append_attribute("content").set_value(uid.c_str());
    ncx.append_child("docTitle").append_child("text").append_child(pugi::node_pcdata).set_value(clean_xml_chars(pkg.mi.title).c_str());
    auto map = ncx.append_child("navMap");
    int order = 0;
    std::function<void(const TocNode &, pugi::xml_node, int)> add = [&](const TocNode &node, pugi::xml_node parent, int depth) {
        for (const auto &child : node.children)
        {
            auto point = parent;
            if (depth < 64 && !child->href.empty())
            {
                point = parent.append_child("navPoint");
                ++order;
                point.append_attribute("id").set_value(("np" + std::to_string(order)).c_str());
                point.append_attribute("playOrder").set_value(std::to_string(order).c_str());
                const auto title = clean_xml_chars(child->title.empty() ? "Unknown" : child->title);
                point.append_child("navLabel").append_child("text").append_child(pugi::node_pcdata).set_value(title.c_str());
                const auto src = url_encode(child->href) + (child->fragment.empty() ? "" : "#" + url_encode(child->fragment));
                point.append_child("content").append_attribute("src").set_value(src.c_str());
            }
            add(*child, point, depth + 1);
        }
    };
    add(pkg.toc, map, 0);
    std::ostringstream out;
    doc.save(out, "  ", pugi::format_default, pugi::encoding_utf8);
    return out.str();
}

std::string content_uid(std::string_view raw)
{
    uint64_t hash = 14695981039346656037ull;
    for (char c : raw)
    {
        hash ^= static_cast<unsigned char>(c);
        hash *= 1099511628211ull;
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(hash));
    return std::string("kindle-") + text;
}
KindlePackage convert_once(std::string_view raw, bool try_extra_data_fix, std::string_view fallback_title)
{
    MobiReader reader(raw, try_extra_data_fix);
    Package pkg;
    KindlePackage result;
    if (reader.kf8_type.empty())
    {
        Mobi6Converter(reader, pkg).run();
        result.format = "MOBI";
    }
    else
    {
        Mobi8Converter(reader, pkg).run();
        result.format = reader.kf8_type == "standalone" ? "AZW3" : "MOBI";
    }
    pkg.warnings.insert(pkg.warnings.end(), reader.warnings.begin(), reader.warnings.end());
    if (strip(pkg.mi.title).empty() || pkg.mi.title == "Unknown")
        pkg.mi.title = fallback_title.empty() ? std::string(reader.pdb.name) : std::string(fallback_title);
    const auto uid = content_uid(raw);
    result.opf_path = "metadata.opf";
    result.files.emplace_back("mimetype", "application/epub+zip");
    result.files.emplace_back("META-INF/container.xml",
                              "<?xml version=\"1.0\"?>\n<container version=\"1.0\" xmlns=\"urn:oasis:names:tc:opendocument:xmlns:container\">\n"
                              "  <rootfiles>\n    <rootfile full-path=\"metadata.opf\" media-type=\"application/oebps-package+xml\"/>\n"
                              "  </rootfiles>\n</container>\n");
    result.files.emplace_back("metadata.opf", build_opf(pkg, uid));
    result.files.emplace_back("toc.ncx", build_ncx(pkg, uid));
    for (auto &[path, data] : pkg.files)
        result.files.emplace_back(path, std::move(data));
    result.warnings = std::move(pkg.warnings);
    return result;
}
} // namespace

bool is_kindle_file(const fs::path &path)
{
    const auto ext = lower(utf8(path.extension()));
    return ext == ".mobi" || ext == ".prc" || ext == ".azw" || ext == ".azw3";
}

std::string palmdoc_decompress(std::string_view input)
{
    std::string out;
    out.reserve(input.size() * 2);
    size_t i = 0;
    while (i < input.size())
    {
        unsigned c = static_cast<unsigned char>(input[i++]);
        if (c >= 1 && c <= 8) // copy 'c' bytes
            while (c-- && i < input.size())
                out += input[i++];
        else if (c <= 0x7F) // 0, 09-7F = self
            out += char(c);
        else if (c >= 0xC0) // space + ASCII char
        {
            out += ' ';
            out += char(c ^ 0x80);
        }
        else if (i < input.size()) // 80-BF repeat sequences
        {
            c = (c << 8) + static_cast<unsigned char>(input[i++]);
            const size_t di = (c & 0x3FFF) >> 3;
            // calibre also accepts di == 0, which reads its uninitialized output buffer.
            if (di >= 1 && di <= out.size())
                for (size_t n = (c & 7) + 3; n--;)
                    out += out[out.size() - di];
        }
    }
    return out;
}

std::pair<uint64_t, size_t> mobi_decint(std::string_view raw)
{
    uint64_t value = 0;
    size_t count = 0;
    for (char ch : raw)
    {
        const auto b = static_cast<unsigned char>(ch);
        value = (value << 7) | (b & 0x7F);
        ++count;
        if (b & 0x80)
            break;
    }
    return {value, count};
}

HuffcdicReader::HuffcdicReader(const std::vector<std::string_view> &records)
{
    if (records.empty() || !records[0].starts_with(std::string_view("HUFF\0\0\0\x18", 8)))
        throw Corrupt("Invalid HUFF header");
    const auto huff = records[0];
    const uint32_t off1 = be32(huff, 8), off2 = be32(huff, 12);
    for (size_t i = 0; i < 256; ++i)
    {
        const uint32_t v = be32(huff, off1 + 4 * i);
        Code code{v & 0x1F, (v & 0x80) != 0, v >> 8};
        if (code.codelen == 0 || (code.codelen <= 8 && !code.term))
            throw Corrupt("Invalid HUFF code table");
        code.maxcode = ((code.maxcode + 1) << (32 - code.codelen)) - 1;
        dict1_[i] = code;
    }
    mincode_[0] = 0;
    maxcode_[0] = (uint64_t(0 + 1) << 32) - 1;
    for (size_t codelen = 1; codelen <= 32; ++codelen)
    {
        mincode_[codelen] = uint64_t(be32(huff, off2 + 8 * (codelen - 1))) << (32 - codelen);
        maxcode_[codelen] = ((uint64_t(be32(huff, off2 + 8 * (codelen - 1) + 4)) + 1) << (32 - codelen)) - 1;
    }
    for (size_t i = 1; i < records.size(); ++i)
        load_cdic(records[i]);
}
void HuffcdicReader::load_cdic(std::string_view cdic)
{
    if (!cdic.starts_with(std::string_view("CDIC\0\0\0\x10", 8)))
        throw Corrupt("Invalid CDIC header");
    const uint32_t phrases = be32(cdic, 8), bits = be32(cdic, 12);
    if (bits > 31)
        throw Corrupt("Invalid CDIC header");
    const int64_t n = std::min<int64_t>(int64_t(1) << bits, int64_t(phrases) - int64_t(dictionary_.size()));
    for (int64_t i = 0; i < n; ++i)
    {
        const size_t off = be16(cdic, 16 + 2 * size_t(i));
        const uint16_t blen = be16(cdic, 16 + off);
        dictionary_.push_back({std::string(slice(cdic, 18 + off, 18 + off + (blen & 0x7FFF))), (blen & 0x8000) != 0});
    }
}
std::string HuffcdicReader::unpack(std::string_view input)
{
    if (++depth_ > 64)
        throw Corrupt("HUFF recursion");
    struct Depth
    {
        int &d;
        ~Depth() { --d; }
    } guard{depth_};
    std::string data(input);
    int64_t bitsleft = int64_t(data.size()) * 8;
    data.append(8, '\0');
    const auto q = [&](size_t pos) {
        uint64_t x = 0;
        for (size_t k = 0; k < 8; ++k)
            x = (x << 8) | (pos + k < data.size() ? static_cast<unsigned char>(data[pos + k]) : 0);
        return x;
    };
    size_t pos = 0;
    uint64_t x = q(pos);
    int n = 32;
    std::string s;
    while (true)
    {
        if (n <= 0)
        {
            pos += 4;
            x = q(pos);
            n += 32;
        }
        const uint64_t code = (x >> n) & 0xFFFFFFFFull;
        auto [codelen, term, maxcode] = dict1_[code >> 24];
        if (!term)
        {
            while (codelen < 32 && code < mincode_[codelen])
                ++codelen;
            maxcode = maxcode_[codelen];
        }
        n -= int(codelen);
        bitsleft -= codelen;
        if (bitsleft < 0)
            break;
        if (maxcode < code)
            throw Corrupt("Invalid HUFF code");
        const uint64_t r = (maxcode - code) >> (32 - codelen);
        if (r >= dictionary_.size())
            throw Corrupt("Invalid HUFF code");
        auto &phrase = dictionary_[size_t(r)];
        if (!phrase.literal)
        {
            if (phrase.busy)
                throw Corrupt("HUFF dictionary loop");
            phrase.busy = true;
            auto expanded = unpack(phrase.data);
            phrase = {std::move(expanded), true, false};
        }
        s += phrase.data;
    }
    return s;
}

Json read_kindle_metadata(std::string_view raw)
{
    try
    {
        MobiReader reader(raw, false);
        const auto &bh = reader.bh;
        const auto mi = metadata_from(bh);
        Json out = {{"title", mi.title},
                    {"authors", mi.authors},
                    {"publisher", mi.publisher},
                    {"language", mi.language},
                    {"description", mi.comments},
                    {"subjects", mi.tags},
                    {"isbn", mi.isbn},
                    {"asin", mi.asin},
                    {"published", mi.pubdate},
                    {"encrypted", bh.encryption_type != 0},
                    {"encryption", bh.encryption_type},
                    {"mobiVersion", bh.mobi_version},
                    {"codec", bh.utf8 ? "utf-8" : "cp1252"},
                    {"kf8", reader.kf8_type}};
        out["coverOffset"] = bh.exth && bh.exth->cover_offset ? Json(*bh.exth->cover_offset) : Json();
        return out;
    }
    catch (const Corrupt &)
    {
        throw std::runtime_error("Kindle 文件已损坏，无法读取");
    }
}

KindlePackage convert_kindle(std::string_view raw, std::string_view fallback_title)
{
    // mobi_input.py MOBIInput.convert: on failure, retry with try_extra_data_fix.
    try
    {
        return convert_once(raw, false, fallback_title);
    }
    catch (const Fatal &)
    {
        throw;
    }
    catch (const std::exception &)
    {
        try
        {
            return convert_once(raw, true, fallback_title);
        }
        catch (const Corrupt &)
        {
            throw std::runtime_error("Kindle 文件已损坏，无法解析");
        }
        catch (const std::range_error &)
        {
            throw std::runtime_error("Kindle 文件已损坏，无法解析");
        }
        catch (const std::length_error &)
        {
            throw std::runtime_error("Kindle 文件已损坏，无法解析");
        }
    }
}

KindlePackage write_kindle_epub(const fs::path &file, const fs::path &epub)
{
    if (fs::file_size(file) > 512ull * 1024 * 1024)
        throw std::runtime_error("Kindle 文件过大");
    const auto raw = read_file(file);
    // An untitled book takes the file name, like import_epub does.
    auto package = convert_kindle(raw, utf8(file.stem()));
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 0))
        throw std::runtime_error("无法创建 EPUB 包");
    struct Writer
    {
        mz_zip_archive &z;
        ~Writer() { mz_zip_writer_end(&z); }
    } guard{zip};
    for (const auto &[path, data] : package.files)
        if (!mz_zip_writer_add_mem(&zip, path.c_str(), data.data(), data.size(),
                                   path == "mimetype" ? MZ_NO_COMPRESSION : MZ_BEST_SPEED))
            throw std::runtime_error("无法写入 EPUB 包");
    void *buffer = nullptr;
    size_t size = 0;
    if (!mz_zip_writer_finalize_heap_archive(&zip, &buffer, &size))
        throw std::runtime_error("无法完成 EPUB 包");
    write_file(epub, std::string_view(static_cast<const char *>(buffer), size));
    mz_free(buffer);
    return package;
}

Json import_kindle(const fs::path &file, const fs::path &destination, const ImportLimits &limits)
{
    auto epub = destination;
    epub += ".kindle.epub";
    struct Remove
    {
        fs::path path;
        ~Remove()
        {
            std::error_code error;
            fs::remove(path, error);
        }
    } cleanup{epub};
    const auto package = write_kindle_epub(file, epub);
    auto book = import_epub(epub, destination, limits);
    book["format"] = package.format;
    book["fileBytes"] = fs::file_size(file);
    for (const auto &warning : package.warnings)
        book["warnings"].push_back(warning);
    return book;
}
} // namespace dr
