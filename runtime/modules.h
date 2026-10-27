// Guest PE images: mapping, relocation, import binding and the LoadLibrary/GetProcAddress view.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace rt {

struct Module {
    std::string name; // lowercase file name, e.g. "vorbisfile.dll"
    std::string path; // host path; empty for native DLLs
    uint32_t base = 0;
    uint32_t size = 0;
    uint32_t entry = 0; // absolute, 0 if none
    bool dll = false;
    bool native = false;
    std::map<std::string, uint32_t> exports; // absolute addresses
    std::map<uint16_t, uint32_t> ordinals;
    std::vector<uint32_t> tls_callbacks; // run with DLL_PROCESS_ATTACH before the entry point
};

// Directories searched for guest DLLs, in order.
void set_search_dirs(std::vector<std::string> dirs);
// Called for each newly loaded guest DLL once its dependencies are initialized (runs DllMain).
void set_dll_init(std::function<void(Module &)> fn);

Module *load_exe(const std::string &path);
// LoadLibrary semantics: native DLLs get a stub image, others load as guest images. nullptr if missing.
Module *load_library(const std::string &name);
// LoadLibrary of a guest DLL at a host path, for names given with a directory. A module with the same
// file name already loaded is returned instead, as is a native DLL of that name.
Module *load_library_at(const std::string &host_path);
Module *find_module(const std::string &name);
Module *module_at(uint32_t addr);
// Loaded modules in load order, the exe first.
std::vector<Module *> all_modules();
uint32_t get_proc(Module &m, const std::string &name);
uint32_t get_proc_ordinal(Module &m, uint16_t ordinal);
// Runs DllMain for DLLs loaded so far that have not been initialized.
void run_dll_inits();

} // namespace rt
