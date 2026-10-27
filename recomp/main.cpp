#include "inspect.h"
#include "pe.h"

#include <cstdio>
#include <cstring>
#include <string>

static int usage() {
    std::fprintf(stderr, "usage: recomp --inspect <image.exe|dll>\n");
    return 2;
}

int main(int argc, char **argv) {
    if (argc != 3 || std::strcmp(argv[1], "--inspect") != 0)
        return usage();
    std::string err;
    auto pe = recomp::PeImage::load(argv[2], &err);
    if (!pe) {
        std::fprintf(stderr, "recomp: %s\n", err.c_str());
        return 1;
    }
    return recomp::inspect(*pe);
}
