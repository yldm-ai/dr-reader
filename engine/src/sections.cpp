#include "dr/sections.h"
#include "dr/splitter.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <unordered_map>
namespace dr
{
namespace
{
std::string fragment(const std::string &href)
{
    auto hash = href.find('#');
    return hash == href.npos ? std::string() : url_decode(href.substr(hash + 1));
}
// Byte offset of a UTF-16 code unit offset (browser Range offsets), or npos past the end.
size_t utf16_to_byte(const std::string &text, int64_t units)
{
    size_t at = 0;
    for (int64_t seen = 0; at < text.size() && seen < units;)
    {
        const auto lead = static_cast<unsigned char>(text[at]);
        const size_t width = lead < 0x80 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        seen += width == 4 ? 2 : 1;
        at += width;
    }
    return at <= text.size() ? at : std::string::npos;
}
} // namespace

SectionLocator SectionLocator::load(const fs::path &content, const std::string &href, const Json &toc)
{
    SectionLocator result;
    for (const auto &item : toc)
    {
        const auto target = item.value("href", std::string());
        if (target.substr(0, target.find('#')) != href)
            continue;
        result.entries_.push_back({item.value("title", std::string()), fragment(target), item.value("depth", 0), {}});
        if (result.entries_.back().anchor.empty())
            result.entries_.back().position = 0;
    }
    if (result.entries_.empty())
        return result;
    // Stored chapters are XML serialised by the importer; whitespace-only text is kept so offsets
    // match the reader's DOM text index (web/anchors.ts textIndex).
    pugi::xml_document doc;
    if (!doc.load_string(xml_compatible_entities(read_file(content / path8(href))).c_str(),
                         pugi::parse_default | pugi::parse_ws_pcdata))
        return result;
    auto html = doc.document_element();
    auto body = child_named(html, "body");
    std::unordered_map<std::string, size_t> anchors;
    std::function<void(pugi::xml_node)> walk = [&](pugi::xml_node n)
    {
        if (n.type() == pugi::node_pcdata || n.type() == pugi::node_cdata)
        {
            result.text_ += n.value();
            return;
        }
        if (n.type() != pugi::node_element)
            return;
        const auto tag = local_name(n);
        if (tag == "script" || tag == "style" || tag == "noscript" || tag == "svg" || tag == "math")
            return;
        // The first text inside or after an anchor element is where its section begins.
        for (const char *attribute : {"id", "name"})
            if (auto value = n.attribute(attribute))
                anchors.emplace(value.value(), result.text_.size());
        for (auto child : n.children())
            walk(child);
    };
    walk(body ? body : html);
    for (auto &entry : result.entries_)
        if (!entry.anchor.empty())
            if (auto found = anchors.find(entry.anchor); found != anchors.end())
                entry.position = found->second;
    return result;
}

bool SectionLocator::has_sections() const { return entries_.size() > 1; }

std::string SectionLocator::title_at(size_t offset) const
{
    if (entries_.empty())
        return {};
    const Entry *best = nullptr;
    // An entry without a fragment opens the file, so it counts as position -infinity.
    auto rank = [](const Entry &e) { return e.anchor.empty() ? -1.0 : static_cast<double>(*e.position); };
    for (const auto &entry : entries_)
    {
        if (!entry.position || *entry.position > offset)
            continue;
        if (!best || rank(entry) > rank(*best) || (rank(entry) == rank(*best) && entry.depth > best->depth))
            best = &entry;
    }
    if (!best)
    {
        // Nothing reached yet: the document start, else the first distinct target, deepest first.
        auto first = std::find_if(entries_.begin(), entries_.end(), [](const Entry &e) { return e.anchor.empty(); });
        if (first == entries_.end())
            first = entries_.begin();
        for (const auto &entry : entries_)
            if (entry.anchor == first->anchor && (!best || entry.depth > best->depth))
                best = &entry;
    }
    return best->title;
}

std::optional<size_t> SectionLocator::locate(const Json &annotation) const
{
    const auto quote = annotation.value("quote", std::string());
    if (quote.empty())
        return std::nullopt;
    const auto start = utf16_to_byte(text_, annotation.value("start", int64_t(-1)));
    if (annotation.value("start", int64_t(-1)) >= 0 && start != std::string::npos &&
        text_.compare(start, quote.size(), quote) == 0)
        return start;
    const auto prefix = annotation.value("prefix", std::string());
    const auto suffix = annotation.value("suffix", std::string());
    std::optional<size_t> best;
    int best_score = -1;
    for (auto at = text_.find(quote); at != std::string::npos; at = text_.find(quote, at + 1))
    {
        const int score = (!prefix.empty() && at >= prefix.size() && text_.compare(at - prefix.size(), prefix.size(), prefix) == 0 ? 2 : 0) +
                          (!suffix.empty() && text_.compare(at + quote.size(), suffix.size(), suffix) == 0 ? 2 : 0);
        // Unlike highlighting, a section label tolerates ties: the first match is still a good guess.
        if (score > best_score)
        {
            best = at;
            best_score = score;
        }
    }
    return best;
}

size_t SectionLocator::offset_at_ratio(double ratio) const
{
    if (!std::isfinite(ratio))
        ratio = 0;
    return static_cast<size_t>(std::clamp(ratio, 0.0, 1.0) * static_cast<double>(text_.size()));
}
} // namespace dr
