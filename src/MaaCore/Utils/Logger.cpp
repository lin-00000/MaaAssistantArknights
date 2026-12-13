#include "Utils/Logger.hpp"

const char* asst::Logger::build_version() noexcept
{
    return MAA_VERSION;
}

const char* asst::Logger::build_date() noexcept
{
    return __DATE__;
}

const char* asst::Logger::build_time() noexcept
{
    return __TIME__;
}
