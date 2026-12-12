#include "SidecarClient.h"

namespace asst
{
void SidecarClient::MacroDecision::execution(
    std::optional<size_t> actual,
    std::optional<bool> sent,
    std::optional<bool> confirmed,
    std::string reason) const
{
    if (report) {
        report(
            json::object { { "phase", "execution" },
                           { "actual_id", actual ? json::value(std::to_string(*actual)) : json::value() },
                           { "click_sent", sent ? json::value(*sent) : json::value() },
                           { "confirmed", confirmed ? json::value(*confirmed) : json::value() },
                           { "reason", std::move(reason) },
                           { "decision_reason", decision_reason } });
    }
}

void SidecarClient::MacroDecision::successor(
    std::string page,
    std::optional<bool> continued,
    std::optional<bool> confirmed,
    std::string reason) const
{
    if (report) {
        report(
            json::object { { "phase", "successor" },
                           { "page", std::move(page) },
                           { "continued", continued ? json::value(*continued) : json::value() },
                           { "confirmed", confirmed ? json::value(*confirmed) : json::value() },
                           { "recovered", json::value() },
                           { "reason", std::move(reason) } });
    }
}

void SidecarClient::end_observation(std::string reason)
{
    if (m_pending.report) {
        m_pending.successor("unknown", std::nullopt, std::nullopt, std::move(reason));
        m_pending = {};
        m_pending_scene.clear();
    }
}

void SidecarClient::follow_click(
    const MacroDecision& decision,
    std::string scene,
    std::optional<size_t> actual,
    bool sent)
{
    if (!decision.report) {
        return;
    }
    end_observation("next_selection_without_confirmation");
    decision.execution(
        sent ? actual : std::nullopt,
        sent ? std::optional(true) : std::nullopt,
        std::nullopt,
        sent ? "controller_accepted" : "delivery_unknown");
    if (sent) {
        m_pending = decision;
        m_pending_scene = std::move(scene);
    }
}

void SidecarClient::observe_task(std::string_view task, bool recruited)
{
    if (!enabled()) {
        return;
    }
    if (task == "AbandonConfirm") {
        m_abandoned = true;
    }
    if (task == "MissionFailedFlag") {
        m_failed_battle = true;
    }
    if (!m_pending.report) {
        return;
    }
    recruited = recruited && m_pending_scene == "recruit";
    const bool entered = (task.starts_with("Stage") && task.ends_with("Enter")) || task == "NextLevel";
    const bool cancelled = task == "StageEncounterGiveUpRecruitConfirm" || task == "EncounterHistoryGiveUpConfirm" ||
                           task == "TraderRandomShoppingCancel";
    if (recruited || entered || cancelled || task == "DropsFlag" || task == "StageTraderLeave" ||
        task == "AbandonConfirm" || task == "MissionFailedFlag" || task == "ChooseOperFlag") {
        // A recognized node is evidence of progress, not of which route was taken.
        const bool progressed = task != "AbandonConfirm" && task != "MissionFailedFlag";
        m_pending.successor(
            std::string(task),
            progressed,
            recruited ? std::optional(true) : std::nullopt,
            recruited   ? "confirmed_transition"
            : cancelled ? "cancelled"
                        : "selection_unverified");
        m_pending = {};
        m_pending_scene.clear();
    }
}

void SidecarClient::confirm_purchase(int paid)
{
    if (m_pending.report && m_pending_scene == "shop" && paid > 0) {
        m_pending.report(
            json::object { { "phase", "successor" },
                           { "page", "shop" },
                           { "continued", true },
                           { "confirmed", true },
                           { "recovered", false },
                           { "reason", "item_removed_and_price_debited" } });
        m_pending.report(json::object { { "phase", "reward" }, { "deltas", json::object { { "ingots", -paid } } } });
        m_pending = {};
        m_pending_scene.clear();
    }
}
}

#ifdef _WIN32
#include "MaaUtils/SafeWindows.hpp"

#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>

#include <meojson/json.hpp>

#include "Utils/Logger.hpp"
#include "Utils/Platform.hpp"

namespace asst
{
using namespace std::chrono_literals;

static unsigned short sidecar_port()
{
    char buffer[256];
    auto length = GetEnvironmentVariableA("MAA_AI_SIDECAR_URL", buffer, sizeof(buffer));
    if (!length) {
        return 0;
    }
    if (length < sizeof(buffer)) {
        std::string_view url(buffer, length);
        if (url.ends_with('/')) {
            url.remove_suffix(1);
        }
        for (std::string_view base : { "http://127.0.0.1", "http://localhost" }) {
            if (url == base) {
                return 80;
            }
            if (!url.starts_with(base) || url.substr(base.size(), 1) != ":") {
                continue;
            }
            auto port_text = url.substr(base.size() + 1);
            unsigned short port = 0;
            auto [end, ec] = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
            if (ec == std::errc() && end == port_text.data() + port_text.size() && port != 0) {
                return port;
            }
        }
    }
    LogWarn << "Invalid sidecar URL, expected a loopback HTTP origin";
    return 0;
}

static std::chrono::milliseconds sidecar_timeout()
{
    static const auto timeout = [] {
        constexpr auto default_timeout = 15'000ms;
        char buffer[64];
        SetLastError(ERROR_SUCCESS);
        auto length = GetEnvironmentVariableA("MAA_AI_SIDECAR_TIMEOUT_MS", buffer, sizeof(buffer));
        if (!length && GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
            return default_timeout;
        }
        if (length && length < sizeof(buffer)) {
            int value = 0;
            auto [end, ec] = std::from_chars(buffer, buffer + length, value);
            if (ec == std::errc() && end == buffer + length && value >= 500 && value <= 60'000) {
                return std::chrono::milliseconds(value);
            }
        }
        LogWarn << "Invalid MAA_AI_SIDECAR_TIMEOUT_MS, expected 500..60000 ms, using 15000 ms";
        return default_timeout;
    }();
    return timeout;
}

// Read UTF-16 paths at the Windows boundary. Distinct workers and successive processes
// may share a ledger directory, so each run gets its own file.
static json::value sidecar_start_payload()
{
    json::value data = json::object {};
    constexpr wchar_t key[] = L"MAA_AI_SIDECAR_MEMORY_DIR";
    const auto size = GetEnvironmentVariableW(key, nullptr, 0);
    if (!size) {
        return data;
    }
    std::wstring buf(size, L'\0');
    const auto length = GetEnvironmentVariableW(key, buf.data(), size);
    if (!length || length >= size) {
        LogWarn << "Sidecar memory directory unavailable";
        return data;
    }
    buf.resize(length);
    const auto directory = utils::path(buf);
    if (!directory.is_absolute()) {
        LogWarn << "Sidecar memory directory must be absolute";
        return data;
    }
    static std::atomic_uint64_t sequence = 0;
    const auto stamp = std::chrono::system_clock::now().time_since_epoch().count();
    const auto filename = "run-" + std::to_string(stamp) + "-" + std::to_string(GetCurrentProcessId()) + "-" +
                          std::to_string(++sequence) + ".json";
    data["memory_path"] = utils::path_to_utf8_string(directory / utils::path(filename));
    return data;
}

static std::optional<json::value> sidecar_post(unsigned short port, const wchar_t* path, const json::value& payload)
{
    using Handle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;
    constexpr DWORD limit = 65'536;
    auto body = payload.to_string();
    if (body.size() > limit) {
        return std::nullopt;
    }
    Handle session(WinHttpOpen(L"MaaCore", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 500, 500, 500, static_cast<int>(sidecar_timeout().count()))) {
        return std::nullopt;
    }
    Handle connection(WinHttpConnect(session.get(), L"127.0.0.1", port, 0), WinHttpCloseHandle);
    if (!connection) {
        return std::nullopt;
    }
    Handle request(
        WinHttpOpenRequest(connection.get(), L"POST", path, nullptr, nullptr, nullptr, 0),
        WinHttpCloseHandle);
    DWORD flags = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_AUTHENTICATION | WINHTTP_DISABLE_COOKIES;
    auto size = static_cast<DWORD>(body.size());
    if (!request || !WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &flags, sizeof(flags)) ||
        !WinHttpSendRequest(
            request.get(),
            L"Content-Type: application/json; charset=utf-8",
            DWORD(-1),
            body.data(),
            size,
            size,
            0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return std::nullopt;
    }
    DWORD status = 0;
    DWORD bytes = sizeof(status);
    if (!WinHttpQueryHeaders(
            request.get(),
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            nullptr,
            &status,
            &bytes,
            nullptr) ||
        status != 200) {
        return std::nullopt;
    }
    std::string response;
    auto deadline = std::chrono::steady_clock::now() + sidecar_timeout();
    char chunk[4096];
    while (std::chrono::steady_clock::now() < deadline && response.size() <= limit) {
        if (!WinHttpReadData(request.get(), chunk, sizeof(chunk), &bytes)) {
            break;
        }
        if (bytes == 0) {
            auto parsed = json::parse(response);
            if (parsed && parsed->is_object()) {
                return parsed;
            }
            break;
        }
        response.append(chunk, bytes);
    }
    return std::nullopt;
}

// A single FIFO preserves start/decision/settlement order. Only the worker touches the server-issued ID.
struct SidecarClient::Worker
{
    struct Run
    {
        std::string id;
        size_t sequence = 0;
        std::optional<std::chrono::steady_clock::time_point> started;
    };

    unsigned short port;
    bool active;
    bool battle_active;
    std::atomic_uint64_t battle_generation = 0;
    json::value start = json::object {};
    std::shared_ptr<Run> current;
    std::mutex mutex;
    std::condition_variable ready;
    std::deque<std::function<void()>> queue;
    bool stopping = false;
    std::thread thread;

    Worker(unsigned short port_, bool active_, bool battle_active_) :
        port(port_),
        active(active_),
        battle_active(battle_active_),
        thread([this] { work(); })
    {
    }

    ~Worker()
    {
        {
            std::lock_guard lock(mutex);
            stopping = true;
        }
        ready.notify_one();
        thread.join();
    }

    bool submit(std::function<void()> job)
    {
        {
            std::lock_guard lock(mutex);
            if (queue.size() >= 16) {
                LogWarn << "Sidecar queue is full";
                return false;
            }
            queue.emplace_back(std::move(job));
        }
        ready.notify_one();
        return true;
    }

    void work()
    {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock lock(mutex);
                ready.wait(lock, [&] { return stopping || !queue.empty(); });
                if (queue.empty()) {
                    return;
                }
                job = std::move(queue.front());
                queue.pop_front();
            }
            try {
                job();
            }
            catch (const std::exception& e) {
                LogWarn << "Sidecar request failed" << e.what();
            }
        }
    }
};

static bool active_mode(const char* name)
{
    char mode[16];
    const auto length = GetEnvironmentVariableA(name, mode, sizeof(mode));
    return length && length < sizeof(mode) && std::string_view(mode, length) == "active";
}

SidecarClient::SidecarClient()
{
    if (auto port = sidecar_port()) {
        const bool active = active_mode("MAA_AI_SIDECAR_MODE");
        const bool battle = active && active_mode("MAA_AI_SIDECAR_BATTLE_MODE");
        try {
            m_worker = std::make_unique<Worker>(port, active, battle);
            LogInfo << "Sidecar enabled" << port << (active ? "active" : "shadow") << sidecar_timeout().count()
                    << "battle" << (battle ? "active" : "shadow");
        }
        catch (const std::exception& e) {
            LogWarn << "Sidecar startup failed" << e.what();
        }
    }
}

SidecarClient::~SidecarClient() = default;

bool SidecarClient::macro_active() const
{
    return m_worker && m_worker->active;
}

bool SidecarClient::battle_active() const
{
    return m_worker && m_worker->battle_active;
}

std::chrono::milliseconds SidecarClient::battle_timeout() const
{
    return sidecar_timeout();
}

void SidecarClient::cancel_battle_plan()
{
    if (m_worker) {
        ++m_worker->battle_generation;
    }
}

std::future<std::optional<json::value>> SidecarClient::request_battle_plan(json::value data, bool replan)
{
    ensure_run_started();
    if (!m_worker || !m_worker->current) {
        return {};
    }
    const auto deadline = std::chrono::steady_clock::now() + battle_timeout();
    const auto generation = ++m_worker->battle_generation;
    auto promise = std::make_shared<std::promise<std::optional<json::value>>>();
    auto future = promise->get_future();
    if (!m_worker->submit([worker = m_worker.get(),
                           run = m_worker->current,
                           data = std::move(data),
                           replan,
                           deadline,
                           generation,
                           promise]() mutable {
            auto expired = [&] {
                return generation != worker->battle_generation || std::chrono::steady_clock::now() >= deadline;
            };
            if (run->id.empty() || expired()) {
                promise->set_value(std::nullopt);
                return;
            }
            data["run_id"] = run->id;
            data["request_id"] = std::to_string(++run->sequence);
            auto reply = sidecar_post(worker->port, replan ? L"/v1/battle/replan" : L"/v1/battle/plan", data);
            if (expired()) {
                reply.reset();
            }
            else if (!reply) {
                LogWarn << "Sidecar battle request unavailable" << run->id << run->sequence;
            }
            promise->set_value(std::move(reply));
        })) {
        return {};
    }
    return future;
}

void SidecarClient::reset_run(std::string reason)
{
    if (m_worker) {
        end_observation(reason);
        if (const auto run = m_worker->current; run && run->started) {
            const auto elapsed = std::chrono::steady_clock::now() - *run->started;
            json::value terminal =
                json::object { { "terminal", m_abandoned ? "abandoned" : "interrupted" },
                               { "reason", std::move(reason) },
                               { "elapsed_ms",
                                 std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() } };
            sync_observation(json::object { { "settlement", std::move(terminal) } });
        }
        m_failed_battle = false;
        m_abandoned = false;
        cancel_battle_plan();
        m_worker->current.reset();
    }
}

void SidecarClient::configure(json::value start)
{
    if (m_worker) {
        m_worker->start = std::move(start);
    }
}

void SidecarClient::ensure_run_started(bool observed_start)
{
    if (!m_worker || m_worker->current) {
        return;
    }
    auto run = std::make_shared<Worker::Run>();
    if (observed_start) {
        run->started = std::chrono::steady_clock::now();
    }
    if (m_worker->submit([port = m_worker->port, run, payload = m_worker->start]() mutable {
            const auto target = sidecar_start_payload();
            if (target.contains("memory_path")) {
                payload["memory_path"] = target.at("memory_path");
            }
            auto reply = sidecar_post(port, L"/v1/run/start", payload);
            if (reply) {
                run->id = reply->get("run_id", std::string());
            }
            if (run->id.empty()) {
                LogWarn << "Sidecar run start failed";
            }
        })) {
        m_worker->current = std::move(run);
    }
}

static bool sidecar_sync(unsigned short port, const std::string& run_id, size_t sequence, json::value data)
{
    data["run_id"] = run_id;
    data["request_id"] = std::to_string(sequence);
    auto reply = sidecar_post(port, L"/v1/run/sync", data);
    if (!reply || reply->get("run_id", std::string()) != run_id) {
        LogWarn << "Sidecar run sync failed" << run_id << sequence;
        return false;
    }
    return true;
}

void SidecarClient::sync_run(json::value state, bool game_pass)
{
    if (!m_worker) {
        return;
    }
    end_observation("settlement_without_confirmation");
    const auto run = m_worker->current;
    const auto now = std::chrono::steady_clock::now();
    state["battle_result"] = json::object { { "game_pass", game_pass } };
    state["settlement"]["terminal"] = game_pass         ? "game_pass"
                                      : m_abandoned     ? "abandoned"
                                      : m_failed_battle ? "battle_failed"
                                                        : "unknown";
    state["settlement"]["elapsed_ms"] =
        run && run->started
            ? json::value(std::chrono::duration_cast<std::chrono::milliseconds>(now - *run->started).count())
            : json::value();
    sync_observation(std::move(state));
    if (run) {
        run->started.reset();
    }
}

void SidecarClient::sync_observation(json::value state)
{
    if (!m_worker) {
        return;
    }
    ensure_run_started();
    if (!m_worker->current) {
        return;
    }
    m_worker->submit([port = m_worker->port, run = m_worker->current, state = std::move(state)]() mutable {
        if (!run->id.empty()) {
            sidecar_sync(port, run->id, ++run->sequence, std::move(state));
        }
    });
}

SidecarClient::MacroDecision SidecarClient::decide_macro(
    std::string scene,
    std::vector<Candidate> candidates,
    size_t fallback,
    json::value state,
    std::string name,
    std::vector<size_t> approved_ids,
    std::string page_context)
{
    const bool encounter = scene == "encounter";
    if (!m_worker || (encounter && (approved_ids.empty() || page_context.empty()))) {
        return { fallback };
    }
    const bool priced_scene = scene == "shop" || scene == "recruit";
    const int balance = state.get("hud", scene == "shop" ? "ingots" : "hope", -1);
    auto selectable = [balance](const Candidate& candidate) {
        return candidate.enabled && (!candidate.check_cost || (candidate.cost && *candidate.cost >= 0 &&
                                                               (*candidate.cost == 0 || *candidate.cost <= balance)));
    };
    const auto native = std::ranges::find(candidates, fallback, &Candidate::index);
    const std::optional<size_t> safe_native =
        priced_scene && (native == candidates.end() || !selectable(*native)) ? std::nullopt : std::optional(fallback);
    const auto on_failure = m_worker->active ? safe_native : std::optional(fallback);
    if (candidates.empty() || candidates.size() > 128) {
        return { on_failure };
    }
    ensure_run_started();
    if (!m_worker->current) {
        return { on_failure };
    }
    // Only the FIFO worker reads or writes the binding. A timeout can enqueue facts
    // while the HTTP call is still in progress without reading a partially assigned ID.
    auto binding = std::make_shared<std::string>();
    MacroDecision result { on_failure };
    result.report = [worker = m_worker.get(), run = m_worker->current, binding](json::value receipt) {
        worker->submit([worker, run, binding, receipt = std::move(receipt)]() mutable {
            if (binding->empty() || run->id.empty()) {
                return;
            }
            receipt["request_id"] = *binding;
            receipt["run_id"] = run->id;
            if (receipt.get("phase", std::string()) == "execution") {
                receipt["mode"] = worker->active ? "active" : "shadow";
            }
            auto ack = sidecar_post(worker->port, L"/v1/run/receipt", receipt);
            if (!ack || ack->get("run_id", std::string()) != run->id ||
                ack->get("request_id", std::string()) != *binding) {
                LogWarn << "Unacknowledged macro receipt" << run->id << *binding << receipt.get("phase", std::string());
            }
        });
    };
    const auto observed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
            .count();
    using Answer = std::pair<std::optional<size_t>, std::string>;
    auto promise = std::make_shared<std::promise<Answer>>();
    auto future = promise->get_future();
    auto deadline = std::chrono::steady_clock::now() + sidecar_timeout();
    auto job = [port = m_worker->port,
                active = m_worker->active,
                binding,
                observed,
                run = m_worker->current,
                scene = std::move(scene),
                name = std::move(name),
                state = std::move(state),
                candidates = std::move(candidates),
                approved_ids = std::move(approved_ids),
                page_context = std::move(page_context),
                fallback,
                safe_native,
                priced_scene,
                encounter,
                selectable,
                balance,
                promise,
                deadline]() mutable {
        if (run->id.empty() || std::chrono::steady_clock::now() >= deadline ||
            !sidecar_sync(port, run->id, ++run->sequence, std::move(state)) ||
            std::chrono::steady_clock::now() >= deadline) {
            promise->set_value({ safe_native, "sync_failed" });
            return;
        }
        json::array rows;
        for (const auto& candidate : candidates) {
            json::value row = json::object { { "id", std::to_string(candidate.index) },
                                             { "slot", candidate.index },
                                             { "enabled", candidate.enabled } };
            if (!candidate.name.empty()) {
                row["name"] = candidate.name;
            }
            if (candidate.check_cost) {
                row[scene == "shop" ? "price" : "hope_cost"] =
                    candidate.cost ? json::value(*candidate.cost) : json::value();
            }
            rows.push_back(std::move(row));
        }
        auto request_id = std::to_string(++run->sequence);
        // The signature binds the reply to this observation. Encounter admission separately compares
        // the full layout and verified handler again on the controller thread before any changed click.
        const auto page = json::value(json::array { scene, name, page_context, balance, rows }).to_string();
        const auto signature = std::to_string(std::hash<std::string> {}(page));
        json::value data = json::object { { "macro_protocol", 3 },          { "run_id", run->id },
                                          { "request_id", request_id },     { "native_id", std::to_string(fallback) },
                                          { "page_signature", signature },  { "scene", scene },
                                          { "candidates", std::move(rows) } };
        if (encounter) {
            json::array approved;
            for (const auto index : approved_ids) {
                approved.push_back(std::to_string(index));
            }
            data["approved_ids"] = std::move(approved);
        }
        if (!name.empty()) {
            data["name"] = name;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            promise->set_value({ safe_native, "expired_before_request" });
            return;
        }
        *binding = request_id;
        data["mode"] = active ? "active" : "shadow";
        data["observed_at_ms"] = observed;
        data["ttl_ms"] = remaining;
        auto reply = sidecar_post(port, L"/v1/macro/decide", data);
        if (!reply || std::chrono::steady_clock::now() >= deadline || reply->get("macro_protocol", 0) != 3 ||
            reply->get("run_id", std::string()) != run->id || reply->get("request_id", std::string()) != request_id ||
            reply->get("page_signature", std::string()) != signature) {
            LogWarn << "Unbound or late sidecar decision" << run->id << request_id << scene;
            promise->set_value({ safe_native, "unbound_or_late" });
            return;
        }
        const auto action = reply->get("action", std::string());
        LogInfo << "Sidecar macro reply" << run->id << request_id << scene << action << "source"
                << reply->get("source", std::string()) << "reason" << reply->get("fallback_reason", std::string())
                << "run_calls" << reply->get("ai_calls", -1);
        if (action == "USE_NATIVE" && !reply->contains("candidate_id")) {
            LogInfo << "Sidecar use native" << run->id << request_id << scene << fallback;
        }
        else if (action == "SELECT") {
            const auto id = reply->get("candidate_id", std::string());
            const auto it =
                std::ranges::find_if(candidates, [&](const Candidate& c) { return std::to_string(c.index) == id; });
            if (it != candidates.end() && selectable(*it) &&
                (!encounter || it->index == fallback ||
                 std::ranges::find(approved_ids, it->index) != approved_ids.end())) {
                LogInfo << "Sidecar decision" << run->id << request_id << scene << "MAA" << fallback << "sidecar" << id
                        << it->name;
                promise->set_value({ it->index, "selected" });
                return;
            }
            LogWarn << "Rejected sidecar candidate" << run->id << request_id << scene << id;
        }
        else if (
            action == "SKIP" && priced_scene && !reply->contains("candidate_id") &&
            reply->get("source", std::string()) == "constraints" &&
            reply->get("fallback_reason", std::string()) == "no_affordable_candidates" &&
            std::ranges::none_of(candidates, selectable)) {
            LogInfo << "Sidecar skip" << run->id << request_id << scene;
            promise->set_value({ std::nullopt, "constraints" });
            return;
        }
        else {
            LogWarn << "Rejected sidecar action" << run->id << request_id << scene << action;
        }
        promise->set_value(
            { safe_native, action == "USE_NATIVE" && !reply->contains("candidate_id") ? "native" : "rejected" });
    };
    if (!m_worker->submit(std::move(job))) {
        return { on_failure };
    }
    if (!m_worker->active) {
        result.decision_reason = "shadow";
        return result;
    }
    // Release the caller's promise so worker exceptions wake the waiter with a broken promise.
    promise.reset();
    if (future.wait_until(deadline) == std::future_status::ready && std::chrono::steady_clock::now() < deadline) {
        try {
            auto answer = future.get();
            result.candidate = answer.first;
            result.decision_reason = std::move(answer.second);
            if (result.candidate && *result.candidate != fallback) {
                result.apply_by = deadline;
            }
            return result;
        }
        catch (const std::future_error& e) {
            LogWarn << "Sidecar decision unavailable" << e.what();
        }
    }
    else {
        LogWarn << "Sidecar decision timed out";
        result.decision_reason = "timeout";
        return result;
    }
    result.decision_reason = "worker_failed";
    return result;
}
}
#else
namespace asst
{
bool SidecarClient::macro_active() const
{
    return false;
}

bool SidecarClient::battle_active() const
{
    return false;
}

std::chrono::milliseconds SidecarClient::battle_timeout() const
{
    return std::chrono::milliseconds::zero();
}

void SidecarClient::cancel_battle_plan()
{
}

std::future<std::optional<json::value>> SidecarClient::request_battle_plan(json::value, bool)
{
    return {};
}

struct SidecarClient::Worker
{
};

SidecarClient::SidecarClient() = default;
SidecarClient::~SidecarClient() = default;

void SidecarClient::reset_run(std::string)
{
}

void SidecarClient::configure(json::value)
{
}

void SidecarClient::ensure_run_started(bool)
{
}

void SidecarClient::sync_observation(json::value)
{
}

void SidecarClient::sync_run(json::value, bool)
{
}

SidecarClient::MacroDecision SidecarClient::decide_macro(
    std::string,
    std::vector<Candidate>,
    size_t fallback,
    json::value,
    std::string,
    std::vector<size_t>,
    std::string)
{
    return { fallback };
}
}
#endif
