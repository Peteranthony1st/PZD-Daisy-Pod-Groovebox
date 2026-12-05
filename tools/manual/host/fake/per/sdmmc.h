#pragma once
#include "ff.h"
#include <cstdint>
// The HAL's SD handle, as far as PerformanceStore::Remount() uses it.
struct SD_HandleTypeDef
{
    uint32_t ErrorCode = 0;
};
inline int HAL_SD_DeInit(SD_HandleTypeDef*) { return 0; }
#define __HAL_RCC_SDMMC1_FORCE_RESET()
#define __HAL_RCC_SDMMC1_RELEASE_RESET()
namespace daisy
{
class SdmmcHandler
{
  public:
    struct Config
    {
        enum class Speed
        {
            SLOW,
            MEDIUM_SLOW,
            STANDARD,
            FAST,
            VERY_FAST
        };
        Speed speed = Speed::FAST;
        int   width = 4;
        bool  clock_powersave = false;
        void  Defaults() {}
    };
    using Speed = Config::Speed;
    int Init(const Config&) { return 0; }
};
} // namespace daisy
