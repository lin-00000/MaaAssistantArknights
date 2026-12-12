#include "RoguelikeShoppingTaskPlugin.h"

#include <algorithm>
#include <array>

#include "Config/Miscellaneous/BattleDataConfig.h"
#include "Config/Roguelike/RoguelikeShoppingConfig.h"
#include "Config/TaskData.h"
#include "Controller/Controller.h"
#include "Task/ProcessTask.h"
#include "Task/Roguelike/BlackFlow/BlackFlowSession.h"
#include "Utils/Logger.hpp"
#include "Utils/StringMisc.hpp"
#include "Vision/Matcher.h"
#include "Vision/OCRer.h"
#include "Vision/RegionOCRer.h"

bool asst::RoguelikeShoppingTaskPlugin::verify(AsstMsg msg, const json::value& details) const
{
    if (details.get("subtask", std::string()) != "ProcessTask") {
        return false;
    }

    const std::string task = details.get("details", "task", "");
    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(m_config->get_theme());
    if (strategy_shopping && m_pending_purchase && m_blackflow_session) {
        if (msg == AsstMsg::SubTaskCompleted && task.ends_with("Roguelike@TraderRandomShoppingConfirm")) {
            m_pending = PendingWork::PurchaseConfirmed;
            return true;
        }
        if (msg == AsstMsg::SubTaskStart &&
            (task.ends_with("Roguelike@TraderRandomShoppingCancel") || task.ends_with("Roguelike@StageTraderLeave") ||
             task.ends_with("Roguelike@StageTraderLeaveConfirm"))) {
            m_pending = PendingWork::ClearPurchase;
            return true;
        }
    }
    if (msg != AsstMsg::SubTaskStart || !task.ends_with("Roguelike@TraderRandomShopping")) {
        return false;
    }
    if (m_config->get_mode() == RoguelikeMode::Investment && !m_config->get_invest_with_more_score()) {
        return false;
    }
    if (m_config->get_mode() == RoguelikeMode::Collectible && !m_config->get_collectible_mode_shopping()) {
        return false;
    }
    if (strategy_shopping) {
        m_pending = PendingWork::Buy;
    }
    return true;
}

void asst::RoguelikeShoppingTaskPlugin::reset_in_run_variables()
{
    m_pending = PendingWork::None;
    m_pending_purchase.reset();
}

bool asst::RoguelikeShoppingTaskPlugin::_run()
{
    LogTraceFunction;

    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(m_config->get_theme());
    if (strategy_shopping) {
        const PendingWork work = std::exchange(m_pending, PendingWork::None);
        if (work == PendingWork::PurchaseConfirmed) {
            const auto purchase = std::exchange(m_pending_purchase, std::nullopt);
            std::string error;
            if (purchase && !m_blackflow_session->apply_shopping_purchase(*purchase, &error)) {
                LogError << __FUNCTION__ << "BlackFlow shopping purchase failed" << error;
                return false;
            }
            return true;
        }
        if (work == PendingWork::ClearPurchase) {
            m_pending_purchase.reset();
            return true;
        }
        if (work != PendingWork::Buy) {
            return true;
        }
        m_pending_purchase.reset();
    }

    buy_once();
    const auto& theme = m_config->get_theme();
    if ((theme == RoguelikeTheme::Sami || theme == RoguelikeTheme::Sarkaz) &&
        // 界园可能没有免费刷新，先不进这里
        m_config->get_mode() == RoguelikeMode::Exp) {
        // 点击刷新
        sleep(500);
        bool ret = ProcessTask(*this, { theme + "@Roguelike@StageTraderRefresh" }).run();
        ret = ret && ProcessTask(*this, { theme + "@Roguelike@StageTraderRefreshConfirm" })
                         .set_retry_times(RetryTimesDefault)
                         .run();
        if (ret) {
            buy_once();
        }
    }

    sleep(1000);

    return true;
}

bool asst::RoguelikeShoppingTaskPlugin::buy_once()
{
    LogTraceFunction;

    const auto& theme = m_config->get_theme();
    const bool strategy_shopping = RoguelikeShopping.strategy_shopping_enabled(theme);

    if (strategy_shopping && m_blackflow_session) {
        // 同店确认购买后事实可能变化，下一笔购买重新选表。
        const auto shopping = m_blackflow_session->shopping_rule();
        auto& status = m_config->status();
        status.shopping_buy_table = shopping ? shopping->get().buy_table : "default";
        status.shopping_sell_table = shopping ? shopping->get().sell_table : std::string();
    }

    auto image = ctrler()->get_image();
    OCRer analyzer(image);
    analyzer.set_task_info("RoguelikeTraderShoppingOcr");
    if (!analyzer.analyze()) {
        return false;
    }

    bool no_longer_buy = m_config->status().trader_no_longer_buy;

    std::unordered_map<battle::Role, size_t> map_roles_count;
    std::unordered_map<battle::Role, std::array<size_t, 6>> map_wait_promotion;
    size_t total_wait_promotion = 0;
    std::unordered_set<std::string> chars_list;
    for (const auto& [name, oper] : m_config->status().opers) {
        int elite = oper.elite;
        int level = oper.level;
        Log.info(name, elite, level);

        // 等级太低的干员没必要为他专门买收藏品什么的
        if (level < 60) {
            continue;
        }

        chars_list.emplace(name);

        if (name == "阿米娅") {
            map_roles_count[battle::Role::Caster] += 1;
            map_roles_count[battle::Role::Warrior] += 1;
            map_roles_count[battle::Role::Medic] += 1;
            if (elite == 1 && level == 70) {
                total_wait_promotion += 1;
                map_wait_promotion[battle::Role::Caster][5 - 1] += 1;
                map_wait_promotion[battle::Role::Warrior][5 - 1] += 1;
                map_wait_promotion[battle::Role::Medic][5 - 1] += 1;
            }
        }
        else {
            battle::Role role = BattleData.get_first_role(name);
            map_roles_count[role] += 1;

            static const std::unordered_map<int, int> RarityPromotionLevel = {
                { 0, INT_MAX }, { 1, INT_MAX }, { 2, INT_MAX }, { 3, INT_MAX }, { 4, 60 }, { 5, 70 }, { 6, 80 },
            };
            int rarity = BattleData.get_rarity(battle::Role::Unknown, name);
            if (elite == 1 && level >= RarityPromotionLevel.at(rarity)) {
                total_wait_promotion += 1;
                map_wait_promotion[role][rarity - 1] += 1;
            }
        }
    }

    const auto& raw_result = analyzer.get_result();
    auto& inventory = m_config->status().observed;
    if (inventory.purchase) {
        auto prior = std::move(*inventory.purchase);
        inventory.purchase.reset();
        // A click, or a confirmation button alone, cannot establish that an item arrived.
        if (prior.prompt && !raw_result.empty() &&
            std::ranges::none_of(raw_result, [&](const auto& row) { return row.text == prior.label; })) {
            const int balance = sidecar_state(image).get("hud", "ingots", -1);
            if (balance >= 0 && prior.balance - balance == prior.price) {
                inventory.collections.emplace_back(std::move(prior.item));
                m_config->sidecar.confirm_purchase(prior.price);
            }
        }
    }

    struct Label
    {
        TextRect item;
        Rect currency_icon;
    };

    std::vector<Label> result;
    Matcher matcher_analyzer;
    matcher_analyzer.set_image(image);
    matcher_analyzer.set_task_info("RoguelikeTraderShopping");
    for (auto& item : raw_result) {
        matcher_analyzer.set_roi(item.rect.move({ -20, 130, 200, 80 }));
        if (const auto match = matcher_analyzer.analyze()) {
            result.push_back({ item, match->rect });
        }
    }

    // bool bought = false;
    const auto& all_goods = strategy_shopping
                                ? RoguelikeShopping.get_goods(theme, m_config->status().shopping_buy_table)
                                : RoguelikeShopping.get_goods(theme);
    const auto wallet = strategy_shopping ? read_wallet(image) : std::nullopt;
    std::vector<std::string> all_foldartal = m_config->get_theme() == RoguelikeTheme::Sami
                                                 ? Task.get<OcrTaskInfo>("Sami@Roguelike@FoldartalGainOcr")->text
                                                 : std::vector<std::string>();
    auto buy = [&](const RoguelikeGoods& goods, const Rect& rect) {
        // 这里仅点一下收藏品，原本的 ProcessTask 还会再点一下，但它是由 rect_move
        // 的，保证不会点出去 即 ProcessTask 多点的那一下会点到不影响的地方 然后继续走 next 里确认
        // or 取消等等的逻辑
        const bool sent = ctrler()->click(rect);
        if (!sent) {
            return false;
        }
        Log.info("Ready to buy", goods.name);
        if (strategy_shopping && m_blackflow_session) {
            m_pending_purchase = goods.name;
        }
        // bought = true;
        if (m_config->get_theme() == RoguelikeTheme::Sami) {
            auto iter = std::find(all_foldartal.begin(), all_foldartal.end(), goods.name);
            if (iter != all_foldartal.end()) {
                // 把goods.name存到密文板overview里
                m_config->status().foldartal_list.emplace_back(goods.name);
            }
        }
        // 把goods.name存到已获得藏品里
        m_config->status().collections.emplace_back(goods.name);
        if (goods.no_longer_buy) {
            m_config->status().trader_no_longer_buy = true;
        }
        return true;
    };

    struct Offer
    {
        const RoguelikeGoods& goods;
        const Label& label;
    };

    std::vector<Offer> offers;
    for (const auto& goods : all_goods) {
        if (need_exit()) {
            return false;
        }
        if (no_longer_buy && !goods.ignore_no_longer_buy) {
            continue;
        }

        // 在萨米肉鸽刷坍缩范式时不再购买会减少坍缩值的藏品
        if (m_config->get_mode() == RoguelikeMode::CLP_PDS && goods.decrease_collapse) {
            continue;
        }

        auto find_it = std::ranges::find_if(result, [&](const Label& label) {
            const auto& text = label.item.text;
            return text.find(goods.name) != std::string::npos || goods.name.find(text) != std::string::npos;
        });
        if (find_it == result.cend()) {
            continue;
        }

        if (strategy_shopping && goods.price && wallet && *goods.price > *wallet) {
            LogTrace << __FUNCTION__ << "Ready to buy" << goods.name << "but the wallet is not enough, skip"
                     << *goods.price << *wallet;
            continue;
        }

        if (!goods.roles.empty()) {
            bool role_matched = false;
            for (const auto& role : goods.roles) {
                if (map_roles_count[role] != 0) {
                    role_matched = true;
                    break;
                }
            }
            if (!role_matched) {
                Log.trace("Ready to buy", goods.name, ", but there is no such professional operator, skip");
                continue;
            }
        }

        if (goods.promotion != 0) {
            if (total_wait_promotion == 0) {
                Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                continue;
            }
            if (!goods.roles.empty()) {
                bool role_matched = false;
                for (const auto& role : goods.roles) {
                    size_t sum_wait_promotion = 0;
                    for (int rarity = 0; rarity < goods.promotion_rarity; ++rarity) {
                        sum_wait_promotion += map_wait_promotion[role][rarity];
                    }
                    if (sum_wait_promotion != 0) {
                        role_matched = true;
                        break;
                    }
                }
                if (!role_matched) {
                    Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                    continue;
                }
            }
            else {
                size_t sum_wait_promotion = 0;
                for (const auto& [role, arr] : map_wait_promotion) {
                    for (int rarity = 0; rarity < goods.promotion_rarity; ++rarity) {
                        sum_wait_promotion += arr[rarity];
                    }
                }
                if (sum_wait_promotion == 0) {
                    Log.trace("Ready to buy", goods.name, ", but there is no one waiting for promotion, skip");
                    continue;
                }
            }
        }

        if (!goods.chars.empty()) {
            if (std::ranges::find_first_of(chars_list, goods.chars) == chars_list.cend()) {
                Log.trace("Ready to buy", goods.name, ", but there is no such character, skip");
                continue;
            }
        }

        if (!m_config->sidecar.enabled()) {
            buy(goods, find_it->item.rect);
            return true;
        }
        // Multiple configured names can match the same OCR box. Keep its original highest-priority match.
        if (std::ranges::none_of(offers, [&](const Offer& offer) { return &offer.label == &*find_it; })) {
            offers.push_back({ goods, *find_it });
        }
    }
    if (!offers.empty()) {
        std::vector<SidecarClient::Candidate> candidates;
        for (size_t index = 0; index < offers.size(); ++index) {
            auto price = offers[index].goods.price;
            if (theme == RoguelikeTheme::JieGarden) {
                // The matched ingot icon moves with the displayed (possibly discounted) price.
                const auto& icon = offers[index].label.currency_icon;
                price = sidecar_number(image, icon.move({ icon.width, -5, 47, 39 }));
            }
            candidates.push_back(
                { index, offers[index].goods.name, theme == RoguelikeTheme::JieGarden || price.has_value(), price });
        }
        auto state = sidecar_state(image);
        if (wallet) {
            state["hud"]["ingots"] = *wallet;
        }
        const int prior_balance = state.get("hud", "ingots", -1);
        const auto decision = m_config->sidecar.decide_macro("shop", candidates, 0, std::move(state));
        if (!decision.candidate) {
            decision.execution(std::nullopt, false, std::nullopt, "no_eligible_offer");
            return true;
        }
        const auto purchase = [&](size_t index, const Rect& rect, int balance) {
            const auto sent = buy(offers[index].goods, rect);
            if (sent && theme == RoguelikeTheme::JieGarden && candidates[index].cost && *candidates[index].cost > 0 &&
                balance >= *candidates[index].cost) {
                inventory.purchase = RoguelikeObservedInventory::Purchase { offers[index].goods.name,
                                                                            offers[index].label.item.text,
                                                                            *candidates[index].cost,
                                                                            balance };
            }
            m_config->sidecar.follow_click(decision, "shop", index, sent);
        };
        const auto selected = *decision.candidate;
        if (!m_config->sidecar.macro_active() || (theme != RoguelikeTheme::JieGarden && selected == 0)) {
            purchase(selected, offers[selected].label.item.rect, prior_balance);
            return true;
        }

        const auto current = ctrler()->get_image();
        if (current.empty()) {
            decision.execution(std::nullopt, false, std::nullopt, "empty_frame");
            return false;
        }
        OCRer names(current);
        names.set_task_info("RoguelikeTraderShoppingOcr");
        const auto labels = names.analyze();
        if (!labels) {
            decision.execution(std::nullopt, false, std::nullopt, "labels_unreadable");
            return false;
        }
        const int available = theme == RoguelikeTheme::JieGarden ? sidecar_state(current).get("hud", "ingots", -1)
                                                                 : read_wallet(current).value_or(-1);

        struct ObservedOffer
        {
            Rect rect;
            bool payable;
        };

        const auto observe_offer = [&](size_t index) -> std::optional<ObservedOffer> {
            const auto& label = offers[index].label;
            const auto& item = label.item;
            const auto same_item = [&](const auto& entry) {
                // OCR boxes can expand while the shop animates. Also check the currency anchor.
                const auto overlap = make_rect<cv::Rect>(entry.rect) & make_rect<cv::Rect>(item.rect);
                return entry.text == item.text &&
                       overlap.area() * 100 >= std::max(item.rect.area(), entry.rect.area()) * 60;
            };
            if (std::ranges::count_if(*labels, same_item) != 1) {
                LogWarn << __FUNCTION__ << "Shop offer changed before purchase";
                return std::nullopt;
            }
            const auto rect = std::ranges::find_if(*labels, same_item)->rect;
            Matcher currency(current);
            currency.set_task_info("RoguelikeTraderShopping");
            currency.set_roi(rect.move({ -20, 130, 200, 80 }));
            const auto match = currency.analyze();
            if (!match || std::abs(label.currency_icon.x - match->rect.x) > 12 ||
                std::abs(label.currency_icon.y - match->rect.y) > 12) {
                return std::nullopt;
            }
            const auto price = sidecar_number(current, match->rect.move({ match->rect.width, -5, 47, 39 }));
            if (!price || *price < 0 || price != candidates[index].cost || (*price > 0 && *price > available)) {
                LogWarn << __FUNCTION__ << "Shop price or wallet changed before purchase";
                return ObservedOffer { rect, false };
            }
            return ObservedOffer { rect, true };
        };
        const auto proposed = observe_offer(selected);
        if (!proposed) {
            decision.execution(std::nullopt, false, std::nullopt, "page_changed");
            return false; // The original page could not be identified.
        }
        if (!decision.expired()) {
            if (!proposed->payable) {
                decision.execution(std::nullopt, false, std::nullopt, "price_or_wallet_changed");
                return false;
            }
            purchase(selected, proposed->rect, available);
        }
        else if (const auto native = observe_offer(0); native && native->payable) {
            purchase(0, native->rect, available);
        }
        else {
            decision.execution(std::nullopt, false, std::nullopt, "expired_no_safe_native");
        }
    }
    /*
    if (!bought) {
        // 如果什么都没买，即使有商品，说明也是不需要买的，这里强制离开商店，后面让 ProcessTask
    继续跑 return ProcessTask(*this, { "RoguelikeTraderShoppingOver" }).run();
    }
    */
    return true;
}

std::optional<int> asst::RoguelikeShoppingTaskPlugin::read_wallet(const cv::Mat& image) const
{
    const std::string themed_task = m_config->get_theme() + "@Roguelike@StageTraderInvest-Wallet";
    const std::string task_name = Task.get(themed_task) != nullptr ? themed_task : "Roguelike@StageTraderInvest-Wallet";
    RegionOCRer ocr(image);
    ocr.set_task_info(task_name);
    ocr.set_use_raw(false);
    ocr.set_replace(Task.get<OcrTaskInfo>("NumberOcrReplace")->replace_map);
    int wallet = 0;
    if (!ocr.analyze() || !utils::chars_to_number(ocr.get_result().text, wallet)) {
        return std::nullopt;
    }
    return wallet;
}
