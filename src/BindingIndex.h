#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace party {
enum class BindingSource { gameplay, framework, lifecast, quickslot };
enum class BindingMatch { none, exact, possible };

struct KnownBinding {
    BindingSource source;
    unsigned scan;
    int modifiers;  // -1: the engine mapping has an unspecified modifier.
    std::string action;
    bool defaultOnly{};

    BindingMatch Match(unsigned keyScan, unsigned held) const;
};

struct BindingIndex {
    std::vector<KnownBinding> rows;
    bool gameplayAvailable{}, incomplete{};
};

void ReadModBindings(BindingIndex& index, const std::filesystem::path& plugins,
    bool framework, bool lifecast, bool quickslot);
}
