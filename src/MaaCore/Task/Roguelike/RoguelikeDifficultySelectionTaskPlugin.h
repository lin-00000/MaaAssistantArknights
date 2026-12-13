#pragma once
#include "AbstractRoguelikeTaskPlugin.h"

namespace asst
{
class RoguelikeDifficultySelectionTaskPlugin : public AbstractRoguelikeTaskPlugin
{
public:
    using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    virtual ~RoguelikeDifficultySelectionTaskPlugin() override = default;
    virtual bool verify(AsstMsg msg, const json::value& details) const override;
    virtual bool load_params(const json::value& params) override;

protected:
    virtual bool _run() override;

private:
    int detect_current_difficulty() const;
    int detect_current_difficulty(const cv::Mat& image) const;
    bool confirm_jie_garden_difficulty();
    bool guard_start() const;
    mutable Rect m_start_rect;
    bool select_difficulty(const int difficulty = 0);

    int m_current_difficulty = -1;
    mutable bool m_has_changed = false;

    mutable int m_collectible_difficulty = -1;
};
}
