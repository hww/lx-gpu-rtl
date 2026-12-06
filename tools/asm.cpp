// tools/asm.cpp — CLI: asm file.asm [-c array_name | -z label_name]
#include "asm.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    const char* src = nullptr;
    const char* c_name = nullptr;
    const char* z_name = nullptr;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            c_name = argv[++i];
        } else if (strcmp(argv[i], "-z") == 0 && i + 1 < argc) {
            z_name = argv[++i];
        } else if (!src) {
            src = argv[i];
        } else {
            fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name]\n", argv[0]);
            return 1;
        }
    }

    if (!src || (c_name && z_name)) {
        fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name]\n", argv[0]);
        return 1;
    }

    uint16_t org = 0x20; // адрес по умолчанию, если в .asm нет .org
    auto words = asm_assemble_file(src, &org);
    if (words.empty()) return 1;

    if (!c_name && !z_name) {
        for (auto w : words) printf("%08X\n", w);
        return 0;
    }

    std::vector<uint16_t> pk;
    pk.reserve(2 + words.size() * 2);
    pk.push_back((uint16_t)(2 * words.size()));
    pk.push_back(org);
    for (uint32_t w : words) {
        pk.push_back((uint16_t)(w & 0xFFFF));
        pk.push_back((uint16_t)(w >> 16));
    }

    const char* slash = strrchr(src, '/');
    const char* base = slash ? slash + 1 : src;

    if (c_name) {
        printf("/* generado desde %s: %zu instrucciones */\n", base, words.size());
        printf("static const uint16_t %s[%zu] = {\n", c_name, pk.size());
        for (size_t i = 0; i < pk.size(); i += 8) {
            printf("    ");
            for (size_t j = i; j < i + 8 && j < pk.size(); ++j) {
                printf("0x%04X,%s", pk[j], (j + 1 < i + 8 && j + 1 < pk.size()) ? " " : "");
            }
            printf("\n");
        }
        printf("};\n");
    } else {
        printf("; generado desde %s: %zu instrucciones\n", base, words.size());
        printf("%s:\n", z_name);
        for (size_t i = 0; i < pk.size(); i += 8) {
            printf("        dw ");
            for (size_t j = i; j < i + 8 && j < pk.size(); ++j) {
                printf("0%04Xh%s", pk[j], (j + 1 < i + 8 && j + 1 < pk.size()) ? ", " : "");
            }
            printf("\n");
        }
        printf("%s_end:\n", z_name);
    }
    return 0;
}
