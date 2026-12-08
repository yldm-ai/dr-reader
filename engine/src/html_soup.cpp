// Lenient HTML parsing for Kindle markup, plus the text helpers of the Kindle reader.
//
// calibre parses MOBI markup with lxml's HTML parser and falls back to html5-parser
// (src/calibre/ebooks/mobi/reader/mobi6.py MobiReader.extract_content; KF8 parts go through
// src/calibre/ebooks/oeb/parse_utils.py parse_html). Neither parser is available here, so this
// file holds a small tree builder that follows the same rules where they matter for books: void
// elements, "/>" closing an element (libxml2's HTML parser does this), a <p> closed by a following
// block, list items, table cells and headings closing their predecessors, stray end tags ignored,
// and a single html/head/body. The result is always well-formed so the EPUB pipeline can parse it.
#include "dr/mobi.h"
#include "dr/splitter.h"
#include "kindle_text.h"
#include <algorithm>
#include <cctype>
#include <stdexcept>
#include <unordered_set>
namespace dr
{
namespace kindle
{
void append_utf8(std::string &out, uint32_t cp)
{
    if (cp < 0x80)
        out += char(cp);
    else if (cp < 0x800)
    {
        out += char(0xC0 | (cp >> 6));
        out += char(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
        out += char(0xE0 | (cp >> 12));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
    else
    {
        out += char(0xF0 | (cp >> 18));
        out += char(0x80 | ((cp >> 12) & 0x3F));
        out += char(0x80 | ((cp >> 6) & 0x3F));
        out += char(0x80 | (cp & 0x3F));
    }
}
namespace
{
// Python's cp1252 codec: 0x81, 0x8D, 0x8F, 0x90 and 0x9D are undefined.
constexpr uint16_t cp1252_high[32] = {0x20AC, 0, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                      0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0, 0x017D, 0,
                                      0, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                      0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0, 0x017E, 0x0178};
// Returns the code point and length of the UTF-8 sequence at `at`, or length 0 when invalid.
std::pair<uint32_t, size_t> utf8_at(std::string_view s, size_t at)
{
    const auto byte = [&](size_t i) { return static_cast<unsigned char>(s[i]); };
    const unsigned char lead = byte(at);
    if (lead < 0x80)
        return {lead, 1};
    size_t length = lead >= 0xF0 && lead <= 0xF4 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC2 && lead < 0xE0 ? 2 : 0;
    if (!length || at + length > s.size())
        return {0, 0};
    uint32_t cp = lead & (length == 2 ? 0x1F : length == 3 ? 0x0F : 0x07);
    for (size_t i = 1; i < length; ++i)
    {
        if ((byte(at + i) & 0xC0) != 0x80)
            return {0, 0};
        cp = (cp << 6) | (byte(at + i) & 0x3F);
    }
    if ((length == 3 && cp < 0x800) || (length == 4 && (cp < 0x10000 || cp > 0x10FFFF)) ||
        (cp >= 0xD800 && cp <= 0xDFFF))
        return {0, 0};
    return {cp, length};
}
} // namespace
std::string decode(std::string_view raw, bool utf8, Errors errors)
{
    std::string out;
    out.reserve(raw.size() + raw.size() / 8);
    for (size_t i = 0; i < raw.size();)
    {
        if (!utf8)
        {
            const auto c = static_cast<unsigned char>(raw[i++]);
            const uint32_t cp = c >= 0x80 && c < 0xA0 ? cp1252_high[c - 0x80] : c;
            if (cp || c == 0)
                append_utf8(out, cp);
            else if (errors == Errors::replace)
                append_utf8(out, 0xFFFD);
            else if (errors == Errors::strict)
                throw std::range_error("cp1252 decode error");
            continue;
        }
        const auto [cp, length] = utf8_at(raw, i);
        if (length)
        {
            out.append(raw.substr(i, length));
            i += length;
            continue;
        }
        if (errors == Errors::strict)
            throw std::range_error("utf-8 decode error");
        if (errors == Errors::replace)
            append_utf8(out, 0xFFFD);
        ++i;
    }
    return out;
}
std::string clean_xml_chars(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();)
    {
        const auto [cp, length] = utf8_at(text, i);
        if (!length)
        {
            ++i;
            continue;
        }
        // calibre's allowed(): note the strict bounds, which also drop U+D7FF, U+E000, U+FFFD and
        // U+10000.
        const bool allowed = (cp != 127 && ((31 < cp && cp < 0xD7FF) || cp == 9 || cp == 10 || cp == 13)) ||
                             (0xE000 < cp && cp < 0xFFFD) || (0x10000 < cp && cp < 0x10FFFF);
        if (allowed)
            out.append(text.substr(i, length));
        i += length;
    }
    return out;
}
std::string clean_ascii_chars(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (char c : text)
    {
        const auto u = static_cast<unsigned char>(c);
        if ((u < 32 && u != 9 && u != 10 && u != 13) || u == 127)
            continue;
        out += c;
    }
    return out;
}
std::string decode_references(std::string_view text)
{
    if (text.find('&') == text.npos)
        return std::string(text);
    // Named HTML5 entities become numeric references first (the same table as the EPUB path).
    const auto numeric = xml_compatible_entities(std::string(text));
    std::string out;
    out.reserve(numeric.size());
    for (size_t i = 0; i < numeric.size(); ++i)
    {
        if (numeric[i] != '&')
        {
            out += numeric[i];
            continue;
        }
        const auto semicolon = numeric.find(';', i + 1);
        if (semicolon == numeric.npos || semicolon - i > 12)
        {
            out += '&';
            continue;
        }
        const auto name = std::string_view(numeric).substr(i + 1, semicolon - i - 1);
        const char *simple = name == "amp" ? "&" : name == "lt" ? "<" : name == "gt" ? ">" : name == "quot" ? "\"" : name == "apos" ? "'" : nullptr;
        if (simple)
        {
            out += simple;
            i = semicolon;
            continue;
        }
        if (name.size() >= 2 && name[0] == '#')
        {
            const bool hex = name[1] == 'x' || name[1] == 'X';
            const auto digits = name.substr(hex ? 2 : 1);
            uint64_t value = 0;
            bool valid = !digits.empty() && digits.size() <= 8;
            for (char c : digits)
            {
                const int d = std::isdigit(static_cast<unsigned char>(c)) ? c - '0'
                              : hex && std::isxdigit(static_cast<unsigned char>(c)) ? std::tolower(static_cast<unsigned char>(c)) - 'a' + 10
                                                                                      : -1;
                if (d < 0)
                {
                    valid = false;
                    break;
                }
                value = value * (hex ? 16 : 10) + d;
            }
            if (valid)
            {
                // Like HTML parsers: NUL, surrogates and out of range values become U+FFFD.
                if (value == 0 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF))
                    value = 0xFFFD;
                append_utf8(out, static_cast<uint32_t>(value));
                i = semicolon;
                continue;
            }
        }
        out += '&';
    }
    return out;
}
std::string lower(std::string_view text)
{
    std::string out(text);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return out;
}
std::string strip(std::string_view text)
{
    const auto a = text.find_first_not_of(" \t\r\n\f\v"), b = text.find_last_not_of(" \t\r\n\f\v");
    return a == text.npos ? std::string() : std::string(text.substr(a, b - a + 1));
}
} // namespace kindle

namespace
{
using kindle::lower;
const std::unordered_set<std::string> void_elements{"area", "base", "basefont", "bgsound", "br", "col", "embed",
                                                    "frame", "hr", "img", "input", "keygen", "link", "meta",
                                                    "param", "source", "track", "wbr", "image"};
const std::unordered_set<std::string> raw_text{"script", "style", "xmp", "iframe", "noembed", "noframes", "plaintext"};
const std::unordered_set<std::string> escapable_raw_text{"title", "textarea"};
const std::unordered_set<std::string> head_elements{"title", "meta", "link", "style", "base", "script"};
// Start tags that close an open <p> (HTML5 "in body" insertion mode).
const std::unordered_set<std::string> closes_p{
    "address", "article", "aside", "blockquote", "center", "details", "dialog", "dir", "div", "dl", "fieldset",
    "figcaption", "figure", "footer", "header", "hgroup", "main", "menu", "nav", "ol", "p", "section", "summary",
    "ul", "h1", "h2", "h3", "h4", "h5", "h6", "pre", "listing", "form", "table", "hr", "xmp", "plaintext", "li",
    "dd", "dt"};
const std::unordered_set<std::string> scope_boundary{"html", "body", "table", "td", "th", "caption", "object",
                                                     "applet", "marquee", "template", "svg", "math"};
// Elements that stop the search for a list item / definition to close.
const std::unordered_set<std::string> special{
    "address", "article", "aside", "blockquote", "body", "caption", "center", "dd", "details", "dir", "div", "dl",
    "dt", "fieldset", "figcaption", "figure", "footer", "form", "h1", "h2", "h3", "h4", "h5", "h6", "header",
    "html", "li", "main", "menu", "nav", "ol", "p", "pre", "section", "table", "tbody", "td", "tfoot", "th",
    "thead", "tr", "ul"};
bool heading(const std::string &name)
{
    return name.size() == 2 && name[0] == 'h' && name[1] >= '1' && name[1] <= '6';
}
bool name_start(char c)
{
    return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}
// Element and attribute names must survive an XML parser: ASCII letters, digits, '.', '-', '_'
// and ':' (not first). Elements get other characters replaced; invalid attributes are dropped.
std::string xml_name(std::string_view raw)
{
    std::string out;
    for (char c : raw)
    {
        const bool ok = std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' || c == ':';
        out += ok ? c : '_';
    }
    while (!out.empty() && (out.front() == ':' || out.front() == '-' || out.front() == '.' ||
                            std::isdigit(static_cast<unsigned char>(out.front()))))
        out.erase(0, 1);
    while (!out.empty() && out.back() == ':')
        out.pop_back();
    return out;
}
bool valid_attribute(std::string_view name)
{
    if (name.empty() || !name_start(name[0]))
        return false;
    for (char c : name)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-' || c == '_' || c == ':'))
            return false;
    return name.back() != ':';
}
std::string text_value(std::string_view raw)
{
    return kindle::clean_xml_chars(kindle::decode_references(raw));
}
struct Attribute
{
    std::string name, value;
};
class Builder
{
  public:
    explicit Builder(pugi::xml_document &doc) : doc_(doc)
    {
        doc_.reset();
        html_ = doc_.append_child("html");
        head_ = html_.append_child("head");
        body_ = html_.append_child("body");
        stack_.push_back({body_, "body"});
    }
    void text(std::string_view decoded)
    {
        if (decoded.empty())
            return;
        if (!body_started_ && decoded.find_first_not_of(" \t\r\n\f") == decoded.npos)
            return;
        body_started_ = true;
        auto target = stack_.back().node;
        if (pending_node_ != target)
            flush();
        pending_node_ = target;
        pending_ += decoded;
    }
    void start(const std::string &raw_name, const std::vector<Attribute> &attributes, bool self_closing,
               std::string_view content, bool has_content)
    {
        const auto name = lower(raw_name);
        if (name == "html" || name == "head" || name == "body")
        {
            merge(name == "html" ? html_ : name == "head" ? head_ : body_, attributes);
            return;
        }
        if (name == "frameset" || name == "frame")
            return;
        flush();
        if (!body_started_ && head_elements.contains(name))
        {
            auto node = head_.append_child(xml_name(name).c_str());
            set_attributes(node, attributes, false);
            if (has_content && !content.empty())
                node.append_child(pugi::node_pcdata).set_value(std::string(content).c_str());
            return;
        }
        body_started_ = true;
        const bool foreign = foreign_ > 0;
        if (!foreign)
            implied_end_tags(name);
        auto parent = stack_.back().node;
        const auto element_name = xml_name(foreign && name != "svg" && name != "math" ? raw_name : name);
        auto node = parent.append_child(element_name.empty() ? "span" : element_name.c_str());
        set_attributes(node, attributes, foreign || name == "svg" || name == "math");
        if (has_content)
        {
            if (!content.empty())
                node.append_child(pugi::node_pcdata).set_value(std::string(content).c_str());
            return;
        }
        if (self_closing || (!foreign && void_elements.contains(name)) || stack_.size() > 900)
            return;
        stack_.push_back({node, name});
        if (name == "svg" || name == "math")
            ++foreign_;
    }
    void end(const std::string &raw_name)
    {
        const auto name = lower(raw_name);
        if (name == "html" || name == "body" || name == "head" || name == "frameset")
            return;
        if (name == "br" && !foreign_)
        {
            start("br", {}, true, {}, false);
            return;
        }
        if (name == "p" && !in_scope("p", true))
            return;
        for (size_t i = stack_.size(); i-- > 1;)
        {
            if (stack_[i].name == name)
            {
                pop_to(i);
                return;
            }
            if (scope_boundary.contains(stack_[i].name))
                return;
        }
    }
    void finish()
    {
        flush();
    }

  private:
    struct Open
    {
        pugi::xml_node node;
        std::string name;
    };
    pugi::xml_document &doc_;
    pugi::xml_node html_, head_, body_, pending_node_;
    std::string pending_;
    std::vector<Open> stack_;
    bool body_started_ = false;
    int foreign_ = 0;

    void flush()
    {
        if (!pending_.empty() && pending_node_)
        {
            auto last = pending_node_.last_child();
            if (last && last.type() == pugi::node_pcdata)
                last.set_value((std::string(last.value()) + pending_).c_str());
            else
                pending_node_.append_child(pugi::node_pcdata).set_value(pending_.c_str());
        }
        pending_.clear();
        pending_node_ = {};
    }
    void merge(pugi::xml_node node, const std::vector<Attribute> &attributes)
    {
        for (const auto &a : attributes)
        {
            const auto name = lower(a.name);
            if (name != "xmlns" && valid_attribute(name) && !node.attribute(name.c_str()))
                node.append_attribute(name.c_str()).set_value(a.value.c_str());
        }
    }
    void set_attributes(pugi::xml_node node, const std::vector<Attribute> &attributes, bool keep_case)
    {
        for (const auto &a : attributes)
        {
            const auto name = keep_case ? a.name : lower(a.name);
            // The XHTML namespace is set on the root; foreign content keeps its own declaration.
            if (!valid_attribute(name) || (name == "xmlns" && !keep_case) || node.attribute(name.c_str()))
                continue;
            node.append_attribute(name.c_str()).set_value(a.value.c_str());
        }
    }
    bool in_scope(const std::string &name, bool button)
    {
        for (size_t i = stack_.size(); i-- > 0;)
        {
            if (stack_[i].name == name)
                return true;
            if (scope_boundary.contains(stack_[i].name) || (button && stack_[i].name == "button"))
                return false;
        }
        return false;
    }
    void close(const std::string &name)
    {
        for (size_t i = stack_.size(); i-- > 1;)
            if (stack_[i].name == name)
            {
                pop_to(i);
                return;
            }
    }
    void pop_to(size_t index)
    {
        while (stack_.size() > index && stack_.size() > 1)
        {
            if (stack_.back().name == "svg" || stack_.back().name == "math")
                --foreign_;
            stack_.pop_back();
        }
    }
    void implied_end_tags(const std::string &name)
    {
        if (closes_p.contains(name) && in_scope("p", true))
            close("p");
        if (heading(name) && heading(stack_.back().name))
            pop_to(stack_.size() - 1);
        const auto close_item = [&](std::initializer_list<const char *> items) {
            for (size_t i = stack_.size(); i-- > 1;)
            {
                const auto &open = stack_[i].name;
                if (std::find_if(items.begin(), items.end(), [&](const char *n) { return open == n; }) != items.end())
                {
                    pop_to(i);
                    return;
                }
                if (special.contains(open) && open != "address" && open != "div" && open != "p")
                    return;
            }
        };
        if (name == "li")
            close_item({"li"});
        else if (name == "dd" || name == "dt")
            close_item({"dd", "dt"});
        const auto close_in_table = [&](std::initializer_list<const char *> items) {
            for (size_t i = stack_.size(); i-- > 1;)
            {
                const auto &open = stack_[i].name;
                if (std::find_if(items.begin(), items.end(), [&](const char *n) { return open == n; }) != items.end())
                {
                    pop_to(i);
                    return;
                }
                if (open == "table" || open == "html" || open == "template")
                    return;
            }
        };
        if (name == "td" || name == "th")
            close_in_table({"td", "th"});
        else if (name == "tr")
            close_in_table({"tr"});
        else if (name == "tbody" || name == "thead" || name == "tfoot")
            close_in_table({"tbody", "thead", "tfoot"});
        if ((name == "option" || name == "optgroup") && stack_.back().name == "option")
            pop_to(stack_.size() - 1);
        if (name == "optgroup" && stack_.back().name == "optgroup")
            pop_to(stack_.size() - 1);
        if (name == "a" && in_scope("a", false))
            close("a");
    }
};
size_t find_icase(std::string_view haystack, std::string_view needle, size_t from)
{
    if (needle.empty())
        return from;
    for (size_t i = from; i + needle.size() <= haystack.size(); ++i)
    {
        size_t k = 0;
        while (k < needle.size() &&
               std::tolower(static_cast<unsigned char>(haystack[i + k])) == std::tolower(static_cast<unsigned char>(needle[k])))
            ++k;
        if (k == needle.size())
            return i;
    }
    return std::string_view::npos;
}
bool space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}
} // namespace

void parse_html_soup(std::string_view html, pugi::xml_document &document)
{
    Builder builder(document);
    const size_t n = html.size();
    size_t i = 0;
    while (i < n)
    {
        if (html[i] != '<')
        {
            const auto next = std::min(html.find('<', i), n);
            builder.text(text_value(html.substr(i, next - i)));
            i = next;
            continue;
        }
        if (html.compare(i, 4, "<!--") == 0)
        {
            const auto end = html.find("-->", i + 4);
            i = end == html.npos ? n : end + 3;
            continue;
        }
        if (html.compare(i, 9, "<![CDATA[") == 0)
        {
            const auto end = html.find("]]>", i + 9);
            const auto stop = end == html.npos ? n : end;
            builder.text(kindle::clean_xml_chars(html.substr(i + 9, stop - i - 9)));
            i = end == html.npos ? n : end + 3;
            continue;
        }
        if (i + 1 < n && (html[i + 1] == '!' || html[i + 1] == '?'))
        {
            const auto end = html.find('>', i + 2);
            i = end == html.npos ? n : end + 1;
            continue;
        }
        const bool closing = i + 1 < n && html[i + 1] == '/';
        const size_t name_at = i + (closing ? 2 : 1);
        if (name_at >= n || !std::isalpha(static_cast<unsigned char>(html[name_at])))
        {
            if (closing && name_at < n)
            {
                // "</ ...>" and similar bogus end tags are comments in HTML.
                const auto end = html.find('>', name_at);
                i = end == html.npos ? n : end + 1;
                continue;
            }
            builder.text("<");
            ++i;
            continue;
        }
        size_t j = name_at;
        while (j < n && !space(html[j]) && html[j] != '/' && html[j] != '>')
            ++j;
        const std::string name(html.substr(name_at, j - name_at));
        if (closing)
        {
            const auto end = html.find('>', j);
            builder.end(name);
            i = end == html.npos ? n : end + 1;
            continue;
        }
        std::vector<Attribute> attributes;
        bool self_closing = false;
        while (j < n)
        {
            while (j < n && (space(html[j]) || (html[j] == '/' && !(j + 1 < n && html[j + 1] == '>'))))
                ++j;
            if (j >= n)
                break;
            if (html[j] == '>')
            {
                ++j;
                break;
            }
            if (html[j] == '/')
            {
                self_closing = true;
                j += 2;
                break;
            }
            const size_t attr_at = j;
            ++j; // a name may begin with '=' or a quote in HTML; take at least one character
            while (j < n && !space(html[j]) && html[j] != '/' && html[j] != '>' && html[j] != '=')
                ++j;
            Attribute attribute{std::string(html.substr(attr_at, j - attr_at)), ""};
            size_t k = j;
            while (k < n && space(html[k]))
                ++k;
            if (k < n && html[k] == '=')
            {
                ++k;
                while (k < n && space(html[k]))
                    ++k;
                if (k < n && (html[k] == '"' || html[k] == '\''))
                {
                    const auto close = html.find(html[k], k + 1);
                    const auto stop = close == html.npos ? n : close;
                    attribute.value = text_value(html.substr(k + 1, stop - k - 1));
                    j = close == html.npos ? n : close + 1;
                }
                else
                {
                    size_t stop = k;
                    while (stop < n && !space(html[stop]) && html[stop] != '>')
                        ++stop;
                    attribute.value = text_value(html.substr(k, stop - k));
                    j = stop;
                }
            }
            attributes.push_back(std::move(attribute));
        }
        i = j;
        const auto lname = lower(name);
        const bool raw = raw_text.contains(lname), rcdata = escapable_raw_text.contains(lname);
        if (!self_closing && (raw || rcdata))
        {
            const auto end = find_icase(html, "</" + lname, i);
            const auto stop = end == html.npos ? n : end;
            const auto body = html.substr(i, stop - i);
            builder.start(name, attributes, false, rcdata ? text_value(body) : kindle::clean_xml_chars(body), true);
            if (end == html.npos)
                i = n;
            else
            {
                const auto gt = html.find('>', end);
                i = gt == html.npos ? n : gt + 1;
            }
            continue;
        }
        builder.start(name, attributes, self_closing, {}, false);
    }
    builder.finish();
}
} // namespace dr
