#include "win32.h"

#include "dispatch.h"
#include "heap.h"
#include "modules.h"
#include "objects.h"
#include "vfs.h"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <mach/mach_time.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

namespace w32 {

using namespace rt;

// --- shared helpers --------------------------------------------------------------------------------

bool log_enabled() {
    static bool on = getenv("W32_LOG") != nullptr;
    return on;
}

void log(const char *fmt, ...) {
    if (!log_enabled())
        return;
    va_list ap;
    va_start(ap, fmt);
    std::fprintf(stderr, "[w32] ");
    std::vfprintf(stderr, fmt, ap);
    std::fprintf(stderr, "\n");
    va_end(ap);
}

uint32_t put_str(uint32_t dst, uint32_t n, const std::string &s) {
    if (s.size() + 1 > n)
        return uint32_t(s.size() + 1);
    std::memcpy(ptr(dst), s.c_str(), s.size() + 1);
    return uint32_t(s.size());
}

std::string get_wstr(uint32_t src) {
    std::string s;
    if (!src)
        return s;
    for (uint32_t a = src;; a += 2) {
        uint16_t ch = rd16(a);
        if (!ch)
            break;
        s += ch < 256 ? char(ch) : '?';
    }
    return s;
}

uint32_t put_wstr(uint32_t dst, uint32_t n, const std::string &s) {
    if (s.size() + 1 > n)
        return uint32_t(s.size() + 1);
    for (size_t i = 0; i <= s.size(); i++)
        wr16(dst + 2 * uint32_t(i), uint8_t(s.c_str()[i]));
    return uint32_t(s.size());
}

namespace {

constexpr uint32_t kInvalidHandle = 0xFFFFFFFF;

uint32_t ok(bool b) { return b ? 1 : 0; }

// --- files -----------------------------------------------------------------------------------------

struct KFile : KObject {
    int fd = -1;
    std::string path;
    bool is_std = false;
    const char *type() const override { return "file"; }
    ~KFile() override {
        if (fd >= 0 && !is_std)
            close(fd);
    }
};

struct KFind : KObject {
    std::vector<std::string> names;
    std::string dir;
    size_t next = 0;
    const char *type() const override { return "find"; }
};

struct KSnapshot : KObject {
    std::vector<Module *> modules;
    size_t next = 0;
    const char *type() const override { return "snapshot"; }
};

struct KMapping : KObject {
    std::shared_ptr<KFile> file;
    uint32_t size = 0;
    uint32_t memory = 0; // pagefile-backed: one block that every view shares
    const char *type() const override { return "mapping"; }
};

uint32_t g_std[3];

uint32_t errno_to_win(int e) {
    switch (e) {
    case ENOENT: return ERROR_FILE_NOT_FOUND;
    case ENOTDIR: return ERROR_PATH_NOT_FOUND;
    case EACCES:
    case EPERM: return ERROR_ACCESS_DENIED;
    case EEXIST: return ERROR_FILE_EXISTS;
    default: return ERROR_ACCESS_DENIED;
    }
}

// The NUL device, which Mod Loader opens to feed the game's directory reader its own entries.
bool is_nul_device(const std::string &win) {
    size_t slash = win.find_last_of("\\/");
    std::string name = win.substr(slash == std::string::npos ? 0 : slash + 1);
    return name.size() == 3 && std::toupper(name[0]) == 'N' && std::toupper(name[1]) == 'U' &&
           std::toupper(name[2]) == 'L';
}

uint32_t create_file(const std::string &win, uint32_t access, uint32_t disp) {
    std::string host = is_nul_device(win) ? "/dev/null" : vfs_host(win);
    int flags = (access & 0x40000000) ? ((access & 0x80000000) ? O_RDWR : O_WRONLY) : O_RDONLY;
    struct stat st;
    bool exists = stat(host.c_str(), &st) == 0;
    switch (disp) {
    case 1: flags |= O_CREAT | O_EXCL; break;   // CREATE_NEW
    case 2: flags |= O_CREAT | O_TRUNC; break;  // CREATE_ALWAYS
    case 3: break;                              // OPEN_EXISTING
    case 4: flags |= O_CREAT; break;            // OPEN_ALWAYS
    case 5: flags |= O_TRUNC; break;            // TRUNCATE_EXISTING
    default: set_last_error(ERROR_INVALID_PARAMETER); return kInvalidHandle;
    }
    if (exists && S_ISDIR(st.st_mode))
        flags = O_RDONLY;
    int fd = open(host.c_str(), flags, 0644);
    log("CreateFile %s -> %s (%s)", win.c_str(), host.c_str(), fd >= 0 ? "ok" : strerror(errno));
    if (fd < 0) {
        set_last_error(errno_to_win(errno));
        return kInvalidHandle;
    }
    auto f = std::make_shared<KFile>();
    f->fd = fd;
    f->path = host;
    set_last_error(exists && (disp == 2 || disp == 4) ? ERROR_ALREADY_EXISTS : 0);
    return handle_new(f);
}

std::shared_ptr<KFile> file(uint32_t h) {
    auto f = handle_as<KFile>(h);
    if (!f)
        set_last_error(ERROR_INVALID_HANDLE);
    return f;
}

void signal_event(uint32_t h) {
    if (auto e = handle_as<KEvent>(h))
        signal_with([&] { e->state = true; });
}

W32(CreateFileA) { return create_file(cstr(a[0]), a[1], a[4]); }
W32(CreateFileW) { return create_file(get_wstr(a[0]), a[1], a[4]); }
W32(CreateFile2) { return create_file(get_wstr(a[0]), a[1], a[3]); }

W32(ReadFile) {
    auto f = file(a[0]);
    if (!f)
        return 0;
    uint32_t ovl = a[4];
    ssize_t n;
    if (ovl) {
        off_t off = off_t(rd32(ovl + 8)) | (off_t(rd32(ovl + 12)) << 32);
        n = pread(f->fd, ptr(a[1]), a[2], off);
    } else {
        n = read(f->fd, ptr(a[1]), a[2]);
    }
    if (n < 0) {
        set_last_error(errno_to_win(errno));
        return 0;
    }
    if (a[3])
        wr32(a[3], uint32_t(n));
    if (ovl) {
        wr32(ovl + 0, 0);
        wr32(ovl + 4, uint32_t(n));
        if (rd32(ovl + 16))
            signal_event(rd32(ovl + 16));
    }
    return 1;
}

W32(WriteFile) {
    auto f = file(a[0]);
    if (!f)
        return 0;
    uint32_t ovl = a[4];
    ssize_t n;
    if (ovl) {
        off_t off = off_t(rd32(ovl + 8)) | (off_t(rd32(ovl + 12)) << 32);
        n = pwrite(f->fd, ptr(a[1]), a[2], off);
    } else {
        n = write(f->fd, ptr(a[1]), a[2]);
    }
    if (n < 0) {
        set_last_error(errno_to_win(errno));
        return 0;
    }
    if (a[3])
        wr32(a[3], uint32_t(n));
    if (ovl) {
        wr32(ovl + 0, 0);
        wr32(ovl + 4, uint32_t(n));
        if (rd32(ovl + 16))
            signal_event(rd32(ovl + 16));
    }
    return 1;
}

W32(GetOverlappedResult) {
    if (a[2])
        wr32(a[2], rd32(a[1] + 4));
    return 1;
}

W32(SetFilePointer) {
    auto f = file(a[0]);
    if (!f)
        return 0xFFFFFFFF;
    off_t off = a[2] ? off_t((uint64_t(rd32(a[2])) << 32) | a[1]) : off_t(int32_t(a[1]));
    off_t r = lseek(f->fd, off, a[3] == 0 ? SEEK_SET : a[3] == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0xFFFFFFFF;
    }
    if (a[2])
        wr32(a[2], uint32_t(uint64_t(r) >> 32));
    set_last_error(0);
    return uint32_t(r);
}

W32(SetFilePointerEx) {
    auto f = file(a[0]);
    if (!f)
        return 0;
    off_t off = off_t((uint64_t(a[2]) << 32) | a[1]);
    off_t r = lseek(f->fd, off, a[4] == 0 ? SEEK_SET : a[4] == 1 ? SEEK_CUR : SEEK_END);
    if (r < 0) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    if (a[3]) {
        wr32(a[3], uint32_t(r));
        wr32(a[3] + 4, uint32_t(uint64_t(r) >> 32));
    }
    return 1;
}

W32(GetFileSizeEx) {
    auto f = file(a[0]);
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0)
        return 0;
    wr32(a[1], uint32_t(st.st_size));
    wr32(a[1] + 4, uint32_t(uint64_t(st.st_size) >> 32));
    return 1;
}

W32(GetFileSize) {
    auto f = file(a[0]);
    struct stat st;
    if (!f || fstat(f->fd, &st) != 0)
        return 0xFFFFFFFF;
    if (a[1])
        wr32(a[1], uint32_t(uint64_t(st.st_size) >> 32));
    return uint32_t(st.st_size);
}

W32(GetFileType) {
    auto f = file(a[0]);
    if (!f)
        return 0;
    return f->is_std ? 2 : 1; // FILE_TYPE_CHAR : FILE_TYPE_DISK
}

W32(FlushFileBuffers) { return 1; }

W32(SetEndOfFile) {
    auto f = file(a[0]);
    if (!f)
        return 0;
    return ok(ftruncate(f->fd, lseek(f->fd, 0, SEEK_CUR)) == 0);
}

W32(CloseHandle) {
    if (a[0] == g_std[0] || a[0] == g_std[1] || a[0] == g_std[2])
        return 1;
    if (!handle_close(a[0])) {
        set_last_error(ERROR_INVALID_HANDLE);
        return 0;
    }
    return 1;
}

W32(GetStdHandle) {
    int i = a[0] == 0xFFFFFFF6 ? 0 : a[0] == 0xFFFFFFF5 ? 1 : a[0] == 0xFFFFFFF4 ? 2 : -1;
    return i < 0 ? kInvalidHandle : g_std[i];
}

W32(SetStdHandle) { return 1; }
W32(SetHandleCount) { return a[0]; }

uint32_t delete_file(const std::string &name) {
    log("DeleteFile %s", name.c_str());
    if (unlink(vfs_host(name).c_str()) != 0) {
        set_last_error(errno_to_win(errno));
        return 0;
    }
    return 1;
}

W32(DeleteFileA) { return delete_file(cstr(a[0])); }
W32(DeleteFileW) { return delete_file(get_wstr(a[0])); }

uint32_t create_directory(const std::string &name) {
    if (mkdir(vfs_host(name).c_str(), 0755) != 0) {
        set_last_error(errno == EEXIST ? ERROR_ALREADY_EXISTS : errno_to_win(errno));
        return 0;
    }
    return 1;
}

W32(CreateDirectoryA) { return create_directory(cstr(a[0])); }
W32(CreateDirectoryW) { return create_directory(get_wstr(a[0])); }

W32(RemoveDirectoryA) {
    if (rmdir(vfs_host(cstr(a[0])).c_str()) != 0) {
        set_last_error(errno_to_win(errno));
        return 0;
    }
    return 1;
}

W32(CopyFileA) {
    std::error_code ec;
    auto opt = a[2] ? std::filesystem::copy_options::none : std::filesystem::copy_options::overwrite_existing;
    std::filesystem::copy_file(vfs_host(cstr(a[0])), vfs_host(cstr(a[1])), opt, ec);
    if (ec) {
        set_last_error(errno_to_win(ec.value()));
        return 0;
    }
    return 1;
}

uint64_t file_time(time_t t) { return uint64_t(t) * 10000000ull + 116444736000000000ull; }

// Fills WIN32_FILE_ATTRIBUTE_DATA when data is non-zero. Returns the attributes, or INVALID_FILE_ATTRIBUTES.
uint32_t file_attributes(const std::string &name, uint32_t data) {
    struct stat st;
    if (stat(vfs_host(name).c_str(), &st) != 0) {
        log("GetFileAttributes %s: missing", name.c_str());
        set_last_error(ERROR_FILE_NOT_FOUND);
        return 0xFFFFFFFF;
    }
    uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10 : 0x80;
    if (data) {
        wr32(data, attrs);
        uint64_t ft = file_time(st.st_mtime);
        for (uint32_t o : {4u, 12u, 20u}) {
            wr32(data + o, uint32_t(ft));
            wr32(data + o + 4, uint32_t(ft >> 32));
        }
        wr32(data + 28, uint32_t(uint64_t(st.st_size) >> 32));
        wr32(data + 32, uint32_t(st.st_size));
    }
    return attrs;
}

W32(GetFileAttributesA) { return file_attributes(cstr(a[0]), 0); }
W32(GetFileAttributesW) { return file_attributes(get_wstr(a[0]), 0); }
W32(GetFileAttributesExA) { return file_attributes(cstr(a[0]), a[2]) != 0xFFFFFFFF; }
W32(GetFileAttributesExW) { return file_attributes(get_wstr(a[0]), a[2]) != 0xFFFFFFFF; }

// WIN32_FIND_DATAA, or WIN32_FIND_DATAW when wide.
void fill_find(uint32_t d, const std::string &dir, const std::string &name, bool wide) {
    std::memset(ptr(d), 0, wide ? 592 : 320);
    struct stat st = {};
    stat((dir + "/" + name).c_str(), &st);
    wr32(d + 0, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
    uint64_t ft = file_time(st.st_mtime);
    for (uint32_t o : {4u, 12u, 20u}) {
        wr32(d + o, uint32_t(ft));
        wr32(d + o + 4, uint32_t(ft >> 32));
    }
    wr32(d + 28, uint32_t(uint64_t(st.st_size) >> 32));
    wr32(d + 32, uint32_t(st.st_size));
    if (wide)
        put_wstr(d + 44, 260, name.substr(0, 259));
    else
        std::strncpy(reinterpret_cast<char *>(ptr(d + 44)), name.c_str(), 259);
}

uint32_t find_first(const std::string &pattern, uint32_t data, bool wide) {
    std::string pat = vfs_full(pattern);
    size_t s = pat.find_last_of('\\');
    std::string dir_win = pat.substr(0, s), glob = pat.substr(s + 1);
    if (dir_win.size() == 2)
        dir_win += "\\";
    auto f = std::make_shared<KFind>();
    f->dir = vfs_host(dir_win);
    if (glob == "*.*")
        glob = "*";
    if (DIR *dp = opendir(f->dir.c_str())) {
        while (dirent *e = readdir(dp))
            if (fnmatch(glob.c_str(), e->d_name, FNM_CASEFOLD) == 0)
                f->names.push_back(e->d_name);
        closedir(dp);
    }
    log("FindFirstFile %s: %zu matches", pat.c_str(), f->names.size());
    if (f->names.empty()) {
        set_last_error(ERROR_FILE_NOT_FOUND);
        return kInvalidHandle;
    }
    fill_find(data, f->dir, f->names[0], wide);
    f->next = 1;
    return handle_new(f);
}

W32(FindFirstFileA) { return find_first(cstr(a[0]), a[1], false); }
W32(FindFirstFileW) { return find_first(get_wstr(a[0]), a[1], true); }
// Both info levels share the WIN32_FIND_DATA layout; search filters are not applied.
W32(FindFirstFileExA) { return find_first(cstr(a[0]), a[2], false); }
W32(FindFirstFileExW) { return find_first(get_wstr(a[0]), a[2], true); }

uint32_t find_next(uint32_t h, uint32_t data, bool wide) {
    auto f = handle_as<KFind>(h);
    if (!f || f->next >= f->names.size()) {
        set_last_error(ERROR_NO_MORE_FILES);
        return 0;
    }
    fill_find(data, f->dir, f->names[f->next++], wide);
    return 1;
}

W32(FindNextFileA) { return find_next(a[0], a[1], false); }
W32(FindNextFileW) { return find_next(a[0], a[1], true); }

W32(FindClose) { return ok(handle_close(a[0])); }

W32(GetFullPathNameA) {
    std::string full = vfs_full(cstr(a[0]));
    uint32_t r = put_str(a[2], a[1], full);
    if (r < a[1] && a[3]) {
        size_t s = full.find_last_of('\\');
        wr32(a[3], a[2] + uint32_t(s + 1));
    }
    return r;
}

W32(GetCurrentDirectoryA) { return put_str(a[1], a[0], vfs_cwd()); }
W32(GetCurrentDirectoryW) { return put_wstr(a[1], a[0], vfs_cwd()); }
W32(SetCurrentDirectoryW) { return ok(vfs_chdir(get_wstr(a[0]))); }
W32(GetFullPathNameW) {
    std::string full = vfs_full(get_wstr(a[0]));
    uint32_t r = put_wstr(a[2], a[1], full);
    if (r < a[1] && a[3])
        wr32(a[3], a[2] + 2 * uint32_t(full.find_last_of('\\') + 1));
    return r;
}
W32(SetCurrentDirectoryA) {
    log("SetCurrentDirectory %s", cstr(a[0]));
    return ok(vfs_chdir(cstr(a[0])));
}

W32(GetDiskFreeSpaceA) {
    if (a[1]) wr32(a[1], 8);
    if (a[2]) wr32(a[2], 512);
    if (a[3]) wr32(a[3], 0x00400000);
    if (a[4]) wr32(a[4], 0x00800000);
    return 1;
}

W32(GetVolumeInformationA) {
    log("GetVolumeInformation %s", cstr(a[0]) ? cstr(a[0]) : "(null)");
    if (a[1]) put_str(a[1], a[2], "LOCAL");
    if (a[3]) wr32(a[3], 0x12345678);
    if (a[4]) wr32(a[4], 255);
    if (a[5]) wr32(a[5], 0x3);
    if (a[6]) put_str(a[6], a[7], "NTFS");
    return 1;
}

W32(GetDriveTypeA) {
    const char *r = cstr(a[0]);
    log("GetDriveType %s", r ? r : "(null)");
    return !r || std::toupper((unsigned char)r[0]) == 'C' ? 3 : 1;
}

W32(GetLogicalDriveStringsA) {
    static const char drives[] = "C:\\\0";
    if (a[0] < sizeof(drives))
        return sizeof(drives);
    std::memcpy(ptr(a[1]), drives, sizeof(drives));
    return sizeof(drives) - 1;
}

W32(GetSystemDirectoryA) { return put_str(a[0], a[1], "C:\\WINDOWS\\system32"); }

// Named pagefile-backed mappings live for the whole process.
std::mutex g_mappings_m;
std::map<std::string, std::shared_ptr<KMapping>> g_mappings;

W32(CreateFileMappingA) {
    std::string name = a[5] ? cstr(a[5]) : "";
    if (a[0] == kInvalidHandle) {
        std::lock_guard<std::mutex> l(g_mappings_m);
        if (auto it = g_mappings.find(name); !name.empty() && it != g_mappings.end()) {
            set_last_error(ERROR_ALREADY_EXISTS);
            return handle_new(it->second);
        }
        auto m = std::make_shared<KMapping>();
        m->size = a[4];
        m->memory = vm_alloc(0, m->size, true, P_R | P_W, "mapping");
        if (!m->memory) {
            set_last_error(ERROR_NOT_ENOUGH_MEMORY);
            return 0;
        }
        if (!name.empty())
            g_mappings[name] = m;
        set_last_error(0);
        return handle_new(m);
    }
    auto f = file(a[0]);
    if (!f)
        return 0;
    auto m = std::make_shared<KMapping>();
    m->file = f;
    struct stat st;
    fstat(f->fd, &st);
    m->size = a[4] ? a[4] : uint32_t(st.st_size);
    return handle_new(m);
}

// Change notifications stay pending forever: mods are picked up on the next launch, not live.
W32(ReadDirectoryChangesW) { return 1; }
W32(CancelIo) { return 1; }

W32(OpenFileMappingA) {
    std::lock_guard<std::mutex> l(g_mappings_m);
    auto it = g_mappings.find(cstr(a[2]));
    if (it == g_mappings.end()) {
        set_last_error(ERROR_FILE_NOT_FOUND);
        return 0;
    }
    return handle_new(it->second);
}

W32(MapViewOfFile) {
    auto m = handle_as<KMapping>(a[0]);
    if (!m)
        return 0;
    uint32_t off = a[2];
    if (m->memory)
        return m->memory + off;
    uint32_t n = a[3] ? a[3] : m->size - off;
    uint32_t p = vm_alloc(0, n, true, P_R | P_W, "view");
    if (p)
        pread(m->file->fd, ptr(p), n, off);
    return p;
}

W32(UnmapViewOfFile) {
    const Region *r = vm_query(a[0]);
    if (r && r->tag == "mapping")
        return 1; // the shared block outlives its views
    return ok(vm_free(a[0]));
}

// --- memory ----------------------------------------------------------------------------------------

W32(VirtualAlloc) {
    uint32_t addr = a[0], size = a[1], type = a[2];
    if (addr) {
        if (const Region *r = vm_query(addr)) {
            if (addr + uint64_t(size) <= uint64_t(r->base) + r->size)
                return addr & ~(kPage - 1); // commit inside an existing reservation
        }
    }
    uint32_t p = vm_alloc(addr, size, type & 0x1000, P_R | P_W | P_X, "virtualalloc");
    if (!p)
        set_last_error(ERROR_NOT_ENOUGH_MEMORY);
    return p;
}

W32(VirtualFree) {
    if (a[2] & 0x8000)
        return ok(vm_free(a[0]));
    return 1; // decommit keeps the pages
}

W32(VirtualProtect) {
    if (a[3])
        wr32(a[3], 0x40);
    return 1;
}

W32(VirtualQuery) {
    uint32_t addr = a[0], mbi = a[1];
    std::memset(ptr(mbi), 0, 28);
    uint32_t page = addr & ~(kPage - 1);
    if (const Region *r = vm_query(addr)) {
        bool image = module_at(addr) != nullptr;
        wr32(mbi + 0, page);
        wr32(mbi + 4, r->base);
        wr32(mbi + 8, 0x40);
        wr32(mbi + 12, r->base + r->size - page);
        wr32(mbi + 16, 0x1000);
        wr32(mbi + 20, 0x40);
        wr32(mbi + 24, image ? 0x1000000 : 0x20000);
    } else {
        wr32(mbi + 0, page);
        wr32(mbi + 12, kPage);
        wr32(mbi + 16, 0x10000);
        wr32(mbi + 20, 0x01);
    }
    return 28;
}

W32(IsBadPtr) { return ok(a[0] < kGranule || !vm_query(a[0])); }

W32(GetProcessHeap) { return 0x00130000; }
W32(IsDebuggerPresent) { return 0; }
// DLL lookup ignores the extra directory; plugins use it for optional DLLs.
W32(SetDllDirectoryA) { return 1; }
// No frames captured; callers treat that as an empty trace.
W32(RtlCaptureStackBackTrace) {
    if (a[3])
        wr32(a[3], 0);
    return 0;
}

W32(HeapCreate) {
    static std::atomic<uint32_t> next{0x00140000};
    return next.fetch_add(0x10000);
}
W32(HeapDestroy) { return 1; }
W32(HeapAlloc) { return heap_alloc(a[2], a[1] & 0x8); }
W32(HeapReAlloc) { return heap_realloc(a[2], a[3], a[1] & 0x8); }
W32(HeapFree) { return ok(heap_free(a[2])); }
W32(HeapSize) { return heap_size(a[2]); }
W32(LocalAlloc) { return heap_alloc(a[1], a[0] & 0x40); }
W32(LocalFree) {
    heap_free(a[0]);
    return 0;
}

W32(GlobalMemoryStatus) {
    uint32_t p = a[0];
    wr32(p + 0, 32);
    wr32(p + 4, 30);
    wr32(p + 8, 0x7FFF0000);  // total physical, kept below 2 GB for 2004-era signed arithmetic
    wr32(p + 12, 0x60000000); // available physical
    wr32(p + 16, 0x7FFF0000);
    wr32(p + 20, 0x60000000);
    wr32(p + 24, 0x7FFE0000);
    wr32(p + 28, 0x60000000);
    return 0;
}

// --- process, modules, environment -----------------------------------------------------------------

uint32_t g_exe_base;
uint32_t g_cmdline, g_cmdline_w, g_env_a, g_env_w;

uint32_t guest_string(const std::string &s) {
    uint32_t p = heap_alloc(uint32_t(s.size() + 1), true);
    std::memcpy(ptr(p), s.c_str(), s.size() + 1);
    return p;
}

W32(GetCommandLineA) { return g_cmdline; }
W32(GetCommandLineW) { return g_cmdline_w; }
W32(GetEnvironmentStrings) { return g_env_a; }
W32(GetEnvironmentStringsW) { return g_env_w; }
// Looks the name up in the guest environment block.
const char *env_lookup(const std::string &name) {
    std::string want = lower(name) + "=";
    for (const char *e = cstr(g_env_a); *e; e += std::strlen(e) + 1)
        if (lower(std::string(e).substr(0, want.size())) == want)
            return e + want.size();
    return nullptr;
}
W32(GetEnvironmentVariableA) {
    if (const char *v = env_lookup(cstr(a[0])))
        return put_str(a[1], a[2], v);
    set_last_error(203); // ERROR_ENVVAR_NOT_FOUND
    return 0;
}
// Unknown %NAME% references stay as written. Returns the size including the terminator.
W32(ExpandEnvironmentStringsA) {
    std::string in = cstr(a[0]), out;
    for (size_t i = 0; i < in.size(); i++) {
        size_t end = in[i] == '%' ? in.find('%', i + 1) : std::string::npos;
        const char *v = end != std::string::npos ? env_lookup(in.substr(i + 1, end - i - 1)) : nullptr;
        if (v) {
            out += v;
            i = end;
        } else {
            out += in[i];
        }
    }
    if (out.size() + 1 <= a[2])
        put_str(a[1], a[2], out);
    return uint32_t(out.size() + 1);
}
W32(FreeEnvironmentStrings) { return 1; }
W32(SetEnvironmentVariableA) { return 1; }

W32(EncodePointer) { return a[0]; }

// --- Profile (.ini) files: read-only, re-read on every call -------------------------------------------

using IniSection = std::vector<std::pair<std::string, std::string>>;

std::string trim(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

// Sections in file order; names keep their case and match case-insensitively.
std::vector<std::pair<std::string, IniSection>> read_ini(std::string file) {
    if (file.find_first_of("\\/") == std::string::npos)
        file = "C:\\WINDOWS\\" + file;
    std::vector<std::pair<std::string, IniSection>> ini;
    FILE *f = std::fopen(vfs_host(vfs_full(file)).c_str(), "rb");
    if (!f) {
        log("ini %s -> %s (missing)", file.c_str(), vfs_host(vfs_full(file)).c_str());
        return ini;
    }
    char line[4096];
    while (std::fgets(line, sizeof(line), f)) {
        std::string l = trim(line);
        if (l.empty() || l[0] == ';')
            continue;
        if (l[0] == '[') {
            ini.push_back({trim(l.substr(1, l.find(']') - 1)), {}});
            continue;
        }
        size_t eq = l.find('=');
        if (!ini.empty())
            ini.back().second.push_back(eq == std::string::npos ? std::make_pair(l, std::string())
                                                                : std::make_pair(trim(l.substr(0, eq)), trim(l.substr(eq + 1))));
    }
    std::fclose(f);
    return ini;
}

const IniSection *ini_section(const std::vector<std::pair<std::string, IniSection>> &ini, const std::string &name) {
    for (auto &[n, sec] : ini)
        if (lower(n) == lower(name))
            return &sec;
    return nullptr;
}

const std::string *ini_value(const std::vector<std::pair<std::string, IniSection>> &ini, const std::string &app,
                             const std::string &key) {
    if (const IniSection *sec = ini_section(ini, app))
        for (auto &[k, v] : *sec)
            if (lower(k) == lower(key))
                return &v;
    return nullptr;
}

uint32_t profile_int(uint32_t app, uint32_t key, uint32_t def, uint32_t file, bool wide) {
    auto str = [&](uint32_t p) { return wide ? get_wstr(p) : std::string(cstr(p)); };
    auto ini = read_ini(str(file));
    const std::string *v = ini_value(ini, str(app), str(key));
    return v ? uint32_t(std::strtol(v->c_str(), nullptr, 10)) : def;
}

// Copies NUL-terminated strings followed by one more NUL. Returns the characters copied without the final
// NUL, or size - 2 when truncated, as GetPrivateProfileString does.
uint32_t put_multi(uint32_t out, uint32_t size, const std::vector<std::string> &items, bool wide) {
    std::string all;
    for (auto &i : items)
        all += i + '\0';
    if (size < 2) {
        if (size)
            wide ? wr16(out, 0) : void(*ptr(out) = 0);
        return 0;
    }
    uint32_t r = uint32_t(all.size());
    if (all.size() + 1 > size) {
        all.resize(size - 2);
        all += '\0';
        r = size - 2;
    }
    all += '\0';
    for (size_t i = 0; i < all.size(); i++)
        wide ? wr16(out + 2 * uint32_t(i), uint8_t(all[i])) : void(ptr(out)[i] = uint8_t(all[i]));
    return r;
}

uint32_t profile_string(const uint32_t *a, bool wide) {
    auto str = [&](uint32_t p) { return wide ? get_wstr(p) : std::string(cstr(p)); };
    auto ini = read_ini(str(a[5]));
    uint32_t out = a[3], size = a[4];
    std::vector<std::string> list;
    if (!a[0]) {
        for (auto &[n, sec] : ini)
            list.push_back(n);
        return put_multi(out, size, list, wide);
    }
    if (!a[1]) {
        if (const IniSection *sec = ini_section(ini, str(a[0])))
            for (auto &[k, v] : *sec)
                list.push_back(k);
        return put_multi(out, size, list, wide);
    }
    const std::string *v = ini_value(ini, str(a[0]), str(a[1]));
    std::string r = v ? *v : trim(str(a[2]));
    if (!size)
        return 0;
    if (r.size() + 1 > size)
        r.resize(size - 1);
    wide ? put_wstr(out, size, r) : put_str(out, size, r);
    return uint32_t(r.size());
}

W32(GetPrivateProfileIntA) { return profile_int(a[0], a[1], a[2], a[3], false); }
W32(GetPrivateProfileIntW) { return profile_int(a[0], a[1], a[2], a[3], true); }
W32(GetPrivateProfileStringA) { return profile_string(a, false); }
W32(GetPrivateProfileStringW) { return profile_string(a, true); }

uint32_t profile_section(const uint32_t *a, bool wide) {
    auto str = [&](uint32_t p) { return wide ? get_wstr(p) : std::string(cstr(p)); };
    auto ini = read_ini(str(a[3]));
    std::vector<std::string> list;
    if (const IniSection *sec = ini_section(ini, str(a[0])))
        for (auto &[k, v] : *sec)
            list.push_back(k + "=" + v);
    return put_multi(a[1], a[2], list, wide);
}

W32(GetPrivateProfileSectionA) { return profile_section(a, false); }
W32(GetPrivateProfileSectionNamesA) {
    std::vector<std::string> list;
    for (auto &[n, sec] : read_ini(cstr(a[2])))
        list.push_back(n);
    return put_multi(a[0], a[1], list, false);
}
W32(GetPrivateProfileSectionW) { return profile_section(a, true); }

W32(GetStartupInfoA) {
    std::memset(ptr(a[0]), 0, 68);
    wr32(a[0], 68);
    return 0;
}

W32(GetVersionExA) {
    uint32_t p = a[0];
    wr32(p + 4, 5);
    wr32(p + 8, 1);
    wr32(p + 12, 2600);
    wr32(p + 16, 2);
    std::strcpy(reinterpret_cast<char *>(ptr(p + 20)), "Service Pack 2");
    return 1;
}

W32(GetVersion) { return 0x0A280105; } // XP SP2: build 2600, version 5.1

W32(GetSystemInfo) {
    uint32_t p = a[0];
    std::memset(ptr(p), 0, 36);
    wr32(p + 4, kPage);
    wr32(p + 8, kGranule);
    wr32(p + 12, 0x7FFEFFFF);
    wr32(p + 16, 3);
    wr32(p + 20, 2);
    wr32(p + 24, 586);
    wr32(p + 28, kGranule);
    wr16(p + 32, 6);
    return 0;
}

W32(IsProcessorFeaturePresent) { return 0; }

Module *module_for_handle(uint32_t h) {
    if (!h)
        return module_at(g_exe_base);
    Module *m = module_at(h);
    return m && m->base == h ? m : nullptr;
}

uint32_t module_handle(uint32_t name_ptr, bool wide) {
    if (!name_ptr)
        return g_exe_base;
    std::string name = wide ? get_wstr(name_ptr) : cstr(name_ptr);
    Module *m = find_module(name);
    if (!m && hle_is_native_dll(lower(name).find('.') == std::string::npos ? lower(name) + ".dll" : lower(name)))
        m = load_library(name);
    log("GetModuleHandle %s -> %08x", name.c_str(), m ? m->base : 0);
    if (!m) {
        set_last_error(126);
        return 0;
    }
    return m->base;
}

W32(GetModuleHandleA) { return module_handle(a[0], false); }

std::string module_path(Module *m) {
    return std::string(kGameDirWin) + "\\" + (m == module_at(g_exe_base) ? "gta_sa.exe" : m->name);
}

// Toolhelp snapshots list modules only (TH32CS_SNAPMODULE); other kinds come back empty.
W32(CreateToolhelp32Snapshot) {
    auto s = std::make_shared<KSnapshot>();
    if (a[0] & 0x8)
        s->modules = all_modules();
    return handle_new(s);
}

// MODULEENTRY32, or MODULEENTRY32W when wide (names twice as wide, so the path starts later).
uint32_t module_next(uint32_t h, uint32_t e, bool wide, bool first) {
    auto s = handle_as<KSnapshot>(h);
    if (!s)
        return 0;
    if (first)
        s->next = 0;
    if (s->next >= s->modules.size()) {
        set_last_error(ERROR_NO_MORE_FILES);
        return 0;
    }
    Module *m = s->modules[s->next++];
    uint32_t size = rd32(e);
    std::memset(ptr(e + 4), 0, size - 4);
    wr32(e + 4, 1);
    wr32(e + 8, kPid);
    wr32(e + 12, 0xFFFF);
    wr32(e + 16, 0xFFFF);
    wr32(e + 20, m->base);
    wr32(e + 24, m->size);
    wr32(e + 28, m->base);
    std::string name = m == module_at(g_exe_base) ? "gta_sa.exe" : m->name;
    if (wide) {
        put_wstr(e + 32, 256, name);
        put_wstr(e + 32 + 512, 260, module_path(m));
    } else {
        put_str(e + 32, 256, name);
        put_str(e + 32 + 256, 260, module_path(m));
    }
    return 1;
}

// Snapshots never list threads.
W32(Thread32First) {
    set_last_error(ERROR_NO_MORE_FILES);
    return 0;
}
W32(Module32First) { return module_next(a[0], a[1], false, true); }
W32(Module32Next) { return module_next(a[0], a[1], false, false); }
W32(Module32FirstW) { return module_next(a[0], a[1], true, true); }
W32(Module32NextW) { return module_next(a[0], a[1], true, false); }

// K32EnumProcessModules: handles of all modules; the needed size counts every one.
W32(K32EnumProcessModules) {
    auto mods = all_modules();
    for (uint32_t i = 0; i < mods.size() && 4 * (i + 1) <= a[2]; i++)
        wr32(a[1] + 4 * i, mods[i]->base);
    if (a[3])
        wr32(a[3], uint32_t(4 * mods.size()));
    return 1;
}
// MODULEINFO: base, image size, entry point.
W32(K32GetModuleInformation) {
    Module *m = module_at(a[1]);
    if (!m || m->base != a[1] || a[3] < 12) {
        set_last_error(ERROR_INVALID_PARAMETER);
        return 0;
    }
    wr32(a[2], m->base);
    wr32(a[2] + 4, m->size);
    wr32(a[2] + 8, m->entry);
    return 1;
}
W32(GetModuleHandleW) { return module_handle(a[0], true); }

// GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS (4) takes an address in the module instead of a name.
uint32_t module_handle_ex(uint32_t flags, uint32_t name, uint32_t out, bool wide) {
    uint32_t h;
    if (flags & 4) {
        Module *m = module_at(name);
        h = m ? m->base : 0;
        if (!h)
            set_last_error(126);
    } else {
        h = module_handle(name, wide);
    }
    if (out)
        wr32(out, h);
    return h != 0;
}

W32(GetModuleHandleExA) { return module_handle_ex(a[0], a[1], a[2], false); }
W32(GetModuleHandleExW) { return module_handle_ex(a[0], a[1], a[2], true); }

uint32_t module_file_name(uint32_t h, uint32_t out, uint32_t n, bool wide) {
    Module *m = module_for_handle(h);
    if (!m)
        return 0;
    std::string p = std::string(kGameDirWin) + "\\" + m->name;
    // Plugins such as GInput find their ini next to the module, so DLLs below the game directory (scripts\)
    // report their real location.
    std::string root = vfs_host(kGameDirWin) + "/";
    if (m->path.compare(0, root.size(), root) == 0) {
        p = std::string(kGameDirWin) + "\\" + m->path.substr(root.size());
        std::replace(p.begin(), p.end(), '/', '\\');
    }
    if (m == module_at(g_exe_base))
        p = std::string(kGameDirWin) + "\\gta_sa.exe";
    if (p.size() + 1 > n) { // truncate like Windows
        p.resize(n ? n - 1 : 0);
        if (n)
            wide ? put_wstr(out, n, p) : put_str(out, n, p);
        return n;
    }
    return wide ? put_wstr(out, n, p) : put_str(out, n, p);
}

W32(GetModuleFileNameA) { return module_file_name(a[0], a[1], a[2], false); }
W32(GetModuleFileNameW) { return module_file_name(a[0], a[1], a[2], true); }

uint32_t load_library_named(const std::string &name) {
    Module *m = nullptr;
    struct stat st;
    std::string host;
    if (name.find_first_of("\\/") != std::string::npos &&
        stat((host = vfs_host(vfs_full(name))).c_str(), &st) == 0 && S_ISREG(st.st_mode))
        m = load_library_at(host);
    else
        m = load_library(name);
    // Windows also searches the current directory, which ASI loaders rely on for scripts\.
    if (!m && name.find_first_of("\\/") == std::string::npos &&
        stat((host = vfs_host(vfs_full(name))).c_str(), &st) == 0 && S_ISREG(st.st_mode))
        m = load_library_at(host);
    log("LoadLibrary %s -> %08x", name.c_str(), m ? m->base : 0);
    if (!m) {
        set_last_error(126);
        return 0;
    }
    run_dll_inits();
    return m->base;
}

W32(LoadLibraryA) { return load_library_named(cstr(a[0])); }
W32(LoadLibraryW) { return load_library_named(get_wstr(a[0])); }
// Flags such as LOAD_LIBRARY_AS_DATAFILE are ignored: the module is loaded normally.
W32(LoadLibraryExA) { return load_library_named(cstr(a[0])); }
W32(LoadLibraryExW) { return load_library_named(get_wstr(a[0])); }
W32(FlushInstructionCache) { return 1; }
W32(AreFileApisANSI) { return 1; }
W32(GetConsoleMode) {
    set_last_error(6); // ERROR_INVALID_HANDLE: no console
    return 0;
}
W32(GetConsoleCP) { return 437; }

W32(FreeLibrary) { return 1; }

W32(GetProcAddress) {
    Module *m = module_for_handle(a[0]);
    if (!m)
        return 0;
    std::string name = a[1] < 0x10000 ? "#" + std::to_string(a[1]) : cstr(a[1]);
    // Like Windows, report functions the native DLLs lack as missing so callers can fall back.
    uint32_t r = m->native && !hle_has(m->name, name) ? 0
                 : a[1] < 0x10000                     ? get_proc_ordinal(*m, uint16_t(a[1]))
                                                      : get_proc(*m, cstr(a[1]));
    log("GetProcAddress %s!%s -> %08x", m->name.c_str(), name.c_str(), r);
    if (!r)
        set_last_error(127);
    return r;
}

W32(GetCurrentProcess) { return kCurrentProcess; }
W32(GetCurrentProcessId) { return kPid; }
W32(GetCurrentThread) { return kCurrentThread; }
W32(GetCurrentThreadId) { return thread_current()->id; }

[[noreturn]] void exit_process(uint32_t code) {
    std::fflush(stdout);
    std::fflush(stderr);
    std::fprintf(stderr, "process exit %u\n", code);
    std::quick_exit(int(code));
}

W32(ExitProcess) { exit_process(a[0]); }
W32(TerminateProcess) { exit_process(a[1]); }
W32(FatalAppExitA) {
    std::fprintf(stderr, "FatalAppExit: %s\n", cstr(a[1]));
    exit_process(1);
}

W32(SetErrorMode) { return 0; }
W32(SetConsoleCtrlHandler) { return 1; }
W32(OutputDebugStringA) {
    std::fprintf(stderr, "[debug] %s", cstr(a[0]));
    return 0;
}

uint32_t g_top_filter;
W32(SetUnhandledExceptionFilter) {
    uint32_t prev = g_top_filter;
    g_top_filter = a[0];
    return prev;
}
W32(UnhandledExceptionFilter) { return 0; }

W32(RaiseException) {
    std::fprintf(stderr, "RaiseException code=%08x flags=%x from %08x\n", a[0], a[1], rd32(c.gpr[R_ESP]));
    exit_process(0xE0000000);
}

// Pops SEH frames down to the target frame. Termination handlers of the popped frames are not run yet.
W32(RtlUnwind) {
    uint32_t teb = c.fs_base;
    if (a[0])
        wr32(teb + TEB_SEH, a[0]);
    return a[3];
}

W32(GetLastError) { return teb_last_error(); }
W32(SetLastError) {
    set_last_error(a[0]);
    return 0;
}

// --- threads and synchronization --------------------------------------------------------------------

W32(CreateThread) {
    GuestThread *t = thread_spawn(a[2], a[3], a[1], a[4] & 4);
    log("CreateThread start=%08x param=%08x -> tid %x", a[2], a[3], t->id);
    if (a[5])
        wr32(a[5], t->id);
    return handle_new(std::make_shared<KThread>(t));
}

GuestThread *thread_of(uint32_t h) {
    if (h == kCurrentThread)
        return thread_current();
    auto t = handle_as<KThread>(h);
    return t ? t->t : nullptr;
}

W32(ResumeThread) {
    GuestThread *t = thread_of(a[0]);
    return t ? uint32_t(thread_resume(t)) : 0xFFFFFFFF;
}
W32(SuspendThread) {
    GuestThread *t = thread_of(a[0]);
    return t ? uint32_t(thread_suspend(t)) : 0xFFFFFFFF;
}
W32(SetThreadPriority) { return 1; }
W32(GetThreadPriority) { return 0; }
W32(TerminateThread) {
    log("TerminateThread %x ignored", a[0]);
    return 1;
}

W32(SwitchToThread) {
    std::this_thread::yield();
    return 1;
}

W32(Sleep) {
    if (a[0] == 0)
        std::this_thread::yield();
    else
        std::this_thread::sleep_for(std::chrono::milliseconds(a[0]));
    return 0;
}

// gta_sa.exe's CdStreamSync sees a read pending, sets the channel's bLocked and waits for the stream thread
// to signal. A read finishing in between is never signalled. Native code keeps that window a few cycles
// wide; between translated blocks it hangs loading, so that wait also ends once the channel is idle.
constexpr uint32_t kCdStreamSyncWait = 0x156cdb4;

W32(WaitForSingleObject) {
    auto o = handle_get(a[0]);
    if (a[1] != kInfinite || rd32(c.gpr[R_ESP]) != kCdStreamSyncWait)
        return wait_objects({o}, false, a[1]);
    uint32_t channel = c.gpr[R_ESI];
    while (wait_objects({o}, false, 10) == kWaitTimeout) {
        // No sectors left and bReading cleared: the stream thread is done with this read.
        if (rd32(channel + 4) == 0 && ptr(channel)[0xe] == 0) {
            wait_objects({o}, false, 0); // a signal racing with the check above
            break;
        }
    }
    return 0;
}

W32(WaitForMultipleObjects) {
    std::vector<std::shared_ptr<KObject>> objs;
    for (uint32_t i = 0; i < a[0]; i++)
        objs.push_back(handle_get(rd32(a[1] + 4 * i)));
    return wait_objects(objs, a[2], a[3]);
}

W32(CreateEventA) {
    auto e = std::make_shared<KEvent>();
    e->manual = a[1];
    e->state = a[2];
    set_last_error(0);
    return handle_new(e);
}
W32(SetEvent) {
    auto e = handle_as<KEvent>(a[0]);
    if (!e)
        return 0;
    signal_with([&] { e->state = true; });
    return 1;
}
W32(ResetEvent) {
    auto e = handle_as<KEvent>(a[0]);
    if (!e)
        return 0;
    signal_with([&] { e->state = false; });
    return 1;
}

// Waitable timers are events that a host thread sets at the due time; a newer SetWaitableTimer or
// CancelWaitableTimer retires the previous thread through the generation count.
struct KTimer : KEvent {
    std::atomic<uint32_t> gen{0};
};
W32(CreateWaitableTimerW) {
    auto t = std::make_shared<KTimer>();
    t->manual = a[1];
    set_last_error(0);
    return handle_new(t);
}
W32(SetWaitableTimer) {
    auto t = handle_as<KTimer>(a[0]);
    if (!t)
        return 0;
    int64_t due = int64_t(uint64_t(rd32(a[1])) | uint64_t(rd32(a[1] + 4)) << 32);
    if (due >= 0) { // absolute FILETIME
        timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int64_t now = int64_t(ts.tv_sec) * 10000000 + ts.tv_nsec / 100 + 116444736000000000ll;
        due = std::min<int64_t>(now - due, 0);
    }
    auto first = std::chrono::microseconds(-due / 10);
    auto period = std::chrono::milliseconds(a[2]);
    uint32_t gen = ++t->gen;
    signal_with([&] { t->state = false; });
    std::thread([t, gen, first, period] {
        auto at = std::chrono::steady_clock::now() + first;
        for (;;) {
            std::this_thread::sleep_until(at);
            if (t->gen != gen)
                return;
            signal_with([&] { t->state = true; });
            if (period.count() == 0)
                return;
            at += period;
        }
    }).detach();
    return 1;
}
W32(CancelWaitableTimer) {
    auto t = handle_as<KTimer>(a[0]);
    if (!t)
        return 0;
    ++t->gen;
    return 1;
}

// INIT_ONCE word: 0 untouched, 1 while the first caller initializes, otherwise the context with bit 1 set.
W32(InitOnceBeginInitialize) {
    auto &w = *reinterpret_cast<std::atomic<uint32_t> *>(ptr(a[0]));
    for (;;) {
        uint32_t v = w.load(std::memory_order_acquire);
        if (v & 2) {
            wr32(a[2], 0);
            if (a[3])
                wr32(a[3], v & ~3u);
            return 1;
        }
        if (a[1] & 1) { // INIT_ONCE_CHECK_ONLY
            set_last_error(ERROR_GEN_FAILURE);
            return 0;
        }
        if (v == 0 && w.compare_exchange_strong(v, 1)) {
            wr32(a[2], 1);
            return 1;
        }
        std::this_thread::yield();
    }
}
W32(InitOnceComplete) {
    auto &w = *reinterpret_cast<std::atomic<uint32_t> *>(ptr(a[0]));
    w.store(a[1] & 4 ? 0 : (a[2] & ~3u) | 2, std::memory_order_release); // INIT_ONCE_INIT_FAILED
    return 1;
}

// Vectored handlers are accepted but never called; guest faults stop the process.
W32(AddVectoredExceptionHandler) { return a[1]; }
W32(RemoveVectoredExceptionHandler) { return 1; }
W32(CreateActCtxW) {
    set_last_error(ERROR_NOT_SUPPORTED);
    return kInvalidHandle;
}
W32(ReleaseActCtx) { return 0; }
W32(FormatMessageA) { return 0; }
W32(GetFileInformationByHandleEx) {
    set_last_error(ERROR_NOT_SUPPORTED);
    return 0;
}

W32(CreateSemaphoreA) {
    auto s = std::make_shared<KSemaphore>();
    s->count = int32_t(a[1]);
    s->max = int32_t(a[2]);
    set_last_error(0);
    return handle_new(s);
}
W32(ReleaseSemaphore) {
    auto s = handle_as<KSemaphore>(a[0]);
    if (!s)
        return 0;
    bool good = true;
    signal_with([&] {
        if (a[2])
            wr32(a[2], uint32_t(s->count));
        if (s->count + int32_t(a[1]) > s->max)
            good = false;
        else
            s->count += int32_t(a[1]);
    });
    return ok(good);
}

W32(CreateMutexA) {
    auto m = std::make_shared<KMutex>();
    if (a[1])
        m->acquire(thread_current());
    set_last_error(0);
    return handle_new(m);
}
W32(ReleaseMutex) {
    auto m = handle_as<KMutex>(a[0]);
    if (!m)
        return 0;
    bool good = true;
    signal_with([&] {
        if (m->owner != thread_current() || !m->recursion)
            good = false;
        else if (--m->recursion == 0)
            m->owner = nullptr;
    });
    return ok(good);
}

// CRITICAL_SECTION lives in guest memory; the lock itself is a host mutex keyed by its address.
std::mutex g_cs_m;
std::unordered_map<uint32_t, std::unique_ptr<std::recursive_mutex>> g_cs;

std::recursive_mutex &cs(uint32_t a) {
    std::lock_guard<std::mutex> l(g_cs_m);
    auto &p = g_cs[a];
    if (!p)
        p = std::make_unique<std::recursive_mutex>();
    return *p;
}

W32(InitializeCriticalSection) {
    std::memset(ptr(a[0]), 0, 24);
    wr32(a[0] + 4, 0xFFFFFFFF);
    cs(a[0]);
    return 0;
}
W32(InitializeCriticalSectionAndSpinCount) {
    InitializeCriticalSection(c, a);
    return 1;
}
W32(DeleteCriticalSection) { return 0; }
W32(EnterCriticalSection) {
    cs(a[0]).lock();
    wr32(a[0] + 8, rd32(a[0] + 8) + 1);
    wr32(a[0] + 12, thread_current()->id);
    return 0;
}
W32(LeaveCriticalSection) {
    uint32_t n = rd32(a[0] + 8) - 1;
    wr32(a[0] + 8, n);
    if (!n)
        wr32(a[0] + 12, 0);
    cs(a[0]).unlock();
    return 0;
}

W32(InterlockedIncrement) { return __atomic_add_fetch(reinterpret_cast<uint32_t *>(ptr(a[0])), 1, __ATOMIC_SEQ_CST); }
W32(InterlockedDecrement) { return __atomic_sub_fetch(reinterpret_cast<uint32_t *>(ptr(a[0])), 1, __ATOMIC_SEQ_CST); }
W32(InterlockedCompareExchange) {
    uint32_t expected = a[2];
    __atomic_compare_exchange_n(reinterpret_cast<uint32_t *>(ptr(a[0])), &expected, a[1], false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    return expected;
}
W32(InterlockedExchange) {
    return __atomic_exchange_n(reinterpret_cast<uint32_t *>(ptr(a[0])), a[1], __ATOMIC_SEQ_CST);
}

// Interlocked singly linked lists: the 8-byte header holds the first entry, depth and sequence.
W32(InitializeSListHead) {
    wr32(a[0], 0);
    wr32(a[0] + 4, 0);
    return 0;
}
W32(InterlockedFlushSList) {
    return uint32_t(__atomic_exchange_n(reinterpret_cast<uint64_t *>(ptr(a[0])), 0, __ATOMIC_SEQ_CST));
}

W32(InterlockedPushEntrySList) {
    auto &h = *reinterpret_cast<std::atomic<uint64_t> *>(ptr(a[0]));
    uint64_t old = h.load();
    uint64_t next;
    do {
        wr32(a[1], uint32_t(old));
        next = a[1] | (((old >> 32) + 0x10001) & 0xFFFFFFFF) << 32; // depth and sequence both + 1
    } while (!h.compare_exchange_weak(old, next));
    return uint32_t(old);
}

// Slim reader/writer locks in their guest word: bit 0 is the writer, readers count in steps of 2.
std::atomic<uint32_t> &srw(uint32_t a) { return *reinterpret_cast<std::atomic<uint32_t> *>(ptr(a)); }
bool srw_try_exclusive(uint32_t a) {
    uint32_t z = 0;
    return srw(a).compare_exchange_strong(z, 1, std::memory_order_acquire);
}
bool srw_try_shared(uint32_t a) {
    uint32_t v = srw(a).load(std::memory_order_relaxed);
    return !(v & 1) && srw(a).compare_exchange_strong(v, v + 2, std::memory_order_acquire);
}
W32(AcquireSRWLockExclusive) {
    while (!srw_try_exclusive(a[0]))
        std::this_thread::yield();
    return 0;
}
W32(AcquireSRWLockShared) {
    while (!srw_try_shared(a[0]))
        std::this_thread::yield();
    return 0;
}
W32(TryAcquireSRWLockExclusive) { return srw_try_exclusive(a[0]); }
W32(TryAcquireSRWLockShared) { return srw_try_shared(a[0]); }
W32(ReleaseSRWLockExclusive) {
    srw(a[0]).store(0, std::memory_order_release);
    return 0;
}
W32(ReleaseSRWLockShared) {
    srw(a[0]).fetch_sub(2, std::memory_order_release);
    return 0;
}

// Condition variables: the guest word counts wakes and sleepers wait for it to change. A wake wakes every
// sleeper, which the API allows (spurious wakeups).
std::mutex g_cv_m;
std::condition_variable g_cv;

W32(InitializeConditionVariable) {
    wr32(a[0], 0);
    return 0;
}

W32(WakeConditionVariable) {
    {
        std::lock_guard<std::mutex> l(g_cv_m);
        wr32(a[0], rd32(a[0]) + 1);
    }
    g_cv.notify_all();
    return 0;
}

// Releases the lock, waits for a wake on cv or the timeout, and takes the lock again.
template <class R, class A> uint32_t sleep_cv(uint32_t cv, uint32_t timeout, R release, A acquire) {
    std::unique_lock<std::mutex> l(g_cv_m);
    uint32_t seq = rd32(cv);
    release();
    auto woken = [&] { return rd32(cv) != seq; };
    bool ok = true;
    if (timeout == kInfinite)
        g_cv.wait(l, woken);
    else
        ok = g_cv.wait_for(l, std::chrono::milliseconds(timeout), woken);
    l.unlock();
    acquire();
    if (!ok)
        set_last_error(ERROR_TIMEOUT);
    return ok;
}

W32(SleepConditionVariableCS) {
    uint32_t lock[1] = {a[1]};
    return sleep_cv(a[0], a[2], [&] { LeaveCriticalSection(c, lock); }, [&] { EnterCriticalSection(c, lock); });
}

W32(SleepConditionVariableSRW) {
    uint32_t lock[1] = {a[1]};
    bool shared = a[3] & 1; // CONDITION_VARIABLE_LOCKMODE_SHARED
    return sleep_cv(
        a[0], a[2], [&] { shared ? ReleaseSRWLockShared(c, lock) : ReleaseSRWLockExclusive(c, lock); },
        [&] { shared ? AcquireSRWLockShared(c, lock) : AcquireSRWLockExclusive(c, lock); });
}

// TLS slots live in the TEB like on Windows, so fs:-relative reads by guest code also work.
std::mutex g_tls_m;
uint64_t g_tls_used;

W32(TlsAlloc) {
    std::lock_guard<std::mutex> l(g_tls_m);
    for (int i = 0; i < kTlsSlots; i++)
        if (!(g_tls_used & (1ull << i))) {
            g_tls_used |= 1ull << i;
            return uint32_t(i);
        }
    return 0xFFFFFFFF;
}
W32(TlsFree) {
    std::lock_guard<std::mutex> l(g_tls_m);
    g_tls_used &= ~(1ull << (a[0] & 63));
    return 1;
}
W32(TlsGetValue) {
    set_last_error(0);
    return a[0] < kTlsSlots ? rd32(c.fs_base + TEB_TLS_SLOTS + 4 * a[0]) : 0;
}
W32(TlsSetValue) {
    if (a[0] >= kTlsSlots)
        return 0;
    wr32(c.fs_base + TEB_TLS_SLOTS + 4 * a[0], a[1]);
    return 1;
}

// --- time ------------------------------------------------------------------------------------------

uint64_t now_ns() {
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t;
        mach_timebase_info(&t);
        return t;
    }();
    return mach_absolute_time() * tb.numer / tb.denom;
}

W32(GetTickCount) { return uint32_t(now_ns() / 1000000) + 10000000; }
W32(GetTickCount64) {
    uint64_t t = now_ns() / 1000000 + 10000000;
    c.gpr[R_EDX] = uint32_t(t >> 32);
    return uint32_t(t);
}
W32(QueryPerformanceFrequency) {
    wr32(a[0], 10000000);
    wr32(a[0] + 4, 0);
    return 1;
}
W32(QueryPerformanceCounter) {
    uint64_t t = now_ns() / 100;
    wr32(a[0], uint32_t(t));
    wr32(a[0] + 4, uint32_t(t >> 32));
    return 1;
}

void put_systemtime(uint32_t p, const std::tm &t, int ms) {
    const int v[8] = {t.tm_year + 1900, t.tm_mon + 1, t.tm_wday, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ms};
    for (int i = 0; i < 8; i++)
        wr16(p + 2 * i, uint16_t(v[i]));
}

// lpnSize is in: buffer chars, out: chars written without the terminator.
W32(GetComputerNameA) {
    std::string name = "GTARUN";
    if (rd32(a[1]) <= name.size()) {
        wr32(a[1], uint32_t(name.size() + 1));
        set_last_error(111); // ERROR_BUFFER_OVERFLOW
        return 0;
    }
    put_str(a[0], rd32(a[1]), name);
    wr32(a[1], uint32_t(name.size()));
    return 1;
}
W32(GetSystemTime) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm t;
    gmtime_r(&ts.tv_sec, &t);
    put_systemtime(a[0], t, int(ts.tv_nsec / 1000000));
    return 0;
}
W32(GetLocalTime) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    std::tm t;
    localtime_r(&ts.tv_sec, &t);
    put_systemtime(a[0], t, int(ts.tv_nsec / 1000000));
    return 0;
}

W32(GetSystemTimeAsFileTime) {
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    uint64_t ft = uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100 + 116444736000000000ull;
    wr32(a[0], uint32_t(ft));
    wr32(a[0] + 4, uint32_t(ft >> 32));
    return 0;
}

W32(GetTimeZoneInformation) {
    std::memset(ptr(a[0]), 0, 172);
    return 0;
}

std::tm read_systemtime(uint32_t p) {
    std::tm t = {};
    if (p) {
        t.tm_year = rd16(p) - 1900;
        t.tm_mon = rd16(p + 2) - 1;
        t.tm_wday = rd16(p + 4);
        t.tm_mday = rd16(p + 6);
        t.tm_hour = rd16(p + 8);
        t.tm_min = rd16(p + 10);
        t.tm_sec = rd16(p + 12);
    } else {
        time_t now = time(nullptr);
        localtime_r(&now, &t);
    }
    return t;
}

W32(GetDateFormatA) {
    std::tm t = read_systemtime(a[2]);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%m/%d/%y", &t);
    uint32_t n = uint32_t(std::strlen(buf)) + 1;
    if (!a[5])
        return n;
    return put_str(a[4], a[5], buf) + 1;
}

W32(GetTimeFormatA) {
    std::tm t = read_systemtime(a[2]);
    char buf[64];
    std::strftime(buf, sizeof(buf), "%I:%M:%S %p", &t);
    uint32_t n = uint32_t(std::strlen(buf)) + 1;
    if (!a[5])
        return n;
    return put_str(a[4], a[5], buf) + 1;
}

// --- locale and strings ----------------------------------------------------------------------------

W32(GetACP) { return 1252; }
W32(GetOEMCP) { return 437; }
W32(IsValidCodePage) { return 1; }
W32(IsValidLocale) { return 1; }
W32(EnumSystemLocalesA) { return 1; }
W32(GetUserDefaultLCID) { return 0x409; }

W32(GetCPInfo) {
    std::memset(ptr(a[1]), 0, 20);
    wr32(a[1], 1);
    ptr(a[1])[4] = '?';
    return 1;
}

const char *locale_value(uint32_t type) {
    switch (type & 0xFFFF) {
    case 0x0001: return "0409";
    case 0x0003: return "ENU";
    case 0x0007: return "USA";
    case 0x000B: return "437";
    case 0x000E: return ".";
    case 0x000F: return ",";
    case 0x0010: return "3;0";
    case 0x0014: return "$";
    case 0x1001: return "English";
    case 0x1002: return "United States";
    case 0x1004: return "1252";
    default: return nullptr;
    }
}

W32(GetLocaleInfoA) {
    const char *v = locale_value(a[1]);
    if (!v) {
        log("GetLocaleInfoA %x unknown", a[1]);
        return 0;
    }
    if (!a[3])
        return uint32_t(std::strlen(v) + 1);
    uint32_t r = put_str(a[2], a[3], v);
    return r < a[3] ? r + 1 : 0;
}

W32(GetLocaleInfoW) {
    const char *v = locale_value(a[1]);
    if (!v) {
        log("GetLocaleInfoW %x unknown", a[1]);
        return 0;
    }
    if (!a[3])
        return uint32_t(std::strlen(v) + 1);
    uint32_t r = put_wstr(a[2], a[3], v);
    return r < a[3] ? r + 1 : 0;
}

uint16_t ctype1(uint32_t ch) {
    uint16_t t = 0;
    if (ch < 128) {
        if (std::isupper(int(ch))) t |= 0x1;
        if (std::islower(int(ch))) t |= 0x2;
        if (std::isdigit(int(ch))) t |= 0x4;
        if (std::isspace(int(ch))) t |= 0x8;
        if (std::ispunct(int(ch))) t |= 0x10;
        if (std::iscntrl(int(ch))) t |= 0x20;
        if (ch == ' ' || ch == '\t') t |= 0x40;
        if (std::isxdigit(int(ch))) t |= 0x80;
        if (std::isalpha(int(ch))) t |= 0x100;
    } else if (ch >= 0xC0 && ch <= 0xFF && ch != 0xD7 && ch != 0xF7) {
        t = (ch <= 0xDE ? 0x1 : 0x2) | 0x100;
    } else if (ch >= 0xA0) {
        t = 0x10;
    } else {
        t = 0x20;
    }
    return t;
}

W32(GetStringTypeA) {
    if (a[1] != 1)
        return 0;
    int n = int32_t(a[3]) < 0 ? int(std::strlen(cstr(a[2])) + 1) : int(a[3]);
    for (int i = 0; i < n; i++)
        wr16(a[4] + 2 * i, ctype1(ptr(a[2])[i]));
    return 1;
}

W32(GetStringTypeW) {
    if (a[0] != 1)
        return 0;
    int n = int(a[2]);
    if (n < 0)
        for (n = 0; rd16(a[1] + 2 * n); n++) {
        }
    for (int i = 0; i < n; i++)
        wr16(a[3] + 2 * i, ctype1(rd16(a[1] + 2 * i)));
    return 1;
}

uint32_t map_case(uint32_t flags, uint32_t ch) {
    if (flags & 0x100)
        return (ch < 128) ? uint32_t(std::tolower(int(ch))) : (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) ? ch + 32 : ch;
    if (flags & 0x200)
        return (ch < 128) ? uint32_t(std::toupper(int(ch))) : (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) ? ch - 32 : ch;
    return ch;
}

W32(LCMapStringA) {
    int n = int32_t(a[3]) < 0 ? int(std::strlen(cstr(a[2])) + 1) : int(a[3]);
    if (!a[5])
        return uint32_t(n);
    if (int(a[5]) < n)
        return 0;
    for (int i = 0; i < n; i++)
        ptr(a[4])[i] = uint8_t(map_case(a[1], ptr(a[2])[i]));
    return uint32_t(n);
}

W32(LCMapStringW) {
    int n = int(a[3]);
    if (n < 0) {
        for (n = 0; rd16(a[2] + 2 * n); n++) {
        }
        n++;
    }
    if (!a[5])
        return uint32_t(n);
    if (int(a[5]) < n)
        return 0;
    for (int i = 0; i < n; i++)
        wr16(a[4] + 2 * i, uint16_t(map_case(a[1], rd16(a[2] + 2 * i))));
    return uint32_t(n);
}

template <class Get> uint32_t compare(uint32_t flags, Get g1, int n1, Get g2, int n2) {
    for (int i = 0;; i++) {
        bool e1 = i >= n1, e2 = i >= n2;
        if (e1 || e2)
            return e1 && e2 ? 2 : e1 ? 1 : 3;
        uint32_t c1 = g1(i), c2 = g2(i);
        if (flags & 1) {
            c1 = map_case(0x100, c1);
            c2 = map_case(0x100, c2);
        }
        if (c1 != c2)
            return c1 < c2 ? 1 : 3;
    }
}

W32(CompareStringA) {
    int n1 = int32_t(a[3]) < 0 ? int(std::strlen(cstr(a[2]))) : int(a[3]);
    int n2 = int32_t(a[5]) < 0 ? int(std::strlen(cstr(a[4]))) : int(a[5]);
    auto g1 = [&](int i) -> uint32_t { return ptr(a[2])[i]; };
    auto g2 = [&](int i) -> uint32_t { return ptr(a[4])[i]; };
    std::function<uint32_t(int)> f1 = g1, f2 = g2;
    return compare(a[1], f1, n1, f2, n2);
}

W32(CompareStringW) {
    auto wlen = [](uint32_t p) {
        int n = 0;
        while (rd16(p + 2 * n))
            n++;
        return n;
    };
    int n1 = int32_t(a[3]) < 0 ? wlen(a[2]) : int(a[3]);
    int n2 = int32_t(a[5]) < 0 ? wlen(a[4]) : int(a[5]);
    std::function<uint32_t(int)> f1 = [&](int i) -> uint32_t { return rd16(a[2] + 2 * i); };
    std::function<uint32_t(int)> f2 = [&](int i) -> uint32_t { return rd16(a[4] + 2 * i); };
    return compare(a[1], f1, n1, f2, n2);
}

W32(MultiByteToWideChar) {
    int n = int32_t(a[3]) < 0 ? int(std::strlen(cstr(a[2])) + 1) : int(a[3]);
    if (!a[5])
        return uint32_t(n);
    if (int(a[5]) < n) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (int i = 0; i < n; i++)
        wr16(a[4] + 2 * i, ptr(a[2])[i]);
    return uint32_t(n);
}

W32(WideCharToMultiByte) {
    int n = int(a[3]);
    if (n < 0) {
        for (n = 0; rd16(a[2] + 2 * n); n++) {
        }
        n++;
    }
    if (!a[5])
        return uint32_t(n);
    if (int(a[5]) < n) {
        set_last_error(ERROR_INSUFFICIENT_BUFFER);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        uint16_t ch = rd16(a[2] + 2 * i);
        ptr(a[4])[i] = ch < 256 ? uint8_t(ch) : '?';
    }
    return uint32_t(n);
}

W32(lstrcpyA) {
    std::strcpy(reinterpret_cast<char *>(ptr(a[0])), cstr(a[1]));
    return a[0];
}
W32(lstrcatA) {
    std::strcat(reinterpret_cast<char *>(ptr(a[0])), cstr(a[1]));
    return a[0];
}
W32(lstrlenA) { return a[0] ? uint32_t(std::strlen(cstr(a[0]))) : 0; }
W32(lstrcmpiA) {
    int r = strcasecmp(cstr(a[0]), cstr(a[1]));
    return uint32_t(r < 0 ? -1 : r > 0 ? 1 : 0);
}

// --- resources -------------------------------------------------------------------------------------

// Finds the directory entry matching id (an integer resource or a guest string) and returns its target.
uint32_t res_lookup(uint32_t root, uint32_t dir, uint32_t id, bool wide) {
    uint16_t named = rd16(dir + 12), ids = rd16(dir + 14);
    std::string want;
    bool by_name = id >= 0x10000;
    if (by_name) {
        want = wide ? get_wstr(id) : cstr(id);
        if (!want.empty() && want[0] == '#') {
            id = uint32_t(std::atoi(want.c_str() + 1));
            by_name = false;
        }
        for (auto &ch : want)
            ch = char(std::toupper((unsigned char)ch));
    }
    for (uint32_t i = 0; i < uint32_t(named) + ids; i++) {
        uint32_t e = dir + 16 + 8 * i, name = rd32(e), off = rd32(e + 4);
        bool match;
        if (name & 0x80000000) {
            if (!by_name)
                continue;
            uint32_t s = root + (name & 0x7FFFFFFF);
            uint16_t len = rd16(s);
            std::string n;
            for (uint16_t k = 0; k < len; k++)
                n += char(std::toupper(rd16(s + 2 + 2 * k) & 0xFF));
            match = n == want;
        } else {
            match = !by_name && name == id;
        }
        if (match)
            return (root + (off & 0x7FFFFFFF)) | (off & 0x80000000);
    }
    return 0;
}

uint32_t find_resource(uint32_t h, uint32_t name, uint32_t type, bool wide) {
    Module *m = module_for_handle(h);
    if (!m || m->native)
        return 0;
    uint32_t hdr = m->base + rd32(m->base + 0x3C);
    uint32_t rva = rd32(hdr + 0x88);
    if (!rva)
        return 0;
    uint32_t root = m->base + rva;
    uint32_t d1 = res_lookup(root, root, type, wide);
    if (!(d1 & 0x80000000))
        return 0;
    uint32_t d2 = res_lookup(root, d1 & 0x7FFFFFFF, name, wide);
    if (!(d2 & 0x80000000))
        return 0;
    uint32_t lang = d2 & 0x7FFFFFFF;
    if (rd16(lang + 12) + rd16(lang + 14) == 0)
        return 0;
    uint32_t off = rd32(lang + 16 + 4);
    return off & 0x80000000 ? 0 : root + off;
}

W32(FindResourceA) {
    uint32_t r = find_resource(a[0], a[1], a[2], false);
    log("FindResourceA %x %x -> %08x", a[1], a[2], r);
    if (!r)
        set_last_error(1814);
    return r;
}
W32(FindResourceW) { return find_resource(a[0], a[1], a[2], true); }
W32(LoadResource) {
    Module *m = module_for_handle(a[0]);
    return m && a[1] ? m->base + rd32(a[1]) : 0;
}
W32(LockResource) { return a[0]; }
W32(SizeofResource) { return a[1] ? rd32(a[1] + 4) : 0; }

#define D(name, n) {"kernel32.dll", #name, name, n}
#define DA(name, fn, n) {"kernel32.dll", name, fn, n}

// Locale-name variants: every locale is en-US, so the name is dropped and the LCID form does the work.
W32(LCMapStringEx) {
    uint32_t b[6] = {0x409, a[1], a[2], a[3], a[4], a[5]};
    return LCMapStringW(c, b);
}
W32(CompareStringEx) {
    uint32_t b[6] = {0x409, a[1], a[2], a[3], a[4], a[5]};
    return CompareStringW(c, b);
}
W32(GetLocaleInfoEx) {
    uint32_t b[4] = {0x409, a[1], a[2], a[3]};
    return GetLocaleInfoW(c, b);
}

const HleDef kDefs[] = {
    D(CreateFileA, 7), D(CreateFileW, 7), D(ReadFile, 5), D(WriteFile, 5), D(GetOverlappedResult, 4),
    D(SetFilePointer, 4), D(GetFileSize, 2), D(GetFileType, 1), D(FlushFileBuffers, 1), D(SetEndOfFile, 1),
    D(CloseHandle, 1), D(GetStdHandle, 1), D(SetStdHandle, 2), D(SetHandleCount, 1), D(DeleteFileA, 1),
    D(CreateDirectoryA, 2), D(RemoveDirectoryA, 1), D(CopyFileA, 3), D(GetFileAttributesA, 1), D(FindFirstFileA, 2), D(FindNextFileA, 2), D(FindClose, 1),
    D(GetFullPathNameA, 4), D(GetCurrentDirectoryA, 2), D(SetCurrentDirectoryA, 1), D(GetCurrentDirectoryW, 2), D(SetCurrentDirectoryW, 1), D(GetFullPathNameW, 4), D(GetDiskFreeSpaceA, 5),
    D(GetVolumeInformationA, 8), D(GetDriveTypeA, 1), D(GetLogicalDriveStringsA, 2), D(GetSystemDirectoryA, 2),
    D(CreateFileMappingA, 6), D(OpenFileMappingA, 3), D(ReadDirectoryChangesW, 8), D(CancelIo, 1), D(MapViewOfFile, 5), D(UnmapViewOfFile, 1),
    D(SetFilePointerEx, 5), D(GetFileSizeEx, 2), D(DeleteFileW, 1), D(CreateDirectoryW, 2),
    D(GetFileAttributesW, 1), D(GetFileAttributesExA, 3), D(GetFileAttributesExW, 3), D(FindFirstFileW, 2),
    D(FindFirstFileExA, 6), D(FindFirstFileExW, 6), D(FindNextFileW, 2), D(AreFileApisANSI, 0),

    D(VirtualAlloc, 4), D(VirtualFree, 3), D(VirtualProtect, 4), D(VirtualQuery, 3),
    DA("IsBadReadPtr", IsBadPtr, 2), DA("IsBadWritePtr", IsBadPtr, 2), DA("IsBadCodePtr", IsBadPtr, 1),
    D(GetProcessHeap, 0), D(IsDebuggerPresent, 0), D(SetDllDirectoryA, 1), {"kernel32.dll", "SetDllDirectoryW", SetDllDirectoryA, 1}, D(CreateWaitableTimerW, 3), D(SetWaitableTimer, 6), D(CancelWaitableTimer, 1), D(InitOnceBeginInitialize, 4), D(InitOnceComplete, 3), D(AddVectoredExceptionHandler, 2), D(RemoveVectoredExceptionHandler, 1), D(CreateActCtxW, 1), D(ReleaseActCtx, 1), D(FormatMessageA, 7), D(GetFileInformationByHandleEx, 4), D(CreateFile2, 5), D(RtlCaptureStackBackTrace, 4), D(HeapCreate, 3), D(HeapDestroy, 1), D(HeapAlloc, 3), D(HeapReAlloc, 4), D(HeapFree, 3), D(HeapSize, 3),
    D(LocalAlloc, 2), D(LocalFree, 1), D(GlobalMemoryStatus, 1),

    D(GetCommandLineA, 0), DA("GetEnvironmentStrings", GetEnvironmentStrings, 0),
    DA("GetEnvironmentStringsA", GetEnvironmentStrings, 0), D(GetEnvironmentStringsW, 0), D(GetEnvironmentVariableA, 3), D(ExpandEnvironmentStringsA, 3),
    DA("FreeEnvironmentStringsA", FreeEnvironmentStrings, 1), DA("FreeEnvironmentStringsW", FreeEnvironmentStrings, 1),
    D(SetEnvironmentVariableA, 2), D(GetStartupInfoA, 1), D(GetVersionExA, 1), D(GetVersion, 0), D(GetSystemInfo, 1),
    D(IsProcessorFeaturePresent, 1), D(GetModuleHandleA, 1), D(GetModuleHandleW, 1), D(GetModuleFileNameA, 3),
    D(GetModuleFileNameW, 3), D(LoadLibraryA, 1), D(LoadLibraryW, 1), D(EncodePointer, 1),
    DA("DecodePointer", EncodePointer, 1), DA("GetStartupInfoW", GetStartupInfoA, 1), D(GetCommandLineW, 0),
    D(GetModuleHandleExA, 3), D(CreateToolhelp32Snapshot, 2), D(Module32First, 2), D(Module32Next, 2),
    D(Thread32First, 2), DA("Thread32Next", Thread32First, 2), D(Module32FirstW, 2), D(Module32NextW, 2), D(K32EnumProcessModules, 4), D(K32GetModuleInformation, 4), D(GetModuleHandleExW, 3), D(LoadLibraryExA, 3), D(LoadLibraryExW, 3),
    D(FlushInstructionCache, 3), D(GetConsoleMode, 2), D(GetConsoleCP, 0), DA("GetConsoleOutputCP", GetConsoleCP, 0),
    D(GetPrivateProfileIntA, 4), D(GetPrivateProfileIntW, 4), D(GetPrivateProfileStringA, 6),
    D(GetPrivateProfileStringW, 6), D(GetPrivateProfileSectionA, 4), D(GetPrivateProfileSectionW, 4), D(GetPrivateProfileSectionNamesA, 3),
    D(FreeLibrary, 1), D(GetProcAddress, 2), D(GetCurrentProcess, 0), D(GetCurrentProcessId, 0),
    D(GetCurrentThread, 0), D(GetCurrentThreadId, 0), D(ExitProcess, 1), D(TerminateProcess, 2),
    D(FatalAppExitA, 2), D(SetErrorMode, 1), D(SetConsoleCtrlHandler, 2), D(OutputDebugStringA, 1),
    D(SetUnhandledExceptionFilter, 1), D(UnhandledExceptionFilter, 1), D(RaiseException, 4), D(RtlUnwind, 4),
    D(GetLastError, 0), D(SetLastError, 1),

    D(CreateThread, 6), D(ResumeThread, 1), D(SuspendThread, 1), D(SetThreadPriority, 2), D(GetThreadPriority, 1),
    D(TerminateThread, 2), D(Sleep, 1), D(SwitchToThread, 0), D(WaitForSingleObject, 2), D(WaitForMultipleObjects, 4),
    DA("WaitForMultipleObjectsEx", WaitForMultipleObjects, 5), DA("WaitForSingleObjectEx", WaitForSingleObject, 3),
    D(CreateEventA, 4), D(SetEvent, 1), D(ResetEvent, 1), D(CreateSemaphoreA, 4), D(ReleaseSemaphore, 3),
    D(CreateMutexA, 3), D(ReleaseMutex, 1), D(InitializeCriticalSection, 1), D(InitializeCriticalSectionAndSpinCount, 2), D(DeleteCriticalSection, 1),
    D(EnterCriticalSection, 1), D(LeaveCriticalSection, 1), D(InterlockedIncrement, 1),
    D(InterlockedDecrement, 1), D(InterlockedExchange, 2), D(InterlockedCompareExchange, 3), D(TlsAlloc, 0), D(TlsFree, 1), D(TlsGetValue, 1),
    D(TlsSetValue, 2),
    DA("FlsAlloc", TlsAlloc, 1), DA("FlsFree", TlsFree, 1), DA("FlsGetValue", TlsGetValue, 1),
    DA("FlsSetValue", TlsSetValue, 2), DA("InitializeCriticalSectionEx", InitializeCriticalSectionAndSpinCount, 3),
    DA("CreateEventW", CreateEventA, 4), DA("CreateSemaphoreW", CreateSemaphoreA, 4),
    DA("CreateMutexW", CreateMutexA, 3), D(InitializeSListHead, 1), D(InterlockedFlushSList, 1),
    D(InterlockedPushEntrySList, 2),
    D(AcquireSRWLockExclusive, 1), D(AcquireSRWLockShared, 1), D(TryAcquireSRWLockExclusive, 1),
    D(TryAcquireSRWLockShared, 1), D(ReleaseSRWLockExclusive, 1), D(ReleaseSRWLockShared, 1),
    D(InitializeConditionVariable, 1), D(WakeConditionVariable, 1), DA("WakeAllConditionVariable", WakeConditionVariable, 1),
    D(SleepConditionVariableCS, 3), D(SleepConditionVariableSRW, 4),

    D(GetTickCount, 0), D(QueryPerformanceFrequency, 1), D(QueryPerformanceCounter, 1), D(GetLocalTime, 1), D(GetSystemTime, 1), D(GetComputerNameA, 2),
    D(GetSystemTimeAsFileTime, 1), DA("GetSystemTimePreciseAsFileTime", GetSystemTimeAsFileTime, 1),
    D(GetTickCount64, 0), D(GetTimeZoneInformation, 1), D(GetDateFormatA, 6), D(GetTimeFormatA, 6),

    D(GetACP, 0), D(GetOEMCP, 0), D(IsValidCodePage, 1), D(IsValidLocale, 2), D(EnumSystemLocalesA, 2),
    DA("EnumSystemLocalesW", EnumSystemLocalesA, 2), D(LCMapStringEx, 9), D(CompareStringEx, 9),
    D(GetLocaleInfoEx, 4),
    D(GetUserDefaultLCID, 0), DA("GetSystemDefaultLCID", GetUserDefaultLCID, 0), D(GetCPInfo, 2),
    D(GetLocaleInfoA, 4), D(GetLocaleInfoW, 4), D(GetStringTypeA, 5), D(GetStringTypeW, 4), D(LCMapStringA, 6),
    D(LCMapStringW, 6), D(CompareStringA, 6), D(CompareStringW, 6), D(MultiByteToWideChar, 6),
    D(WideCharToMultiByte, 8), D(lstrcpyA, 2), D(lstrcatA, 2), D(lstrlenA, 1), D(lstrcmpiA, 2),

    D(FindResourceA, 3), D(FindResourceW, 3), D(LoadResource, 2), D(LockResource, 1), D(SizeofResource, 2),

    {"psapi.dll", "EnumProcessModules", K32EnumProcessModules, 4},
    {"psapi.dll", "GetModuleInformation", K32GetModuleInformation, 4},
};

} // namespace

void kernel32_init(uint32_t exe_base, const std::string &cmdline) {
    g_exe_base = exe_base;
    g_cmdline = guest_string(cmdline);
    g_cmdline_w = heap_alloc(uint32_t(cmdline.size() + 1) * 2, true);
    put_wstr(g_cmdline_w, uint32_t(cmdline.size() + 1), cmdline);
    std::string env = std::string("PATH=C:\\WINDOWS\\system32;C:\\WINDOWS") + '\0' + "SystemRoot=C:\\WINDOWS" + '\0' +
                      "TEMP=C:\\TEMP" + '\0' + '\0';
    g_env_a = heap_alloc(uint32_t(env.size()), true);
    std::memcpy(ptr(g_env_a), env.data(), env.size());
    g_env_w = heap_alloc(uint32_t(env.size() * 2), true);
    for (size_t i = 0; i < env.size(); i++)
        wr16(g_env_w + 2 * uint32_t(i), uint8_t(env[i]));
    for (int i = 0; i < 3; i++) {
        auto f = std::make_shared<KFile>();
        f->fd = i;
        f->is_std = true;
        g_std[i] = handle_new(f);
    }
    wr32(g_peb + PEB_PROCESS_HEAP, 0x00130000);
}

void register_kernel32() { hle_register(kDefs, sizeof(kDefs) / sizeof(kDefs[0])); }

} // namespace w32
