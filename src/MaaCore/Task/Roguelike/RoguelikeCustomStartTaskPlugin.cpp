#include "RoguelikeCustomStartTaskPlugin.h"

#include <algorithm>
#include <optional>

#include "Config/GeneralConfig.h"
#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Task/ProcessTask.h"
#include "Utils/DebugImageHelper.hpp"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/Miscellaneous/PipelineAnalyzer.h"
#include "Vision/OCRer.h"

bool asst::RoguelikeCustomStartTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    if (!RoguelikeConfig::is_valid_theme(m_config->get_theme())) {
        Log.error("Roguelike name doesn't exist!");
        return false;
    }

    const std::string roguelike_name = m_config->get_theme() + "@";
    const std::string& task = details.get("details", "task", "");
    std::string_view task_view = task;
    if (task_view.starts_with(roguelike_name)) {
        task_view.remove_prefix(roguelike_name.length());
    }
    static const std::array<std::tuple<AsstMsg, std::string_view, RoguelikeCustomType>, 5> TaskMap = {
        std::make_tuple(AsstMsg::SubTaskCompleted, "Roguelike@Squad-EnterPoint", RoguelikeCustomType::Squad),
        std::make_tuple(AsstMsg::SubTaskStart, "Roguelike@LastReward-EnterPoint", RoguelikeCustomType::Reward),
        std::make_tuple(AsstMsg::SubTaskCompleted, "Roguelike@RolesDefault", RoguelikeCustomType::Roles),
        std::make_tuple(AsstMsg::SubTaskStart, "Roguelike@RecruitMain", RoguelikeCustomType::CoreChar),
        // 仅开局专用的 RecruitOther 入口；不带 StartExplore 前缀的 Roguelike@RecruitOther 是局内招募，不 hijack
        std::make_tuple(AsstMsg::SubTaskStart, "StartExplore@Roguelike@RecruitOther", RoguelikeCustomType::CoreChar),
    };

    m_waiting_to_run = RoguelikeCustomType::None;
    if (m_config->get_theme() == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active() &&
        m_squad == "指挥分队" && !m_config->get_run_for_collectible()) {
        if (msg == AsstMsg::SubTaskCompleted && task_view == "Roguelike@Begin") {
            m_waiting_to_run = RoguelikeCustomType::CheckSquadPage;
            return true;
        }
        if (msg == AsstMsg::SubTaskStart && task_view == "Roguelike@ExitThenAbandon") {
            m_waiting_to_run = RoguelikeCustomType::CheckSquadExit;
            return true;
        }
        if (msg == AsstMsg::SubTaskStart && task_view == "Roguelike@SquadConfirm" && m_squad_column >= 0) {
            const auto box = details.get("details", "result", "rect", json::array());
            m_confirm_rect = {};
            if (box.size() == 4 && box[0].is_number() && box[1].is_number() && box[2].is_number() &&
                box[3].is_number()) {
                m_confirm_rect =
                    Rect { box[0].as_integer(), box[1].as_integer(), box[2].as_integer(), box[3].as_integer() };
            }
            m_waiting_to_run = RoguelikeCustomType::CheckSquadConfirmation;
            return true;
        }
    }
    for (const auto& [t_msg, t_task, t] : TaskMap) {
        if (t_msg == msg && task_view.ends_with(t_task)) {
            m_waiting_to_run = t;
            break;
        }
    }

    if (m_waiting_to_run == RoguelikeCustomType::None) {
        return false;
    }
    if (m_waiting_to_run == RoguelikeCustomType::Reward) {
        // 黑流的支援页按策略顺序选，由黑流生命周期插件处理
        return m_config->get_theme() != RoguelikeTheme::BlackFlow;
    }
    if (m_waiting_to_run == RoguelikeCustomType::Squad) {
        if (m_config->get_run_for_collectible()) { // 烧水分队
        }
        else {                                     // 开局分队
        }
        return true;
    }
    if (m_config->get_mode() == RoguelikeMode::BlackFlowStartRun && !m_config->get_run_for_collectible() &&
        !m_config->get_blackflow_start_utopia()) {
        // 目标局在选择支援页由黑流生命周期插件判断后就结束，不选职业组和开局干员；
        // 凹第一层实托邦时目标局要开局进第一层，照常选。
        return false;
    }
    if (m_waiting_to_run == RoguelikeCustomType::CoreChar) {
        // 点刺投资直接放弃招募，无需按指定干员选择招募券。
        if (m_config->get_theme() == RoguelikeTheme::Sarkaz && m_config->get_mode() == RoguelikeMode::Investment &&
            m_config->get_squad() == "点刺成锭分队") {
            return false;
        }

        // hijack 在招募入口 SubTaskStart 触发，先于招募插件消耗顺位，当前顺位即本次招募的顺位
        return m_config->get_current_start_oper() != nullptr;
    }

    // Roles
    return !m_config->get_start_roles().empty();
}

bool asst::RoguelikeCustomStartTaskPlugin::load_params(const json::value& params)
{
    const auto mode = m_config->get_mode();
    if (mode == RoguelikeMode::Squad) {
        m_squad = "指挥分队";
        m_config->set_start_roles({});
        m_config->set_start_opers({});
        m_config->set_use_nonfriend_support(false);
    }
    else {
        m_squad = params.get("squad", "");
        m_config->set_start_roles(params.get("roles", ""));
        m_config->set_start_opers(RoguelikeConfig::parse_start_opers(params));
        m_config->set_use_nonfriend_support(params.get("use_nonfriend_support", false));
        if (mode == RoguelikeMode::Collectible || mode == RoguelikeMode::BlackFlowStartRun) {
            m_collectible_mode_squad = params.get("collectible_mode_squad", m_squad);
        }
    }

    if (auto select_list = params.find<json::object>("collectible_mode_start_list"); select_list) {
        RoguelikeStartSelect list;
        list.hot_water = select_list->get("hot_water", false);
        list.shield = select_list->get("shield", false);
        list.ingot = select_list->get("ingot", false);
        list.hope = select_list->get("hope", false);
        list.random = select_list->get("random", false);
        if (m_config->get_theme() == RoguelikeTheme::Mizuki) {
            list.key = select_list->get("key", false);
            list.dice = select_list->get("dice", false);
        }
        else if (m_config->get_theme() == RoguelikeTheme::Sarkaz) {
            list.ideas = select_list->get("ideas", false);
        }
        else if (m_config->get_theme() == RoguelikeTheme::JieGarden) {
            list.ticket = select_list->get("ticket", false);
        }
        m_start_select = list;
    }

    return true;
}

bool asst::RoguelikeCustomStartTaskPlugin::_run()
{
    if (m_waiting_to_run == RoguelikeCustomType::CheckSquadPage) {
        return check_squad_page();
    }
    if (m_waiting_to_run == RoguelikeCustomType::CheckSquadExit) {
        const auto image = ctrler()->get_image();
        if (image.empty()) {
            return stop_squad(image, "exit_without_frame");
        }
        OCRer title(image);
        title.set_task_info("JieGarden@Roguelike@Squad-EnterPoint");
        if (title.analyze()) {
            return stop_squad(image, "exit_on_squad_page");
        }
        return true;
    }
    if (m_waiting_to_run == RoguelikeCustomType::CheckSquadConfirmation) {
        // ProcessTask performs a separate match after the selection plugin returns. Bind
        // that match to the selected column and recheck the page just before its input.
        const auto image = ctrler()->get_image();
        const int target = m_squad_column;
        m_squad_column = -1;
        if (image.empty() || m_confirm_rect.area() <= 0 ||
            std::abs(m_confirm_rect.x + m_confirm_rect.width / 2 - target) > 35) {
            return stop_squad(image, "confirmation_moved");
        }
        OCRer title(image);
        title.set_task_info("JieGarden@Roguelike@Squad-EnterPoint");
        Matcher button(image);
        button.set_task_info("JieGarden@Roguelike@SquadConfirm");
        const auto match = button.analyze();
        if (!match || std::abs(match->rect.x - m_confirm_rect.x) > 3 ||
            std::abs(match->rect.y - m_confirm_rect.y) > 3 || !title.analyze()) {
            return stop_squad(image, "confirmation_page_changed");
        }
        LogInfo << "Sidecar squad confirmation verified" << m_confirm_rect;
        return true;
    }
    const std::unordered_map<RoguelikeCustomType, std::function<bool(void)>> TypeActuator = {
        { RoguelikeCustomType::Squad, std::bind(&RoguelikeCustomStartTaskPlugin::hijack_squad, this) },
        { RoguelikeCustomType::Reward, std::bind(&RoguelikeCustomStartTaskPlugin::hijack_reward, this) },
        { RoguelikeCustomType::Roles, std::bind(&RoguelikeCustomStartTaskPlugin::hijack_roles, this) },
        { RoguelikeCustomType::CoreChar, std::bind(&RoguelikeCustomStartTaskPlugin::hijack_core_char, this) },
    };

    auto it = TypeActuator.find(m_waiting_to_run);
    if (it == TypeActuator.cend()) {
        return false;
    }

    return it->second();
}

bool asst::RoguelikeCustomStartTaskPlugin::stop_squad(const cv::Mat& frame, std::string_view reason)
{
    m_task_ptr->set_enable(false);
    LogWarn << "Sidecar squad selection stopped" << reason;
    utils::save_debug_image(frame, utils::path("debug/roguelike/squad"), true, reason);
    auto info = basic_info_with_what("RoguelikeSquadSelectionStopped");
    info["details"]["reason"] = std::string(reason);
    callback(AsstMsg::SubTaskExtraInfo, info);
    // End this chain, including plugin retries. Never fall through to ExitThenAbandon.
    return true;
}

bool asst::RoguelikeCustomStartTaskPlugin::check_squad_page()
{
    // An interrupted opening also has the red back icon used by ExitThenAbandon.
    // Route only this Begin instance; leave all ordinary lobby and battle routes intact.
    constexpr std::string_view begin = "JieGarden@Roguelike@Begin";
    auto* process = static_cast<ProcessTask*>(m_task_ptr);
    if (!m_resume_squad_frame.empty()) {
        process->remove_override_next(begin);
        m_resume_squad_frame.release();
    }
    m_squad_column = -1;
    const auto frame = ctrler()->get_image();
    if (frame.empty()) {
        return true;
    }
    OCRer title(frame);
    title.set_task_info("JieGarden@Roguelike@Squad-EnterPoint");
    title.set_required({ "选择分队" });
    if (!title.analyze()) {
        return true;
    }
    if (!process->override_next(begin, { "JieGarden@Roguelike@Squad-EnterPoint" })) {
        return stop_squad(frame, "resume_route_unavailable");
    }
    LogInfo << "Sidecar resuming interrupted command squad";
    m_resume_squad_frame = frame.clone();
    return true;
}

// Only reselect when the original card and its unexpanded description are still visible.
// A missing confirm template by itself is not evidence that a click was dropped.
static std::optional<asst::Rect>
    unselected_command_squad(const cv::Mat& first, const cv::Mat& image, const asst::Rect& original)
{
    using namespace asst;
    const int x = original.x + original.width / 2;
    if (first.size() != image.size() || first.type() != image.type() || x < 135 || x > 1145) {
        return std::nullopt;
    }
    OCRer title(image);
    title.set_task_info("JieGarden@Roguelike@Squad-EnterPoint");
    if (!title.analyze()) {
        return std::nullopt;
    }
    OCRer names(image, Rect { 0, 383, 1280, 142 });
    const auto cards = names.analyze();
    if (!cards) {
        return std::nullopt;
    }
    const auto target = std::ranges::find(*cards, "指挥分队", &OCRer::Result::text);
    if (target == cards->end() || target->score < 0.9 || std::abs(target->rect.x - original.x) > 4 ||
        std::abs(target->rect.y - original.y) > 4 || std::abs(target->rect.width - original.width) > 6 ||
        std::abs(target->rect.height - original.height) > 6) {
        return std::nullopt;
    }
    OCRer description(image, Rect { x - 132, 488, 264, 109 });
    description.set_required({ "目标生命上限" });
    if (!description.analyze()) {
        return std::nullopt;
    }
    // The label, artwork and confirmation area must still look like the pre-click card.
    for (const auto& area : { cv::Rect(x - 122, 245, 244, 235), cv::Rect(x - 108, 500, 216, 109) }) {
        cv::Mat delta;
        cv::absdiff(first(area), image(area), delta);
        if (cv::countNonZero(delta.reshape(1) > 32) > area.area() * 3 / 50) {
            return std::nullopt;
        }
    }
    return target->rect;
}

bool asst::RoguelikeCustomStartTaskPlugin::hijack_squad()
{
    const cv::Mat resume = std::move(m_resume_squad_frame);
    if (!resume.empty()) {
        static_cast<ProcessTask*>(m_task_ptr)->remove_override_next("JieGarden@Roguelike@Begin");
    }
    std::string squad = !m_config->get_run_for_collectible() ? m_squad : m_collectible_mode_squad;
    if (squad.empty()) { // 简单处理，认为指挥分队无需滑屏，没有就随机
        return ProcessTask(
                   *this,
                   { m_config->get_theme() + "@Roguelike@SquadDefault",
                     m_config->get_theme() + "@Roguelike@Squad-Random" })
            .run();
    }

    constexpr size_t SwipeTimes = 7;
    for (size_t i = 0; i != SwipeTimes; ++i) {
        if (need_exit()) {
            return false;
        }
        auto image = ctrler()->get_image();
        OCRer analyzer(image);
        analyzer.set_task_info("RoguelikeCustom-HijackSquad");
        analyzer.set_required({ squad });

        if (!analyzer.analyze()) {
            if (!resume.empty()) {
                return stop_squad(image, "resume_card_not_found");
            }
            ProcessTask(*this, { "Roguelike@SquadSlowlySwipeToTheRight" }).run();
            sleep(Task.get("RoguelikeCustom-HijackSquad")->post_delay);
            continue;
        }
        const auto& rect = analyzer.get_result().front().rect;
        if (m_config->get_theme() == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active() &&
            squad == "指挥分队") {
            const auto valid = [](const cv::Mat& frame) {
                return frame.cols == 1280 && frame.rows == 720 && frame.type() == CV_8UC3;
            };
            if (!valid(image)) {
                return stop_squad(image, "invalid_image");
            }
            auto confirmation = [&](const cv::Mat& frame) {
                Matcher button(frame);
                button.set_task_info("JieGarden@Roguelike@SquadConfirm");
                auto match = button.analyze();
                if (!match) {
                    return 0;
                }
                const int dx = match->rect.x + match->rect.width / 2 - rect.x - rect.width / 2;
                return std::abs(dx) <= 35 ? 1 : -1;
            };
            if (confirmation(image) != 0) {
                return stop_squad(image, "already_selected");
            }
            if (!resume.empty() && !unselected_command_squad(resume, image, rect)) {
                return stop_squad(image, "resume_card_unverified");
            }
            const cv::Mat first = image.clone();
            Rect card = rect;
            // A cold resume already follows a possible click in the previous process.
            const int limit = resume.empty() ? 2 : 1;
            for (int attempt = 1; attempt <= limit; ++attempt) {
                if (need_exit() || !ctrler()->click(card)) {
                    return stop_squad(image, "input_failed");
                }
                LogInfo << "Sidecar squad card input" << squad << attempt << card;
                std::optional<Rect> stable_card;
                // Normal case takes one check. The 2.1 s and 2.65 s checks protect against late input.
                for (const int wait : { 350, 1750, 550 }) {
                    sleep(wait);
                    if (need_exit()) {
                        return true;
                    }
                    image = ctrler()->get_image();
                    if (!valid(image)) {
                        return stop_squad(image, "invalid_image");
                    }
                    const int selected = confirmation(image);
                    if (selected < 0) {
                        return stop_squad(image, "wrong_column");
                    }
                    if (selected > 0) {
                        // LastReward uses the same button image. Never hand that page to SquadConfirm.
                        OCRer title(image);
                        title.set_task_info("JieGarden@Roguelike@Squad-EnterPoint");
                        if (!title.analyze()) {
                            return stop_squad(image, "page_changed");
                        }
                        m_squad_column = rect.x + rect.width / 2;
                        LogInfo << "Sidecar squad marker" << squad << attempt;
                        m_config->set_squad(std::move(squad));
                        return true; // The normal SquadConfirm task owns the confirmation click.
                    }
                    if (wait == 350 || attempt == limit) {
                        continue;
                    }
                    auto fresh = unselected_command_squad(first, image, rect);
                    if (!fresh || (stable_card && (std::abs(fresh->x - stable_card->x) > 2 ||
                                                   std::abs(fresh->y - stable_card->y) > 2))) {
                        return stop_squad(image, "unverified_card");
                    }
                    stable_card = fresh;
                }
                if (!stable_card) {
                    return stop_squad(image, "missing_confirmation");
                }
                card = *stable_card;
            }
            return stop_squad(image, "missing_confirmation");
        }
        if (!ctrler()->click(rect)) {
            return false;
        }
        m_config->set_squad(std::move(squad));
        return true;
    }
    ProcessTask(*this, { "SwipeToTheLeft" }).run();
    return false;
}

bool asst::RoguelikeCustomStartTaskPlugin::hijack_reward()
{
    const auto& list = get_select_list();
    if (list.empty()) {
        // 执行默认选择顺序
        ProcessTask(*this, { m_config->get_theme() + "@Roguelike@LastReward-Strategy" }).run();
        return true;
    }

    // 处理选择顺序
    PipelineAnalyzer analyzer(ctrler()->get_image());
    analyzer.set_tasks(list);
    if (auto ret = analyzer.analyze(); !ret) {
        // 未获取到期望物品，设置烧水flag，重开
        m_config->set_run_for_collectible(true);
        m_control_ptr->exit_then_stop(true);
    }
    else if (m_config->get_start_with_elite_two() || m_config->get_first_floor_foldartal()) {
        // 之后还要凹开局精二或第一层密文板，不停止任务，继续探索
        ctrler()->click(ret->rect);
        sleep(Config.get_options().task_delay);
    }
    else {
        m_control_ptr->exit_then_stop(false);
        m_task_ptr->set_enable(false);
    }

    return true;
}

bool asst::RoguelikeCustomStartTaskPlugin::hijack_roles()
{
    constexpr size_t SwipeTimes = 7;
    const std::string& required_role = m_config->get_start_roles();

    for (size_t i = 0; i != SwipeTimes; ++i) {
        if (need_exit()) {
            return false;
        }

        auto image = ctrler()->get_image();
        OCRer analyzer(image);
        analyzer.set_task_info("RoguelikeCustom-HijackRoles");
        analyzer.set_required({ required_role });

        if (analyzer.analyze()) {
            const auto& rect = analyzer.get_result().front().rect;
            ctrler()->click(rect);
            return true;
        }

        ProcessTask(*this, { "Roguelike@SquadSlowlySwipeToTheRight" }).run();
        sleep(Task.get("RoguelikeCustom-HijackRoles")->post_delay);
    }

    ProcessTask(*this, { "SwipeToTheLeft" }).run();
    return false;
}

bool asst::RoguelikeCustomStartTaskPlugin::hijack_core_char()
{
    static const std::unordered_map<battle::Role, std::string> RoleOcrNameMap = {
        { battle::Role::Caster, "术师" }, { battle::Role::Medic, "医疗" },   { battle::Role::Pioneer, "先锋" },
        { battle::Role::Sniper, "狙击" }, { battle::Role::Special, "特种" }, { battle::Role::Support, "辅助" },
        { battle::Role::Tank, "重装" },   { battle::Role::Warrior, "近卫" }
    };
    // 开局免费招募的干员职业必定互异，每次招募前按当前顺位干员的职业重新选 tab；
    // 顺位已耗尽或局内招募时不会进入本函数（verify 的启用条件已排除）
    const RoguelikeStartOper* start_oper = m_config->get_current_start_oper();
    const std::string& char_name = start_oper->name;
    const auto& role = BattleData.get_first_role(char_name);
    auto role_iter = RoleOcrNameMap.find(role);
    if (role_iter == RoleOcrNameMap.cend()) {
        Log.error("Unknown role", char_name, static_cast<int>(role));
        return false;
    }
    // select role
    const std::string& role_ocr_name = role_iter->second;
    Log.info("role", role_ocr_name);
    auto image = ctrler()->get_image();
    OCRer analyzer(image);
    analyzer.set_task_info("RoguelikeCustom-HijackCoChar");
    analyzer.set_required({ role_ocr_name });
    if (!analyzer.analyze()) {
        return false;
    }
    for (int retry = 0; retry < 3; ++retry) {
        const auto& role_rect = analyzer.get_result().front().rect;
        ctrler()->click(role_rect);
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->pre_delay);

        ProcessTask check(
            *this,
            { m_config->get_theme() + "@Roguelike@ChooseOperFlag",
              m_config->get_theme() + "@Roguelike@RecruitCloseGuide" });
        check.set_times_limit("Roguelike@ChooseOperFlag", 0);
        check.set_retry_times(0);
        if (check.run()) {
            return true; // 进入选择干员界面
        }
    }
    return false; // 进入选择干员界面失败
}

std::vector<std::string> asst::RoguelikeCustomStartTaskPlugin::get_select_list() const
{
    if (m_config->get_mode() != RoguelikeMode::Collectible ||
        m_config->get_run_for_collectible() /* 正在烧水，使用默认策略 */ ||
        m_config->get_only_start_with_elite_two() /* 只凹精二没有奖励，但第一次开时可能有之前的奖励 */) {
        return {};
    }

    std::vector<std::string> list;
    if (m_start_select.hot_water) {
        list.emplace_back(m_config->get_theme() + "@Roguelike@LastReward"); // 热水壶
    }
    if (m_start_select.shield) {
        list.emplace_back(m_config->get_theme() + "@Roguelike@LastReward2"); // 盾；傀影没盾，是生命
    }
    if (m_start_select.ingot) {
        list.emplace_back(m_config->get_theme() + "@Roguelike@LastReward3"); // 源石锭
    }
    if (m_start_select.hope) {
        list.emplace_back(m_config->get_theme() + "@Roguelike@LastReward4"); // 希望
    }

    if (m_start_select.random) {
        list.emplace_back(m_config->get_theme() + "@Roguelike@LastRewardRand"); // 随机奖励
    }
    if (m_config->get_theme() == RoguelikeTheme::Mizuki) {
        if (m_start_select.key) {
            list.emplace_back("Mizuki@Roguelike@LastReward5"); // 钥匙
        }
        if (m_start_select.dice) {
            list.emplace_back("Mizuki@Roguelike@LastReward6"); // 骰子
        }
    }
    else if (m_config->get_theme() == RoguelikeTheme::Sarkaz && m_start_select.ideas) {
        list.emplace_back("Sarkaz@Roguelike@LastReward5"); // 构想
    }
    else if (m_config->get_theme() == RoguelikeTheme::JieGarden && m_start_select.ticket) {
        list.emplace_back("JieGarden@Roguelike@LastReward5"); // 票券
    }

    return list;
}
