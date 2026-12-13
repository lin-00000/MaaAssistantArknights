#include "RoguelikeResetTaskPlugin.h"

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Utils/Logger.hpp"
#include "Vision/RegionOCRer.h"

bool asst::RoguelikeResetTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if ((msg != AsstMsg::SubTaskStart && msg != AsstMsg::SubTaskCompleted) ||
        details.get("subtask", std::string()) != "ProcessTask") {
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
    if (msg == AsstMsg::SubTaskCompleted) {
        // Initial vouchers inherit a separate task chain. Only normalize the known
        // opening scope for observations; never reinterpret it as a new run.
        constexpr std::string_view opening = "StartExplore@";
        if (task_view.starts_with(opening)) {
            task_view.remove_prefix(opening.size());
        }
        if (m_config->sidecar.enabled() && task_view.starts_with("Roguelike@")) {
            const bool recognized = details.get("details", "result", "rect", json::array()).size() == 4;
            if (recognized) {
                task_view.remove_prefix(std::string_view("Roguelike@").size());
                m_config->observe_transition(task_view);
            }
        }
        return false;
    }
    m_check_panel = false;
    m_unexpected_give_up = false;
    if (m_config->get_theme() == RoguelikeTheme::JieGarden && m_config->sidecar.macro_active() &&
        !m_config->status().observed.pending_oper.empty()) {
        // A card click cannot authorize consuming the voucher via a give-up dialog.
        // Keep the native give-up paths available when no candidate was clicked.
        if (task_view.starts_with("StartExplore@")) {
            task_view.remove_prefix(std::string_view("StartExplore@").size());
        }
        m_unexpected_give_up = task_view == "Roguelike@ChooseOperConfirmToGiveUp" ||
                               task_view == "Roguelike@StageEncounterGiveUpRecruitConfirm" ||
                               task_view == "Roguelike@EncounterHistoryGiveUpConfirm";
        m_check_panel =
            task_view == "Roguelike@ChooseOperConfirm" || task_view == "Roguelike@EncounterHistoryRecruitConfirm";
        if (m_unexpected_give_up || m_check_panel) {
            return true;
        }
    }
    if (task_view == "Roguelike@StartExplore") {
        return true;
    }
    else {
        return false;
    }
}

bool asst::RoguelikeResetTaskPlugin::verify_recruit_panel()
{
    auto& evidence = m_config->status().observed;
    evidence.panel_matches = false;
    const auto expected = evidence.pending_oper;
    const auto find = evidence.pending_recruits.find(expected);
    if (expected.empty() || find == evidence.pending_recruits.end()) {
        return true;
    }
    const int expected_elite = find->second.target_elite;
    const auto replacements = Task.get<OcrTaskInfo>("CharsNameOcrReplace");
    int conflicts = 0;
    bool panel_present = false;
    // Bind identity to the actual frame that authorized the parent's confirm action.
    const auto hit = get_hit_image();
    if (!need_exit() && hit && hit->cols == 1280 && hit->rows == 720 && hit->channels() == 3) {
        const auto& image = *hit;
        panel_present = true;
        RegionOCRer name(image, Rect { 8, 87, 322, 30 });
        name.set_replace(replacements->replace_map, replacements->replace_full);
        name.set_use_raw(true);
        name.set_bin_threshold(0, 150);
        name.set_bin_expansion(2);
        const auto text = name.analyze();
        const std::string seen = text ? text->text : "";
        // Current-level glyph only. Never infer an upgrade from the maximum-level glyph to its right.
        cv::Mat gray;
        cv::cvtColor(image(cv::Rect(12, 136, 55, 42)), gray, cv::COLOR_BGR2GRAY);
        const int edges = cv::countNonZero(gray(cv::Rect(0, 0, 55, 41)) < 210);
        const int lower = cv::countNonZero(gray(cv::Rect(13, 38, 31, 4)) < 210);
        const int elite = edges >= 245 && edges <= 420 && lower >= 10  ? 2
                          : edges >= 115 && edges <= 225 && lower <= 4 ? 1
                                                                       : -1;
        LogInfo << "Sidecar recruit panel" << expected << expected_elite << "observed" << seen << elite << edges
                << lower;
        if (seen == expected && elite >= 1 && elite == expected_elite) {
            evidence.panel_matches = true;
            return true;
        }
        if (seen.empty() && edges == 0 && lower == 0) {
            RegionOCRer placeholder(image, Rect { 5, 155, 333, 91 });
            placeholder.set_use_raw(true);
            placeholder.set_bin_threshold(0, 170);
            placeholder.set_bin_expansion(2);
            const auto hint = placeholder.analyze();
            if (hint && hint->text == "轻触右侧干员以查看详情") {
                return stop_recruit("panel_empty");
            }
        }
        const bool known_other = !seen.empty() && seen != expected &&
                                 (BattleData.get_all_oper_names().contains(seen) || seen.starts_with("预备干员"));
        if (known_other || (seen == expected && expected_elite >= 1 && elite >= 1 && elite != expected_elite)) {
            ++conflicts;
        }
    }
    // A native card with unreadable text may continue on the native path, but its identity is unverified.
    // Never commit a known mismatch or an unverified override.
    if (!need_exit() && panel_present && conflicts == 0 && !evidence.require_verified_panel) {
        LogWarn << "Sidecar recruit panel unknown, withholding inventory confirmation";
        return true;
    }
    return stop_recruit(conflicts ? "panel_conflict" : "panel_unverified");
}

bool asst::RoguelikeResetTaskPlugin::stop_recruit(const char* reason)
{
    LogWarn << "Sidecar recruit confirmation stopped" << m_config->status().observed.pending_oper << reason;
    m_config->sidecar.reject_recruit();
    m_task_ptr->set_enable(false);
    auto info = basic_info_with_what("RoguelikeRecruitmentStopped");
    info["details"]["reason"] = reason;
    callback(AsstMsg::SubTaskExtraInfo, info);
    return true;
}

bool asst::RoguelikeResetTaskPlugin::_run()
{
    if (m_unexpected_give_up) {
        return stop_recruit("unexpected_give_up");
    }
    if (m_check_panel) {
        return verify_recruit_panel();
    }
    for (const auto& plugin : m_task_ptr->get_plugins()) {
        if (auto ptr = std::dynamic_pointer_cast<AbstractRoguelikeTaskPlugin>(plugin)) {
            ptr->reset_in_run_variables();
        }
    }
    m_config->clear();
    return true;
}
