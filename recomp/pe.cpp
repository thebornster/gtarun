#include "pe.h"

#include <cstring>
#include <fstream>
#include <iterator>

namespace recomp {

namespace {

template <typename T> bool rd(const std::vector<uint8_t> &b, size_t off, T *out) {
    if (off + sizeof(T) > b.size())
        return false;
    std::memcpy(out, b.data() + off, sizeof(T));
    return true;
}

} // namespace

std::optional<PeImage> PeImage::load(const std::string &path, std::string *err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        *err = "cannot open " + path;
        return std::nullopt;
    }
    PeImage img;
    img.file_.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    if (!img.parse(err))
        return std::nullopt;
    return img;
}

bool PeImage::parse(std::string *err) {
    uint16_t mz;
    uint32_t pe_off, sig;
    if (!rd(file_, 0, &mz) || mz != 0x5A4D || !rd(file_, 0x3C, &pe_off) || !rd(file_, pe_off, &sig) ||
        sig != 0x00004550) {
        *err = "not a PE file";
        return false;
    }
    size_t coff = pe_off + 4;
    uint16_t machine, nsect, opt_size;
    rd(file_, coff + 0, &machine);
    rd(file_, coff + 2, &nsect);
    rd(file_, coff + 16, &opt_size);
    rd(file_, coff + 18, &characteristics_);
    if (machine != 0x14c) {
        *err = "not an i386 image";
        return false;
    }

    size_t opt = coff + 20;
    uint16_t magic;
    uint32_t ndirs;
    if (!rd(file_, opt, &magic) || magic != 0x10b) {
        *err = "not a PE32 optional header";
        return false;
    }
    rd(file_, opt + 16, &entry_rva_);
    rd(file_, opt + 28, &image_base_);
    rd(file_, opt + 56, &size_of_image_);
    rd(file_, opt + 92, &ndirs);
    for (uint32_t i = 0; i < ndirs && i < 16; i++) {
        DirEntry d{};
        rd(file_, opt + 96 + i * 8, &d.rva);
        rd(file_, opt + 100 + i * 8, &d.size);
        dirs_.push_back(d);
    }

    size_t sh = opt + opt_size;
    for (uint16_t i = 0; i < nsect; i++, sh += 40) {
        if (sh + 40 > file_.size()) {
            *err = "truncated section table";
            return false;
        }
        Section s;
        char name[9] = {};
        std::memcpy(name, file_.data() + sh, 8);
        s.name = name;
        rd(file_, sh + 8, &s.vsize);
        rd(file_, sh + 12, &s.vaddr);
        rd(file_, sh + 16, &s.raw_size);
        rd(file_, sh + 20, &s.raw_off);
        rd(file_, sh + 36, &s.flags);
        sections_.push_back(s);
    }
    return parse_imports(err);
}

bool PeImage::parse_imports(std::string *err) {
    DirEntry d = dir(DIR_IMPORT);
    if (!d.rva)
        return true;
    for (uint32_t desc = d.rva;; desc += 20) {
        auto ilt = read_u32(desc), name_rva = read_u32(desc + 12), iat = read_u32(desc + 16);
        if (!ilt || !name_rva || !iat) {
            *err = "bad import descriptor";
            return false;
        }
        if (!*name_rva && !*iat)
            break;
        ImportDll dll;
        auto *nm = reinterpret_cast<const char *>(at_rva(*name_rva));
        dll.dll = nm ? nm : "?";
        uint32_t lookup = *ilt ? *ilt : *iat;
        for (uint32_t i = 0;; i++) {
            auto t = read_u32(lookup + i * 4);
            if (!t || !*t)
                break;
            Import imp{};
            imp.iat_rva = *iat + i * 4;
            if (*t & 0x80000000u) {
                imp.ordinal = *t & 0xFFFF;
            } else {
                auto *hn = at_rva(*t + 2);
                imp.name = hn ? reinterpret_cast<const char *>(hn) : "?";
            }
            dll.funcs.push_back(imp);
        }
        imports_.push_back(std::move(dll));
    }
    return true;
}

const Section *PeImage::section_for_rva(uint32_t rva) const {
    for (auto &s : sections_) {
        uint32_t span = s.vsize ? s.vsize : s.raw_size;
        if (rva >= s.vaddr && rva < s.vaddr + span)
            return &s;
    }
    return nullptr;
}

const uint8_t *PeImage::at_rva(uint32_t rva, uint32_t len) const {
    const Section *s = section_for_rva(rva);
    if (!s)
        return nullptr;
    uint32_t off = rva - s->vaddr;
    if (off + len > s->raw_size || s->raw_off + off + len > file_.size())
        return nullptr;
    return file_.data() + s->raw_off + off;
}

std::optional<uint32_t> PeImage::read_u32(uint32_t rva) const {
    const uint8_t *p = at_rva(rva, 4);
    if (!p)
        return std::nullopt;
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

} // namespace recomp
