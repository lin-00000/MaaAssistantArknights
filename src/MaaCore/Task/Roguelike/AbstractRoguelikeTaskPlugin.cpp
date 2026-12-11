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
    for (const auto& [name, oper] : status.opers) {
        if (!name.empty()) {
            operators[name] = json::array {};
            if (oper.elite >= 0 && oper.elite <= 2) {
                elites[name] = oper.elite;
            }
        }
    }
    json::array items;
    for (const auto& name : status.collections) {
        if (!name.empty()) {
            items.push_back(name);
        }
    }
    return json::object { { "operators", std::move(operators) },
                          { "operator_elites", std::move(elites) },
                          { "items", std::move(items) } };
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
        if (recruit_page) {
            hope = sidecar_number(image, { 571, 19, 45, 28 });
        }
        else {
            Matcher flag(image);
            flag.set_task_info("Roguelike@HpFlag");
            if (flag.analyze()) {
                hope = sidecar_number(image, { 875, 18, 37, 31 });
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
