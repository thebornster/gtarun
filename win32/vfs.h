// Windows path view of the host file system. The game directory appears as C:\GTA and the rest of C:\ is
// a host directory standing in for the system drive.
#pragma once

#include <string>

namespace w32 {

void vfs_init(const std::string &game_dir, const std::string &drive_c);
// Absolute Windows path for a guest path (relative paths resolve against the current directory).
std::string vfs_full(const std::string &win);
// Host path for a guest path. Existing components are matched case-insensitively.
std::string vfs_host(const std::string &win);
std::string vfs_cwd();
bool vfs_chdir(const std::string &win);
extern const char *const kGameDirWin;

} // namespace w32
