#pragma once

#include <filesystem>
#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <nlohmann/json.hpp>

namespace party {
struct LanguagePack {
    std::string name;
    nlohmann::json strings;
};

class Catalog {
public:
    Catalog();
    void Configure(std::string_view preferred, std::filesystem::path catalogFolder = {},
        std::filesystem::path selectionFile = {});
    bool Select(std::string_view language);
    bool Has(std::string_view language) const;
    std::string_view Language() const { return language; }
    const std::map<std::string, LanguagePack, std::less<>>& Packs() const { return packs; }
    std::string LanguageControl(std::string_view key) const;
    const std::string& Get(std::string_view key) const;
    std::string_view ModuleLabelKey(std::string_view module) const;
    std::string WriterLabel(std::string_view module, std::string_view method) const;
    std::string ModuleName(std::string_view module) const;
    std::string Format(std::string_view key, std::initializer_list<std::string_view> arguments = {}) const;
    std::string Resolve(const nlohmann::json& label, std::string_view fallback = {}) const;

private:
    bool Register(const nlohmann::json& document, const std::filesystem::path& filename = {});
    void Load(std::string_view nextLanguage);
    std::string ResolveAt(const nlohmann::json& label, std::string_view fallback, unsigned depth) const;
    std::filesystem::path settings;
    std::map<std::string, LanguagePack, std::less<>> packs;
    std::string language{"en"};
    nlohmann::json entries;
    struct ModuleHash {
        using is_transparent = void;
        std::size_t operator()(std::string_view key) const noexcept { return std::hash<std::string_view>{}(key); }
    };
    struct ModuleLabel { std::string key, name; };
    const ModuleLabel* FindModule(std::string_view module) const;
    std::unordered_map<std::string, ModuleLabel, ModuleHash, std::equal_to<>> moduleKeys;
};

Catalog& Locales();
nlohmann::json TextRef(std::string_view key, std::initializer_list<nlohmann::json> args = {});
}
