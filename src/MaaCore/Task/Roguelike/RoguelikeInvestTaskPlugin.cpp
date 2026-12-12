#include "RoguelikeInvestTaskPlugin.h"

#include <chrono>

#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Task/Roguelike/RoguelikeControlTaskPlugin.h"
#include "Utils/Logger.hpp"
#include "Vision/Matcher.h"
#include "Vision/OCRer.h"
#include "Vision/RegionOCRer.h"

bool asst::RoguelikeInvestTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (msg != AsstMsg::SubTaskStart || details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    const auto& task = details.get("details", "task", "");
    m_recover_empty_recruit = task == "JieGarden@Roguelike@InvestEmptyRecruit";
    return m_recover_empty_recruit ||
           (!m_invset_error && task.ends_with("Roguelike@StageTraderInvestConfirm") && m_invest_count < m_maximum);
}

bool asst::RoguelikeInvestTaskPlugin::load_params(const json::value& params)
{
    m_maximum = params.get("investments_count", INT_MAX);
    m_stop_when_full = params.get("stop_when_investment_full", false);

    return true;
}

bool asst::RoguelikeInvestTaskPlugin::_run()
{
    if (m_recover_empty_recruit) {
        const auto image = ctrler()->get_image();
        if (!image.empty()) {
            OCRer empty(image);
            empty.set_task_info("JieGarden@Roguelike@InvestEmptyRecruit");
            Matcher recruit(image);
            recruit.set_task_info("JieGarden@Roguelike@ChooseOperFlag");
            Matcher give_up(image);
            give_up.set_task_info("JieGarden@RoguelikeRecruit-GiveUp");
            if (auto button = give_up.analyze(); button && recruit.analyze() && empty.analyze() && !need_exit()) {
                LogInfo << __FUNCTION__ << "leaving confirmed empty recruitment after investment";
                ctrler()->click(button->rect);
                return true;
            }
        }
        LogWarn << __FUNCTION__ << "empty recruitment changed before input";
        return true;
    }
    return m_config->get_theme() == RoguelikeTheme::JieGarden ? invest_jiegarden() : invest();
}

bool asst::RoguelikeInvestTaskPlugin::invest_jiegarden()
{
    LogTraceFunction;

    const auto started = std::chrono::steady_clock::now();
    std::optional<int> deposit;
    std::optional<int> initial;
    int count = 0;
    bool outstanding = false;
    int observations_without_progress = 0;
    const int count_limit = m_maximum - m_invest_count;
    const std::string confirm_task = m_config->get_theme() + "@Roguelike@StageTraderInvestConfirm";
    std::string reason = "observation_timeout";
    const auto match = [](const cv::Mat& image, const std::string& task) {
        Matcher matcher(image);
        matcher.set_task_info(task);
        return matcher.analyze();
    };
    const auto valid_balance = [&](const std::optional<int>& balance) {
        return balance && *balance >= 0 && *balance <= 999 &&
               (!deposit || *balance == *deposit || (outstanding && *balance == *deposit + 1));
    };
    while (!need_exit() && observations_without_progress < 16) {
        sleep(200);
        if (need_exit()) {
            break;
        }
        ++observations_without_progress;
        auto image = ctrler()->get_image();
        if (image.empty()) {
            continue;
        }
        if (match(image, "Roguelike@StageTraderInvestSystemError")) {
            m_invset_error = true;
            reason = "machine_error";
            sleep(500); // Wait for the balance to move into its error-state ROI.
            if (!need_exit()) {
                auto settled = ctrler()->get_image();
                if (!settled.empty() && match(settled, "Roguelike@StageTraderInvestSystemError")) {
                    const auto balance = get_deposit_when_error(settled);
                    if (valid_balance(balance)) {
                        if (deposit) {
                            count += *balance - *deposit;
                        }
                        deposit = balance;
                        outstanding = false;
                    }
                }
            }
            break;
        }
        if (!match(image, "Roguelike@StageTraderInvest-Arrow")) {
            if (match(image, "JieGarden@Roguelike@ChooseOperFlag") &&
                match(image, "JieGarden@RoguelikeRecruit-GiveUp")) {
                reason = "recruitment_page";
                break;
            }
            continue;
        }
        const auto balance = get_deposit(image);
        if (!valid_balance(balance)) {
            continue;
        }
        if (!initial) {
            initial = balance;
        }
        if (deposit && *balance > *deposit) {
            ++count;
            outstanding = false;
            observations_without_progress = 0;
        }
        deposit = balance;
        if (*deposit == 999 || count >= count_limit) {
            reason = "limit";
            break;
        }
        if (outstanding) {
            continue;
        }
        const auto wallet = get_wallet(image);
        if (!wallet || *wallet < 0) {
            continue;
        }
        if (*wallet == 0) {
            reason = "wallet_empty";
            break;
        }
        if (auto button = match(image, confirm_task); button && !need_exit()) {
            // Delivery may be uncertain even when the controller reports an error.
            outstanding = true;
            if (!ctrler()->click(button->rect)) {
                reason = "input_unconfirmed";
                break;
            }
        }
    }
    if (need_exit()) {
        reason = "stopped";
    }
    if (reason == "observation_timeout" || reason == "input_unconfirmed") {
        LogWarn << __FUNCTION__ << "investment observation ended" << reason << "unconfirmed input" << outstanding;
        save_img(utils::path("debug") / utils::path("roguelike") / utils::path("invest_system"));
    }

    if (m_config->sidecar.enabled()) {
        const auto elapsed = std::chrono::steady_clock::now() - started;
        json::value investment =
            json::object { { "outcome", outstanding ? "input_unconfirmed" : reason },
                           { "before", initial ? json::value(*initial) : json::value() },
                           { "after", deposit ? json::value(*deposit) : json::value() },
                           { "count", count },
                           { "elapsed_ms", std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() } };
        m_config->sidecar.sync_observation(json::object { { "investment", std::move(investment) } });
    }
    return finish_round(count, deposit, reason, outstanding);
}

bool asst::RoguelikeInvestTaskPlugin::invest()
{
    LogTraceFunction;

    auto image = ctrler()->get_image();
    int count = 0;                     // 当次已投资的个数
    int retry = 0;                     // 重试次数
    auto deposit = get_deposit(image); // 当前的存款
    // auto wallet = get_wallet(image); // 当前的钱包余额
    int count_limit = m_maximum - m_invest_count; // 可用投资次数
    const auto& settlement = [&](auto& image) {
        int retry = 0;
        while (!need_exit()) {
            if (auto ocr = get_deposit(image); ocr) {
                if (*ocr >= 0 && *ocr <= 999 && *ocr >= *deposit) {
                    count += *ocr - *deposit;
                    deposit = *ocr;
                    break;
                }
            }
            if (retry++ > 5) {
                Log.error(__FUNCTION__, "failed to get deposit in investable state");
                save_img(utils::path("debug") / utils::path("roguelike") / utils::path("invest_system"));
                break;
            }
            sleep(500);
            image = ctrler()->get_image();
        }
    };
    // 投资确认按钮
    const auto& click_rect = Task.get("Roguelike@StageTraderInvest-Confirm")->specific_rect;
    LogInfo << __FUNCTION__ << "start investing, deposit: " << deposit.value_or(-1)
            << ", investable count: " << count_limit;
    while (!need_exit() && deposit && *deposit < 999 && count_limit - count > 0) {
        int times = std::min(15, count_limit - count);
        while (!need_exit() && times > 0) {
            ctrler()->click(click_rect);
            sleep(100);
            times--;
        }
        if (count_limit - count < 5) {
            sleep(500);
        }
        image = ctrler()->get_image();
        if (is_investment_available(image)) {          // 检查是否处于可投资状态
            const auto& wallet_ = get_wallet(image);   // 获取当前钱包余额
            const auto& deposit_ = get_deposit(image); // 获取当前存款
            if (!wallet_) {
                Log.error(__FUNCTION__, "failed to get wallet balance");
            }
            if (wallet_ && *wallet_ == 0) { // 手头没钱了
                Log.info(__FUNCTION__, "no money left, exit investing");
                settlement(image);
                break;
            }
            else if (!deposit_ || *deposit_ < 0 || *deposit_ > 999 || deposit.value_or(-1) == *deposit_) {
                Log.warn(__FUNCTION__, "abnormal deposit, retry: ", ++retry);
            }
            else if (deposit_) {
                count += *deposit_ - *deposit;
                deposit = *deposit_;
                retry = 0;
            }
            if (retry == 0) {
                continue;
            }
            else if (retry > 20) {
                Log.error(__FUNCTION__, "invest failed after too many retries, exit investing");
                save_img(utils::path("debug") / utils::path("roguelike") / utils::path("invest_system"));
                break;
            }
            else {
                sleep(200);
            }
        }
        else if (is_investment_error(image)) {
            m_invset_error = true;
            Log.info(__FUNCTION__, "invest system error, exit investing");

            sleep(500); // 此处UI有一个从左往右的移动，等待后重新截图，防止UI错位
            auto ocr = get_deposit_when_error(ctrler()->get_image());
            if (ocr) {
                // 可继续投资 / 到达投资上限999
                count += *ocr - deposit.value_or(0);
                deposit = *ocr;
            }
            else {
                Log.error(__FUNCTION__, "failed to get deposit in error state");
                save_img(utils::path("debug") / utils::path("roguelike") / utils::path("invest_system"));
            }

            break;
        }
        else {
            Log.error(__FUNCTION__, "unknown state, investing aborted");
            return false;
        }
    }

    return finish_round(count, deposit);
}

bool asst::RoguelikeInvestTaskPlugin::finish_round(
    int count,
    std::optional<int> deposit,
    const std::string& reason,
    bool outstanding)
{
    const int count_limit = m_maximum - m_invest_count;
    const auto total = count + m_invest_count;

    auto info = basic_info_with_what("RoguelikeInvestment");
    info["details"]["count"] = count;
    info["details"]["total"] = total;
    info["details"]["deposit"] = deposit.value_or(-1);
    if (!reason.empty()) {
        info["details"]["end_reason"] = reason;
        info["details"]["unconfirmed_input"] = outstanding;
    }
    callback(AsstMsg::SubTaskExtraInfo, info);

    LogInfo << __FUNCTION__ << "invest round finished, count: " << count << ", total: " << total
            << "; deposit: " << (deposit ? *deposit : -1);
    m_invest_count = total;

    if (count >= 0 && count_limit <= count) {
        Log.info(__FUNCTION__, "investment reached the configured limit: ", m_maximum);
        auto cb = basic_info_with_what("RoguelikeInvestmentReachLimit");
        cb["details"]["limit"] = m_maximum;
        callback(AsstMsg::SubTaskExtraInfo, cb);
        stop_roguelike();
        return true;
    }
    if (deposit.value_or(0) < 999) {
    }
    else if (m_stop_when_full) {
        Log.info(__FUNCTION__, "deposit is full");
        auto cb = basic_info_with_what("RoguelikeInvestmentReachFull");
        callback(AsstMsg::SubTaskExtraInfo, cb);
        stop_roguelike();
        return true;
    }
    else if (auto ptr = dynamic_cast<ProcessTask*>(m_task_ptr)) {
        ptr->set_times_limit("Roguelike@StageTraderInvestSystem", 0);
        return true;
    }
    else {
        LogError << __FUNCTION__ << "Could not cast m_task_ptr to ProcessTask, unable to set times limit";
    }

    return true;
}

std::optional<int> asst::RoguelikeInvestTaskPlugin::ocr_count(const auto& img, const auto& task_name) const
{
    const auto& number_replace = Task.get<OcrTaskInfo>("NumberOcrReplace")->replace_map;
    auto task_replace = Task.get<OcrTaskInfo>(task_name)->replace_map;
    auto merge_map = std::vector(number_replace);
    std::ranges::copy(task_replace, std::back_inserter(merge_map));

    RegionOCRer ocr(img);
    ocr.set_task_info(task_name);
    ocr.set_use_raw(false);
    ocr.set_replace(merge_map);
    if (!ocr.analyze()) {
        Log.error(__FUNCTION__, "unable to analyze current investment count. task:", task_name);
        return std::nullopt;
    }
    int count = 0;
    if (!utils::chars_to_number(ocr.get_result().text, count)) {
        LogError << __FUNCTION__ << "unable to convert current investment count<" << ocr.get_result().text
                 << "> to number.";
        return std::nullopt;
    }
    return count;
}

bool asst::RoguelikeInvestTaskPlugin::is_investment_available(const cv::Mat& image) const
{
    auto task = ProcessTask(*this, { "Roguelike@StageTraderInvest-Arrow" });
    task.set_reusable_image(image).set_task_delay(0).set_retry_times(0);
    return task.run();
}

bool asst::RoguelikeInvestTaskPlugin::is_investment_error(const cv::Mat& image) const
{
    auto task = ProcessTask(*this, { "Roguelike@StageTraderInvestSystemError" });
    task.set_reusable_image(image)
        .set_task_delay(0)
        .set_times_limit("Roguelike@StageTraderInvestSystemError", 0)
        .set_retry_times(0);
    return task.run();
}

std::optional<int> asst::RoguelikeInvestTaskPlugin::get_deposit(const cv::Mat& image) const
{
    return ocr_count(image, "Roguelike@StageTraderInvest-Deposit");
}

std::optional<int> asst::RoguelikeInvestTaskPlugin::get_deposit_when_error(const cv::Mat& image) const
{
    return ocr_count(image, "Roguelike@StageTraderInvestError-Count");
}

std::optional<int> asst::RoguelikeInvestTaskPlugin::get_wallet(const cv::Mat& image) const
{
    const std::string themed_task = m_config->get_theme() + "@Roguelike@StageTraderInvest-Wallet";
    return ocr_count(image, Task.get(themed_task) != nullptr ? themed_task : "Roguelike@StageTraderInvest-Wallet");
}

void asst::RoguelikeInvestTaskPlugin::stop_roguelike() const
{
    m_control_ptr->exit_then_stop(true);
    m_task_ptr->set_enable(false);
}
