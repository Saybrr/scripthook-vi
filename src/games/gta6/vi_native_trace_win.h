// GAME-SPECIFIC (GTA VI), Windows: installs the native call tracer described in vi_native_trace.h.
// Off unless <game>\shvi\native_trace.txt exists. Writes <game>\shvi\native_trace.log (the previous
// session's log is kept as native_trace.prev.log). See docs/PHONE_LOGGER.md.
#pragma once
#include "core/native_table.h"

#include <cstdint>
#include <string>

namespace shvi::gta6::trace {

struct InstallContext {
    std::wstring shviDir;                      // <game>\shvi\ with the trailing separator
    const NativeTable* table = nullptr;        // the installed native table, or null when none loaded
    std::uint32_t build = 0;
    std::uintptr_t imageBase = 0;
    std::size_t imageSize = 0;
    bool (*readHandlerId)(std::uintptr_t fn, std::uint64_t* id) = nullptr;  // SEH-guarded
    std::uintptr_t (*currentThread)() = nullptr;  // the script thread in TLS, or 0
    bool (*inPlugin)() = nullptr;                 // true while a plugin's script runs on this thread
};

// Returns a one-line summary for shvi.log ("off" when there is no config file).
std::string Install(const InstallContext& ctx);

}  // namespace shvi::gta6::trace
