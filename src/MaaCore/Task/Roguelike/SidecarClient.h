#pragma once

#include <cstddef>
#include <memory>
#include <optional>

#include <meojson/json.hpp>
#include <string>
#include <vector>

namespace asst
{
class SidecarClient
{
public:
    struct Candidate
    {
        size_t index;
        std::string name;
        // A priced offer whose amount could not be read is sent as null.
        bool check_cost = false;
        std::optional<int> cost = std::nullopt;
    };

    SidecarClient();
    ~SidecarClient();

    bool enabled() const { return m_worker != nullptr; }

    void reset_run();
    void ensure_run_started();
    void sync_run(json::value state, bool game_pass);
    std::optional<size_t> decide_macro(
        std::string scene,
        std::vector<Candidate> candidates,
        size_t fallback,
        json::value state,
        std::string name = {});

private:
    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
}
