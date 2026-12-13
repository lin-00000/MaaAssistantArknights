#include "RoguelikeRecruitTaskPlugin.h"

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Task/ProcessTask.h"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/OCRer.h"
#include "Vision/Roguelike/RoguelikeRecruitImageAnalyzer.h"
#include "Vision/Roguelike/RoguelikeRecruitSupportAnalyzer.h"

using namespace asst::battle::roguelike;

namespace
{
bool recruit_page_visible(const cv::Mat& image)
{
    if (image.empty()) {
        return false;
    }
    asst::Matcher flag(image);
    flag.set_task_info("JieGarden@Roguelike@ChooseOperFlag");
    return flag.analyze().has_value();
}

// Match the column immediately left of the target in the original view. A projected
// position authorizes one scroll only. A click always requires a fresh OCR result.
using Cards = std::vector<Recruitment>;

const Recruitment* unique_card(const Cards& cards, const std::string& name)
{
    const Recruitment* found = nullptr;
    for (const auto& card : cards) {
        if (card.name == name) {
            if (found) {
                return nullptr;
            }
            found = &card;
        }
    }
    return found;
}

bool same_card(const Recruitment& a, const Recruitment& b)
{
    return a.name == b.name && a.elite == b.elite && a.level == b.level && std::abs(a.rect.y - b.rect.y) <= 4;
}

std::optional<int> left_column_shift(const Cards& original, const Cards& current, const Recruitment& target,
                                     const Cards* overlap = nullptr)
{
    std::optional<int> dx;
    std::optional<int> first_y;
    bool different_rows = false;
    for (const auto& card : original) {
        if (std::abs(target.rect.x - card.rect.x - 390) > 10) {
            continue;
        }
        if (overlap && !unique_card(*overlap, card.name)) {
            continue;
        }
        const auto* now = unique_card(current, card.name);
        if (!now) {
            if (std::ranges::any_of(current, [&](const auto& c) { return c.name == card.name; })) {
                return std::nullopt;
            }
            continue;
        }
        const int delta = now->rect.x - card.rect.x;
        if (!unique_card(original, card.name) || !same_card(card, *now) || (dx && std::abs(delta - *dx) > 6)) {
            return std::nullopt;
        }
        dx = delta;
        if (!first_y) {
            first_y = card.rect.y;
        }
        else if (std::abs(card.rect.y - *first_y) >= 100) {
            different_rows = true;
        }
    }
    return different_rows ? dx : std::nullopt;
}
}

bool asst::RoguelikeRecruitTaskPlugin::same_recruit_page(const cv::Mat& before, const cv::Mat& current)
{
    if (!recruit_page_visible(before) || !recruit_page_visible(current) || before.size() != current.size()) {
        return false;
    }
    auto cards = [](const cv::Mat& frame) {
        std::vector<std::tuple<std::string, int, int, int, int, std::optional<int>>> rows;
        RoguelikeRecruitImageAnalyzer analyzer(frame);
        if (analyzer.analyze()) {
            for (const auto& card : analyzer.get_result()) {
                const auto& flag = card.flag_rect;
                rows.emplace_back(
                    card.name,
                    card.elite,
                    card.level,
                    flag.x,
                    flag.y,
                    sidecar_number(frame, flag.move({ 39, -4, 36, 24 })));
            }
        }
        return rows;
    };
    const auto original = cards(before);
    if (original != cards(current)) {
        return false;
    }
    // At the end of a multi-page list the remaining cards can all be unaffordable.
    // With no readable identities, bind that view to the original card artwork.
    if (original.empty()) {
        const cv::Rect area(395, 75, 875, 545);
        if (before.cols < area.br().x || before.rows < area.br().y ||
            cv::norm(before(area), current(area), cv::NORM_L1) > 2.0 * area.area() * before.channels()) {
            return false;
        }
    }
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::settle_recruit_scroll(cv::Mat& image)
{
    // Inertia can move the last column after the normal swipe delay. Observe the list
    // before reading cards. Never rebase the page signature after sending a decision.
    const cv::Rect list(395, 75, 875, 545);
    if (image.cols < list.br().x || image.rows < list.br().y || !recruit_page_visible(image)) {
        return false;
    }
    // Fast PC capture can exhaust five samples while a normal swipe is still decelerating.
    // Bound each settling interval by elapsed time, independently of the decision deadline.
    using Clock = std::chrono::steady_clock;
    const auto settle_by = Clock::now() + std::chrono::seconds(3);
    while (!need_exit() && Clock::now() < settle_by) {
        sleep(120);
        if (need_exit() || Clock::now() >= settle_by) {
            return false;
        }
        auto next = ctrler()->get_image();
        if (need_exit() || next.size() != image.size() || next.type() != image.type() || !recruit_page_visible(next)) {
            return false;
        }
        const auto previous = image(list);
        const auto current = next(list);
        if (cv::norm(previous, current, cv::NORM_L1) <= 2.0 * list.area() * image.channels()) {
            if (need_exit() || Clock::now() >= settle_by) {
                return false;
            }
            image = std::move(next);
            return true;
        }

        // Only follow horizontal motion of the same artwork within half a column.
        constexpr int margin = 195;
        const cv::Rect strip(margin, 0, list.width - 2 * margin, list.height);
        cv::Mat scores;
        cv::matchTemplate(current, previous(strip), scores, cv::TM_CCOEFF_NORMED);
        double score = 0;
        cv::Point match;
        cv::minMaxLoc(scores, nullptr, &score, nullptr, &match);
        if (!(score >= 0.95) || match.x == margin) {
            return false;
        }
        LogTrace << "Recruit list still moving" << match.x - margin << score;
        image = std::move(next);
    }
    return false;
}

bool asst::RoguelikeRecruitTaskPlugin::stop_changed_recruit()
{
    LogWarn << "Recruitment offer changed or could not be confirmed; stopping before further input";
    save_img(utils::path("debug") / utils::path("roguelike") / utils::path("recruit_changed"));
    auto info = basic_info_with_what("RoguelikeRecruitmentStopped");
    info["details"]["reason"] = "offer_unconfirmed";
    callback(AsstMsg::SubTaskExtraInfo, info);
    m_task_ptr->set_enable(false);
    // The containing task is held. Reporting completion here prevents plugin-level retries from sending stale input.
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (msg != AsstMsg::SubTaskCompleted || details.get("subtask", std::string()) != "ProcessTask") {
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
    if (task_view.ends_with("Roguelike@StartExplore")) {
        m_initail_recruit = true;
    }
    if (task_view.ends_with("Roguelike@EnterAfterRecruit")) {
        m_initail_recruit = false;
    }
    if (task_view.ends_with("Roguelike@ChooseOper")) {
        return true;
    }
    else {
        return false;
    }
}

bool asst::RoguelikeRecruitTaskPlugin::load_params(const json::value& params)
{
    m_resume_check.reset();
    if (const auto guard = params.find("sidecar_resume_recruit")) {
        m_resume_check = ResumeCheck {
            guard->get("name", std::string()),
            guard->get("elite", -1),
            guard->get("level", -1),
            guard->get("hope_cost", -1),
            guard->get("hope", -1),
            params.get("starts_count", -1),
        };
    }
    m_blackflow_strategy = params.get("blackflow_strategy", std::string());
    return true;
}

std::unordered_set<std::string> asst::RoguelikeRecruitTaskPlugin::calculate_condition_oper(
    const RecruitPriorityOffset& condition,
    const std::unordered_map<std::string, RoguelikeOper>& chars_map)
{
    std::unordered_set<std::string> opers; // 符合这个策略组的干员
    for (const auto& [oper_name, oper_level] : chars_map) {
        if (condition.opers.contains(oper_name)) {
            opers.insert(oper_name);
        }
    }
    return opers;
}

bool asst::RoguelikeRecruitTaskPlugin::_run()
{
    LogTraceFunction;

    ++m_recruit_count;

    auto& theme = m_config->get_theme();
    auto mode = m_config->get_mode();
    auto& squad = m_config->get_squad();
    auto difficulty = m_config->get_difficulty();

    const auto* resume = m_resume_check && m_recruit_count == 1 ? &*m_resume_check : nullptr;
    if (resume && (theme != RoguelikeTheme::JieGarden || mode != RoguelikeMode::Exp || m_initail_recruit ||
                   !m_config->sidecar.enabled() || !m_config->sidecar.macro_active() || resume->starts != 0 ||
                   resume->name.empty() ||
                   resume->elite < 0 || resume->elite > 2 || resume->level <= 0 || resume->cost < 0 ||
                   resume->hope < resume->cost || m_config->monthly_squad_promotion_target())) {
        return stop_changed_recruit();
    }

    if (theme == RoguelikeTheme::Sarkaz && mode == RoguelikeMode::Investment) {
        if (squad == "点刺成锭分队") {
            ProcessTask(*this, { "Sarkaz@RoguelikeRecruit-GiveUp" }).run();
            return true;
        }
        if (squad == "蓝图测绘分队" && m_recruit_count > 1) {
            lazy_recruit();
            return true;
        }
    }

    // 精二机械师保证了结构性原理，整局都不必打架，多招干员只会拖慢开局。刷等级指定了结局策略就不飞，照常招募；
    // 刷开局只看准备局，目标局按自己的开局配置招募。
    if (theme == RoguelikeTheme::BlackFlow && m_initail_recruit && m_recruit_count > 1 &&
        ((mode == RoguelikeMode::Exp && m_blackflow_strategy.empty()) || mode == RoguelikeMode::Investment ||
         (mode == RoguelikeMode::BlackFlowStartRun && m_config->get_run_for_collectible())) &&
        m_config->get_core_char() == "机械师" && (squad == "特勤分队" || squad == "堡垒战术分队") &&
        (m_config->get_start_roles() == "稳扎稳打" || m_config->get_start_roles() == "坚不可摧")) {
        ProcessTask(*this, { "BlackFlow@RoguelikeRecruit-GiveUp" }).run();
        return true;
    }

    // 时光之末的特殊用法
    if (theme == RoguelikeTheme::JieGarden && squad == "指挥分队" && difficulty >= 3) {
        if (mode == RoguelikeMode::Investment ||
            (mode == RoguelikeMode::Collectible && m_config->get_run_for_collectible())) {
            if (m_config->get_skip_recruit_in_fast_pass()) {
                ProcessTask(*this, { "JieGarden@RoguelikeRecruit-GiveUp" }).run();
                return true;
            }
        }
    }

    // 刷常乐节点保存路上招募券
    // 只在非开局招募时保存招募券
    if (theme == RoguelikeTheme::JieGarden && mode == RoguelikeMode::FindPlaytime && !m_initail_recruit) {
        bool ret = ProcessTask(*this, { "JieGarden@Roguelike@ReserveRecruitmentVoucher" }).run();
        if (ret) {
            // 判断当前界面是否存在尚未消失的确认招募按钮，等待其消失
            Matcher analyzer;
            analyzer.set_task_info("JieGarden@Roguelike@ChooseOperConfirm");
            for (int i = 0; i < 5; ++i) {
                analyzer.set_image(ctrler()->get_image());
                if (analyzer.analyze().has_value()) {
                    Log.info(__FUNCTION__, "| Waiting for confirm button to disappear...");
                    sleep(200);
                }
                else {
                    return true;
                }
            }
            // 没有消失的话就继续招募流程
            Log.warn(__FUNCTION__, "| Confirm button did not disappear in time, continue recruitment process.");
        }
    }

    if (m_initail_recruit) {
        // 开局指定招募：顺位无论成败都消耗，本次没招到则落入下方默认优先级遍历
        const RoguelikeStartOper* start_oper = m_config->get_current_start_oper();
        if (start_oper != nullptr) {
            const int max_refresh = Task.get("RoguelikeRefreshSupportBtnOcr")->special_params.front();
            const bool recruited = start_oper->use_support ? recruit_support_char(start_oper->name, max_refresh)
                                                           : recruit_own_char(start_oper->name);
            m_config->advance_start_oper_index();
            if (recruited) {
                m_starts_complete = true;
                return true;
            }
        }
    }

    bool team_full_without_rookie = m_config->status().team_full_without_rookie;
    // Log.info("team_full_without_rookie", team_full_without_rookie);

    // 编队信息 (已有角色)
    const auto& chars_map = m_config->status().opers;

    // 月度干员随队入场，第一张券可能早于编队识别。确认精二前都要为晋升留希望。
    const std::optional<std::string> monthly_promotion_target = m_config->monthly_squad_promotion_target();
    const bool reserve_hope_for_monthly = monthly_promotion_target.has_value();
    if (reserve_hope_for_monthly) {
        LogInfo << __FUNCTION__ << "reserve hope for monthly squad operator:" << *monthly_promotion_target;
    }

    if (!m_starts_complete) {
        for (const auto& oper : chars_map) {
            auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper.first);
            if (recruit_info.is_start) {
                m_starts_complete = true;
            }
        }
    }

    if (!m_team_complete) {
        bool complete = true;
        int complete_count = 0;
        const auto& team_complete_condition = RoguelikeRecruit.get_team_complete_info(m_config->get_theme());
        for (const auto& condition : team_complete_condition) { // 每个完备度的策略组
            std::unordered_set<std::string> opers =
                calculate_condition_oper(condition, chars_map); // 符合这个策略组的干员

            complete_count += int(opers.size());
            if (int(opers.size()) < condition.threshold) {
                complete = false;
            }

            Log.trace("__FUNCTION__", "groups:", condition.groups);
            Log.trace("__FUNCTION__", "opers:", opers);
        }
        m_team_complete = complete;
        if (complete_count <= RoguelikeRecruit.get_team_complete_require(m_config->get_theme()) / 2 &&
            m_recruit_count >= 10) {
            // 如果第10次招募还没拿到半队key干员，说明账号阵容不齐，放开招募限制，有啥用啥吧
            m_team_complete = true;
        }
        Log.trace("__FUNCTION__", "complete_count:", complete_count, "m_team_complete:", m_team_complete);
    }

    if (m_recruit_count >= 3 && !m_starts_complete) {
        // 如果第3次招募还没拿到start干员，说明账号练度低且阵容不齐，放开招募限制，有啥用啥吧
        m_starts_complete = true;
        m_team_complete = true;
    }

    // 候选干员
    std::vector<RoguelikeRecruitInfo> recruit_list;
    const bool guarded = theme == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active();
    ScannedCards scanned_cards;
    bool scan_ended_on_unreadable_cards = false;

    // 干员名字的识别位置
    std::unordered_map<std::string, Rect> last_oper_rects;

    int SwipeTimes = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    int i = 0;
    std::unordered_set<std::string> pre_oper_names;

    // 开始识别前先往前翻两页，是方舟的bug，有可能进招募界面时不是从最左边开始
    swipe_to_the_left_of_operlist();

    bool temp_recruit_exist = false; // 检测是否存在临时招募
    auto image = ctrler()->get_image();
    Matcher temp_recruit_analyzer(image);
    temp_recruit_analyzer.set_task_info("Roguelike@TempRecruitFlag");
    temp_recruit_exist = temp_recruit_analyzer.analyze().has_value();
    Log.trace(__FUNCTION__, "temp_recruit_exist", temp_recruit_exist);

    // 翻页找出所有候选干员
    for (; i != SwipeTimes; ++i) {
        if (need_exit()) {
            return false;
        }
        image = ctrler()->get_image();
        if (guarded && i > 0 && !settle_recruit_scroll(image)) {
            return stop_changed_recruit();
        }
        RoguelikeRecruitImageAnalyzer analyzer(image);
        if (!analyzer.analyze()) {
            Log.trace(__FUNCTION__, "| Page", i, "recruit list analyse failed");
            // 还没滑动就识别失败，通常是招募界面为空，视为招募成功并退出
            if (resume) {
                return stop_changed_recruit();
            }
            if (i == 0 && !reserve_hope_for_monthly) {
                return true;
            }
            // 已经滑动过，识别失败可能是干员不可选
            scan_ended_on_unreadable_cards = true;
            break;
        }

        std::unordered_set<std::string> oper_names;
        const auto& oper_list = analyzer.get_result();
        if (guarded) {
            scanned_cards.views.emplace_back(oper_list);
            for (const auto& card : oper_list) {
                scanned_cards.identities.emplace(card.name, card.elite, card.level);
            }
        }
        if (reserve_hope_for_monthly) {
            const auto promotion = std::ranges::find_if(oper_list, [&](const auto& oper) {
                return oper.name == *monthly_promotion_target && oper.elite == 2;
            });
            if (promotion != oper_list.end()) {
                LogInfo << __FUNCTION__ << "promote monthly squad operator:" << promotion->name;
                select_oper(*promotion);
                return true;
            }
        }
        bool stop_swipe = false;
        const auto& owned_collection = m_config->status().collections;

        int max_oper_x = 0;
        for (const auto& oper_info : oper_list) {
            oper_names.emplace(oper_info.name);

            max_oper_x = std::max(max_oper_x, oper_info.rect.x);
            // 查询上次识别位置
            const auto& rect_it = last_oper_rects.find(oper_info.name);
            if (rect_it == last_oper_rects.cend()) {
                last_oper_rects.emplace(oper_info.name, oper_info.rect);
            }
            else {
                const auto x_offset = abs(rect_it->second.x - oper_info.rect.x);
                const auto y_offset = abs(rect_it->second.y - oper_info.rect.y);

                // 偏移低于阈值，代表划动没有效果，已经到达屏幕最右侧
                if (x_offset < 20 && y_offset < 5) {
                    stop_swipe = true;
                    Log.trace(
                        __FUNCTION__,
                        "| Page",
                        i,
                        "oper",
                        oper_info.name,
                        "last rect:",
                        rect_it->second.to_string(),
                        "current rect:",
                        oper_info.rect.to_string(),
                        " - stop swiping");
                    break;
                }

                rect_it->second = oper_info.rect;
            }

            // 查询招募配置
            const auto& recruit_info = RoguelikeRecruit.get_oper_info(m_config->get_theme(), oper_info.name);
            int priority = 0;

            // 查询编队是否已持有该干员
            if (const auto& char_opt = chars_map.find(oper_info.name); char_opt != chars_map.end()) {
                // 干员已在编队中，又出现在招募列表，只有待晋升和预备干员两种情况
                if (recruit_info.is_alternate) {
                    // 预备干员可以重复招募，但是最好不要重复招募预备干员占用编队位置
                    priority = recruit_info.recruit_priority_when_team_full;
                }
                else {
                    // 干员待晋升
                    priority = team_full_without_rookie ? recruit_info.promote_priority_when_team_full
                                                        : recruit_info.promote_priority;
                    if (temp_recruit_exist) { // 临时招募干员的进阶优先级略微提高
                        priority += 150;
                        temp_recruit_exist = false;
                    }
                    if (oper_info.elite < 2) { // 若未精二，则晋升无意义
                        priority = 0;
                    }
                }
            }
            else {
                // 干员待招募，检查练度
                if (oper_info.elite == 2) {
                    // TODO: 招募时已精二 (随机提升或对应分队) => promoted_priority
                    priority = team_full_without_rookie ? recruit_info.recruit_priority_when_team_full +
                                                              recruit_info.promote_priority_when_team_full
                                                        : recruit_info.recruit_priority + recruit_info.promote_priority;
                }
                else if (oper_info.elite == 1 && (oper_info.level >= 55 || oper_info.level == 0)) {
                    // 精一55级以上
                    // 等级是 0 一般是识别错了，多发生于外服，一般都是一错全错，先凑合着招一个吧，比不招人强 orz
                    priority = team_full_without_rookie ? recruit_info.recruit_priority_when_team_full
                                                        : recruit_info.recruit_priority;
                }
                else {
                    // 精一55级以下，默认不招募
                    Log.trace(
                        __FUNCTION__,
                        "| Ignored low level oper:",
                        oper_info.name,
                        oper_info.elite,
                        oper_info.level);

                    // REFACTOR ME: 不招募情况没有对 oper_list 进行处理
                    // 若遇到 offset ，最终 priority 可能为正，会导致练度不够也招募 @Daydreamer114 @Saratoga-Official
                    priority -= 114'514;
                }

                if (temp_recruit_exist && !oper_info.name.starts_with("预备干员")) {
                    // 临时招募干员具有极高抓取优先级，但是在编队时会占用前面的位置
                    priority += 600;
                    temp_recruit_exist = false;
                }

                if (!recruit_info.is_alternate) {
                    for (const auto& priority_offset : recruit_info.recruit_priority_offsets) {
                        std::unordered_set<std::string> opers = // 符合这个策略组的干员
                            calculate_condition_oper(priority_offset, chars_map);
                        if (priority_offset.is_less) {
                            if (int(opers.size()) <= priority_offset.threshold) {
                                priority += priority_offset.offset;
                            }
                        }
                        else {
                            if (int(opers.size()) >= priority_offset.threshold) {
                                priority += priority_offset.offset;
                            }
                        }
                    }
                    for (const auto& priority_offset : recruit_info.collection_priority_offsets) {
                        auto iter =
                            std::find(owned_collection.begin(), owned_collection.end(), priority_offset.collection);
                        if (iter != owned_collection.end()) {
                            priority += priority_offset.offset;
                        }
                    }
                    if (!m_starts_complete) {
                        if (!recruit_info.is_start) {
                            priority -= 1000;
                        }
                    }
                    else if (!m_team_complete) {
                        if (!recruit_info.is_key) {
                            priority -= 1000;
                        }
                    }
                }
            }

            if (reserve_hope_for_monthly && !is_zero_hope_recruit(oper_info.name)) {
                continue;
            }

            // 优先级为0，可能练度不够被忽略
            if (priority <= 0) {
                continue;
            }

            // 添加到候选名单
            auto existing_it = std::ranges::find_if(recruit_list, [&](const RoguelikeRecruitInfo& pri) -> bool {
                return pri.name == recruit_info.name;
            });
            if (existing_it == recruit_list.cend()) {
                RoguelikeRecruitInfo info;
                info.name = recruit_info.name;
                info.priority = priority;
                info.is_alternate = recruit_info.is_alternate;
                info.page_index = i;
                if (m_config->sidecar.enabled() && theme == RoguelikeTheme::JieGarden) {
                    info.hope_cost = sidecar_number(image, oper_info.flag_rect.move({ 39, -4, 36, 24 }));
                }
                recruit_list.emplace_back(info);
            }
            Log.info(__FUNCTION__, "| Operator", recruit_info.name, "priority:", priority);
        }

        Log.info(__FUNCTION__, "| Page", i, "oper list:", oper_names);

        // Keep the screen on the last observed page while the guarded decision is pending.
        if (stop_swipe || (guarded && i + 1 == SwipeTimes)) {
            break;
        }

        // 每列4个干员，未滑动时可以显示2列，滑动后至少可以显示1列
        const size_t oper_count = oper_list.size();
        if ((i == 0 && oper_count < 8) || (oper_count != 4 && oper_count != 8)) {
            Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- stop swiping");
            break;
        }
        if (pre_oper_names == oper_names) {
            Log.trace(__FUNCTION__, "| Oper list not changed, stop swiping");
            break;
        }
        pre_oper_names = std::move(oper_names);

        // 向右滑动
        Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- continue swiping");
        slowly_swipe(false, max_oper_x - 200);
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }

    bool recruited = false;
    auto recruit_oper = [&](const battle::roguelike::Recruitment& info) {
        select_oper(info);
        recruited = true;
    };

    // 没有候选干员，进入后备逻辑
    if (recruit_list.empty()) {
        if (resume) {
            return stop_changed_recruit();
        }
        Log.trace(__FUNCTION__, "| No oper in recruit list.");
        if (reserve_hope_for_monthly) {
            return true; // 本券没有可选目标，放弃招募，保留晋升希望。
        }

        // 如果划动过，先划回最左边
        if (i != 0) {
            swipe_to_the_left_of_operlist(i + 1);
        }

        image = ctrler()->get_image();
        RoguelikeRecruitImageAnalyzer analyzer(image);
        if (!analyzer.analyze()) {
            Log.error(__FUNCTION__, "| Random recruitment analyse failed");
            return false;
        }

        const auto& oper_list = analyzer.get_result();

        // 可能有临时招募的精二的，不要白不要
        for (const auto& info : oper_list) {
            if (info.elite != 2) {
                continue;
            }
            Log.trace(__FUNCTION__, "| Choose temporary recruitment elite 2:", info.name, info.elite, info.level);
            recruit_oper(info);
            return true;
        }

        //// 仍然没选，随便选个精一 50 以上的
        // for (const auto& info : oper_list) {
        //     if (info.elite == 0 || (info.elite == 1 && info.level < 50)) {
        //         continue;
        //     }
        //     Log.trace(__FUNCTION__, "| Choose random elite 1:", info.name, info.elite, info.level);
        //     recruit_oper(info);
        //     return true;
        // }

        Log.trace(__FUNCTION__, "| Did not choose oper");
        return true;
    }

    // 选择优先级最高的干员
    auto selected_oper =
        std::ranges::max_element(recruit_list, std::less {}, std::mem_fn(&RoguelikeRecruitInfo::priority));
    if (selected_oper == recruit_list.cend()) {
        Log.trace(__FUNCTION__, "| No opers in recruit list.");
        return false;
    }

    SidecarClient::MacroDecision decision;
    m_clicked_name.clear();
    m_click_sent = false;
    const auto native_slot = static_cast<size_t>(selected_oper - recruit_list.begin());
    const auto record_recruit = [&](bool ok) {
        if (decision.report) {
            if (m_clicked_name.empty()) {
                decision.execution(std::nullopt, false, std::nullopt, "no_card_clicked");
            }
            else {
                const auto index = decision.candidate && recruit_list[*decision.candidate].name == m_clicked_name
                                       ? *decision.candidate
                                       : native_slot;
                const auto actual = recruit_list[index].name == m_clicked_name ? std::optional(index) : std::nullopt;
                if (m_click_sent && actual != native_slot) {
                    m_config->status().observed.require_verified_panel = true;
                }
                m_config->sidecar.follow_click(decision, "recruit", actual, m_click_sent);
            }
        }
        return ok;
    };
    if (m_config->sidecar.enabled()) {
        std::vector<SidecarClient::Candidate> candidates;
        for (size_t index = 0; index < recruit_list.size(); ++index) {
            candidates.push_back(
                { index, recruit_list[index].name, theme == RoguelikeTheme::JieGarden, recruit_list[index].hope_cost });
        }
        auto state = sidecar_state(image, true);
        const int original_hope = state.get("hud", "hope", -1);
        decision = m_config->sidecar.decide_macro(
            "recruit",
            std::move(candidates),
            selected_oper - recruit_list.begin(),
            std::move(state));
        const auto choice = decision.candidate;
        if (guarded) {
            const auto current = ctrler()->get_image();
            if (!same_recruit_page(image, current) ||
                sidecar_state(current, true).get("hud", "hope", -1) != original_hope) {
                decision.execution(std::nullopt, false, std::nullopt, "page_or_hope_changed");
                return stop_changed_recruit();
            }
            scanned_cards.hope = original_hope;
            if (resume) {
                const auto& identities = scanned_cards.identities;
                const auto count = std::ranges::count_if(identities, [&](const auto& id) {
                    return std::get<0>(id) == resume->name;
                });
                if (!choice || *choice != native_slot || selected_oper->name != resume->name ||
                    selected_oper->hope_cost != resume->cost || original_hope != resume->hope ||
                    count != 1 || !identities.contains({ resume->name, resume->elite, resume->level })) {
                    decision.execution(std::nullopt, false, std::nullopt, "resume_target_mismatch");
                    return stop_changed_recruit();
                }
                LogInfo << "Recruit resume verified native" << resume->name;
            }
            if (!choice) {
                Matcher give_up(current);
                give_up.set_task_info("JieGarden@RoguelikeRecruit-GiveUp");
                const auto button = give_up.analyze();
                if (!button || need_exit()) {
                    decision.execution(std::nullopt, false, std::nullopt, "give_up_unavailable");
                    return stop_changed_recruit();
                }
                if (!ctrler()->click(button->rect)) {
                    decision.execution(std::nullopt, std::nullopt, std::nullopt, "delivery_unknown");
                    return stop_changed_recruit();
                }
                decision.execution(std::nullopt, true, std::nullopt, "give_up_requested");
                return true;
            }
            if (decision.expired() && (!selected_oper->hope_cost ||
                                       (*selected_oper->hope_cost > 0 && *selected_oper->hope_cost > original_hope))) {
                decision.execution(std::nullopt, false, std::nullopt, "expired_no_safe_native");
                return stop_changed_recruit();
            }
            // Resume from the end of the scanned list, checking every view before moving left.
            // The old batch of quick swipes had no intervening observation.
            if (scan_ended_on_unreadable_cards && !need_exit()) {
                if (!slowly_swipe(true, 500, false, true)) {
                    decision.execution(std::nullopt, false, std::nullopt, "return_swipe_failed");
                    return stop_changed_recruit();
                }
                sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
            }
            const auto& target = recruit_list[*choice];
            const RecruitOverride proposal { *selected_oper, decision.apply_by };
            return record_recruit(recruit_appointed_char(
                target.name,
                true,
                target.hope_cost,
                &scanned_cards,
                target.name == selected_oper->name ? nullptr : &proposal,
                false,
                target.page_index == 0 && i >= 2));
        }
        if (!choice) {
            // ChooseOper normally continues to the confirm button; explicitly open the native give-up dialog.
            const bool requested = ProcessTask(*this, { theme + "@RoguelikeRecruit-GiveUp" }).run();
            decision.execution(
                std::nullopt,
                requested ? std::optional(true) : std::nullopt,
                std::nullopt,
                "give_up_requested");
            if (!requested) {
                LogWarn << "Sidecar recruit skip: give-up button unavailable";
            }
            return true;
        }
        selected_oper = recruit_list.begin() + *choice;
    }
    std::string char_name = selected_oper->name;
    Log.trace(
        __FUNCTION__,
        "| Top priority oper:",
        char_name,
        selected_oper->priority,
        "page",
        selected_oper->page_index,
        "/",
        i);

    // 滑动方向
    // 页码大于一半: 从右往左划动
    // 页码小于一半: 划回最左边再往右
    bool is_rtl = false;

    // 如果划动过，判断目标角色离哪个方向更近
    if (i != 0) {
        is_rtl = (selected_oper->page_index * 2) >= i;
        if (!is_rtl) {
            // 从左往右需要先划回最左边
            swipe_to_the_left_of_operlist(i + 1);
        }
    }

    return record_recruit(recruit_appointed_char(
        char_name,
        is_rtl,
        m_config->sidecar.macro_active() ? selected_oper->hope_cost : std::nullopt));
}

void asst::RoguelikeRecruitTaskPlugin::reset_in_run_variables()
{
    m_recruit_count = 0;
    m_starts_complete = false;
    m_team_complete = false;
    m_config->reset_start_oper_index();
}

bool asst::RoguelikeRecruitTaskPlugin::lazy_recruit()
{
    LogTraceFunction;

    ProcessTask(*this, { "RoguelikeRecruitLazyClick1" }).run();
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_appointed_char(
    const std::string& char_name,
    bool is_rtl,
    std::optional<int> expected_cost,
    const ScannedCards* scanned_cards,
    const RecruitOverride* proposal,
    bool reverse_on_miss,
    bool first_page_target)
{
    LogTraceFunction;
    const int scan_limit = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    // A return swipe can move only one column. Keep the same bound even on fast returns.
    const int max_views =
        scanned_cards ? std::max(scan_limit, static_cast<int>((scanned_cards->identities.size() + 3) / 4) + 1) : scan_limit;
    std::unordered_set<std::string> pre_oper_names;
    bool has_been_same = false;
    int i = 0;
    // 是否凹直升
    bool start_with_elite_two = m_config->get_start_with_elite_two();
    bool only_start_with_elite_two = m_config->get_only_start_with_elite_two();
    auto expired = [&] {
        return proposal && std::chrono::steady_clock::now() >= proposal->apply_by;
    };
    auto resume_native = [&] {
        const auto& native = proposal->native;
        if (!native.hope_cost) {
            return stop_changed_recruit();
        }
        LogInfo << "Recruitment override expired, locating native operator" << native.name;
        // The native card may already have passed while following the proposal. Search the confirmed
        // list in at most two bounded passes, checking its identity and cost again before selection.
        return recruit_appointed_char(native.name, is_rtl, native.hope_cost, scanned_cards, nullptr, true);
    };

    bool guarded_pc_return = false;
#ifdef _WIN32
    guarded_pc_return = scanned_cards && is_rtl && ctrler()->get_controller_type() == ControllerType::Win32 &&
                        ControlFeat::support(ctrler()->support_features(), ControlFeat::PRECISE_SWIPE);
#endif
    // Only the native return can correct an overshoot. Never add a second
    // traversal to an expired proposal's bounded fallback search.
    const Cards* original_view = nullptr;
    const Recruitment* original_target = nullptr;
    if (guarded_pc_return && !proposal && !reverse_on_miss && expected_cost && !first_page_target) {
        for (const auto& view : scanned_cards->views) {
            if (std::ranges::any_of(view, [&](const auto& c) { return c.name == char_name; })) {
                original_view = &view;
                original_target = unique_card(view, char_name);
                break;
            }
        }
    }
    Cards overshoot;
    for (; i != max_views; ++i) {
        if (need_exit()) {
            return false;
        }
        auto image = ctrler()->get_image();
        if (scanned_cards && (i == 0 ? !recruit_page_visible(image) : !settle_recruit_scroll(image))) {
            return stop_changed_recruit();
        }
        RoguelikeRecruitImageAnalyzer analyzer(image);

        int max_oper_x = 700;
        // 只处理识别成功的情况，失败(无任何结果)时继续滑动
        if (analyzer.analyze()) {
            const auto& chars = analyzer.get_result();
            if (scanned_cards) {
                for (const auto& card : chars) {
                    if (!scanned_cards->identities.contains({ card.name, card.elite, card.level })) {
                        LogWarn << "Recruit return outside scanned cards" << i << card.name << card.elite << card.level;
                        return stop_changed_recruit();
                    }
                }
            }
            max_oper_x = std::ranges::max(chars | std::views::transform([&](const auto& x) { return x.rect.x; }));
            auto it = std::ranges::find_if(chars, [&](const battle::roguelike::Recruitment& oper) -> bool {
                return oper.name == char_name;
            });

            std::unordered_set<std::string> oper_names;
            std::ranges::transform(
                chars,
                std::inserter(oper_names, oper_names.end()),
                std::mem_fn(&battle::roguelike::Recruitment::name));
            Log.info(__FUNCTION__, "| Oper list:", oper_names);

            if (m_resume_check && m_recruit_count == 1 && it != chars.cend() && !unique_card(chars, char_name)) {
                return stop_changed_recruit();
            }
            if (!overshoot.empty()) {
                const auto* found = unique_card(chars, char_name);
                const auto shift = left_column_shift(*original_view, chars, *original_target, &overshoot);
                if (!found || !same_card(*original_target, *found) || !shift ||
                    std::abs(found->rect.x - original_target->rect.x - *shift) > 6) {
                    LogWarn << "Recruit correction lost target or anchors";
                    return stop_changed_recruit();
                }
            }
            if (it != chars.cend()) {
                if (expected_cost) {
                    const auto current_cost = sidecar_number(image, it->flag_rect.move({ 39, -4, 36, 24 }));
                    const int hope = sidecar_state(image, true).get("hud", "hope", -1);
                    if (current_cost != expected_cost || (*expected_cost > 0 && *expected_cost > hope)) {
                        LogWarn << __FUNCTION__ << "Recruit cost or hope changed before selection" << char_name;
                        return scanned_cards ? stop_changed_recruit() : false;
                    }
                    if (!overshoot.empty() || (m_resume_check && m_recruit_count == 1)) {
                        const auto current = ctrler()->get_image();
                        if (!scanned_cards || hope < 0 || hope != scanned_cards->hope ||
                            !same_recruit_page(image, current) ||
                            sidecar_state(current, true).get("hud", "hope", -1) != hope || need_exit()) {
                            return stop_changed_recruit();
                        }
                    }
                }
                if (expired()) {
                    return resume_native();
                }
                // !get_run_for_collectible() 即当前没有在烧开水/水已经烧好了
                // 需要凹直升且，要么已经烧好了水，要么只需要凹直升不需要烧水
                // 凹直升只对第一位招募的干员生效
                if (start_with_elite_two && (!m_config->get_run_for_collectible() || only_start_with_elite_two) &&
                    m_recruit_count == 1) {
                    if (it->elite == 2) {
                        if (m_config->get_first_floor_foldartal()) {
                            select_oper(*it); // 放心选择精二，之后还要继续凹密文板
                        }
                        else {
                            m_task_ptr->set_enable(false); // 仅当之后没有东西要凹了才停止
                        }
                    }
                    else {
                        // 非只凹直升时，重新烧水
                        if (!only_start_with_elite_two) {
                            m_config->set_run_for_collectible(true);
                        }
                        m_control_ptr->exit_then_stop();
                    }
                }
                else {
                    select_oper(*it);
                    if (m_click_sent && (!overshoot.empty() || (m_resume_check && m_recruit_count == 1))) {
                        m_config->status().observed.require_verified_panel = true;
                    }
                }
                return true;
            }
            if (original_target && i > 0 && i + 1 < max_views) {
                const auto offset = left_column_shift(*original_view, chars, *original_target);
                // A one-column overshoot exposes the target's left neighbours on
                // the right. Do not turn around on mere lack of movement.
                if (offset && *offset >= 300 && *offset <= 480 && original_target->rect.x + *offset >= 1350) {
                    const auto current = ctrler()->get_image();
                    if (!same_recruit_page(image, current) || scanned_cards->hope < 0 ||
                        sidecar_state(current, true).get("hud", "hope", -1) != scanned_cards->hope ||
                        *expected_cost > scanned_cards->hope || need_exit()) {
                        return stop_changed_recruit();
                    }
                    LogTrace << "Guarded PC recruit correction" << *offset;
                    const Point start { 990, 280 };
                    const Point end { start.x - *offset, start.y };
                    if (!ctrler()->swipe(start, end, 550, SwipeExtraDirection::None, 1.5, 0.0) ||
                        !sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay)) {
                        return stop_changed_recruit();
                    }
                    overshoot = chars;
                    continue;
                }
            }
            if (pre_oper_names == oper_names) {
                if (has_been_same) {
                    Log.trace(__FUNCTION__, "| Oper list not changed for three times, stop swiping");
                    break;
                }
                else {
                    has_been_same = true;
                }
            }
            else {
                has_been_same = false;
                pre_oper_names = std::move(oper_names);
            }
        }
        else if (scanned_cards) {
            return stop_changed_recruit();
        }

        // 没识别到目标干员，可能不在这一页，继续划动
        if (expired()) {
            return resume_native();
        }
        if (scanned_cards && i + 1 == max_views) {
            break;
        }
        if (is_rtl) {
            // Only a known first-page target permits a longer stride towards the left boundary.
            // On a repeated view, change the drag origin without resetting the three-view stop.
            const bool alternate = guarded_pc_return && has_been_same;
            const int distance = guarded_pc_return && first_page_target ? 760 : 500;
            if (guarded_pc_return) {
                LogTrace << "Guarded PC recruit return" << distance << alternate;
            }
            if (!slowly_swipe(true, distance, alternate, scanned_cards != nullptr)) {
                return stop_changed_recruit();
            }
        }
        else {
            slowly_swipe(false, max_oper_x - 200);
        }
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }
    if (expired()) {
        return resume_native();
    }
    if (reverse_on_miss) {
        return recruit_appointed_char(char_name, !is_rtl, expected_cost, scanned_cards);
    }
    Log.info(__FUNCTION__, "| Cannot find oper `" + char_name + "`");
    if (scanned_cards) {
        return stop_changed_recruit();
    }
    swipe_to_the_left_of_operlist(i + 1);
    return false;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_support_char(const std::string& name, const int max_refresh)
{
    LogTraceFunction;

    // 判断是否存在“选择助战”按钮，存在则点击
    auto screen_choose = ctrler()->get_image();
    RoguelikeRecruitSupportAnalyzer analyzer_choose(screen_choose);
    analyzer_choose.set_mode(SupportAnalyzeMode::ChooseSupportBtn);
    if (!analyzer_choose.analyze()) { // 非开局招募，无助战按钮
        return false;
    }
    const auto& choose_btn_rect = analyzer_choose.get_result_choose_support();
    Log.info(__FUNCTION__, "| check choose support btn ", choose_btn_rect);
    ctrler()->click(choose_btn_rect);
    ProcessTask(*this, { "RoguelikeRecruitSupportEnterFlag" }).run(); // 等待页面加载

    // 识别所有干员，应该最多两页
    const int MaxPageCnt = 2;

    std::vector<RecruitSupportCharInfo> satisfied_chars;
    for (int retry = 0; retry <= max_refresh; ++retry) {
        for (int page = 0; page < MaxPageCnt; ++page) {
            auto screen_char = ctrler()->get_image();
            RoguelikeRecruitSupportAnalyzer analyzer_char(screen_char);
            analyzer_char.set_mode(SupportAnalyzeMode::AnalyzeChars);
            analyzer_char.set_required({ name });
            if (analyzer_char.analyze()) {
                auto& chars_page = analyzer_char.get_result_char();

                bool use_nonfriend_support = m_config->get_use_nonfriend_support();
                auto check_satisfy = [&use_nonfriend_support](const RecruitSupportCharInfo& chara) {
                    return chara.is_friend || use_nonfriend_support;
                };
                std::copy_if(
                    chars_page.begin(),
                    chars_page.end(),
                    std::inserter(satisfied_chars, std::begin(satisfied_chars)),
                    check_satisfy);

                if (satisfied_chars.size()) {
                    break;
                }
            }
            if (page != MaxPageCnt - 1) {
                ProcessTask(*this, { "RoguelikeSupportSwipeRight" }).run();
            }
        }
        if (satisfied_chars.size()) {
            break;
        }

        // 刷新助战
        if (retry >= max_refresh) {
            break;
        }
        auto screen_refresh = ctrler()->get_image();
        RoguelikeRecruitSupportAnalyzer analyzer_refresh(screen_refresh);
        analyzer_refresh.set_mode(SupportAnalyzeMode::RefreshSupportBtn);
        if (!analyzer_refresh.analyze()) {
            click_return_button();
            return false;
        }
        auto& refresh_info = analyzer_refresh.get_result_refresh();
        if (refresh_info.in_cooldown) {
            sleep(refresh_info.remain_secs * 1000);
        }
        ctrler()->click(refresh_info.rect);
        sleep(Task.get("RoguelikeRefreshSupportBtnOcr")->post_delay);
        ProcessTask(*this, { "RoguelikeSupportSwipeLeft" }).run();
    }
    if (satisfied_chars.empty()) {
        // 找不到需要的助战干员，返回正常招募逻辑
        Log.info(__FUNCTION__, "| can't find support char `", name, "`");
        click_return_button();
        return false;
    }

    // 点击干员并记录信息
    auto& satisfied_char = satisfied_chars.front();
    select_oper(satisfied_char.oper_info);

    sleep(500);

    // 确认选择
    ProcessTask(*this, { "Roguelike@RecruitSupportConfirm" }).set_retry_times(20).run();
    return true;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_own_char(const std::string& name)
{
    LogTraceFunction;

    return recruit_appointed_char(name);
}

bool asst::RoguelikeRecruitTaskPlugin::is_zero_hope_recruit(const std::string& name) const
{
    const battle::Role role = BattleData.get_first_role(name);
    const int rarity = BattleData.get_rarity(role, name);
    if (rarity == 4) {
        // 界园和萨卡兹的四星首次招募免费，已持有的四星再次出现在券上时需要消耗希望晋升。
        const auto& theme = m_config->get_theme();
        return (theme == RoguelikeTheme::JieGarden || theme == RoguelikeTheme::Sarkaz) &&
               !m_config->status().opers.contains(name);
    }
    return rarity > 0 && rarity <= 3;
}

void asst::RoguelikeRecruitTaskPlugin::select_oper(const battle::roguelike::Recruitment& oper)
{
    Log.info(__FUNCTION__, "| Choose oper:", oper.name, "( elite", oper.elite, "level", oper.level, ")");

    m_clicked_name = oper.name;
    m_click_sent = ctrler()->click(oper.rect);
    if (!m_click_sent) {
        return;
    }
    m_config->status().opers[oper.name] = { .elite = oper.elite, .level = oper.level };
    if (m_config->sidecar.enabled()) {
        auto& observed = m_config->status().observed;
        observed.panel_matches = false;
        observed.require_verified_panel = false;
        observed.prior_attempt.reset();
        if (m_config->get_theme() == RoguelikeTheme::JieGarden && !oper.name.empty()) {
            if (auto it = observed.pending_recruits.find(oper.name); it != observed.pending_recruits.end()) {
                observed.prior_attempt = it->second;
            }
            observed.pending_recruits[oper.name] = { .target_elite = oper.elite };
            LogInfo << "Sidecar roster pending" << oper.name << oper.elite;
        }
        observed.pending_oper = oper.name;
        observed.recruit_prompt.clear();
    }
}

void asst::RoguelikeRecruitTaskPlugin::swipe_to_the_left_of_operlist(int loop_times)
{
    for (int i = 0; i != loop_times; ++i) {
        ProcessTask(*this, { "RoguelikeRecruitOperListSwipeToTheLeft" }).run();
    }
    ProcessTask(*this, { "SleepAfterOperListQuickSwipe" }).run();
}

bool asst::RoguelikeRecruitTaskPlugin::slowly_swipe(
    bool to_left,
    int swipe_dist,
    bool alternate_anchor,
    bool checked_return)
{
    std::string swipe_task_name =
        to_left ? "RoguelikeRecruitOperListSlowlySwipeToTheLeft" : "RoguelikeRecruitOperListSlowlySwipeToTheRight";
    if (!ControlFeat::support(
            ctrler()->support_features(),
            ControlFeat::PRECISE_SWIPE)) { // 不能精准滑动时不使用 swipe_dist 参数
        ProcessTask(*this, { swipe_task_name }).run();
        return true;
    }

    if (!to_left) {
        swipe_dist = -swipe_dist;
    }
    auto swipe_task = Task.get(swipe_task_name);
    const Rect StartPoint = swipe_task->specific_rect;
#ifdef _WIN32
    if (checked_return && to_left && ctrler()->get_controller_type() == ControllerType::Win32) {
        // The generic 3.7/0.1 cubic reverses just before release. Keep a horizontal
        // path inside a card row, with derivative 1.5 * (1 - t*t) and zero final speed.
        const Point begin = alternate_anchor ? Point { 438, 306 } : Point { 510, 280 };
        const Point end { begin.x + swipe_dist - StartPoint.width, begin.y };
        const int duration = swipe_task->special_params.empty() ? 200 : swipe_task->special_params.front();
        if (need_exit() || !ctrler()->swipe(begin, end, duration, SwipeExtraDirection::None, 1.5, 0.0)) {
            LogWarn << "Recruit return swipe not delivered";
            return false;
        }
        return sleep(swipe_task->post_delay);
    }
#else
    std::ignore = alternate_anchor;
    std::ignore = checked_return;
#endif
    ctrler()->swipe(
        StartPoint,
        { StartPoint.x + swipe_dist - StartPoint.width, StartPoint.y, StartPoint.width, StartPoint.height },
        swipe_task->special_params.empty() ? 0 : swipe_task->special_params.at(0),
        (swipe_task->special_params.size() < 2) ? SwipeExtraDirection::None
                                                : to_swipe_extra_direction(swipe_task->special_params.at(1)),
        (swipe_task->special_params.size() < 3) ? 1 : swipe_task->special_params.at(2) / 10.0,
        (swipe_task->special_params.size() < 4) ? 1 : swipe_task->special_params.at(3) / 10.0);
    sleep(swipe_task->post_delay);
    return true;
}
