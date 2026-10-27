#include "vfs.h"

#include <dirent.h>
#include <sys/stat.h>

#include <cctype>
#include <mutex>
#include <vector>

namespace w32 {

const char *const kGameDirWin = "C:\\GTA";

namespace {

std::string g_game, g_drive_c;
std::string g_cwd = "C:\\GTA";
std::mutex g_m;

std::string lower(std::string s) {
    for (auto &ch : s)
        ch = char(std::tolower((unsigned char)ch));
    return s;
}

std::vector<std::string> split(const std::string &p) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : p) {
        if (ch == '\\' || ch == '/') {
            if (!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

// Finds name in dir ignoring case; returns name unchanged when absent.
std::string match(const std::string &dir, const std::string &name) {
    struct stat st;
    if (stat((dir + "/" + name).c_str(), &st) == 0)
        return name;
    std::string want = lower(name);
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            if (lower(e->d_name) == want) {
                std::string n = e->d_name;
                closedir(d);
                return n;
            }
        }
        closedir(d);
    }
    return name;
}

} // namespace

void vfs_init(const std::string &game_dir, const std::string &drive_c) {
    g_game = game_dir;
    g_drive_c = drive_c;
    mkdir(drive_c.c_str(), 0755);
    mkdir((drive_c + "/My Documents").c_str(), 0755);
    mkdir((drive_c + "/Application Data").c_str(), 0755);
}

std::string vfs_full(const std::string &win) {
    std::string p = win;
    std::string base;
    if (p.size() >= 2 && p[1] == ':') {
        base = std::string(1, char(std::toupper((unsigned char)p[0]))) + ":";
        p = p.substr(2);
        if (p.empty() || (p[0] != '\\' && p[0] != '/'))
            p = "\\" + p; // "C:foo" relative to that drive's root is close enough
    } else if (!p.empty() && (p[0] == '\\' || p[0] == '/')) {
        base = "C:";
    } else {
        std::lock_guard<std::mutex> l(g_m);
        base = g_cwd;
        p = "\\" + p;
    }
    std::vector<std::string> parts = split(base.substr(2) + p), out;
    for (auto s : parts) {
        // Win32 drops trailing spaces and dots from path components ("DEFAULT.IDE " opens DEFAULT.IDE).
        if (s != "." && s != "..")
            while (!s.empty() && (s.back() == ' ' || s.back() == '.'))
                s.pop_back();
        if (s.empty() || s == ".")
            continue;
        if (s == "..") {
            if (!out.empty())
                out.pop_back();
            continue;
        }
        out.push_back(s);
    }
    std::string r = base.substr(0, 2);
    for (auto &s : out)
        r += "\\" + s;
    if (out.empty())
        r += "\\";
    return r;
}

std::string vfs_host(const std::string &win) {
    std::string full = vfs_full(win);
    std::vector<std::string> parts = split(full.substr(2));
    std::string host;
    size_t i = 0;
    if (!parts.empty() && lower(parts[0]) == "gta") {
        host = g_game;
        i = 1;
    } else {
        host = g_drive_c;
    }
    for (; i < parts.size(); i++)
        host += "/" + match(host, parts[i]);
    return host;
}

std::string vfs_cwd() {
    std::lock_guard<std::mutex> l(g_m);
    return g_cwd;
}

bool vfs_chdir(const std::string &win) {
    std::string full = vfs_full(win);
    struct stat st;
    if (stat(vfs_host(full).c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        return false;
    std::lock_guard<std::mutex> l(g_m);
    g_cwd = full;
    if (g_cwd.size() > 3 && g_cwd.back() == '\\')
        g_cwd.pop_back();
    return true;
}

} // namespace w32
