#pragma once
#include "AbstractRoguelikeTaskPlugin.h"

namespace asst
{
class RoguelikeResetTaskPlugin : public AbstractRoguelikeTaskPlugin
{
public:
    using AbstractRoguelikeTaskPlugin::AbstractRoguelikeTaskPlugin;
    virtual ~RoguelikeResetTaskPlugin() = default;

    virtual bool verify(AsstMsg msg, const json::value& details) const override;

protected:
    virtual bool _run() override;

private:
    bool verify_recruit_panel();
    bool stop_recruit(const char* reason);
    mutable bool m_check_panel = false;
    mutable bool m_unexpected_give_up = false;
};
}
