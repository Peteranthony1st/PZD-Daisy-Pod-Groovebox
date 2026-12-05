// Host stand-in for FatFs's driver table (ff_gen_drv.h): just enough for
// PerformanceStore::Remount() to clear the SD drive's start-up flag.
#pragma once
#include <cstdint>
typedef struct
{
    int unused;
} Diskio_drvTypeDef;
typedef struct
{
    uint8_t                  is_initialized[4];
    const Diskio_drvTypeDef* drv[4];
    uint8_t                  lun[4];
    volatile uint8_t         nbr;
} Disk_drvTypeDef;
