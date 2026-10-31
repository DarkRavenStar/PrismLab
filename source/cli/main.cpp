// apps/cli/main.cpp
// PrismLab command line tool (headless). Now: --version. Later: validate, compile, render, bench.
#include <cstdio>
#include <cstring>

#include "prismlab/version.h"

int main(int argc, char** argv)
{
    if (argc >= 2 && std::strcmp(argv[1], "--version") == 0)
    {
        std::printf("prismlab %s\n", prismlab::Version());
        return 0;
    }
    std::printf("usage: prismlab_cli --version\n");
    return argc >= 2 ? 2 : 0;
}
