#include "RoguelikeSettlementTaskPlugin.h"

#include <charconv>
#include <string_view>

#include "Config/GeneralConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/ImageIo.h"
#include "Utils/DebugImageHelper.hpp"
#include "Vision/Matcher.h"
#include "Vision/RegionOCRer.h"

bool asst::RoguelikeSettlementTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (msg != AsstMsg::SubTaskStart || details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    const auto task_name = details.get("details", "task", "");
    const RoguelikeMode mode = m_config->get_mode();
    const bool report_settlement = mode == RoguelikeMode::Exp || mode == RoguelikeMode::BlackFlowBabyAnimal ||
                                   mode == RoguelikeMode::BlackFlowStartRun;
    if (task_name.ends_with("Roguelike@GamePass")) {
        m_game_pass = true;
        m_direct_battle_failure = false;
        return report_settlement || m_config->sidecar.enabled();
    }
    else if (task_name.ends_with("Roguelike@MissionFailedFlag2")) {
        m_game_pass = false;
        // A fast defeat can skip MissionFailedFlag. The same settlement page also occurs
        // on other routes, so require the immediate battle predecessor and the actual match.
        m_direct_battle_failure =
            m_config->get_theme() == RoguelikeTheme::JieGarden &&
            task_name == "JieGarden@Roguelike@MissionFailedFlag2" &&
            details.get("pre_task", "") == "JieGarden@Roguelike@StartActionReCheck" &&
            details.get("details", "algorithm", "") == "MatchTemplate" &&
            details.get("details", "result", "template", "") == "JieGarden@Roguelike@MissionFailedFlag2.png";
        return report_settlement || m_config->sidecar.enabled();
    }
    else {
        return false;
    }
}

bool asst::RoguelikeSettlementTaskPlugin::_run()
{
    LogTraceFunction;
    const auto sync_settlement = [&](std::string reason, const json::value& details, bool direct_failure = false) {
        if (!m_config->sidecar.enabled()) {
            return;
        }
        auto state = sidecar_inventory();
        const auto text = details.get("exp", std::string());
        json::value result = json::object { { "exp_raw", text.empty() ? json::value() : json::value(text) },
                                            { "exp", json::value() },
                                            { "reason", std::move(reason) } };
        std::string_view amount = text;
        if (amount.starts_with('+')) {
            amount.remove_prefix(1);
        }
        if (!amount.empty()) {
            int value = 0;
            const auto end = amount.data() + amount.size();
            const auto parsed = std::from_chars(amount.data(), end, value);
            if (parsed.ec == std::errc() && parsed.ptr == end && value >= 0 && amount.front() != '-') {
                result["exp"] = value;
            }
        }
        for (const auto* field : { "floor", "score", "difficulty" }) {
            const int value = details.get(field, -1);
            if (value >= 0) {
                result[field] = value;
            }
        }
        if (const int floor = details.get("floor", -1); floor > 0) {
            state["floor"] = floor;
        }
        state["settlement"] = std::move(result);
        m_config->sidecar.sync_run(std::move(state), m_game_pass, direct_failure);
        m_config->sidecar.reset_run();
    };
    const auto mode = m_config->get_mode();
    if (mode != RoguelikeMode::Exp && mode != RoguelikeMode::BlackFlowBabyAnimal) {
        sync_settlement("mode_without_statistics", json::object {});
        return true;
    }
    const auto& task = Task.get("RoguelikeSettlementConfirm");
    auto json_msg = basic_info_with_what("RoguelikeSettlement");
    json_msg["details"]["game_pass"] = m_game_pass;

    sleep(task->special_params[0]);
    if (m_game_pass) {
        save_img(ctrler()->get_image(), utils::path("achievement") / utils::path("roguelike"), "Page1");
    }

    const bool jie_garden = m_config->get_theme() == RoguelikeTheme::JieGarden;
    const auto is_statistics = [this](const cv::Mat& frame) {
        if (frame.empty()) {
            return false;
        }
        // Overview and statistics share the title. The level-up screen has the tick 28 pixels higher.
        Matcher tick(frame);
        tick.set_task_info("JieGarden@RoguelikeSettlementConfirm");
        const auto hit = tick.analyze();
        if (!hit || hit->rect.y < 610) {
            return false;
        }
        Matcher title(frame);
        title.set_task_info(m_game_pass ? "JieGarden@Roguelike@GamePass" : "JieGarden@Roguelike@MissionFailedFlag2");
        return title.analyze().has_value();
    };

    // The defeat transition may have advanced to statistics before this plugin starts.
    // Only suppress navigation. The final frame still needs independent verification.
    if (jie_garden && !m_game_pass && is_statistics(ctrler()->get_image())) {
        LogInfo << __FUNCTION__ << "Statistics already visible, skipping advance";
    }
    else {
        const auto& rect = Task.get("Roguelike@ClickToStartPoint")->specific_rect;
        ctrler()->click(rect);
        sleep(task->pre_delay);
    }

    if (!wait_for_whole_page()) {
        Log.error(__FUNCTION__, "wait for whole page failed");
        save_img(ctrler()->get_image(), utils::path("debug") / utils::path("roguelike"), "Page2_Error");
        sync_settlement("statistics_timeout", json::object {});
        return true;
    }
    sleep(task->post_delay);
    auto image = ctrler()->get_image();

    if (jie_garden) {
        if (image.empty()) {
            sync_settlement("statistics_empty", json::object {});
            return true;
        }
        if (!is_statistics(image)) {
            LogWarn << __FUNCTION__ << "Unverified settlement page";
            sync_settlement("statistics_page_mismatch", json::object {});
            return true;
        }
    }
    if (m_game_pass) {
        save_img(image, utils::path("achievement") / utils::path("roguelike"), "Page2");
    }
    get_settlement_info(json_msg, image);
    if (m_config->sidecar.enabled()) {
        sync_settlement("statistics_observed", json_msg.at("details"), m_direct_battle_failure);
    }
    callback(AsstMsg::SubTaskExtraInfo, json_msg);
    return true;
}

bool asst::RoguelikeSettlementTaskPlugin::get_settlement_info(json::value& info, const cv::Mat& image)
{
    const auto& number_replace = Task.get<OcrTaskInfo>("NumberOcrReplace")->replace_map;
    const auto& append_data = [&](std::string task_name, const std::string& ocr_result) {
        int num = -1;
        if (!utils::chars_to_number(ocr_result, num)) {
            Log.error(__FUNCTION__, "convert str to int failed, task:", task_name, ", string:", ocr_result);
            return;
        }

        utils::tolowers(task_name);
        info["details"][task_name] = num;
    };

    auto analyze_battle_data = [&](const std::string& task_name) {
        RegionOCRer ocr(image);
        ocr.set_task_info("RoguelikeSettlementOcr-" + task_name);
        ocr.set_bin_threshold(0, 160);
        auto merge_map = number_replace;
        merge_map.emplace_back("[^\\d]+", "");
        ocr.set_replace(merge_map);
        if (!ocr.analyze()) {
            Log.error(__FUNCTION__, "analyze battle data failed, task:", task_name);
            return;
        }
        append_data(task_name, ocr.get_result().text);
    };

    auto analyze_text_data = [&](const std::string& task_name, bool is_number) {
        RegionOCRer ocr(image);
        ocr.set_task_info(m_config->get_theme() + "@RoguelikeSettlementOcr-" + task_name);
        ocr.set_bin_threshold(50, 255);
        const auto& task_replace = Task.get<OcrTaskInfo>("RoguelikeSettlementOcr-" + task_name)->replace_map;
        auto merge_map = number_replace;
        std::ranges::copy(task_replace, std::back_inserter(merge_map));
        ocr.set_replace(merge_map);
        if (!ocr.analyze()) {
            Log.error(__FUNCTION__, "analyze battle data failed, task:", task_name);
            return;
        }

        if (is_number) {
            append_data(task_name, ocr.get_result().text);
        }
        else {
            std::string tag = task_name;
            utils::tolowers(tag);
            info["details"][tag] = ocr.get_result().text;
        }
    };

    static const auto& battle_tasks =
        std::vector<std::string> { "Floor", "Step", "Combat", "Recruit", "Collection", "BOSS", "Emergency" };
    static const auto& text_tasks = std::vector<std::pair<std::string, bool>> { { "Difficulty", true },
                                                                                { "Score", true },
                                                                                { "Exp", false },
                                                                                { "Skill", false } };

    std::ranges::for_each(battle_tasks, analyze_battle_data);

    using Theme = RoguelikeTheme;
    for (const auto& [task, is_number] :
         text_tasks | std::views::take(m_config->get_theme() == Theme::Phantom ? 3 : 4)) {
        analyze_text_data(task, is_number);
    }

    return true;
}

bool asst::RoguelikeSettlementTaskPlugin::wait_for_whole_page()
{
    int retry = 0;
    cv::Mat image;
    do {
        image = ctrler()->get_image();
        Matcher matcher(image);
        matcher.set_task_info(m_config->get_theme() + "@RoguelikeSettlementConfirm");
        if (matcher.analyze()) {
            return true;
        }
        Log.error(__FUNCTION__, "RoguelikeSettlementConfirm match failed, retry:", retry);
        ++retry;
        sleep(Config.get_options().task_delay);
    } while (!need_exit() && retry < 20);
    return false;
}

void asst::RoguelikeSettlementTaskPlugin::save_img(
    const cv::Mat& image,
    const std::filesystem::path& relative_dir,
    std::string suffix)
{
    utils::save_debug_image(image, relative_dir, true, "", suffix);
}
