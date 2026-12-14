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

bool asst::RoguelikeRecruitTaskPlugin::recruit_page_visible(const cv::Mat& image)
{
    if (image.empty()) {
        return false;
    }
    asst::Matcher flag(image);
    flag.set_task_info("JieGarden@Roguelike@ChooseOperFlag");
    return flag.analyze().has_value();
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_price_visible(const cv::Mat& image, bool first_column)
{
    Matcher price(image);
    price.set_task_info(GuardedRecruitFlag);
    if (first_column) {
        // The price icon in the first fully aligned column starts at x=613 on a 1280-wide capture.
        price.set_roi({ 597, 110, 68, 500 });
    }
    return price.analyze().has_value();
}

std::optional<int> asst::RoguelikeRecruitTaskPlugin::verified_recruit_swipe_hope(
    const cv::Mat& image,
    RecruitCheck* check,
    cv::Mat* stationary_page)
{
    // A price icon can survive the level filter even when none of the cards can be recruited.
    // Only retry on a stationary voucher. Never use the first scan's coordinates as an input target.
    if (!recruit_price_visible(image) || need_exit()) {
        return std::nullopt;
    }
    const int hope = sidecar_state(image, true).get("hud", "hope", -1);
    if (hope < 0 || (check && check->hope != hope)) {
        return std::nullopt;
    }
    const auto current = ctrler()->get_image();
    const cv::Rect pane(395, 75, 875, 545);
    const cv::Rect hud(550, 20, 172, 27);
    if (current.size() != image.size() || current.type() != image.type() || !recruit_page_visible(current) ||
        current.cols < pane.br().x || current.rows < pane.br().y ||
        cv::norm(image(pane), current(pane), cv::NORM_L1) > 2.0 * pane.area() * image.channels() ||
        cv::norm(image(hud), current(hud), cv::NORM_INF) > 3 || need_exit()) {
        return std::nullopt;
    }
    if (check && check->proposal && check->proposal->expired()) {
        check->expired = true;
        return std::nullopt;
    }
    if (stationary_page) {
        // Bind a second native drag to the final frame before the first one. The earlier
        // OCR frame may still show a transient highlight. The voucher banner pulses above y=75.
        if (stationary_page->empty()) {
            *stationary_page = current.clone();
        }
        else {
            const auto unchanged = [&](const cv::Mat& frame) {
                return stationary_page->size() == frame.size() && stationary_page->type() == frame.type() &&
                       cv::norm(
                           stationary_page->rowRange(75, frame.rows),
                           frame.rowRange(75, frame.rows),
                           cv::NORM_INF) <= 3;
            };
            if (!unchanged(image) || !unchanged(current) || need_exit()) {
                return std::nullopt;
            }
            LogInfo << "Recruit list retry on unchanged later page";
        }
    }
    return hope;
}

bool asst::RoguelikeRecruitTaskPlugin::recenter_recruit_list(
    const cv::Mat& image,
    RecruitCheck* check,
    cv::Mat* stationary_page)
{
    if (!verified_recruit_swipe_hope(image, check, stationary_page)) {
        return false;
    }
    LogInfo << "Recruit list recenter from interior";
    return ProcessTask(*this, { "JieGarden@Roguelike@RecruitRecenter" }).run();
}

bool asst::RoguelikeRecruitTaskPlugin::same_recruit_page(
    const cv::Mat& before,
    const cv::Mat& current,
    size_t expected_cards)
{
    if (!recruit_page_visible(before) || !recruit_page_visible(current) || before.size() != current.size()) {
        return false;
    }
    auto cards = [](const cv::Mat& frame) {
        std::vector<std::tuple<std::string, int, int, int, int, std::optional<int>>> rows;
        RoguelikeRecruitImageAnalyzer analyzer(frame);
        if (analyzer.analyze(GuardedRecruitFlag)) {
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
    if (expected_cards != 0 && (original.size() != expected_cards || std::ranges::any_of(original, [](const auto& row) {
                                    return !std::get<5>(row).has_value();
                                }))) {
        return false;
    }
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

    // 干员名字的识别位置
    std::unordered_map<std::string, Rect> last_oper_rects;

    int SwipeTimes = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    int i = 0;
    std::unordered_set<std::string> pre_oper_names;

    // 开始识别前先往前翻两页，是方舟的bug，有可能进招募界面时不是从最左边开始
    swipe_to_the_left_of_operlist();

    const bool guarded = theme == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active();
    const std::string flag_task = guarded ? GuardedRecruitFlag : "RoguelikeRecruitOcrFlag";
    std::optional<int> advance_hope;
    RecruitPages scanned_pages;
    cv::Mat first_page;
    size_t first_page_count = 0;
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
        if (guarded && !recruit_page_visible(image)) {
            return stop_changed_recruit();
        }
        RoguelikeRecruitImageAnalyzer analyzer(image);
        bool readable = analyzer.analyze(flag_task);
        if (advance_hope && ((!readable && recruit_list.empty()) ||
                             sidecar_state(image, true).get("hud", "hope", -1) != *advance_hope)) {
            return stop_changed_recruit();
        }
        if (guarded && !readable && i == 0 && recruit_price_visible(image) && !recruit_price_visible(image, true)) {
            // A previous session may have stopped at the unaffordable tail. A failed reset is not an empty voucher.
            for (int attempt = 0; attempt < 2 && !recruit_price_visible(image, true); ++attempt) {
                if (!recenter_recruit_list(image, nullptr)) {
                    return stop_changed_recruit();
                }
                image = ctrler()->get_image();
                if (need_exit() || !recruit_page_visible(image)) {
                    return stop_changed_recruit();
                }
            }
            if (!recruit_price_visible(image, true)) {
                return stop_changed_recruit();
            }
            temp_recruit_analyzer.set_image(image);
            temp_recruit_exist = temp_recruit_analyzer.analyze().has_value();
            analyzer.set_image(image);
            readable = analyzer.analyze(flag_task);
        }
        if (!readable) {
            Log.trace(__FUNCTION__, "| Page", i, "recruit list analyse failed");
            // 还没滑动就识别失败，通常是招募界面为空，视为招募成功并退出
            if (i == 0 && !reserve_hope_for_monthly) {
                return true;
            }
            // 已经滑动过，识别失败可能是干员不可选
            break;
        }

        std::unordered_set<std::string> oper_names;
        const auto& oper_list = analyzer.get_result();
        if (guarded) {
            if (i == 0 && !oper_list.empty()) {
                first_page = image.clone();
                first_page_count = oper_list.size();
            }
            // A single repeated name does not prove that an entire page stopped moving.
            const bool stalled =
                (oper_list.size() == 4 || oper_list.size() == 8) && pre_oper_names.size() == oper_list.size() &&
                std::ranges::all_of(oper_list, [&](const auto& card) {
                    const auto prev = last_oper_rects.find(card.name);
                    return pre_oper_names.contains(card.name) && prev != last_oper_rects.end() &&
                           std::abs(prev->second.x - card.rect.x) < 20 && std::abs(prev->second.y - card.rect.y) < 5;
                });
            if (stalled) {
                const auto normal = Task.get("RoguelikeRecruitOcrFlag")->roi;
                const bool edge = std::ranges::any_of(oper_list, [&](const auto& card) {
                    return card.flag_rect.x + card.flag_rect.width > normal.x + normal.width;
                });
                if (!reserve_hope_for_monthly && recruit_list.empty() && (edge || advance_hope)) {
                    // A failed forward swipe is not evidence of an empty voucher. Spend at most one
                    // remaining scan on an interior gesture, then hold if the same page persists.
                    if (advance_hope || i + 1 >= SwipeTimes) {
                        return stop_changed_recruit();
                    }
                    advance_hope = verified_recruit_swipe_hope(image, nullptr);
                    if (!advance_hope) {
                        return stop_changed_recruit();
                    }
                    LogInfo << "Recruit list advance from interior";
                    if (!ProcessTask(*this, { "JieGarden@Roguelike@RecruitAdvance" }).run()) {
                        return stop_changed_recruit();
                    }
                    continue;
                }
                break;
            }
            for (const auto& card : oper_list) {
                auto page = scanned_pages.try_emplace(card.name, i, i).first;
                page->second.second = i;
            }
        }
        if (reserve_hope_for_monthly) {
            const auto promotion = std::ranges::find_if(oper_list, [&](const auto& oper) {
                return oper.name == *monthly_promotion_target && oper.elite == 2;
            });
            if (promotion != oper_list.end()) {
                LogInfo << __FUNCTION__ << "promote monthly squad operator:" << promotion->name;
                auto target = stable_recruit_target(image, oper_list, *promotion);
                if (!target) {
                    return stop_changed_recruit();
                }
                select_oper(*target);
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
                if (!guarded && x_offset < 20 && y_offset < 5) {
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
                if (theme == RoguelikeTheme::JieGarden && m_config->sidecar.enabled()) {
                    info.hope_cost = sidecar_number(image, oper_info.flag_rect.move({ 39, -4, 36, 24 }));
                    info.elite = oper_info.elite;
                    info.level = oper_info.level;
                }
                recruit_list.emplace_back(info);
            }
            Log.info(__FUNCTION__, "| Operator", recruit_info.name, "priority:", priority);
        }

        Log.info(__FUNCTION__, "| Page", i, "oper list:", oper_names);

        if (stop_swipe) {
            break;
        }

        // 每列4个干员，未滑动时可以显示2列，滑动后至少可以显示1列
        const size_t oper_count = oper_list.size();
        if ((i == 0 && oper_count < 8) || (oper_count != 4 && oper_count != 8)) {
            Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- stop swiping");
            break;
        }
        if (!guarded && pre_oper_names == oper_names) {
            Log.trace(__FUNCTION__, "| Oper list not changed, stop swiping");
            break;
        }
        pre_oper_names = std::move(oper_names);

        // Keep the last enumerated page under the guarded decision. An extra swipe
        // would invalidate its page check and start the return search one page too far.
        // Preserve the original page count used to choose the search direction.
        if (guarded && i + 1 == SwipeTimes) {
            continue;
        }

        // 向右滑动
        Log.trace(__FUNCTION__, "| Page", i, "oper count:", oper_count, "- continue swiping");
        slowly_swipe(false, max_oper_x - 200);
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }

    // 没有候选干员，进入后备逻辑
    if (recruit_list.empty()) {
        Log.trace(__FUNCTION__, "| No oper in recruit list.");
        if (reserve_hope_for_monthly) {
            return true; // 本券没有可选目标，放弃招募，保留晋升希望。
        }

        // 如果划动过，先划回最左边
        if (i != 0) {
            swipe_to_the_left_of_operlist(i + 1);
        }

        image = ctrler()->get_image();
        if (guarded && !recruit_page_visible(image)) {
            return stop_changed_recruit();
        }
        RoguelikeRecruitImageAnalyzer analyzer(image);
        if (!analyzer.analyze(flag_task)) {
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
            auto target = stable_recruit_target(image, oper_list, info);
            if (!target) {
                return stop_changed_recruit();
            }
            select_oper(*target);
            return true;
        }

        //// 仍然没选，随便选个精一 50 以上的
        // for (const auto& info : oper_list) {
        //     if (info.elite == 0 || (info.elite == 1 && info.level < 50)) {
        //         continue;
        //     }
        //     Log.trace(__FUNCTION__, "| Choose random elite 1:", info.name, info.elite, info.level);
        //     select_oper(info);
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

    // Keep MAA's candidate list, default and traversal. Only replace the selected iterator.
    const auto native = selected_oper;
    const auto native_slot = static_cast<size_t>(native - recruit_list.begin());
    SidecarClient::MacroDecision decision;
    int hope = -1;
    if (m_config->sidecar.enabled()) {
        std::vector<SidecarClient::Candidate> candidates;
        for (size_t index = 0; index < recruit_list.size(); ++index) {
            candidates.push_back(
                { index, recruit_list[index].name, theme == RoguelikeTheme::JieGarden, recruit_list[index].hope_cost });
        }
        auto state = sidecar_state(image, true);
        hope = state.get("hud", "hope", -1);
        decision = m_config->sidecar.decide_macro("recruit", std::move(candidates), native_slot, std::move(state));
        if (guarded && !decision.candidate && decision.decision_reason == "constraints") {
            // Only an explicit, validated SKIP may open the native give-up dialog.
            const auto current = ctrler()->get_image();
            if (!same_recruit_page(image, current) || sidecar_state(current, true).get("hud", "hope", -1) != hope ||
                need_exit() || decision.expired()) {
                decision.execution(std::nullopt, false, std::nullopt, "page_or_hope_changed");
                return stop_changed_recruit();
            }
            const bool requested = ProcessTask(*this, { theme + "@RoguelikeRecruit-GiveUp" }).run();
            decision.execution(
                std::nullopt,
                requested ? std::optional(true) : std::nullopt,
                std::nullopt,
                requested ? "give_up_requested" : "give_up_unavailable");
            return requested || stop_changed_recruit();
        }
        if (guarded && decision.candidate && *decision.candidate < recruit_list.size() &&
            *decision.candidate != native_slot && !decision.expired()) {
            const auto current = ctrler()->get_image();
            if (!same_recruit_page(image, current) || sidecar_state(current, true).get("hud", "hope", -1) != hope ||
                need_exit()) {
                decision.execution(std::nullopt, false, std::nullopt, "page_or_hope_changed");
                return stop_changed_recruit();
            }
            if (!decision.expired()) {
                selected_oper = recruit_list.begin() + *decision.candidate;
            }
        }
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

    m_clicked_name.clear();
    m_click_sent = false;
    RecruitCheck check { *selected_oper, hope, selected_oper == native ? nullptr : &decision, scanned_pages };
    bool ok = recruit_appointed_char(char_name, is_rtl, guarded ? &check : nullptr);
    if (!ok && check.expired && !need_exit() && m_clicked_name.empty()) {
        // Only before input. Re-enter the stock locator once for MAA's own choice.
        LogInfo << "Recruitment override expired, locating native operator" << native->name;
        // A completed swipe sequence does not prove that the list moved. Only reuse a verified
        // return to the first scan, before any locator gesture. Native targeting still uses fresh frames.
        bool reuse_first_page = false;
        if (i != 0 && !is_rtl && check.expired_at_entry && first_page_count != 0) {
            const auto current = ctrler()->get_image();
            if (!recruit_page_visible(current) || hope < 0 ||
                sidecar_state(current, true).get("hud", "hope", -1) != hope) {
                decision.execution(std::nullopt, false, std::nullopt, "page_or_hope_changed");
                return stop_changed_recruit();
            }
            reuse_first_page = recruit_price_visible(first_page, true) && recruit_price_visible(current, true) &&
                               same_recruit_page(first_page, current, first_page_count);
        }
        if (need_exit()) {
            decision.execution(std::nullopt, false, std::nullopt, "no_card_clicked");
            return false;
        }
        if (reuse_first_page) {
            LogInfo << "Recruitment override expired on verified first page, reusing position";
        }
        else if (i != 0) {
            swipe_to_the_left_of_operlist(i + 1);
        }
        RecruitCheck fallback { *native, hope, nullptr, scanned_pages };
        ok = recruit_appointed_char(native->name, false, &fallback);
        selected_oper = native;
    }
    if (decision.report) {
        if (m_clicked_name.empty()) {
            decision.execution(std::nullopt, false, std::nullopt, "no_card_clicked");
        }
        else {
            const auto actual = static_cast<size_t>(selected_oper - recruit_list.begin());
            m_config->status().observed.require_verified_panel = m_click_sent && actual != native_slot;
            m_config->sidecar.follow_click(decision, "recruit", actual, m_click_sent);
        }
    }
    if (guarded && !need_exit() && (!ok || (!m_clicked_name.empty() && !m_click_sent))) {
        return stop_changed_recruit();
    }
    return ok;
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

bool asst::RoguelikeRecruitTaskPlugin::same_recruit_rank(
    const cv::Mat& frame,
    const cv::Mat& sample,
    const battle::roguelike::Recruitment& card)
{
    const auto icon = card.rect.move(Task.get("RoguelikeRecruitElite1")->rect_move);
    const auto level = card.rect.move(Task.get("RoguelikeRecruitLevel")->rect_move);
    const auto rank_roi = make_rect<cv::Rect>(icon);
    const auto level_roi = make_rect<cv::Rect>(level);
    const Rect bounds(0, 0, frame.cols, frame.rows);
    if (frame.size() != sample.size() || frame.type() != sample.type() || rank_roi.empty() || level_roi.empty() ||
        !bounds.include(icon) || !bounds.include(level)) {
        return false;
    }
    if (cv::norm(frame(rank_roi), sample(rank_roi), cv::NORM_INF) <= 3 &&
        cv::norm(frame(level_roi), sample(level_roi), cv::NORM_INF) <= 3) {
        return true;
    }
    // The orange promotion glow spills into both boxes on a stationary elite-two card.
    // Compare exactly the channel used by match_level. No OCR runs after the final capture.
    if (card.elite != 2 || card.level <= 0 || frame.depth() != CV_8U || frame.channels() < 3) {
        return false;
    }
    cv::Mat before, after;
    cv::extractChannel(frame(level_roi), before, 0);
    cv::extractChannel(sample(level_roi), after, 0);
    if (cv::norm(before, after, cv::NORM_INF) > 3) {
        return false;
    }
    // Retain bright strokes common to all channels. Require the original elite-two template
    // at exactly the same position as well, so a missing or replaced icon cannot pass.
    const auto strokes = [](const cv::Mat& image) {
        cv::Mat white, channel;
        cv::extractChannel(image, white, 0);
        for (int i = 1; i < 3; ++i) {
            cv::extractChannel(image, channel, i);
            cv::min(white, channel, white);
        }
        cv::subtract(white, cv::Scalar(128), white);
        return white;
    };
    const auto reference = strokes(frame(rank_roi));
    if (!cv::countNonZero(reference) || cv::norm(reference, strokes(sample(rank_roi)), cv::NORM_INF) > 3) {
        return false;
    }
    const auto badge = [&](const cv::Mat& image) {
        Matcher matcher(image);
        matcher.set_task_info("RoguelikeRecruitElite2");
        matcher.set_roi(icon);
        return matcher.analyze();
    };
    const auto original = badge(frame);
    const auto current = badge(sample);
    if (!original || !current || original->rect != current->rect) {
        return false;
    }
    LogTrace << "Recruit elite-two badge rechecked" << card.name << current->rect;
    return true;
}

std::optional<asst::battle::roguelike::Recruitment> asst::RoguelikeRecruitTaskPlugin::stable_recruit_target(
    const cv::Mat& image,
    const std::vector<battle::roguelike::Recruitment>& cards,
    const battle::roguelike::Recruitment& expected,
    RecruitCheck* check)
{
    using Card = battle::roguelike::Recruitment;
    if (m_config->get_theme() != RoguelikeTheme::JieGarden || !m_config->sidecar.macro_active()) {
        return expected;
    }

    const auto price = [](const cv::Mat& frame, const Card& card) {
        return sidecar_number(frame, card.flag_rect.move({ 39, -4, 36, 24 }));
    };
    const auto cost = price(image, expected);
    const int hope = sidecar_state(image, true).get("hud", "hope", -1);
    if (!recruit_page_visible(image) || std::ranges::count(cards, expected.name, &Card::name) != 1 || !cost ||
        (*cost > 0 && *cost > hope) ||
        (check && (expected.name != check->target.name || expected.elite != check->target.elite ||
                   expected.level != check->target.level || cost != check->target.hope_cost || hope != check->hope))) {
        return std::nullopt;
    }

    // OCR can take longer than a scroll animation. Reacquire the unique card by identity, never by its old slot.
    // Repeated reads are passive. There is no second tap or additional swipe on a changed offer.
    constexpr int MaxReads = 3;
    for (int pass = 0; pass < MaxReads; ++pass) {
        if (!sleep(100)) {
            return std::nullopt;
        }
        const auto frame = ctrler()->get_image();
        if (!recruit_page_visible(frame) || frame.size() != image.size() ||
            sidecar_state(frame, true).get("hud", "hope", -1) != hope) {
            return std::nullopt;
        }
        RoguelikeRecruitImageAnalyzer analyzer(frame);
        if (!analyzer.analyze(GuardedRecruitFlag)) {
            return std::nullopt;
        }
        const auto& current = analyzer.get_result();
        const auto it = std::ranges::find(current, expected.name, &Card::name);
        if (it == current.end() || std::ranges::count(current, expected.name, &Card::name) != 1 ||
            it->elite != expected.elite || it->level != expected.level || price(frame, *it) != cost ||
            std::abs(it->flag_rect.y - expected.flag_rect.y) > 4 || need_exit()) {
            LogWarn << "Recruit target lost or changed" << expected.name;
            return std::nullopt;
        }

        // Capture again AFTER recognition. Compare the scroll pane and the actual target text, not a cached preview.
        const auto latest = ctrler()->get_image();
        const cv::Rect pane(395, 75, 875, 545);
        if (frame.size() != latest.size() || frame.type() != latest.type() || !recruit_page_visible(latest) ||
            pane.br().x > latest.cols || pane.br().y > latest.rows ||
            sidecar_state(latest, true).get("hud", "hope", -1) != hope) {
            return std::nullopt;
        }
        const auto changed = [&](const cv::Mat& sample) {
            const auto moved = [&](const Rect& roi) {
                const cv::Rect area(roi.x, roi.y, roi.width, roi.height);
                return area.empty() || area.x < 0 || area.y < 0 || area.br().x > sample.cols ||
                       area.br().y > sample.rows || cv::norm(frame(area), sample(area), cv::NORM_INF) > 3;
            };
            return cv::norm(frame(pane), sample(pane), cv::NORM_L1) > pane.area() * frame.channels() ||
                   moved(it->rect) || moved(it->flag_rect.move({ 39, -4, 36, 24 })) || moved({ 550, 20, 172, 27 }) ||
                   !same_recruit_rank(frame, sample, *it);
        };
        if (changed(latest)) {
            LogInfo << "Recruit list still moving" << expected.name << pass;
            continue;
        }
        if (price(latest, *it) != cost || need_exit()) {
            return std::nullopt;
        }
        // Price and hope OCR can outlast the visible card. Only cheap visual checks may follow this last capture.
        const auto ready = ctrler()->get_image();
        if (ready.size() != frame.size() || ready.type() != frame.type() || !recruit_page_visible(ready)) {
            return std::nullopt;
        }
        if (changed(ready)) {
            LogInfo << "Recruit list changed during numeric OCR" << expected.name << pass;
            continue;
        }
        if (need_exit()) {
            return std::nullopt;
        }
        if (check && check->proposal && check->proposal->expired()) {
            check->expired = true;
            return std::nullopt;
        }
        LogInfo << "Recruit target stable" << it->name << expected.rect << it->rect << *cost << hope;
        return *it;
    }
    LogWarn << "Recruit list did not settle" << expected.name;
    return std::nullopt;
}

bool asst::RoguelikeRecruitTaskPlugin::recruit_appointed_char(
    const std::string& char_name,
    bool is_rtl,
    RecruitCheck* check)
{
    LogTraceFunction;
    // 最大滑动次数
    int SwipeTimes = Task.get("RoguelikeRecruitSwipeMaxTime")->max_times;
    std::unordered_set<std::string> pre_oper_names;
    bool has_been_same = false;
    int recenter_count = 0;
    cv::Mat stationary_page;
    const bool guarded = m_config->get_theme() == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active();
    const std::string flag_task = guarded ? GuardedRecruitFlag : "RoguelikeRecruitOcrFlag";
    std::unordered_map<std::string, Point> previous_positions;
    int i = 0;
    // 是否凹直升
    bool start_with_elite_two = m_config->get_start_with_elite_two();
    bool only_start_with_elite_two = m_config->get_only_start_with_elite_two();

    // A guarded search must examine the result of its final swipe. Reuse all
    // identity, price, hope, page and deadline checks without issuing another swipe.
    const int last_read = check && SwipeTimes > 0 ? SwipeTimes : SwipeTimes - 1;
    for (; i <= last_read; ++i) {
        if (need_exit()) {
            return false;
        }
        auto image = ctrler()->get_image();
        if (check && !recruit_page_visible(image)) {
            return false;
        }
        if (check && check->proposal && check->proposal->expired()) {
            check->expired = true;
            check->expired_at_entry = i == 0;
            return false;
        }
        RoguelikeRecruitImageAnalyzer analyzer(image);

        int max_oper_x = 700;
        bool recenter = false;
        bool native_later_page = false;
        // 只处理识别成功的情况，失败(无任何结果)时继续滑动
        if (analyzer.analyze(flag_task)) {
            const auto& chars = analyzer.get_result();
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

            if (it != chars.cend()) {
                const auto target = stable_recruit_target(image, chars, *it, check);
                if (!target) {
                    return !check && !need_exit() && stop_changed_recruit();
                }
                // !get_run_for_collectible() 即当前没有在烧开水/水已经烧好了
                // 需要凹直升且，要么已经烧好了水，要么只需要凹直升不需要烧水
                // 凹直升只对第一位招募的干员生效
                if (start_with_elite_two && (!m_config->get_run_for_collectible() || only_start_with_elite_two) &&
                    m_recruit_count == 1) {
                    if (target->elite == 2) {
                        if (m_config->get_first_floor_foldartal()) {
                            select_oper(*target); // 放心选择精二，之后还要继续凹密文板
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
                    select_oper(*target);
                }
                return true;
            }
            bool stationary = pre_oper_names == oper_names;
            if (check) {
                // Identical names can still be moving. Use the positions only to detect a stalled gesture.
                for (const auto& card : chars) {
                    const auto prev = previous_positions.find(card.name);
                    if (prev == previous_positions.end() || std::abs(prev->second.x - card.flag_rect.x) >= 20 ||
                        std::abs(prev->second.y - card.flag_rect.y) >= 5) {
                        stationary = false;
                    }
                    previous_positions[card.name] = { card.flag_rect.x, card.flag_rect.y };
                }
                // A fast return can skip past the target. Change direction only on unambiguous known neighbours.
                bool earlier = false;
                bool later = false;
                bool overlap = false;
                for (const auto& name : oper_names) {
                    const auto known = check->pages.find(name);
                    if (known == check->pages.end()) {
                        continue;
                    }
                    const auto [first, last] = known->second;
                    earlier |= last < check->target.page_index;
                    later |= first > check->target.page_index;
                    overlap |= first <= check->target.page_index && last >= check->target.page_index;
                }
                if (!overlap && earlier != later && is_rtl != later) {
                    LogInfo << "Recruit list direction corrected from visible cards" << char_name << later;
                    is_rtl = later;
                }
            }
            if (stationary) {
                // A swipe can be swallowed even in the middle of the panel. Only retry
                // MAA's own target if every visible card is known to follow its page.
                native_later_page =
                    check && !check->proposal && is_rtl && !oper_names.empty() && oper_names.size() == chars.size() &&
                    std::ranges::all_of(oper_names, [&](const auto& name) {
                        auto page = check->pages.find(name);
                        return page != check->pages.end() && page->second.first > check->target.page_index;
                    });
                if (has_been_same && (!native_later_page || stationary_page.empty() || recenter_count != 1)) {
                    Log.trace(__FUNCTION__, "| Oper list not changed for three times, stop swiping");
                    break;
                }
                has_been_same = true;
                recenter = check && is_rtl;
            }
            else {
                has_been_same = false;
                stationary_page.release();
                pre_oper_names = std::move(oper_names);
            }
        }
        else if (check) {
            // No selectable cards on a page with price icons. Moving farther into the tail cannot find our target.
            recenter = true;
            has_been_same = false;
            pre_oper_names.clear();
        }

        if (i == SwipeTimes) {
            break;
        }
        if (recenter) {
            if (recenter_count >= 2 ||
                !recenter_recruit_list(image, check, native_later_page ? &stationary_page : nullptr)) {
                return false;
            }
            ++recenter_count;
            continue;
        }
        // 没识别到目标干员，可能不在这一页，继续划动
        if (is_rtl) {
            slowly_swipe(true);
        }
        else {
            // During a guarded return search keep adjacent columns in view. The first scan retains its full reach.
            slowly_swipe(false, check ? std::min(450, max_oper_x - 200) : max_oper_x - 200);
        }
        sleep(Task.get("RoguelikeCustom-HijackCoChar")->post_delay);
    }
    Log.info(__FUNCTION__, "| Cannot find oper `" + char_name + "`");
    if (!check) {
        swipe_to_the_left_of_operlist(i + 1);
    }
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

void asst::RoguelikeRecruitTaskPlugin::slowly_swipe(bool to_left, int swipe_dist)
{
    std::string swipe_task_name =
        to_left ? "RoguelikeRecruitOperListSlowlySwipeToTheLeft" : "RoguelikeRecruitOperListSlowlySwipeToTheRight";
    if (!ControlFeat::support(
            ctrler()->support_features(),
            ControlFeat::PRECISE_SWIPE)) { // 不能精准滑动时不使用 swipe_dist 参数
        ProcessTask(*this, { swipe_task_name }).run();
        return;
    }

    if (!to_left) {
        swipe_dist = -swipe_dist;
    }
    auto swipe_task = Task.get(swipe_task_name);
    const Rect& StartPoint = swipe_task->specific_rect;
    ctrler()->swipe(
        StartPoint,
        { StartPoint.x + swipe_dist - StartPoint.width, StartPoint.y, StartPoint.width, StartPoint.height },
        swipe_task->special_params.empty() ? 0 : swipe_task->special_params.at(0),
        (swipe_task->special_params.size() < 2) ? SwipeExtraDirection::None
                                                : to_swipe_extra_direction(swipe_task->special_params.at(1)),
        (swipe_task->special_params.size() < 3) ? 1 : swipe_task->special_params.at(2) / 10.0,
        (swipe_task->special_params.size() < 4) ? 1 : swipe_task->special_params.at(3) / 10.0);
    sleep(swipe_task->post_delay);
}
