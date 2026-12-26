// Stand-ins for the emulator's logging and assert handlers (host test only).
#include <cstdio>
#include <cstdlib>
#include "common/logging.h"
void AssertFailSoftImpl() { std::printf("assert (soft)\n"); }
[[noreturn]] void AssertFatalImpl() { std::printf("assert (fatal)\n"); std::abort(); }
namespace Common::Log {
void FmtLogMessageImpl(Class, Level, const char*, unsigned int, const char*, fmt::string_view, const fmt::format_args&) {}
}
#include <array>
#include <filesystem>
#include <string>
#include "common/fs/path_util.h"
#include "common/time_zone.h"
namespace Common::FS {
const std::filesystem::path& GetEdenPath(EdenPath) { static std::filesystem::path p{"/tmp"}; return p; }
std::string PathToUTF8String(const std::filesystem::path& p) { return p.string(); }
}
namespace Common::TimeZone {
const std::array<const char*, 46>& GetTimeZoneStrings() { static std::array<const char*, 46> a{}; return a; }
std::string FindSystemTimeZone() { return "UTC"; }
}
#include "common/thread.h"
namespace Common {
void SetCurrentThreadPriority(ThreadPriority) {}
void SetCurrentThreadName(const char*) {}
void SetCurrentThreadToEfficiencyCores() {}
void SetCurrentThreadToBackgroundWork() {}
void SetCurrentThreadToAllCores() {}
}
