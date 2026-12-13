#include "Localization.h"
#include "LocaleData.h"
#include "ResourceWriteSource.h"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <optional>
#include <set>
#include <span>
#include <vector>

namespace party {
namespace {
using Json = nlohmann::json;

Json Read(const std::filesystem::path& path)
{
    constexpr auto maxBytes = 256 * 1024;
    std::error_code error;
    if (std::filesystem::file_size(path, error) > maxBytes || error) return nullptr;
    std::ifstream stream{path, std::ios::binary};
    if (!stream) return nullptr;
    return Json::parse(stream, nullptr, false);
}

const Json& English()
{
    static const auto english = Json::parse(englishText);
    return english;
}

char FoldModuleChar(char c)
{
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool ValidId(std::string_view id)
{
    const auto lower = [](char ch) { return ch >= 'a' && ch <= 'z'; };
    return !id.empty() && id.size() <= 24 && lower(id.front()) && id.back() != '-' &&
        id.find("--") == std::string_view::npos &&
        std::ranges::all_of(id, [&](char ch) { return lower(ch) || (ch >= '0' && ch <= '9') || ch == '-'; });
}

std::optional<std::set<std::size_t>> Placeholders(std::string_view text)
{
    std::set<std::size_t> indices;
    while (!text.empty()) {
        const auto start = text.find_first_of("{}");
        if (start == std::string_view::npos) break;
        if (text[start] != '{') return std::nullopt;
        text.remove_prefix(start + 1);
        const auto end = text.find('}');
        if (end == std::string_view::npos || end == 0 || end > 2 || (end > 1 && text.front() == '0')) return std::nullopt;
        std::size_t index{};
        const auto parsed = std::from_chars(text.data(), text.data() + end, index);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + end) return std::nullopt;
        indices.insert(index);
        text.remove_prefix(end + 1);
    }
    return indices;
}

std::string Substitute(std::string_view line, std::span<const std::string_view> arguments)
{
    std::string result;
    while (!line.empty()) {
        const auto begin = line.find('{');
        if (begin == std::string_view::npos) {
            result += line;
            break;
        }
        result += line.substr(0, begin);
        line.remove_prefix(begin);
        const auto end = line.find('}');
        std::size_t index{};
        if (end != std::string_view::npos) {
            const auto parsed = std::from_chars(line.data() + 1, line.data() + end, index);
            if (parsed.ec == std::errc{} && parsed.ptr == line.data() + end && index < arguments.size()) {
                result += arguments[index];
                line.remove_prefix(end + 1);
                continue;
            }
        }
        result += '{';
        line.remove_prefix(1);
    }
    return result;
}
}

Catalog::Catalog()
{
    Configure("en");
}

bool Catalog::Has(std::string_view value) const
{
    return packs.contains(value);
}

bool Catalog::Register(const Json& document, const std::filesystem::path& filename)
{
    if (!document.is_object() || !document.contains("id") || !document["id"].is_string() ||
        !document.contains("name") || !document["name"].is_string() ||
        !document.contains("strings") || !document["strings"].is_object() || document["strings"].empty()) return false;
    const auto& id = document["id"].get_ref<const std::string&>();
    const auto& name = document["name"].get_ref<const std::string&>();
    if (!ValidId(id) || (!filename.empty() && filename.stem() != std::filesystem::path{id}) ||
        name.empty() || name.size() > 96 || name.find_first_not_of(' ') == std::string::npos ||
        name.find("##") != std::string::npos || std::ranges::any_of(name, [](unsigned char byte) { return byte < 32; })) return false;
    const auto& reference = English().at("strings");
    for (const auto& [key, value] : document["strings"].items()) {
        if (!value.is_string()) return false;
        const auto& text = value.get_ref<const std::string&>();
        if (IsResourceLabel(key)) {
            if (!ValidResourceLabel(text)) return false;
            continue;
        }
        if (!reference.contains(key) || text.empty() || text.size() > 1024 || text.find('\0') != std::string::npos ||
            Placeholders(text) != Placeholders(reference.at(key).get_ref<const std::string&>())) return false;
    }
    auto& pack = packs[id];
    pack.name = name;
    if (!pack.strings.is_object()) pack.strings = Json::object();
    pack.strings.update(document["strings"]);
    return true;
}

void Catalog::Configure(std::string_view preferred, std::filesystem::path catalogFolder,
    std::filesystem::path selectionFile)
{
    settings = std::move(selectionFile);
    packs.clear();
    Register(English());
    static const auto chinese = Json::parse(chineseText);
    Register(chinese);
    moduleKeys.clear();
    const auto loadMappings = [&](const Json& names) {
        if (!names.is_object() || names.size() > 512) return;
        std::map<std::string, std::string> accepted;
        for (const auto& [module, label] : names.items()) {
            if (!ValidModuleFilename(module) || !label.is_string()) continue;
            auto key = module;
            std::ranges::transform(key, key.begin(), FoldModuleChar);
            const auto& id = label.get_ref<const std::string&>();
            if (!ValidResourceKey(id, "resource.module.")) continue;
            auto [it, unique] = accepted.emplace(key, id);
            if (!unique) it->second.clear();
        }
        for (auto& [module, id] : accepted)
            if (!id.empty()) moduleKeys.insert_or_assign(module, ModuleLabel{std::move(id), {}});
    };
    static const auto defaults = Json::parse(moduleKeyText);
    moduleKeys.reserve(defaults.size());
    loadMappings(defaults);
    if (!catalogFolder.empty()) {
        const auto overrides = Read(catalogFolder.parent_path() / "resource-modules.json");
        if (overrides != defaults) loadMappings(overrides);
        std::error_code error;
        std::filesystem::directory_iterator it(catalogFolder, std::filesystem::directory_options::skip_permission_denied, error);
        for (const std::filesystem::directory_iterator stop; !error && it != stop; it.increment(error)) {
            const auto& path = it->path();
            if (path.extension() == ".json") Register(Read(path), path.filename());
        }
    }
    const auto saved = settings.empty() ? Json{} : Read(settings);
    if (saved.contains("language")) {
        const auto& choice = saved.at("language");
        Load(choice.is_string() ? std::string_view{choice.get_ref<const std::string&>()} : "en");
        return;
    }
    std::string tag{preferred};
    for (char& c : tag) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (!Has(tag)) {
        const auto suffix = tag.rfind('-');
        if (suffix == std::string::npos) break;
        tag.resize(suffix);
    }
    Load(tag);
}

void Catalog::Load(std::string_view nextLanguage)
{
    language = Has(nextLanguage) ? nextLanguage : std::string_view{"en"};
    entries = packs.at("en").strings;
    if (language != "en") entries.update(packs.at(language).strings);
    for (auto& [module, label] : moduleKeys) label.name = Get(label.key);
}

bool Catalog::Select(std::string_view nextLanguage)
{
    if (!Has(nextLanguage)) return false;
    Load(nextLanguage);
    if (settings.empty()) return true;
    std::error_code error;
    if (settings.has_parent_path()) std::filesystem::create_directories(settings.parent_path(), error);
    if (error) return false;
    auto staged = settings;
    staged += ".tmp";
    std::ofstream stream{staged, std::ios::binary};
    stream << Json{{"language", language}}.dump(2) << '\n';
    stream.close();
    if (!stream) return false;
    std::filesystem::rename(staged, settings, error);
    return !error;
}

const Catalog::ModuleLabel* Catalog::FindModule(std::string_view module) const
{
    if (module.size() <= 4 || module.size() > maxModuleBytes) return nullptr;
    // Lookups on the resource page never allocate a temporary lowercase string.
    char folded[maxModuleBytes];
    std::ranges::transform(module, folded, FoldModuleChar);
    const auto it = moduleKeys.find(std::string_view{folded, module.size()});
    return it == moduleKeys.end() ? nullptr : &it->second;
}

std::string_view Catalog::ModuleLabelKey(std::string_view module) const
{
    const auto* label = FindModule(module);
    return label ? std::string_view{label->key} : std::string_view{};
}

std::string Catalog::ModuleName(std::string_view module) const
{
    const auto* label = FindModule(module);
    return label && !label->name.empty() ? label->name : std::string(module);
}

std::string Catalog::WriterLabel(std::string_view module, std::string_view method) const
{
    const auto name = ModuleName(module);
    if (method.empty()) return name;
    const auto& reason = Get(method);
    return reason.empty() ? name : Format("hud.resource.method", {name, reason});
}

const std::string& Catalog::Get(std::string_view key) const
{
    static const std::string missing;
    const auto found = entries.find(key);
    return found != entries.end() ? found->get_ref<const std::string&>() : missing;
}

std::string Catalog::Format(std::string_view key, std::initializer_list<std::string_view> arguments) const
{
    return Substitute(Get(key), {arguments.begin(), arguments.size()});
}

std::string Catalog::LanguageControl(std::string_view key) const
{
    const auto& local = Get(key);
    const auto& anchor = English()["strings"].at(key).get_ref<const std::string&>();
    return local == anchor ? local : Format("language.control", {local, anchor});
}

std::string Catalog::Resolve(const Json& label, std::string_view fallback) const
{
    return ResolveAt(label, fallback, 0);
}

std::string Catalog::ResolveAt(const Json& label, std::string_view fallback, unsigned depth) const
{
    if (label.is_string()) return label.get<std::string>();
    if (label.is_number()) return label.dump();
    if (depth >= 8 || !label.is_object()) return std::string{fallback};
    auto key = label.find("key");
    if (key == label.end() || !key->is_string()) return std::string{fallback};
    const auto& pattern = Get(key->get_ref<const std::string&>());
    if (pattern.empty()) return std::string{fallback};
    auto args = label.find("args");
    if (args == label.end() || !args->is_array()) return pattern;
    std::vector<std::string> strings;
    strings.reserve(args->size());
    for (const auto& arg : *args) strings.push_back(ResolveAt(arg, {}, depth + 1));
    // Some effects already include the complete spell name. Require a word
    // separator, so distinct names with a common prefix stay distinct.
    if (*key == "combat.skill.spell_effect" && strings.size() == 2 && !strings[0].empty() &&
        strings[1].starts_with(strings[0])) {
        const auto rest = std::string_view(strings[1]).substr(strings[0].size());
        if (rest.empty() || rest.starts_with(" · ") || rest.starts_with(" - ")) return strings[1];
    }
    std::vector<std::string_view> views(strings.begin(), strings.end());
    return Substitute(pattern, views);
}

Catalog& Locales()
{
    static Catalog locale;
    return locale;
}

Json TextRef(std::string_view key, std::initializer_list<Json> args)
{
    Json result{{"key", key}};
    if (args.size()) result["args"] = std::vector<Json>(args);
    return result;
}
}
