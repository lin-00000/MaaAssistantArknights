#pragma once

#include <chrono>
#include <cstddef>
#include <functional>
#include <future>
#include <memory>
#include <optional>

#include <meojson/json.hpp>
#include <string>
#include <string_view>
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

        std::function<void(json::value)> report;
        std::string decision_reason;
        void execution(
            std::optional<size_t> actual,
            std::optional<bool> sent,
            std::optional<bool> confirmed,
            std::string reason) const;
        void successor(
            std::string page,
            std::optional<bool> continued,
            std::optional<bool> confirmed,
            std::string reason) const;

        bool expired() const { return std::chrono::steady_clock::now() >= apply_by; }
    };

    SidecarClient();
    ~SidecarClient();

    bool enabled() const { return m_worker != nullptr; }

    bool macro_active() const;
    bool roster_evidence() const;

    bool battle_active() const;
    std::chrono::milliseconds battle_timeout() const;
    std::future<std::optional<json::value>> request_battle_plan(json::value data, bool replan);
    void cancel_battle_plan();

    void reset_run(std::string reason = "restart_without_settlement");
    void confirm_purchase(int paid);
    void reject_recruit();
    void configure(json::value start);
    void ensure_run_started(bool observed_start = false);
    void sync_observation(json::value state);
    void sync_run(json::value state, bool game_pass, bool direct_battle_failure);
    void observe_task(std::string_view task, bool recruited);
    void follow_click(const MacroDecision& decision, std::string scene, std::optional<size_t> actual, bool sent);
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
    MacroDecision m_pending;
    std::string m_pending_scene;
    bool m_abandoned = false;
    bool m_failed_battle = false;
    void end_observation(std::string reason);
    std::unique_ptr<Worker> m_worker;
};
}
