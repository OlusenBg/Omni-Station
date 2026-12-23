// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// 0.8.0 (agent G): the PS4 launcher's access to the emulated Switch profile (its name), for
// externals/ps4sup/ps4_username.cpp. Only the name is changed: the UUID and creation time are kept
// (saves belong to the UUID), and ProfileManager::SetProfileBase writes profiles.dat the usual way.

#ifdef __OPENORBIS__

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "common/fs/fs_util.h"
#include "common/fs/path_util.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/hle/service/acc/profile_manager.h"

extern "C" void ps4_username_startup(); // ps4sup/ps4_username.cpp
extern "C" void ps4_boot_trace(const char* stage);

namespace {
Core::System* g_system = nullptr;

std::optional<Common::UUID> CurrentUser() {
    if (!g_system)
        return std::nullopt;
    auto& manager = g_system->GetProfileManager();
    const int index = std::clamp(static_cast<int>(Settings::values.current_user.GetValue()), 0,
                                 static_cast<int>(Service::Account::MAX_USERS) - 1);
    auto user = manager.GetUser(static_cast<std::size_t>(index));
    if (!user || user->IsInvalid())
        user = manager.GetUser(0);
    if (!user || user->IsInvalid())
        return std::nullopt;
    return user;
}

// What profiles.dat on disk holds for this UUID (0x10 header, then 8 entries of 0xC8 bytes: uuid,
// uuid2, timestamp, 32-byte name, 0x80 extra) - to check that a rename really reached the disk.
bool NameOnDisk(const Common::UUID& uuid, const Service::Account::ProfileUsername& name) {
    const auto path = Common::FS::GetEdenPath(Common::FS::EdenPath::NANDDir) /
                      "system/save/8000000000000010/su/avators/profiles.dat";
    FILE* f = std::fopen(Common::FS::PathToUTF8String(path).c_str(), "rb");
    if (!f)
        return false;
    std::vector<u8> data(0x650);
    const bool read = std::fread(data.data(), 1, data.size(), f) == data.size();
    std::fclose(f);
    if (!read)
        return false;
    for (std::size_t i = 0; i < Service::Account::MAX_USERS; i++) {
        const u8* entry = data.data() + 0x10 + i * 0xC8;
        if (std::memcmp(entry, uuid.uuid.data(), 0x10) == 0)
            return std::memcmp(entry + 0x28, name.data(), name.size()) == 0;
    }
    return false;
}
} // namespace

// yuzu.cpp: once, after Core::System is constructed (the profiles are loaded) and before the launcher.
void PS4ProfileAttach(Core::System& system) {
    g_system = &system;
    ps4_username_startup();
}

extern "C" bool ps4_profile_get_name(char* name, int size) {
    if (size <= 0)
        return false;
    name[0] = 0;
    const auto user = CurrentUser();
    if (!user)
        return false;
    Service::Account::ProfileBase base{};
    if (!g_system->GetProfileManager().GetProfileBase(*user, base))
        return false;
    const auto& raw = base.username;
    const std::size_t len = std::find(raw.begin(), raw.end(), u8{0}) - raw.begin();
    const std::size_t n = std::min(len, static_cast<std::size_t>(size - 1));
    std::memcpy(name, raw.data(), n);
    name[n] = 0;
    return true;
}

extern "C" bool ps4_profile_set_name(const char* name) {
    const auto user = CurrentUser();
    if (!user || !name || !name[0])
        return false;
    auto& manager = g_system->GetProfileManager();
    Service::Account::ProfileBase base{};
    if (!manager.GetProfileBase(*user, base))
        return false;
    base.username.fill(0);
    std::memcpy(base.username.data(), name,
                std::min(std::strlen(name), base.username.size() - 1));
    // (base.user_uuid and base.timestamp are the profile's own: unchanged.)
    if (!manager.SetProfileBase(*user, base))
        return false;
    // SetProfileBase writes profiles.dat; check that it really did (it keeps the name in memory either way).
    Service::Account::ProfileBase check{};
    const bool ok = manager.GetProfileBase(*user, check) && check.username == base.username &&
                    check.user_uuid == *user && NameOnDisk(*user, base.username);
    char line[160];
    std::snprintf(line, sizeof(line), "username: profile %s renamed to \"%s\" (%s)", user->FormattedString().c_str(),
                  name, ok ? "saved to profiles.dat" : "NOT in profiles.dat");
    ps4_boot_trace(line);
    return ok;
}

#endif // __OPENORBIS__
