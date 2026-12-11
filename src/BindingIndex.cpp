#include "BindingIndex.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <optional>
#include <string_view>

#include <nlohmann/json.hpp>

namespace party {
BindingMatch KnownBinding::Match(unsigned keyScan, unsigned held) const
{
    if (!keyScan || scan != keyScan) return BindingMatch::none;
    if (source == BindingSource::lifecast && modifiers != static_cast<int>(held)) return BindingMatch::none;
    if (defaultOnly || modifiers != static_cast<int>(held)) return BindingMatch::possible;
    return BindingMatch::exact;
}

namespace {
using Json = nlohmann::json;

// Read through the game's virtual Data directory. Never enumerate the player's mod collection.
std::optional<std::string> Read(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    if (!in || length < 0 || length > 256 * 1024) return std::nullopt;
    std::string bytes(static_cast<std::size_t>(length), '\0');
    in.seekg(0);
    if (!in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) return std::nullopt;
    return bytes;
}

std::string_view Trim(std::string_view s)
{
    const auto first = s.find_first_not_of(" \t\r");
    return first == s.npos ? std::string_view{} : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

unsigned FrameworkScan(std::string_view key)
{
    constexpr std::array<std::string_view, 4> rows{"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"};
    constexpr unsigned starts[]{2, 16, 30, 44};
    if (key.size() == 1) {
        for (std::size_t i = 0; i < rows.size(); ++i)
            if (const auto n = rows[i].find(key.front()); n != key.npos) return starts[i] + static_cast<unsigned>(n);
    }
    for (unsigned f = 1; f <= 12; ++f)
        if (key == "F" + std::to_string(f)) return f <= 10 ? 58 + f : 76 + f;
    return 0;
}

void ReadFramework(BindingIndex& index, std::string bytes)
{
    for (auto& c : bytes) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    std::string_view text(bytes), key = "F1", mode = "SINGLEPRESS";
    if (text.starts_with("\xef\xbb\xbf")) text.remove_prefix(3);
    bool general{};
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = Trim(text.substr(0, end));
        text = end == text.npos ? std::string_view{} : text.substr(end + 1);
        if (line.starts_with('[')) { general = line == "[GENERAL]"; continue; }
        const auto split = line.find('=');
        if (!general || split == line.npos) continue;
        const auto field = Trim(line.substr(0, split));
        const auto value = Trim(line.substr(split + 1));
        if (field == "TOGGLEKEY") key = value;
        if (field == "TOGGLEMODE") mode = value;
    }
    if (const auto scan = FrameworkScan(key); scan && mode != "OFF")
        index.rows.push_back({BindingSource::framework, scan, 0, {}});
}

std::optional<unsigned> Integer(const Json& n, unsigned maximum)
{
    if (!n.is_number_integer() || n < 0 || n > maximum) return std::nullopt;
    return n.get<unsigned>();
}

bool Lifecast(BindingIndex& index, const Json& doc)
{
    if (!doc.is_object()) return false;
    const bool missingKey = !doc.contains("actorPanelKey");
    const auto scan = Integer(doc.value("actorPanelKey", Json(68)), 255);
    const auto flags = Integer(doc.value("actorPanelModifiers", Json(0)), 7);
    if (!scan || !flags) return false;
    const int mods = ((*flags & 1) ? 2 : 0) | ((*flags & 2) ? 1 : 0) | (*flags & 4);
    if (*scan) index.rows.push_back({BindingSource::lifecast, *scan, mods, {}, missingKey});
    return true;
}

bool Quickslot(BindingIndex& index, const Json& doc)
{
    if (!doc.is_object() || !doc.contains("groupCount") || !doc.contains("groupOrder") || !doc.contains("keys")) return false;
    const auto count = Integer(doc.at("groupCount"), 64);
    const auto& order = doc.at("groupOrder");
    const auto& keys = doc.at("keys");
    if (!count || !order.is_array() || !keys.is_array() || order.size() < *count) return false;
    std::vector<KnownBinding> groups;
    for (unsigned i = 0; i < *count; ++i) {
        const auto group = Integer(order[i], 63);
        if (!group || *group >= keys.size()) return false;
        const auto scan = Integer(keys[*group], 255);
        if (!scan) return false;
        if (*scan) groups.push_back({BindingSource::quickslot, *scan, 0, std::to_string(i + 1)});
    }
    index.rows.insert(index.rows.end(), groups.begin(), groups.end());
    return true;
}
}

void ReadModBindings(BindingIndex& index, const std::filesystem::path& plugins, bool framework, bool lifecast, bool quickslot)
{
    if (framework) {
        if (auto bytes = Read(plugins / "SKSEMenuFramework.ini")) ReadFramework(index, std::move(*bytes));
        else index.incomplete = true;
    }
    const auto readJson = [&](const std::filesystem::path& file, auto parse) {
        auto bytes = Read(plugins / file);
        if (!bytes || !parse(index, Json::parse(*bytes, nullptr, false))) index.incomplete = true;
    };
    if (lifecast) readJson("Lifecast/settings.json", Lifecast);
    if (quickslot) readJson("Quickslot.settings.json", Quickslot);
}
}
