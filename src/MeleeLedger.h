// SPDX-License-Identifier: GPL-3.0-or-later WITH LicenseRef-Modding-Exception
#pragma once

#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace party {
class MeleeLedger {
public:
    using Json = nlohmann::json;
    using Tick = std::uint64_t;
    using ActorId = std::uint32_t;

    void Attempt(const Json& row, ActorId credit);
    void Release(const Json& row);
    void End(const Json& row);
    void Observe(const Json& row, ActorId credit, bool contact);
    void Gap(Tick time);
    std::vector<Json> Drain(Tick now, bool finish = false);

private:
    struct Punch {
        Json row;
        std::optional<Tick> release, end;
        std::map<ActorId, Json> victims;
        unsigned hands{};
        bool uncertain{};
    };
    struct Collision {
        Tick at{}, seq{};
        ActorId target{}, aim{}, credit{};
        double damage{}, distance{-1};
        unsigned hand{};
        bool contact{}, blocked{}, gap{};
        std::string attack;
    };
    struct ActorStream {
        std::deque<Punch> punches;
        std::deque<Collision> collisions;
    };
    static void Bind(Punch& punch, const Collision& collision, const char* evidence = nullptr);
    static void Resolve(ActorId actor, ActorStream& stream, const Collision& collision, std::vector<Json>& ready);
    std::map<ActorId, ActorStream> streams;
    Tick gapUntil{};
};
}
