#include "inspect.h"

#include <CommonCrypto/CommonDigest.h>

#include <cmath>
#include <cstdio>
#include <cstring>

namespace recomp {

namespace {

double entropy(const uint8_t *p, size_t n) {
    if (!n)
        return 0;
    size_t hist[256] = {};
    for (size_t i = 0; i < n; i++)
        hist[p[i]]++;
    double h = 0;
    for (size_t c : hist) {
        if (!c)
            continue;
        double q = double(c) / n;
        h -= q * std::log2(q);
    }
    return h;
}

void print_sha256(const std::vector<uint8_t> &b) {
    uint8_t md[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(b.data(), (CC_LONG)b.size(), md);
    std::printf("sha256      ");
    for (uint8_t c : md)
        std::printf("%02x", c);
    std::printf("\n");
}

void print_version(const std::vector<uint8_t> &b) {
    const uint32_t sig = 0xFEEF04BD;
    for (size_t i = 0; i + 16 <= b.size(); i += 4) {
        uint32_t v;
        std::memcpy(&v, b.data() + i, 4);
        if (v != sig)
            continue;
        uint32_t ms, ls;
        std::memcpy(&ms, b.data() + i + 8, 4);
        std::memcpy(&ls, b.data() + i + 12, 4);
        std::printf("version     %u.%u.%u.%u\n", ms >> 16, ms & 0xFFFF, ls >> 16, ls & 0xFFFF);
        return;
    }
    std::printf("version     (no VS_FIXEDFILEINFO)\n");
}

bool in_exec(const PeImage &pe, uint32_t va) {
    if (va < pe.image_base())
        return false;
    const Section *s = pe.section_for_rva(va - pe.image_base());
    return s && s->exec();
}

// Runs of >=3 consecutive dwords in non-exec sections that all point into code:
// vtables, jump tables and function pointer arrays.
void print_code_pointer_tables(const PeImage &pe) {
    size_t tables = 0, ptrs = 0;
    for (auto &s : pe.sections()) {
        if (s.exec())
            continue;
        uint32_t run = 0;
        for (uint32_t off = 0; off + 4 <= s.raw_size; off += 4) {
            auto v = pe.read_u32(s.vaddr + off);
            if (v && in_exec(pe, *v)) {
                run++;
                continue;
            }
            if (run >= 3) {
                tables++;
                ptrs += run;
            }
            run = 0;
        }
    }
    std::printf("code-ptr tables (>=3 entries, non-exec sections): %zu tables, %zu pointers\n", tables, ptrs);
}

} // namespace

int inspect(const PeImage &pe) {
    const auto &b = pe.bytes();
    print_sha256(b);
    print_version(b);
    std::printf("type        %s\n", pe.is_dll() ? "dll" : "exe");
    std::printf("image base  0x%08x\n", pe.image_base());
    std::printf("entry       0x%08x\n", pe.image_base() + pe.entry_rva());
    std::printf("image size  0x%08x\n", pe.size_of_image());
    std::printf("relocs      %s\n", pe.dir(DIR_RELOC).size ? "yes" : "no");
    std::printf("tls         %s\n", pe.dir(DIR_TLS).size ? "yes" : "no");

    std::printf("\nsections\n  %-8s %-10s %-10s %-10s %-4s %s\n", "name", "vaddr", "vsize", "rawsize", "prot",
                "entropy");
    bool suspicious = false;
    const Section *entry_sec = pe.section_for_rva(pe.entry_rva());
    for (auto &s : pe.sections()) {
        uint32_t n = std::min<uint32_t>(s.raw_size, b.size() > s.raw_off ? uint32_t(b.size() - s.raw_off) : 0);
        double h = entropy(b.data() + s.raw_off, n);
        char prot[4] = {s.flags & SCN_READ ? 'r' : '-', s.flags & SCN_WRITE ? 'w' : '-', s.exec() ? 'x' : '-', 0};
        // Plain x86 code sits around 6.0-6.7 bits/byte; packed or encrypted code is ~7.9+.
        const char *note = "";
        if (s.exec() && h > 7.2) {
            note = "  <- high for code: packed/encrypted?";
            suspicious = true;
        }
        std::printf("  %-8s 0x%08x 0x%08x 0x%08x %-4s %.2f%s%s\n", s.name.c_str(), s.vaddr, s.vsize, s.raw_size, prot,
                    h, &s == entry_sec ? " (entry)" : "", note);
    }

    size_t nimp = 0;
    std::printf("\nimports\n");
    for (auto &d : pe.imports()) {
        std::printf("  %s (%zu)\n", d.dll.c_str(), d.funcs.size());
        for (auto &f : d.funcs) {
            if (f.name.empty())
                std::printf("    #%u\n", f.ordinal);
            else
                std::printf("    %s\n", f.name.c_str());
        }
        nimp += d.funcs.size();
    }
    std::printf("  total: %zu functions from %zu dlls\n\n", nimp, pe.imports().size());

    print_code_pointer_tables(pe);
    if (suspicious || (entry_sec && !entry_sec->exec()))
        std::printf("\nWARNING: image looks packed or protected; static recompilation needs plain code.\n");
    return 0;
}

} // namespace recomp
