#include "RoguelikeStageEncounterTaskPlugin.h"

#include <algorithm>
#include <array>

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Task/ProcessTask.h"
#include "Utils/DebugImageHelper.hpp"
#include "Utils/Logger.hpp"
#include "Vision/Miscellaneous/PipelineAnalyzer.h"
#include "Vision/MultiMatcher.h"
#include "Vision/OCRer.h"

namespace asst::jiegarden
{
constexpr std::string_view Judge = "JieGarden@Roguelike@StageEncounterJudgeOption";
constexpr std::string_view Prefix = "JieGarden@Roguelike@";

static std::optional<Rect> text_rect(const cv::Mat& image, const Rect& roi, const std::string& text)
{
    if (image.empty()) {
        return std::nullopt;
    }
    OCRer reader(image, roi);
    const auto lines = reader.analyze();
    if (lines) {
        auto it = std::ranges::find(*lines, text, &OCRer::Result::text);
        if (it != lines->end()) {
            return it->rect;
        }
    }
    return std::nullopt;
}

static bool matches_branch(const RoguelikeStageEncounterConfig::RoguelikeEvent& event)
{
    return (event.name == "烛堂" && event.continuation_option == "借用司岁台库存" &&
            event.continuation_handler == "CandleV1" &&
            Task.get("JieGarden@Roguelike@EncounterContinuationCandleClose")) ||
           (event.name == "百氏之乱" && event.continuation_option == "改换历史" &&
            event.continuation_handler == "HistoryV3" && Task.get("JieGarden@Roguelike@EncounterHistoryV3") &&
            Task.get("JieGarden@Roguelike@EncounterContinuationHistoryClose") &&
            Task.get("JieGarden@Roguelike@EncounterContinuationHistoryReveal"));
}

static bool history_page(const cv::Mat& image)
{
    return text_rect(image, { 140, 482, 110, 45 }, "百氏之乱") &&
           text_rect(image, { 820, 330, 460, 125 }, "招募一名随机职业的干员") &&
           text_rect(image, { 820, 230, 460, 120 }, "稍作努力");
}

// The nameplate slides independently of the rarity stars. Its square class badge stays
// on the same baseline. A moving particle or a white patch alone is not a reveal.
static std::optional<int> history_reveal_badge(const cv::Mat& image)
{
    if (image.size() != cv::Size(1280, 720) || image.type() != CV_8UC3) {
        return std::nullopt;
    }
    cv::Mat white;
    cv::inRange(image, cv::Scalar::all(235), cv::Scalar::all(255), white);
    static const cv::Mat star = [] {
        cv::Mat mask(93, 96, CV_8U, cv::Scalar(0));
        const std::vector<cv::Point> points { { 0, 22 },  { 38, 30 }, { 55, 0 },  { 57, 36 }, { 95, 44 },
                                              { 59, 56 }, { 62, 92 }, { 40, 65 }, { 4, 80 },  { 26, 49 } };
        cv::fillPoly(mask, std::vector<std::vector<cv::Point>> { points }, cv::Scalar(255));
        return mask;
    }();
    cv::Mat scores;
    cv::matchTemplate(white(cv::Rect(0, 394, 1280, 105)), star, scores, cv::TM_CCOEFF_NORMED);
    double score = 0;
    cv::Point best;
    cv::minMaxLoc(scores, nullptr, &score, nullptr, &best);
    if (score < 0.76) {
        return std::nullopt;
    }
    cv::Mat dark;
    cv::inRange(image(cv::Rect(0, 500, 1280, 65)), cv::Scalar::all(0), cv::Scalar::all(48), dark);
    int badge = -1;
    int most_dark = 0;
    for (int x = std::max(200, best.x - 570); x <= std::min(1080, best.x + 220); x += 2) {
        const int black = cv::countNonZero(dark(cv::Rect(x, 0, 66, 65)));
        if (black < 2600 || black <= most_dark) {
            continue;
        }
        const int emblem = cv::countNonZero(white(cv::Rect(x, 500, 66, 65)));
        const int label = cv::countNonZero(white(cv::Rect(x + 68, 497, 130, 67)));
        if (emblem >= 120 && emblem <= 1550 && label >= 850 && label <= 5900) {
            badge = x;
            most_dark = black;
        }
    }
    if (badge < 0) {
        return std::nullopt;
    }
    LogInfo << "History recruit reveal" << score << best.x << badge;
    return badge;
}

static Rect branch_title_roi(const std::string& handler)
{
    // Omit the decorative circle immediately after the event name.
    return { 140, 457, handler == "CandleV1" ? 69 : 110, 74 };
}

static RoguelikeEncounterOptionAnalyzer::ResultOpt full_candle_view(const cv::Mat& image)
{
    const auto header_task = Task.get<MatchTaskInfo>("JieGarden@Roguelike@CandleVisibleHeader");
    const auto enabled_task = Task.get<MatchTaskInfo>("JieGarden@Roguelike@CandleVisibleHeaderEnabled");
    if (!header_task || !enabled_task || image.cols != 1280 || image.rows != 720 ||
        !text_rect(image, branch_title_roi("CandleV1"), "烛堂")) {
        return std::nullopt;
    }
    MultiMatcher headers(image);
    headers.set_task_info(header_task);
    auto rows = headers.analyze();
    constexpr std::array<const char*, 4> labels { "燃烛", "向秉烛人们证明自己", "借用司岁台库存", "离开" };
    constexpr std::array<int, 4> widths { 59, 229, 179, 60 };
    if (!rows || rows->size() != labels.size()) {
        return std::nullopt;
    }
    std::ranges::sort(*rows, [](const auto& lhs, const auto& rhs) { return lhs.rect.y < rhs.rect.y; });
    RoguelikeEncounterOptionAnalyzer::Result options;
    for (size_t i = 0; i < labels.size(); ++i) {
        const auto& header = rows->at(i).rect;
        if (header.x != 835 || header.width != 40 || header.height != 43 || header.y < 34 ||
            header.y + header.height > 635 || (i && std::abs(header.y - rows->at(i - 1).rect.y - 165) > 3)) {
            return std::nullopt;
        }
        const auto glyph = text_rect(image, { 876, header.y + 6, widths[i], 33 }, labels[i]);
        if (!glyph || glyph->area() <= 0) {
            return std::nullopt;
        }
        Matcher active(image(cv::Rect(header.x, header.y, header.width, header.height)));
        active.set_task_info(enabled_task);
        const bool enabled = active.analyze().has_value();
        cv::Mat gray;
        cv::cvtColor(image(cv::Rect(glyph->x, glyph->y, glyph->width, glyph->height)), gray, cv::COLOR_BGR2GRAY);
        double low = 0, high = 0;
        cv::minMaxLoc(gray, &low, &high);
        if (high - low < 30 || (enabled ? high < 165 : high > 130)) {
            return std::nullopt;
        }
        options.push_back({ enabled, image(cv::Rect(835, header.y, 300, 43)), labels[i], header.y });
    }
    return options;
}

static bool candle_page(const cv::Mat& image)
{
    return text_rect(image, { 1030, 630, 250, 87 }, "确认秉烛") && text_rect(image, { 865, 635, 172, 82 }, "放弃");
}

static bool history_or_candle_page(const cv::Mat& image, const std::string& handler)
{
    return handler == "CandleV1" ? candle_page(image) : history_page(image);
}

static std::optional<std::string> expanded_option_name(const cv::Mat& image, const Rect& confirm)
{
    // The selected option expands to the left; other options retain their original x coordinate.
    if (image.cols != 1280 || image.rows != 720 || std::abs(confirm.x - 1136) > 4 || confirm.y < 72 ||
        confirm.width != 114 || confirm.height != 48 || confirm.y + confirm.height > 700) {
        return std::nullopt;
    }
    Matcher header(image);
    header.set_task_info("JieGarden@RoguelikeEncounterOptionAnalyzer-OptionHeaderBar");
    header.set_roi({ confirm.x - 474, confirm.y - 69, 49, 54 });
    const auto emblem = header.analyze();
    if (!emblem) {
        return std::nullopt;
    }
    OCRer reader(image, { confirm.x - 441, confirm.y - 72, 247, 64 });
    auto lines = reader.analyze();
    if (!lines) {
        return std::nullopt;
    }
    const auto& icon = emblem->rect;
    std::optional<std::string> name;
    for (const auto& line : *lines) {
        const auto& glyph = line.rect;
        if (glyph.x >= icon.x + 35 && glyph.x <= icon.x + 57 && glyph.y >= icon.y - 1 && glyph.y <= icon.y + 20 &&
            glyph.y + glyph.height <= icon.y + 52 && !line.text.empty()) {
            if (name) {
                return std::nullopt;
            }
            name = line.text;
        }
    }
    return name;
}

static bool candle_epilogue(const cv::Mat& image)
{
    if (!text_rect(image, { 307, 483, 68, 45 }, "烛堂")) {
        return false;
    }
    OCRer reader(image, { 307, 528, 365, 45 });
    const auto lines = reader.analyze();
    if (!lines || lines->size() != 1) {
        return false;
    }
    // Punctuation at the end of a single OCR line is sometimes omitted.
    std::string_view text = lines->front().text;
    if (text.ends_with("。")) {
        text.remove_suffix(std::string_view("。").size());
    }
    return text == "在注视了烛光许久后，你离开了这里" || text == "在注视了烛光许久后,你离开了这里";
}

static std::optional<Rect> epilogue_close_button(const cv::Mat& image, bool candle)
{
    if (image.cols != 1280 || image.rows != 720 || image.type() != CV_8UC3) {
        return std::nullopt;
    }
    Matcher check(image);
    check.set_task_info(
        candle ? "JieGarden@Roguelike@EncounterContinuationCandleClose"
               : "JieGarden@Roguelike@EncounterContinuationHistoryClose");
    const auto hit = check.analyze();
    if (!hit) {
        return std::nullopt;
    }
    // Normalized correlation is already high during the non-interactive fade-in.
    const auto& r = hit->rect;
    if (std::abs(r.x - 622) > 4 || std::abs(r.y - 640) > 4 || r.width != 35 || r.height != 35) {
        return std::nullopt;
    }
    cv::Mat white;
    cv::inRange(image(cv::Rect(r.x, r.y, r.width, r.height)), cv::Scalar::all(235), cv::Scalar::all(255), white);
    if (cv::countNonZero(white) * 2 < r.width * r.height ||
        !(candle ? candle_epilogue(image) : text_rect(image, { 307, 483, 120, 48 }, "百氏之乱").has_value())) {
        return std::nullopt;
    }
    return r;
}

static bool same_candle_epilogue(const cv::Mat& verified, const cv::Mat& fresh, const Rect& button)
{
    if (fresh.size() != verified.size() || fresh.type() != verified.type()) {
        return false;
    }
    // Recheck glyphs immediately after OCR. Animated light moves behind the text.
    // The history epilogue has an almost identical check mark at the very same position.
    const auto same_ink = [&](const cv::Rect& roi, cv::Scalar low, int min_pixels, double overlap) {
        cv::Mat before, now;
        cv::inRange(verified(roi), low, cv::Scalar::all(255), before);
        cv::inRange(fresh(roi), low, cv::Scalar::all(255), now);
        const int shared = cv::countNonZero(before & now);
        return shared >= min_pixels && shared >= overlap * cv::countNonZero(before | now);
    };
    const int majority = (button.width * button.height + 1) / 2;
    return same_ink({ button.x, button.y, button.width, button.height }, cv::Scalar::all(235), majority, 0.92) &&
           same_ink({ 307, 483, 68, 45 }, { 0, 146, 0 }, 200, 0.8) &&
           same_ink({ 307, 528, 365, 45 }, cv::Scalar::all(150), 800, 0.85);
}

static bool bosky_map_visible(const cv::Mat& image)
{
    Matcher candle(image);
    candle.set_task_info("JieGarden@Roguelike@ClickRemainingCandleFlame");
    Matcher node(image);
    node.set_task_info("JieGarden@Roguelike@Routing_BoskyPassage");
    return candle.analyze() && node.analyze();
}
}

void asst::RoguelikeStageEncounterTaskPlugin::reset_in_run_variables()
{
    m_branch_decision = {};
    m_option_sent = false;
    m_direct_candle = false;
    m_waiting_for_node = false;
    m_continuation_task.clear();
    m_pending_override.clear();
}

bool asst::RoguelikeStageEncounterTaskPlugin::read_initial_candle(const Config::RoguelikeEvent& event)
{
    if (event.name != "烛堂" || event.continuation_handler != "CandleV1" || event.option_num != 4 || need_exit()) {
        return false;
    }
    auto options = jiegarden::full_candle_view(ctrler()->get_image());
    if (!options) {
        return false;
    }
    m_option_list = std::move(*options);
    m_direct_candle = true;
    report_analyzed_options();
    return true;
}

std::vector<std::string> asst::RoguelikeStageEncounterTaskPlugin::option_layout(const OptionAnalyzer::Result& options)
{
    std::vector<std::string> layout;
    for (const auto& option : options) {
        layout.emplace_back((option.enabled ? "+" : "-") + option.text);
    }
    return layout;
}

std::optional<asst::RoguelikeStageEncounterTaskPlugin::SelectedOption>
    asst::RoguelikeStageEncounterTaskPlugin::select_jiegarden_option(
        const Config::RoguelikeEvent& event,
        size_t native,
        bool used_fallback)
{
    SidecarClient::MacroDecision choice;
    m_option_sent = false;
    const auto layout = option_layout(m_option_list);
    const auto& handler = event.continuation_handler;
    const auto version = Task.get("JieGarden@Roguelike@EncounterResourcesV1");
    const bool has_handler =
        jiegarden::matches_branch(event) && version && version->special_params == std::vector<int> { 1 };
    // A changed selection owns this marker through entry into the next node. A failed or interrupted
    // run leaves the same resource/handler version closed to future overrides, including after restart.
    const auto marker = has_handler ? UserDir.get() / utils::path("cache/maa-ai/encounters/JieGarden/resources-1") /
                                          utils::path(handler)
                                    : std::filesystem::path {};
    std::error_code marker_error;
    auto target = std::ranges::find(m_option_list, event.continuation_option, &OptionAnalyzer::Option::text);
    const auto slot = static_cast<size_t>(target - m_option_list.begin()) + 1;
    if (has_handler && layout.size() == event.option_num && target != m_option_list.end() && target->enabled &&
        slot != native &&
        std::ranges::count(m_option_list, event.continuation_option, &OptionAnalyzer::Option::text) == 1 &&
        std::ranges::find(event.verified_layouts, layout) != event.verified_layouts.end() &&
        m_config->sidecar.enabled() && !std::filesystem::exists(marker, marker_error) && !marker_error) {
        const auto page =
            json::array { "JieGarden", event.name, "initial", layout, event.continuation_option, handler, 1 };
        std::vector<SidecarClient::Candidate> candidates;
        for (size_t i = 0; i < m_option_list.size(); ++i) {
            const auto& option = m_option_list[i];
            candidates.push_back({ i + 1, option.text, false, std::nullopt, option.enabled });
        }
        choice = m_config->sidecar.decide_macro(
            "encounter",
            std::move(candidates),
            native,
            sidecar_state(ctrler()->get_image()),
            event.name,
            { slot },
            json::value(page).to_string());
        if (choice.candidate == slot && !choice.expired()) {
            std::filesystem::create_directories(marker.parent_path(), marker_error);
            if (!marker_error && std::filesystem::create_directory(marker, marker_error)) {
                m_pending_override = marker;
                const auto result = click_guarded_option(event, slot - 1, layout, choice.apply_by);
                if (result == GuardedClick::Unconfirmed) {
                    choice.execution(
                        m_option_sent.value_or(false) ? std::optional(slot) : std::nullopt,
                        m_option_sent,
                        std::nullopt,
                        "page_changed_or_selection_unconfirmed");
                    m_branch_decision = choice;
                    hold_continuation("page_changed_or_selection_unconfirmed");
                    return std::nullopt;
                }
                if (result == GuardedClick::Confirmed) {
                    choice.execution(slot, true, true, "secondary_page_verified");
                    m_branch_decision = choice;
                    return SelectedOption { slot - 1, false, handler };
                }
                // The proposal expired before any input was issued. Release only our own
                // reservation and revalidate the native choice on the current page.
                std::filesystem::remove(m_pending_override, marker_error);
                m_pending_override.clear();
                LogInfo << "Encounter proposal expired before input; rechecking native choice" << event.name;
            }
            else {
                LogWarn << __FUNCTION__ << "Continuation already pending or marker unavailable" << handler;
            }
        }
        // A slow or rejected proposal must not send the native click to a different page.
        if (!verified_option_y(event, native - 1, layout)) {
            choice.execution(std::nullopt, false, std::nullopt, "page_changed_before_native");
            hold_continuation("page_changed_before_native");
            return std::nullopt;
        }
    }

    // A native selection can itself lead to one of the known successors.
    if (has_handler && target != m_option_list.end() && native == slot) {
        if (click_guarded_option(event, slot - 1, layout) != GuardedClick::Confirmed) {
            hold_continuation("native_branch_unconfirmed");
            return std::nullopt;
        }
        return SelectedOption { slot - 1, used_fallback, handler };
    }
    if (!select_analyzed_option(native - 1)) {
        choice.execution(
            m_option_sent.value_or(false) ? std::optional(native) : std::nullopt,
            m_option_sent,
            std::nullopt,
            "native_input_unconfirmed");
        return std::nullopt;
    }
    choice.execution(native, true, true, "native_prompt_closed");
    return SelectedOption { native - 1, used_fallback, {} };
}

std::optional<int> asst::RoguelikeStageEncounterTaskPlugin::verified_option_y(
    const Config::RoguelikeEvent& event,
    size_t index,
    const std::vector<std::string>& layout,
    const cv::Mat& observed)
{
    const Rect title_roi = jiegarden::branch_title_roi(event.continuation_handler);
    const auto& theme = m_config->get_theme();

    struct View
    {
        size_t first;
        OptionAnalyzer::Result options;
    };

    // Map a visible run of rows back to the original full scan. An ambiguous or reordered
    // slice is never a new list of slot IDs.
    auto read_view = [&](const cv::Mat& frame) -> std::optional<View> {
        if (!jiegarden::text_rect(frame, title_roi, event.name) || need_exit()) {
            return std::nullopt;
        }
        OptionAnalyzer reader(frame);
        reader.set_theme(theme);
        if (!reader.analyze()) {
            return std::nullopt;
        }
        auto rows = option_layout(reader.get_result());
        auto hit = std::search(layout.begin(), layout.end(), rows.begin(), rows.end());
        if (rows.empty() || hit == layout.end() ||
            std::search(hit + 1, layout.end(), rows.begin(), rows.end()) != layout.end()) {
            return std::nullopt;
        }
        return View { static_cast<size_t>(hit - layout.begin()), reader.get_result() };
    };
    auto frame = observed.empty() ? ctrler()->get_image() : observed;
    if (event.name == "烛堂" && event.continuation_handler == "CandleV1") {
        if (auto full = jiegarden::full_candle_view(frame)) {
            if (option_layout(*full) != layout || index >= full->size() || !full->at(index).enabled) {
                return std::nullopt;
            }
            return full->at(index).merged_y;
        }
    }
    auto view = read_view(frame);
    if (!view) {
        return std::nullopt;
    }
    if (view->options.size() != layout.size()) {
        // Taller layouts hide an edge row behind the HUD. On the already-identified event
        // repeat the same bounded top-to-bottom scan used for the native option list.
        if (!move_to_option_list_head()) {
            return std::nullopt;
        }
        frame = ctrler()->get_image();
        auto top = read_view(frame);
        if (!top || top->first != 0) {
            return std::nullopt;
        }
        OptionAnalyzer merged(frame);
        merged.set_theme(theme);
        if (!move_forward()) {
            return std::nullopt;
        }
        frame = ctrler()->get_image();
        view = read_view(frame);
        if (!view || view->first + view->options.size() != layout.size() || !merged.merge_image(frame) ||
            !merged.analyze() || option_layout(merged.get_result()) != layout) {
            return std::nullopt;
        }
    }
    if (index < view->first || index - view->first >= view->options.size()) {
        return std::nullopt;
    }
    const auto& target = view->options[index - view->first];
    return target.enabled ? std::optional(target.merged_y) : std::nullopt;
}

asst::RoguelikeStageEncounterTaskPlugin::GuardedClick asst::RoguelikeStageEncounterTaskPlugin::click_guarded_option(
    const Config::RoguelikeEvent& event,
    size_t index,
    const std::vector<std::string>& layout,
    std::chrono::steady_clock::time_point apply_by)
{
    auto y = verified_option_y(event, index, layout);
    if (!y) {
        return GuardedClick::Unconfirmed;
    }
    const Rect title_roi = jiegarden::branch_title_roi(event.continuation_handler);
    Rect rect = Task.get("JieGarden@RoguelikeEncounter-ClickOption")->specific_rect;
    rect.y = *y;
    if (std::chrono::steady_clock::now() >= apply_by) {
        return GuardedClick::ExpiredBeforeInput;
    }
    if (need_exit()) {
        return GuardedClick::Unconfirmed;
    }
    m_option_sent.reset();
    if (!ctrler()->click(rect)) {
        return GuardedClick::Unconfirmed;
    }
    m_option_sent = true;
    bool confirmed = false;
    for (int i = 0; i < 20 && sleep(250); ++i) {
        const auto fresh = ctrler()->get_image();
        if (fresh.empty()) {
            return GuardedClick::Unconfirmed;
        }
        if (jiegarden::history_or_candle_page(fresh, event.continuation_handler)) {
            return GuardedClick::Confirmed;
        }
        if (!confirmed && jiegarden::text_rect(fresh, title_roi, event.name)) {
            Matcher confirm(fresh);
            confirm.set_task_info("JieGarden@Roguelike@StageEncounterLeaveConfirm");
            if (auto hit = confirm.analyze()) {
                const auto name = jiegarden::expanded_option_name(fresh, hit->rect);
                if (need_exit() || std::chrono::steady_clock::now() >= apply_by) {
                    return GuardedClick::Unconfirmed;
                }
                // The prompt may appear during the slide. Wait without input until its header is readable.
                if (!name ||
                    std::ranges::find(m_option_list, *name, &OptionAnalyzer::Option::text) == m_option_list.end()) {
                    continue;
                }
                if (*name != m_option_list.at(index).text || !ctrler()->click(hit->rect)) {
                    return GuardedClick::Unconfirmed;
                }
                confirmed = true;
            }
        }
    }
    return GuardedClick::Unconfirmed;
}

bool asst::RoguelikeStageEncounterTaskPlugin::resume_visible_continuation(const cv::Mat& image, bool title_unknown)
{
    if (title_unknown ? jiegarden::candle_page(image) : jiegarden::history_page(image)) {
        route_continuation(title_unknown ? "CandleV1" : "HistoryV3");
        return true;
    }
    return false;
}

bool asst::RoguelikeStageEncounterTaskPlugin::route_continuation(const std::string& handler)
{
    const std::string entry = std::string(jiegarden::Prefix) + "Encounter" + handler;
    if (!static_cast<ProcessTask*>(m_task_ptr)->override_next(jiegarden::Judge, { entry })) {
        hold_continuation("missing_continuation_resource");
        return false;
    }
    return true;
}

void asst::RoguelikeStageEncounterTaskPlugin::hold_continuation(std::string_view reason)
{
    LogWarn << __FUNCTION__ << "Encounter continuation stopped" << reason;
    const auto frame = ctrler()->get_image();
    const auto suffix = "held-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const bool saved = !frame.empty() &&
                       utils::save_debug_image(frame, utils::path("debug/roguelike/encounter"), true, reason, suffix);
    if (m_branch_decision.report) {
        json::value receipt =
            json::object { { "phase", "successor" },
                           { "continued", false },
                           { "recovered", false },
                           { "page", m_continuation_task.empty() ? "unknown" : m_continuation_task },
                           { "reason", std::string(reason) },
                           { "failure_class",
                             reason.ends_with("input_failed") ? "input" : "recognition_or_transition" } };
        if (saved) {
            receipt["screenshot_ref"] = "debug/roguelike/encounter/*_" + suffix + ".png";
        }
        m_branch_decision.report(std::move(receipt));
    }
    m_branch_decision = {};
    auto info = basic_info_with_what("RoguelikeEncounterContinuation");
    info["details"] =
        json::object { { "outcome", "stopped" }, { "reason", std::string(reason) }, { "task", m_continuation_task } };
    callback(AsstMsg::SubTaskExtraInfo, info);
    // Keep the durable marker. A later, unrelated native success must not clear it.
    m_waiting_for_node = false;
    m_pending_override.clear();
    m_task_ptr->set_enable(false);
}

void asst::RoguelikeStageEncounterTaskPlugin::finish_map_transition()
{
    m_waiting_for_node = false;
    std::error_code error;
    std::filesystem::remove(m_pending_override, error);
    if (error) {
        LogWarn << __FUNCTION__ << "Unable to clear completed continuation marker" << error.message();
    }
    m_pending_override.clear();
    m_branch_decision.successor(m_continuation_task, true, true, "node_entered");
    m_branch_decision = {};
    auto info = basic_info_with_what("RoguelikeEncounterSuccessor");
    info["details"] = json::object { { "task", m_continuation_task } };
    m_continuation_task.clear();
    callback(AsstMsg::SubTaskExtraInfo, info);
}

bool asst::RoguelikeStageEncounterTaskPlugin::select_candle_bearer(const cv::Mat& image)
{
    if (!jiegarden::candle_page(image) || !jiegarden::text_rect(image, { 0, 95, 350, 213 }, "轻触右侧干员以查看详情")) {
        return false;
    }
    OCRer cards(image, Rect { 395, 75, 875, 545 });
    auto labels = cards.analyze();
    if (!labels) {
        return false;
    }
    sort_by_horizontal_(*labels);
    auto card = std::ranges::find_if(*labels, [&](const auto& label) {
        return BattleData.get_first_id(battle::Role::Unknown, label.text, true).has_value();
    });
    if (card == labels->end() || need_exit() || !ctrler()->click(card->rect)) {
        return false;
    }
    for (int i = 0; i < 10 && sleep(250); ++i) {
        const auto selected = ctrler()->get_image();
        if (!jiegarden::candle_page(selected)) {
            return false;
        }
        if (jiegarden::text_rect(selected, { 0, 0, 350, 620 }, card->text)) {
            const auto confirm = jiegarden::text_rect(selected, { 1030, 630, 250, 87 }, "确认秉烛");
            return confirm && !need_exit() && ctrler()->click(*confirm);
        }
    }
    return false;
}

bool asst::RoguelikeStageEncounterTaskPlugin::handle_continuation_page()
{
    const auto image = ctrler()->get_image();
    if (m_continuation_task.ends_with("Candle")) {
        if (!select_candle_bearer(image)) {
            hold_continuation("candle_identity_or_selection_unconfirmed");
        }
    }
    else if (m_continuation_task.ends_with("History")) {
        const auto action = jiegarden::text_rect(image, { 820, 230, 460, 120 }, "稍作努力");
        if (!action || !jiegarden::history_page(image) || need_exit() || !ctrler()->click(*action)) {
            hold_continuation("history_reward_page_unconfirmed");
        }
    }
    else if (m_continuation_task.ends_with("HistoryClose") || m_continuation_task.ends_with("CandleClose")) {
        const bool candle = m_continuation_task.ends_with("CandleClose");
        std::optional<Rect> previous;
        for (int i = 0; i < 9 && !need_exit(); ++i) {
            if (i && !sleep(350)) {
                break;
            }
            const auto frame = i ? ctrler()->get_image() : image;
            const auto button = jiegarden::epilogue_close_button(frame, candle);
            if (button && previous && std::abs(button->x - previous->x) <= 2 &&
                std::abs(button->y - previous->y) <= 2) {
                if (candle && !jiegarden::same_candle_epilogue(frame, ctrler()->get_image(), *button)) {
                    hold_continuation("candle_epilogue_changed");
                    return true;
                }
                if (need_exit() || !ctrler()->click(*button)) {
                    hold_continuation(candle ? "candle_close_input_failed" : "history_close_input_failed");
                }
                else if (candle) {
                    LogInfo << "Candle epilogue verified before close" << *button;
                }
                return true;
            }
            previous = button;
        }
        hold_continuation(candle ? "candle_close_unconfirmed" : "history_close_unconfirmed");
    }
    else if (m_continuation_task.ends_with("HistoryReveal")) {
        // No generic RecruitWithoutButton fallback. The next edges contain only the
        // epilogue and map, so a missed click cannot repeat on another screen.
        std::optional<int> previous;
        for (int i = 0; i < 10 && !need_exit(); ++i) {
            if (i && !sleep(250)) {
                break;
            }
            const auto frame = i ? ctrler()->get_image() : image;
            if (frame.empty()) {
                previous.reset();
                continue;
            }
            auto visible = [&](const char* name) {
                Matcher matcher(frame);
                matcher.set_task_info(name);
                return matcher.analyze().has_value();
            };
            if (visible("JieGarden@Roguelike@EncounterContinuationHistoryClose") ||
                visible("JieGarden@Roguelike@EncounterContinuationMap")) {
                return true;
            }
            const auto badge = jiegarden::history_reveal_badge(frame);
            if (badge && previous && std::abs(*badge - *previous) <= 20 &&
                !visible("JieGarden@Roguelike@EncounterHistoryRecruitConfirm") &&
                !visible("JieGarden@Roguelike@EncounterHistoryRecruitSkip") &&
                !visible("JieGarden@Roguelike@EncounterHistoryGiveUpConfirm")) {
                m_config->observe_transition("HistoryRevealVerified");
                if (need_exit() || !ctrler()->click(Rect { 1180, 15, 85, 60 })) {
                    hold_continuation("history_reveal_input_failed");
                }
                return true;
            }
            previous = badge;
        }
        hold_continuation("history_reveal_unconfirmed");
    }
    else if (m_continuation_task.ends_with("Map")) {
        std::vector<std::string> nodes;
        const auto stages = Task.get("JieGarden@Roguelike@Stages");
        if (!stages) {
            hold_continuation("map_stages_missing");
            return true;
        }
        for (const auto& task : stages->next) {
            if ((task.starts_with("JieGarden@Roguelike@Stage") &&
                 task.find('@', std::string_view("JieGarden@Roguelike@").size()) == std::string::npos) ||
                task == "JieGarden@Roguelike@NextLevel") {
                auto node = Task.get(task);
                if (node && node->algorithm != AlgorithmType::JustReturn) {
                    nodes.push_back(task);
                }
            }
        }
        bool bosky_seen = false;
        auto map_ready = [&](const cv::Mat& frame) {
            if (frame.empty()) {
                return false;
            }
            Matcher tutorial(frame);
            tutorial.set_task_info("JieGarden@Roguelike@EncounterContinuationMap");
            if (!tutorial.analyze()) {
                return false;
            }
            if (jiegarden::bosky_map_visible(frame)) {
                // A resumed run can still have the main map's Stages. Re-read the active
                // mode's rule on this same frame before allowing any route or exit click.
                bosky_seen = true;
                PipelineAnalyzer strategy(frame, {}, m_inst);
                strategy.set_tasks({ "JieGarden@Roguelike@StrategyChange" });
                const auto result = strategy.analyze();
                const auto* rule = result ? std::get_if<OCRer::Result>(&result->result) : nullptr;
                if (!rule || (rule->text != "_boskyPassageDefault" && rule->text != "_leaveBoskyPassage")) {
                    return false;
                }
                const std::string name = "JieGarden@Roguelike@Stages";
                const auto target = Task.get(name + rule->text);
                const auto route = rule->text == "_boskyPassageDefault"
                                       ? "JieGarden@Roguelike@Routing_BoskyPassage"
                                       : "JieGarden@Roguelike@ClickRemainingCandleFlame";
                if (!target || std::ranges::find(target->next, route) == target->next.end()) {
                    return false;
                }
                const auto current = Task.get(name);
                if (!current || current->next != target->next) {
                    Log.info(__FUNCTION__, "Restoring JieGarden map strategy", rule->text);
                    Task.set_task_base(name, name + rule->text);
                }
                const auto effective = Task.get(name);
                return effective && effective->next == target->next;
            }
            if (bosky_seen || nodes.empty()) {
                return false;
            }
            PipelineAnalyzer map(frame, {}, m_inst);
            map.set_tasks(nodes);
            return map.analyze().has_value();
        };
        bool ready = map_ready(image);
        for (int i = 0; !ready && i < 5 && sleep(250); ++i) {
            ready = map_ready(ctrler()->get_image());
        }
        if (!ready) {
            hold_continuation(bosky_seen ? "bosky_strategy_unconfirmed" : "map_node_unconfirmed");
        }
        else {
            m_waiting_for_node = !m_pending_override.empty();
            auto info = basic_info_with_what("RoguelikeEncounterContinuation");
            info["details"] = json::object { { "outcome", "map_ready" } };
            callback(AsstMsg::SubTaskExtraInfo, info);
        }
    }
    else {
        hold_continuation("expected_successor_missing");
    }
    return true;
}
