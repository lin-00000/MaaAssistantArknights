#pragma once

#include <chrono>
#include <cstddef>
#include <future>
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
        bool enabled = true;
    };

    struct MacroDecision
    {
        std::optional<size_t> candidate;
        std::chrono::steady_clock::time_point apply_by = std::chrono::steady_clock::time_point::max();

        bool expired() const { return std::chrono::steady_clock::now() >= apply_by; }
    };

    SidecarClient();
    ~SidecarClient();

    bool enabled() const { return m_worker != nullptr; }

    bool macro_active() const;

    bool battle_active() const;
    std::chrono::milliseconds battle_timeout() const;
    std::future<std::optional<json::value>> request_battle_plan(json::value data, bool replan);
    void cancel_battle_plan();

    void reset_run();
    void ensure_run_started();
    void sync_run(json::value state, bool game_pass);
    MacroDecision decide_macro(
        std::string scene,
        std::vector<Candidate> candidates,
        size_t fallback,
        json::value state,
        std::string name = {},
        std::vector<size_t> approved_ids = {},
        std::string page_context = {});

private:
    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
}
