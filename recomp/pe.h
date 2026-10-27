#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace recomp {

enum : uint32_t {
    SCN_CODE = 0x00000020,
    SCN_EXEC = 0x20000000,
    SCN_READ = 0x40000000,
    SCN_WRITE = 0x80000000,
};

enum DataDir : int {
    DIR_EXPORT = 0,
    DIR_IMPORT = 1,
    DIR_RESOURCE = 2,
    DIR_RELOC = 5,
    DIR_TLS = 9,
    DIR_IAT = 12,
};

struct Section {
    std::string name;
    uint32_t vaddr;
    uint32_t vsize;
    uint32_t raw_off;
    uint32_t raw_size;
    uint32_t flags;

    bool exec() const { return flags & (SCN_EXEC | SCN_CODE); }
};

struct Import {
    std::string name; // empty when imported by ordinal
    uint16_t ordinal;
    uint32_t iat_rva; // slot the loader fills
};

struct ImportDll {
    std::string dll;
    std::vector<Import> funcs;
};

struct DirEntry {
    uint32_t rva;
    uint32_t size;
};

class PeImage {
public:
    static std::optional<PeImage> load(const std::string &path, std::string *err);

    const std::vector<uint8_t> &bytes() const { return file_; }
    uint32_t image_base() const { return image_base_; }
    uint32_t entry_rva() const { return entry_rva_; }
    uint32_t size_of_image() const { return size_of_image_; }
    bool is_dll() const { return characteristics_ & 0x2000; }
    const std::vector<Section> &sections() const { return sections_; }
    const std::vector<ImportDll> &imports() const { return imports_; }
    DirEntry dir(DataDir d) const { return d < (int)dirs_.size() ? dirs_[d] : DirEntry{0, 0}; }

    const Section *section_for_rva(uint32_t rva) const;
    // File-backed pointer for rva, or nullptr if the rva is outside raw data (e.g. .bss).
    const uint8_t *at_rva(uint32_t rva, uint32_t len = 1) const;
    std::optional<uint32_t> read_u32(uint32_t rva) const;

private:
    bool parse(std::string *err);
    bool parse_imports(std::string *err);

    std::vector<uint8_t> file_;
    uint32_t image_base_ = 0;
    uint32_t entry_rva_ = 0;
    uint32_t size_of_image_ = 0;
    uint16_t characteristics_ = 0;
    std::vector<DirEntry> dirs_;
    std::vector<Section> sections_;
    std::vector<ImportDll> imports_;
};

} // namespace recomp
