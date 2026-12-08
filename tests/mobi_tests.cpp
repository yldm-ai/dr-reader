// Kindle import regression tests: PalmDOC, HUFF/CDIC, header/EXTH parsing, DRM / Topaz / KFX
// rejection, the tag-soup parser, and end-to-end imports of the fixtures in fixtures/kindle
// (generated once with calibre's ebook-convert from original text, see fixtures/kindle/README.md).
#include "dr/library.h"
#include "dr/mobi.h"
#include "dr/splitter.h"
#include <chrono>
#include <functional>
#include <iostream>
#include <stdexcept>
namespace
{
void require(bool ok, const std::string &message)
{
    if (!ok)
        throw std::runtime_error(message);
}
template <class F> std::string error_of(F fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        return e.what();
    }
    return {};
}
const dr::fs::path fixtures = dr::path8(DR_KINDLE_FIXTURES);
void put32(std::string &s, uint32_t v)
{
    for (int shift = 24; shift >= 0; shift -= 8)
        s += char((v >> shift) & 0xFF);
}
void put16(std::string &s, uint16_t v)
{
    s += char(v >> 8);
    s += char(v & 0xFF);
}
void set16(std::string &s, size_t at, uint16_t v)
{
    s[at] = char(v >> 8);
    s[at + 1] = char(v & 0xFF);
}
uint32_t get32(const std::string &s, size_t at)
{
    return (uint32_t(uint8_t(s[at])) << 24) | (uint32_t(uint8_t(s[at + 1])) << 16) | (uint32_t(uint8_t(s[at + 2])) << 8) |
           uint32_t(uint8_t(s[at + 3]));
}

void palmdoc_checks()
{
    // literal "abcd", back-reference (distance 4, length 4), space + 'A', copy of 2 raw bytes.
    const std::string input = std::string("abcd") + "\x80\x21" + "\xC1" + "\x02xy";
    require(dr::palmdoc_decompress(input) == "abcdabcd Axy", "PalmDOC literals, back-references, space pairs and raw runs");
    require(dr::palmdoc_decompress(std::string("\x80\x21", 2)).empty(), "PalmDOC back-reference before any output is ignored");
    require(dr::palmdoc_decompress(std::string("\x05" "ab", 3)) == "ab", "PalmDOC raw run truncated at the end of input");
}

void decint_checks()
{
    require(dr::mobi_decint(std::string("\x81", 1)) == std::make_pair<uint64_t, size_t>(1, 1), "decint single byte");
    require(dr::mobi_decint(std::string("\x01\x80", 2)) == std::make_pair<uint64_t, size_t>(128, 2), "decint two bytes");
}

// A HUFF table where every byte is an 8-bit terminal code and byte b selects phrase 255 - b.
void huffcdic_checks()
{
    std::string huff = std::string("HUFF\0\0\0\x18", 8);
    put32(huff, 24);
    put32(huff, 24 + 1024);
    huff.resize(24);
    for (int i = 0; i < 256; ++i)
        put32(huff, (255u << 8) | 0x80 | 8);
    for (int i = 0; i < 64; ++i)
        put32(huff, 0);
    std::vector<std::pair<std::string, bool>> phrases(256, {"", true});
    phrases[255 - 1] = {"Hello, ", true};
    phrases[255 - 2] = {"世界", true};
    phrases[255 - 3] = {std::string("\x01\x02", 2), false}; // itself compressed
    std::string cdic = std::string("CDIC\0\0\0\x10", 8);
    put32(cdic, 256);
    put32(cdic, 8);
    std::string offsets, entries;
    for (const auto &[text, literal] : phrases)
    {
        put16(offsets, uint16_t(512 + entries.size()));
        put16(entries, uint16_t(text.size() | (literal ? 0x8000 : 0)));
        entries += text;
    }
    cdic += offsets + entries;
    dr::HuffcdicReader reader({huff, cdic});
    require(reader.unpack(std::string("\x03\x02\x01", 3)) == "Hello, 世界世界Hello, ", "HUFF/CDIC decoding with a recursive phrase");
    require(reader.unpack(std::string("\x03", 1)) == "Hello, 世界", "expanded HUFF phrases are cached");
    require(!error_of([] { dr::HuffcdicReader({std::string("HUFX")}); }).empty(), "invalid HUFF header rejected");
}

void soup_checks()
{
    pugi::xml_document doc;
    dr::parse_html_soup("<html><head><title>T &amp; t</title><guide><reference type=toc filepos=12></guide></head>"
                        "<body><p>one<p>two<div>three</b></div><br><img src=a.jpg><mbp:pagebreak/>"
                        "<p class='x' class='y'>&nbsp;&#x4E2D;&unknown; &amp;nbsp; \x01</p><ul><li>a<li>b</ul></body></html>",
                        doc);
    const auto xml = dr::xml_string(doc);
    pugi::xml_document again;
    require(again.load_string(xml.c_str()), "tag soup serializes to well-formed XML");
    const auto body = dr::child_named(again.document_element(), "body");
    require(std::string(dr::child_named(dr::child_named(again.document_element(), "head"), "title").text().get()) == "T & t",
            "title stays in head with entities decoded");
    int paragraphs = 0;
    for (auto p : body.children("p"))
    {
        ++paragraphs;
        require(!p.child("p"), "a <p> start tag closes the open paragraph");
    }
    require(paragraphs == 3, "three paragraphs at body level");
    require(xml.find("\xC2\xA0中&amp;unknown; &amp;nbsp; </p>") != std::string::npos &&
                xml.find("class=\"x\"") != std::string::npos && xml.find("class=\"y\"") == std::string::npos,
            "entities decoded once, unknown references literal, control characters and duplicate attributes dropped");
    require(xml.find("<li>a</li><li>b</li>") != std::string::npos, "list items close each other");
    require(xml.find("<br/><img src=\"a.jpg\"/><mbp:pagebreak/>") != std::string::npos, "void and self-closed elements");
}

std::string fixture(const char *name)
{
    return dr::read_file(fixtures / name);
}

void metadata_checks()
{
    for (const char *name : {"lighthouse.azw3", "lighthouse-mobi6.mobi", "lighthouse-joint.mobi"})
    {
        const auto meta = dr::read_kindle_metadata(fixture(name));
        const std::string label = name;
        require(meta["title"] == "灯塔笔记 Lighthouse Notes", label + ": EXTH long title");
        require(meta["authors"] == dr::Json::array({"林小舟"}), label + ": EXTH author");
        require(meta["publisher"] == "DR 测试出版社", label + ": EXTH publisher");
        require(meta["language"] == "zh", label + ": EXTH language");
        require(meta["description"].get<std::string>().find("regression tests") != std::string::npos, label + ": EXTH description");
        require(meta["subjects"] == dr::Json::array({"测试"}), label + ": EXTH subjects");
        require(meta["codec"] == "utf-8" && meta["encrypted"] == false, label + ": codec and encryption");
        require(!meta["coverOffset"].is_null(), label + ": EXTH cover offset");
    }
    require(dr::read_kindle_metadata(fixture("lighthouse.azw3"))["kf8"] == "standalone", "AZW3 is a standalone KF8");
    require(dr::read_kindle_metadata(fixture("lighthouse-mobi6.mobi"))["kf8"] == "", "old MOBI has no KF8 part");
    require(dr::read_kindle_metadata(fixture("lighthouse-joint.mobi"))["kf8"] == "joint", "joint MOBI detected");
    require(dr::read_kindle_metadata(fixture("lighthouse-mobi6.mobi"))["mobiVersion"] == 6, "MOBI 6 version");
}

// Sets the MOBI header's encryption type (record 0, offset 12), like a DRM-protected book.
std::string with_encryption(std::string raw, uint16_t type)
{
    set16(raw, get32(raw, 78) + 12, type);
    return raw;
}

void rejection_checks(const dr::fs::path &root)
{
    for (const char *name : {"lighthouse.azw3", "lighthouse-mobi6.mobi", "lighthouse-joint.mobi"})
    {
        auto raw = fixture(name);
        if (std::string(name) == "lighthouse-joint.mobi")
        {
            // calibre checks the KF8 header (the record after BOUNDARY) of a joint file.
            const size_t count = (uint8_t(raw[76]) << 8) | uint8_t(raw[77]);
            size_t kf8 = 0;
            for (size_t i = 0; i + 1 < count && !kf8; ++i)
                if (raw.compare(get32(raw, 78 + i * 8), 8, "BOUNDARY") == 0)
                    kf8 = get32(raw, 78 + (i + 1) * 8);
            require(kf8 != 0, "joint fixture has a KF8 header");
            auto encrypted = raw;
            set16(encrypted, kf8 + 12, 2);
            require(error_of([&] { dr::convert_kindle(encrypted); }).find("DRM") != std::string::npos,
                    "joint MOBI with an encrypted KF8 part rejected");
        }
        const auto message = error_of([&] { dr::convert_kindle(with_encryption(raw, 2)); });
        require(message.find("DRM") != std::string::npos && message.find("灯塔笔记") != std::string::npos,
                std::string(name) + ": DRM-encrypted MOBI rejected with the book title: " + message);
    }
    require(error_of([] { dr::convert_kindle("TPZ0 topaz book"); }).find("Topaz") != std::string::npos, "Topaz rejected");
    require(error_of([] { dr::convert_kindle(std::string("\xEA" "DRMION" "\xEE" "kfx", 11)); }).find("KFX") != std::string::npos,
            "KFX (DRMION) rejected");
    require(error_of([] { dr::convert_kindle(std::string("CONT\x02\x00", 6) + std::string(100, '\0')); }).find("KFX") != std::string::npos,
            "KFX container rejected");
    require(error_of([] { dr::convert_kindle(std::string(100, 'x')); }).find("MOBI") != std::string::npos, "non-MOBI data rejected");
    auto truncated = fixture("lighthouse.azw3");
    truncated.resize(truncated.size() / 3);
    require(!error_of([&] { dr::convert_kindle(truncated); }).empty(), "truncated AZW3 rejected without crashing");
    // Damaged files either convert or throw; they must never crash or hang.
    uint32_t state = 12345;
    const auto next = [&] { return state = state * 1103515245u + 12345u; };
    for (const char *name : {"lighthouse.azw3", "lighthouse-mobi6.mobi", "lighthouse-joint.mobi"})
    {
        const auto raw = fixture(name);
        for (int round = 0; round < 150; ++round)
        {
            auto damaged = raw;
            if (round % 3 == 0)
                damaged.resize(next() % damaged.size());
            for (int flips = 1 + int(next() % 8); flips > 0 && !damaged.empty(); --flips)
                damaged[next() % damaged.size()] = char(next() >> 8);
            error_of([&] { dr::convert_kindle(damaged); });
        }
    }

    // DRM through the library: nothing is added and no staging data is left behind.
    dr::Library library(root / "drm-library");
    const auto drm = root / "drm.azw3";
    dr::write_file(drm, with_encryption(fixture("lighthouse.azw3"), 1));
    const auto message = error_of([&] { library.import_book(drm); });
    require(message.find("DRM") != std::string::npos, "library reports DRM in Chinese: " + message);
    require(library.list().empty(), "DRM book not added");
    for (const auto &entry : dr::fs::directory_iterator(root / "drm-library"))
        require(!dr::utf8(entry.path().filename()).starts_with("staging-"), "staging removed after a failed import");
}

std::string search_text(const dr::fs::path &book, const dr::Json &meta)
{
    std::string all;
    for (size_t i = 0; i < meta["chapters"].size(); ++i)
        all += dr::read_file(book / "search" / (std::to_string(i) + ".txt"));
    return all;
}

void import_checks(const dr::fs::path &root)
{
    struct Case
    {
        const char *file, *format;
    };
    for (const auto &[file, format] : {Case{"lighthouse.azw3", "AZW3"}, Case{"lighthouse-mobi6.mobi", "MOBI"},
                                       Case{"lighthouse-joint.mobi", "MOBI"}})
    {
        const std::string label = file;
        // Imports read a copy with an upper-case extension; the copy must stay unchanged.
        auto name = label;
        const auto dot = name.rfind('.');
        for (auto i = dot; i < name.size(); ++i)
            name[i] = char(std::toupper(static_cast<unsigned char>(name[i])));
        const auto source = root / dr::path8(name);
        dr::fs::copy_file(fixtures / file, source, dr::fs::copy_options::overwrite_existing);
        const auto before = dr::read_file(source);
        dr::Library library(root / ("library-" + label));
        const auto book = library.import_book(source);
        require(dr::read_file(source) == before, label + ": original file untouched");
        require(book["format"] == format, label + ": format " + book["format"].dump());
        require(book["fileBytes"] == before.size(), label + ": original file size");
        require(book["title"] == "灯塔笔记 Lighthouse Notes" && book["author"] == "林小舟", label + ": title and author");
        require(book["language"] == "zh" && book["publisher"] == "DR 测试出版社", label + ": language and publisher");
        const auto content = root / ("library-" + label) / "books" / book["id"].get<std::string>();
        require(!book["cover"].get<std::string>().empty() && dr::fs::exists(content / "content" / dr::path8(book["cover"].get<std::string>())),
                label + ": cover image exists");
        // Chapter titles with an '&' and a nested section, mapped to readable chapter files.
        const auto &toc = book["toc"];
        require(toc.size() == 4, label + ": four TOC entries, got " + toc.dump());
        require(toc[0]["title"] == "第一章 海边的早晨" && toc[1]["title"] == "第二章 Signals & Stars" &&
                    toc[2]["title"] == "2.1 夜间的光" && toc[3]["title"] == "第三章 回到港口",
                label + ": TOC titles");
        require(toc[2]["depth"] == 1 && toc[1]["depth"] == 0, label + ": nested TOC entry");
        for (const auto &entry : toc)
        {
            const auto href = entry["href"].get<std::string>();
            require(dr::fs::exists(content / "content" / dr::path8(href.substr(0, href.find('#')))), label + ": TOC target exists " + href);
        }
        require(book["chapters"].size() >= 3, label + ": chapters");
        const auto text = search_text(content, book);
        for (const char *phrase : {"清晨六点，灯塔的影子落在潮湿的石阶上", "Tom & Jerry 是港口两只猫的名字", "代码 <lamp> 只是字面文本",
                                   "Sailors learn the rhythm", "夜里，灯光扫过海面", "Maps remember what the sea forgets"})
            require(text.find(phrase) != std::string::npos, label + ": chapter text contains " + phrase);
        require(text.find("&nbsp;") == std::string::npos && text.find("&amp;") == std::string::npos &&
                    text.find("&lt;") == std::string::npos && text.find("\xEF\xBF\xBD") == std::string::npos,
                label + ": no literal entities or replacement characters in the text");
        require(text.find("sea calm\xC2\xA0") != std::string::npos, label + ": &nbsp; decoded to U+00A0");
        // Every chapter is well-formed XHTML and its images exist.
        size_t images = 0;
        for (const auto &chapter : book["chapters"])
        {
            const auto href = chapter["href"].get<std::string>();
            const auto html = dr::read_file(content / "content" / dr::path8(href));
            pugi::xml_document doc;
            require(doc.load_string(html.c_str()), label + ": chapter parses as XML " + href);
            std::function<void(pugi::xml_node)> visit = [&](pugi::xml_node n) {
                if (dr::local_name(n) == "img")
                {
                    ++images;
                    const auto src = dr::resolve_href(href, n.attribute("src").value());
                    require(dr::fs::exists(content / "content" / dr::path8(src)), label + ": image exists " + src);
                }
                for (auto c : n.children())
                    visit(c);
            };
            visit(doc);
        }
        require(images >= 1, label + ": figure image kept");
        // Importing the same file again finds the existing book.
        require(library.import_book(source)["id"] == book["id"], label + ": re-import returns the same book");
        const auto info = library.info(book["id"].get<std::string>());
        require(info["format"] == format && info["authors"] == dr::Json::array({"林小舟"}), label + ": book details");
        require(info["description"].get<std::string>().find("回归测试") != std::string::npos, label + ": description");
    }
    // Re-conversion is deterministic (calibre's random anchor suffix is seeded from the file).
    const auto a = dr::convert_kindle(fixture("lighthouse.azw3")), b = dr::convert_kindle(fixture("lighthouse.azw3"));
    require(a.files == b.files, "AZW3 conversion is deterministic");
    require(dr::is_kindle_file("a.MOBI") && dr::is_kindle_file("b.prc") && dr::is_kindle_file("c.Azw") &&
                dr::is_kindle_file("d.azw3") && !dr::is_kindle_file("e.epub") && !dr::is_kindle_file("f.azw4"),
            "Kindle extensions");
}
} // namespace

int main()
{
    const auto root = dr::fs::temp_directory_path() /
                      ("dr-reader-mobi-tests-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int status = 0;
    try
    {
        dr::fs::create_directories(root);
        palmdoc_checks();
        decint_checks();
        huffcdic_checks();
        soup_checks();
        metadata_checks();
        rejection_checks(root);
        import_checks(root);
        std::cout << "mobi tests passed\n";
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAILED: " << e.what() << '\n';
        status = 1;
    }
    std::error_code error;
    dr::fs::remove_all(root, error);
    return status;
}
