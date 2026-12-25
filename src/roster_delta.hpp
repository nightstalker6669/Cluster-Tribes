#pragma once

#include "json.hpp"

inline nlohmann::json NativeDelta(nlohmann::json shared, const nlohmann::json& before,
                                  const nlohmann::json& after)
{
    for (const auto* field : {"name", "ranks"}) {
        if (before.at(field) != after.at(field)) shared[field] = after.at(field);
    }
    const auto& old = before.at("members");
    const auto& now = after.at("members");
    auto& members = shared["members"];
    for (auto it = old.begin(); it != old.end(); ++it) {
        if (!now.contains(it.key())) members.erase(it.key());
    }
    for (auto it = now.begin(); it != now.end(); ++it) {
        const auto& key = it.key();
        if (!old.contains(key)) {
            // A native invite may only add a previously unknown survivor.
            if (!members.contains(key)) members[key] = it.value();
        } else if (members.contains(key)) {
            for (const auto* field : {"role", "rank", "survivor"}) {
                if (old.at(key).at(field) != it.value().at(field)) members[key][field] = it.value().at(field);
            }
        }
    }
    return shared;
}
