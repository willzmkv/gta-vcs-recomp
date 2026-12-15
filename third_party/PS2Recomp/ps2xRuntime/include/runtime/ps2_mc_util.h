// [gta-recomp][sa] Public runtime helper for MemoryCard JST (UTC+9) timestamp formatting (used by MemoryCard.cpp and selftest).
#pragma once

#include <cstdint>
#include <ctime>

namespace ps2_stubs
{
    // Fills 8-byte SceMcStDateTime { Resv2, Sec, Min, Hour, Day, Month, YearLE } in JST (UTC+9) or host local time.
    void formatMcDateTime(uint8_t out[8], std::time_t value, bool hostLocal);
}
