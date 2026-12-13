#include "RoguelikeBattleTaskPlugin.h"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <mutex>
#include <string_view>

#ifdef _WIN32
#include "MaaUtils/SafeWindows.hpp"
#endif
#include "Config/TaskData.h"
#include "MaaUtils/ImageIo.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Utils/Platform.hpp"

#include "Config/Roguelike/RoguelikeRecruitConfig.h"
#include "Utils/Logger.hpp"

namespace asst
{
using namespace std::chrono_literals;

// Captures use the existing game frame only. No extra controller or planner request.
static int snapshot_probe(const cv::Mat& frame)
{
#ifdef _WIN32
    using Clock = std::chrono::steady_clock;
    static std::mutex lock;
    static Clock::time_point next {};
    static int slot = 0;
    std::lock_guard guard(lock);
    if (Clock::now() < next || frame.empty()) {
        return 0;
    }
    next = Clock::now() + 10s;
    constexpr wchar_t key[] = L"MAA_AI_BATTLE_DIAGNOSTICS";
    const auto length = GetEnvironmentVariableW(key, nullptr, 0);
    if (!length) {
        return 0;
    }
    try {
        std::wstring raw(length, L'\0');
        const auto count = GetEnvironmentVariableW(key, raw.data(), length);
        if (!count || count >= length) {
            return 0;
        }
        raw.resize(count);
        auto dir = utils::path(raw);
        if (!dir.is_absolute() || dir.root_name().native().size() != 2 ||
            GetDriveTypeW(dir.root_path().c_str()) != DRIVE_FIXED) {
            return 0;
        }
        dir = std::filesystem::weakly_canonical(dir);
        if (dir == dir.root_path() || dir.root_name().native().size() != 2 ||
            GetDriveTypeW(dir.root_path().c_str()) != DRIVE_FIXED) {
            return 0;
        }
        for (auto parent = dir;; parent = parent.parent_path()) {
            if (std::filesystem::exists(parent / utils::path("MaaCore.dll")) ||
                std::filesystem::exists(parent / utils::path("MAA.exe"))) {
                return 0;
            }
            if (parent == parent.root_path()) {
                break;
            }
        }
        std::filesystem::create_directories(dir);
        slot = slot % 12 + 1;
        const auto path = dir / utils::path("battle-probe-" + std::to_string(slot) + ".png");
        if (!std::filesystem::is_symlink(std::filesystem::symlink_status(path)) &&
            (!std::filesystem::exists(path) || std::filesystem::hard_link_count(path) == 1) &&
            MAA_NS::imwrite(path, frame)) {
            return slot;
        }
        LogWarn << "Sidecar diagnostic image unavailable";
    }
    catch (const std::exception& ex) {
        LogWarn << "Sidecar diagnostic capture failed" << ex.what();
    }
#endif
    return 0;
}

void RoguelikeBattleTaskPlugin::record_battle_probe(const cv::Mat& frame, bool kills_known, bool dp_known)
{
    auto& state = m_probe;
    const auto now = BattleProbe::Clock::now();
    auto age = [&](auto at) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - at).count();
    };
    if (m_kills_fresh) {
        if (state.last_kills != m_kills) {
            state.last_progress = now;
        }
        state.last_kills = m_kills;
        state.last_read = now;
        state.invalid_streak = 0;
        state.valid = true;
        ++state.fresh_frames;
    }
    else if (!kills_known) {
        state.valid = false;
        ++state.invalid_streak;
        ++state.invalid_frames;
    }
    else {
        ++state.cached_frames;
    }
    if (now < state.next_log || frame.empty()) {
        return;
    }
    state.next_log = now + 2s;
    const bool never_read = state.last_kills < 0;
    const auto elapsed = age(state.started);
    const auto since_read = never_read ? -1 : age(state.last_read);
    const bool missing = state.invalid_streak >= 3 || (never_read ? elapsed : since_read) >= 6000;
    const bool stalled = !never_read && age(state.last_progress) >= 30'000;
    const bool reliable = !missing && state.valid;
    const int slot = (missing || stalled) ? snapshot_probe(frame) : 0;
    cv::Mat thumbnail;
    cv::resize(frame, thumbnail, cv::Size(80, 45), 0, 0, cv::INTER_AREA);
    const double change = state.thumbnail.empty() || state.thumbnail.type() != thumbnail.type()
                              ? -1.0
                              : cv::norm(thumbnail, state.thumbnail, cv::NORM_L1) /
                                    static_cast<double>(thumbnail.total() * thumbnail.channels());
    state.thumbnail = std::move(thumbnail);
    int pause_pixels = -1;
    const auto task = Task.get("BattleHasStarted");
    if (task && !task->special_params.empty() && frame.channels() == 3) {
        const auto rect = make_rect<cv::Rect>(task->roi);
        if (rect.area() > 0 && (rect & cv::Rect(0, 0, frame.cols, frame.rows)) == rect) {
            cv::Mat gray;
            cv::cvtColor(frame(rect), gray, cv::COLOR_BGR2GRAY);
            pause_pixels = cv::countNonZero(gray > task->special_params[0]);
        }
    }
    const auto ready =
        std::ranges::count_if(m_cur_deployment_opers, [](const auto& op) { return op.available && !op.cooling; });
    json::value probe = json::object { { "stage", m_stage_name },
                                       { "elapsed_ms", elapsed },
                                       { "read",
                                         m_kills_fresh ? "fresh"
                                         : kills_known ? "cache"
                                                       : "invalid" },
                                       { "kills", reliable ? json::value(state.last_kills) : json::value() },
                                       { "total", reliable ? json::value(m_total_kills) : json::value() },
                                       { "progress_ms", age(state.last_progress) },
                                       { "age_ms", since_read },
                                       { "invalid_streak", state.invalid_streak },
                                       { "fresh_frames", state.fresh_frames },
                                       { "invalid_frames", state.invalid_frames },
                                       { "cached_frames", state.cached_frames },
                                       { "dp", dp_known ? json::value(m_cost) : json::value() },
                                       { "hand", static_cast<int>(m_cur_deployment_opers.size()) },
                                       { "ready", static_cast<int>(ready) },
                                       { "occupied", static_cast<int>(m_used_tiles.size()) },
                                       { "speed_match", check_in_speedup(frame) },
                                       { "pause_pixels", pause_pixels },
                                       { "frame_delta", change },
                                       { "previous_step", std::string(state.previous_step) },
                                       { "reason",
                                         missing   ? "unreadable"
                                         : stalled ? "stalled"
                                                   : "normal" },
                                       { "snapshot", slot } };
    LogInfo << "Sidecar battle probe" << probe.to_string();
    state.fresh_frames = state.cached_frames = state.invalid_frames = 0;
}

static std::string_view sidecar_direction(battle::DeployDirection direction)
{
    switch (direction) {
    case battle::DeployDirection::Right:
        return "right";
    case battle::DeployDirection::Left:
        return "left";
    case battle::DeployDirection::Up:
        return "up";
    case battle::DeployDirection::Down:
        return "down";
    default:
        return "none";
    }
}

static int sidecar_integer(const json::value& value)
{
    if (!value.is_number()) {
        return -1;
    }
    const auto raw = value.to_string();
    int result = -1;
    const auto [end, error] = std::from_chars(raw.data(), raw.data() + raw.size(), result);
    return error == std::errc() && end == raw.data() + raw.size() ? result : -1;
}

void RoguelikeBattleTaskPlugin::record_native_deploy(
    const battle::OperNameTag& oper,
    Point tile,
    battle::DeployDirection direction)
{
    if (m_sidecar_battle.pending.valid()) {
        m_sidecar_battle.continuous_hand.erase(oper);
    }
    if (m_sidecar_battle.capture_native) {
        m_sidecar_battle.native_action =
            "deploy " + oper.to_string() + " " + tile.to_string() + " " + std::string(sidecar_direction(direction));
    }
}

bool RoguelikeBattleTaskPlugin::update_battle_hand(const cv::Mat& image, bool read_cost)
{
    const bool ok = update_deployment(false, image, read_cost);
    if (ok && m_config->sidecar.enabled() && m_config->get_theme() == RoguelikeTheme::JieGarden) {
        auto& seen = m_config->status().observed;
        if (!seen.pending_recruits.empty()) {
            for (const auto& card : m_cur_deployment_opers) {
                if (!card.cooling && !card.name.empty()) {
                    seen.observe_name(card.name, true);
                }
            }
        }
    }
    if (m_sidecar_battle.pending.valid()) {
        if (ok) {
            observe_sidecar_hand();
        }
        else {
            m_sidecar_battle.continuous_hand.clear();
        }
    }
    return ok;
}

void RoguelikeBattleTaskPlugin::observe_sidecar_hand()
{
    // This set only shrinks until the next request. A redeployed card can reuse its original slot and identity.
    std::unordered_map<battle::OperNameTag, bool> visible;
    for (const auto& card : m_cur_deployment_opers) {
        const auto [it, unique] = visible.emplace(battle::OperNameTag { card.role, card.name }, !card.cooling);
        if (!unique) {
            it->second = false;
        }
    }
    std::erase_if(m_sidecar_battle.continuous_hand, [&](const auto& tag) {
        const auto it = visible.find(tag);
        return it == visible.end() || !it->second || m_battlefield_opers.contains(tag);
    });
}

bool RoguelikeBattleTaskPlugin::confirm_sidecar_deploy()
{
    auto& state = m_sidecar_battle;
    const auto& [tag, tile] = *state.issued_deploy;
    const auto card = std::ranges::find_if(m_cur_deployment_opers, [&](const auto& oper) {
        return oper.role == tag.role && oper.name == tag.name;
    });
    if (card == m_cur_deployment_opers.end()) {
        LogInfo << "Sidecar battle card left hand" << m_stage_name << state.epoch << tag << tile;
        m_deployed_time.insert_or_assign(tag, std::chrono::steady_clock::now());
        const auto& info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), tag);
        configure_skill_usage(tag, info.skill_usage, info.skill_times);
    }
    else if (!card->cooling && ++state.still_in_hand < 2) {
        return true;
    }
    else {
        // BattleHelper registers a swipe immediately. Release only this attempt's provisional entries.
        const auto pos = m_used_tiles.find(tile);
        if (pos != m_used_tiles.end() && pos->second == tag) {
            m_used_tiles.erase(pos);
        }
        const auto oper = m_battlefield_opers.find(tag);
        if (oper != m_battlefield_opers.end() && oper->second == tile) {
            m_battlefield_opers.erase(oper);
        }
        LogWarn << "Sidecar battle deploy unconfirmed" << m_stage_name << state.epoch << tag << tile;
    }
    state.issued_deploy.reset();
    return false;
}

bool RoguelikeBattleTaskPlugin::sample_sidecar_battle() const
{
    if (!m_config->sidecar.enabled() || m_config->get_theme() != RoguelikeTheme::JieGarden ||
        m_map_data.key.stageId.empty() || m_config->monthly_squad_deploy_task()) {
        return false;
    }
    const auto& state = m_sidecar_battle;
    const auto now = std::chrono::steady_clock::now();
    if (state.pending.valid()) {
        return now >= state.deadline || state.pending.wait_for(0ms) == std::future_status::ready;
    }
    return now >= state.next_probe;
}

bool RoguelikeBattleTaskPlugin::tick_sidecar_battle(std::optional<int> dp, std::optional<int> kills)
{
    auto& state = m_sidecar_battle;
    const auto now = std::chrono::steady_clock::now();
    if (state.pending.valid()) {
        auto response = std::move(state.pending);
        state.retry = true;
        state.next_probe = now + 4s;
        if (now >= state.deadline) {
            LogWarn << "Sidecar battle expired" << m_stage_name << state.epoch;
            return false;
        }
        try {
            if (auto reply = response.get()) {
                state.retry = false;
                state.next_probe = now + 1s;
                return apply_sidecar_battle(*reply, dp, kills);
            }
        }
        catch (const std::future_error& error) {
            LogWarn << "Sidecar battle unavailable" << error.what();
        }
        LogWarn << "Sidecar battle missing response" << m_stage_name << state.epoch;
        return false;
    }

    state.next_probe = now + 2s;
    SidecarObservation observation;
    observation.occupied = m_used_tiles;
    observation.dp_known = dp.has_value();
    const auto& status = m_config->status();
    // Do not echo the click-time prediction back to the planner as visual evidence.
    const auto& roster = m_config->sidecar.roster_evidence() ? status.observed.opers : status.opers;
    for (const auto& oper : m_cur_deployment_opers) {
        if (oper.index > 31 || oper.name.empty()) {
            continue;
        }
        const auto it = roster.find(oper.name);
        observation.hand.emplace(
            oper.index,
            SidecarHandCard {
                { oper.role, oper.name },
                oper.available,
                oper.cooling,
                dp && oper.cost >= 0 && *dp >= oper.cost,
                oper.cost,
                it == roster.end() || status.observed.pending_recruits.contains(oper.name) ? -1 : it->second.elite });
    }
    if (state.epoch && !state.retry && state.sent == observation) {
        return false;
    }
    json::array hand, ready, occupied;
    const auto& theme = m_config->get_theme();
    const auto groups = RoguelikeRecruit.get_group_names(theme);
    state.continuous_hand.clear();
    for (const auto& [index, card] : observation.hand) {
        json::value row = json::object { { "slot", index }, { "name", card.oper.name } };
        if (card.cost >= 0) {
            row["cost"] = card.cost;
        }
        if (card.elite >= 0 && card.elite <= 2) {
            row["elite"] = card.elite;
        }
        if (card.available && !card.cooling) {
            ready.push_back(row);
            if (!m_battlefield_opers.contains(card.oper)) {
                state.continuous_hand.insert(card.oper);
            }
        }
        json::array names;
        for (int group : RoguelikeRecruit.get_group_ids_of_oper(theme, card.oper)) {
            if (group >= 0 && static_cast<size_t>(group) < groups.size()) {
                names.push_back(groups[group]);
            }
        }
        row["groups"] = std::move(names);
        row["available"] = card.available;
        row["cooling"] = card.cooling;
        hand.push_back(std::move(row));
    }
    for (const auto& [pos, oper] : observation.occupied) {
        occupied.push_back(json::array { pos.x, pos.y });
    }
    json::value battle_state = json::object { { "occupied", std::move(occupied) }, { "hand", std::move(hand) } };
    if (dp) {
        battle_state["dp"] = *dp;
    }
    if (kills) {
        battle_state["kills"] = *kills;
    }
    state.ttl_ms = static_cast<int>(m_config->sidecar.battle_timeout().count());
    state.deadline = now + std::chrono::milliseconds(state.ttl_ms);
    const bool replan = state.epoch != 0;
    json::value payload =
        json::object { { "stage", m_stage_name },           { "stage_id", m_map_data.key.stageId },
                       { "ttl_ms", state.ttl_ms },          { "epoch", ++state.epoch },
                       { "ready_slots", std::move(ready) }, { "battle_state", std::move(battle_state) } };
    state.sent = std::move(observation);
    state.pending = m_config->sidecar.request_battle_plan(std::move(payload), replan);
    state.retry = !state.pending.valid();
    state.capture_native = state.pending.valid();
    state.native_action = "wait";
    return false;
}

bool RoguelikeBattleTaskPlugin::sidecar_tile_allowed(
    const battle::DeploymentOper& oper,
    Point tile,
    battle::DeployDirection direction,
    std::optional<int> kills) const
{
    const auto available = available_locations(oper);
    if (std::ranges::find(available, tile) == available.end()) {
        return false;
    }
    const auto forced = m_force_deploy_direction.find(tile);
    if (forced != m_force_deploy_direction.end() && forced->second.role.contains(oper.role) &&
        forced->second.direction != direction) {
        return false;
    }
    const auto& theme = m_config->get_theme();
    const auto& groups = RoguelikeRecruit.get_group_names(theme);
    for (int id : RoguelikeRecruit.get_group_ids_of_oper(theme, battle::OperNameTag { oper.role, oper.name })) {
        if (id < 0 || static_cast<size_t>(id) >= groups.size()) {
            continue;
        }
        const auto script = m_deploy_plan.find(groups[id]);
        if (script != m_deploy_plan.end() && std::ranges::any_of(script->second, [&](const auto& step) {
                return step.location == tile && step.direction == direction &&
                       ((kills && *kills >= step.kill_lower_bound && *kills <= step.kill_upper_bound) ||
                        (!kills && step.kill_lower_bound == 0 && step.kill_upper_bound == 9999));
            })) {
            return true;
        }
    }
    return false;
}

bool RoguelikeBattleTaskPlugin::apply_sidecar_battle(
    const json::value& reply,
    std::optional<int> dp,
    std::optional<int> kills)
{
    auto& state = m_sidecar_battle;
    const auto ttl = reply.contains("ttl_ms") ? sidecar_integer(reply.at("ttl_ms")) : -1;
    if (reply.get("stage_id", std::string {}) != m_map_data.key.stageId || ttl <= 0 || ttl > state.ttl_ms ||
        !reply.contains("plan") || !reply.contains("slots") || !reply.at("slots").is_object()) {
        LogWarn << "Invalid sidecar battle envelope" << m_stage_name << state.epoch;
        state.retry = true;
        state.next_probe = std::chrono::steady_clock::now() + 4s;
        return false;
    }
    const auto deadline = state.deadline - std::chrono::milliseconds(state.ttl_ms - ttl);
    const auto& plan = reply.at("plan");
    if (!plan.contains("epoch") || sidecar_integer(plan.at("epoch")) != state.epoch || !plan.contains("rules") ||
        !plan.at("rules").is_array() || plan.at("rules").as_array().size() > 128 ||
        std::chrono::steady_clock::now() >= deadline) {
        LogWarn << "Invalid or expired sidecar battle plan" << m_stage_name << state.epoch;
        state.retry = true;
        state.next_probe = std::chrono::steady_clock::now() + 4s;
        return false;
    }
    const bool retreat_due = std::ranges::any_of(m_retreat_plan, [&](const auto& step) {
        return m_used_tiles.contains(step.location) &&
               (!kills || (*kills >= step.kill_lower_bound && *kills <= step.kill_upper_bound));
    });
    const auto& slots = reply.at("slots");
    for (const auto& rule : plan.at("rules").as_array()) {
        // Only independent deploy rules can be executed from this observation.
        if (!rule.is_object() || rule.get("id", std::string {}).empty() ||
            (rule.contains("action") && rule.get("action", std::string {}) != "deploy") || !rule.contains("after") ||
            !rule.at("after").is_array() || !rule.at("after").as_array().empty() || !rule.contains("min_dp") ||
            !rule.contains("tile") || !rule.at("tile").is_array()) {
            continue;
        }
        const auto cid = rule.get("candidate_id", std::string {});
        const auto slot = slots.contains(cid) ? sidecar_integer(slots.at(cid)) : -1;
        const auto found = state.sent.hand.find(static_cast<size_t>(slot));
        const auto min_dp = sidecar_integer(rule.at("min_dp"));
        const auto& xy = rule.at("tile").as_array();
        if (found == state.sent.hand.end() || cid != "slot-" + std::to_string(slot) || !found->second.available ||
            found->second.cooling || min_dp < 0 || xy.size() != 2) {
            continue;
        }
        const Point tile { sidecar_integer(xy[0]), sidecar_integer(xy[1]) };
        const auto dir = rule.get("direction", std::string {});
        static constexpr std::array directions { battle::DeployDirection::Right,
                                                 battle::DeployDirection::Left,
                                                 battle::DeployDirection::Up,
                                                 battle::DeployDirection::Down };
        const auto direction_it = std::ranges::find(directions, dir, sidecar_direction);
        if (direction_it == directions.end() || !m_side_tile_info.contains(tile) ||
            state.sent.occupied.contains(tile)) {
            continue;
        }
        const auto direction = *direction_it;
        const auto& tag = found->second.oper;
        if (std::ranges::count_if(state.sent.hand, [&](const auto& entry) { return entry.second.oper == tag; }) != 1) {
            continue;
        }
        auto same_oper = [&](const auto& oper) {
            return oper.role == tag.role && oper.name == tag.name;
        };
        const auto it = std::ranges::find_if(m_cur_deployment_opers, same_oper);
        // Other deployments can slide this card to a different slot while the server is planning.
        const bool same_card = state.continuous_hand.contains(tag);
        const bool executable =
            same_card && !retreat_due && it != m_cur_deployment_opers.end() && it->role != battle::Role::Drone &&
            it->available && !it->cooling && dp && it->cost >= 0 && *dp >= std::max(it->cost, min_dp) &&
            std::ranges::count_if(m_cur_deployment_opers, same_oper) == 1 && !m_battlefield_opers.contains(tag) &&
            sidecar_tile_allowed(*it, tile, direction, kills) && !need_exit() &&
            std::chrono::steady_clock::now() < deadline;
        if (!same_card) {
            state.retry = true;
            state.next_probe = std::chrono::steady_clock::now() + 4s;
        }
        if (!m_config->sidecar.battle_active()) {
            LogInfo << "Sidecar battle shadow" << m_stage_name << state.epoch << "MAA" << state.native_action
                    << "sidecar deploy" << tag << tile << dir << "same card" << same_card << "executable now"
                    << executable;
            return false;
        }
        if (!executable) {
            continue;
        }
        if (!deploy_oper(tag.role, tag.name, tile, direction)) {
            return false;
        }
        cancel_oper_selection();
        m_first_deploy = false;
        state.issued_deploy.emplace(tag, tile);
        state.still_in_hand = 0;
        LogInfo << "Sidecar battle active deploy issued" << m_stage_name << state.epoch << tag << tile << dir;
        return true;
    }
    LogInfo << "Sidecar battle no eligible deploy" << m_stage_name << state.epoch << "MAA" << state.native_action;
    return false;
}
} // namespace asst
