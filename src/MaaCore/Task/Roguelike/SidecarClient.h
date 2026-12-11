#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace asst
{
class SidecarClient
{
public:
    struct Candidate
    {
        size_t index;
        std::string name;
    };

    SidecarClient();
    ~SidecarClient();

    bool enabled() const { return m_worker != nullptr; }

    void reset_run();
    void ensure_run_started();
    void sync_run(bool game_pass, int floor);
    size_t decide_macro(std::string scene, std::vector<Candidate> candidates, size_t fallback, std::string name = {});

private:
    struct Worker;
    std::unique_ptr<Worker> m_worker;
};
}
