#include "AbstractRoguelikeTaskPlugin.h"

#include <algorithm>

#include "Config/TaskData.h"
#include "MaaUtils/NoWarningCV.hpp"
#include "Utils/StringMisc.hpp"
#include "Vision/Matcher.h"
#include "Vision/RegionOCRer.h"

asst::AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin(
    const AsstCallback& callback,
    Assistant* inst,
    std::string_view task_chain,
    const std::shared_ptr<RoguelikeConfig>& config,
    const std::shared_ptr<RoguelikeControlTaskPlugin>& control) :
    AbstractTaskPlugin(callback, inst, task_chain),
    m_config(config),
    m_control_ptr(control)
{
}

json::value asst::AbstractRoguelikeTaskPlugin::sidecar_inventory() const
{
    const auto& status = m_config->status();
    json::value operators = json::object {};
    json::value elites = json::object {};
    const bool track = m_config->get_theme() == RoguelikeTheme::JieGarden && m_config->sidecar.enabled();
    const auto& roster = track ? status.observed.opers : status.opers;
    for (const auto& [name, oper] : roster) {
        if (!name.empty()) {
            operators[name] = json::array {};
            if (oper.elite >= 0 && oper.elite <= 2) {
                elites[name] = oper.elite;
            }
        }
    }
    json::array items;
    for (const auto& name : track ? status.observed.collections : status.collections) {
        if (!name.empty()) {
            items.push_back(name);
        }
    }
    json::value inventory = json::object { { "operators", std::move(operators) },
                                           { "operator_elites", std::move(elites) },
                                           { "items", std::move(items) } };
    if (track && m_config->sidecar.roster_evidence() && !status.observed.pending_recruits.empty()) {
        json::value pending = json::object {};
        for (const auto& [name, entry] : status.observed.pending_recruits) {
            const auto source =
                entry.skill_ocr ? (entry.hand ? "skill_and_hand" : "skill_ocr") : (entry.hand ? "hand" : "click");
            const int elite = entry.target_elite;
            pending[name] =
                json::object { { "name_source", std::string(source) },
                               { "target_elite", elite >= 0 && elite <= 2 ? json::value(elite) : json::value() } };
        }
        inventory["pending_recruits"] = std::move(pending);
    }
    return inventory;
}

std::optional<int> asst::AbstractRoguelikeTaskPlugin::sidecar_number(const cv::Mat& image, const Rect& roi)
{
    if (roi.x < 0 || roi.y < 0 || roi.x + roi.width > image.cols || roi.y + roi.height > image.rows) {
        return std::nullopt;
    }
    RegionOCRer ocr(image, roi);
    ocr.set_use_char_model(true);
    ocr.set_bin_threshold(75);
    const auto result = ocr.analyze();
    int value = 0;
    if (result && result->score >= 0.7 && utils::chars_to_number<int, true>(result->text, value) && value >= 0) {
        return value;
    }
    return std::nullopt;
}

json::value asst::AbstractRoguelikeTaskPlugin::sidecar_state(const cv::Mat& image, bool recruit_page) const
{
    auto state = sidecar_inventory();
    auto number = [](std::optional<int> value) {
        return value ? json::value(*value) : json::value();
    };
    auto& status = m_config->status();
    // Explicit null invalidates a previous page's wallet/hope. A measured zero is spendable information.
    std::optional<int> life, hope, ingots;
    if (m_config->get_theme() == RoguelikeTheme::JieGarden && !image.empty()) {
        // The yellow current value follows the moving bar marker. The gray cap has a separate marker.
        const auto read_hope = [&]() -> std::optional<int> {
            const cv::Rect band = recruit_page ? cv::Rect(550, 20, 172, 27) : cv::Rect(854, 22, 143, 27);
            if (band.br().x > image.cols || band.br().y > image.rows) {
                return std::nullopt;
            }
            cv::Mat yellow;
            cv::inRange(image(band), cv::Scalar(0, 130, 180), cv::Scalar(85, 255, 255), yellow);
            std::vector<std::vector<cv::Point>> shapes;
            cv::findContours(yellow, shapes, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
            std::optional<cv::Rect> marker;
            for (const auto& shape : shapes) {
                const auto rect = cv::boundingRect(shape);
                if (rect.width >= 4 && rect.width <= 8 && rect.height >= 5 && rect.height <= 9 && rect.y >= 8 &&
                    rect.y <= 12 && cv::countNonZero(yellow(rect).col(0)) <= 3 &&
                    cv::countNonZero(yellow(rect).col(rect.width - 1)) >= rect.height - 2) {
                    if (marker) {
                        return std::nullopt;
                    }
                    marker = rect;
                }
            }
            if (!marker || marker->br().x >= band.width) {
                return std::nullopt;
            }
            const auto right = yellow.colRange(marker->br().x, band.width);
            const auto digits = cv::boundingRect(right);
            if (digits.empty() || digits.x > 8 || digits.width > 48 || digits.height < 13 || digits.height > 23) {
                return std::nullopt;
            }
            // Keep the antialiased glyph edges for character OCR, excluding both markers and the gray cap.
            const auto crop = cv::Rect(digits.x - 2, digits.y - 2, digits.width + 4, digits.height + 4) &
                              cv::Rect(0, 0, right.cols, right.rows);
            return sidecar_number(
                image,
                { band.x + marker->br().x + crop.x, band.y + crop.y, crop.width, crop.height });
        };
        if (recruit_page) {
            hope = read_hope();
        }
        else {
            Matcher flag(image);
            flag.set_task_info("Roguelike@HpFlag");
            if (flag.analyze()) {
                hope = read_hope();
                ingots = sidecar_number(image, Task.get("JieGarden@Roguelike@StageTraderInvest-Wallet")->roi);
                // Only current life is cyan; maximum life, the slash, and shields are gray on this HUD.
                const auto roi = Task.get("Roguelike@HpRecognition")->roi;
                cv::Mat mask, digits;
                cv::inRange(image(make_rect<cv::Rect>(roi)), cv::Scalar(130, 70, 0), cv::Scalar(255, 255, 110), mask);
                cv::cvtColor(mask, digits, cv::COLOR_GRAY2BGR);
                life = sidecar_number(digits, { 0, 0, digits.cols, digits.rows });
                // NextLevel can be skipped by the game's loading transition. Recover the floor from the map title.
                const auto titles = Task.get<OcrTaskInfo>("JieGarden@Roguelike@NextLevel");
                RegionOCRer title(image, { 627, 14, 71, 28 });
                title.set_required(titles->text);
                if (auto result = title.analyze()) {
                    const auto match = std::ranges::find(titles->text, result->text);
                    const auto index = std::distance(titles->text.begin(), match);
                    if (match != titles->text.end() && index < 6) {
                        status.floor = static_cast<int>(index + 1);
                    }
                }
            }
        }
    }
    state["hud"] = json::object { { "life", number(life) },
                                  { "hope", number(hope) },
                                  { "ingots", number(ingots) },
                                  { "floor", status.floor > 0 ? json::value(status.floor) : json::value() } };
    return state;
}
