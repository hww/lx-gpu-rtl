// tools/asm.cpp — CLI: asm file.asm [-c array_name | -z label_name]
#include "asm.h"
#include <cstdio>
#include <cstring>

// tools/asm.cpp — CLI: asm file.asm [-c array_name | -z label_name] [-e entry_addr]
#include "asm.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    const char* src = nullptr;
    const char* c_name = nullptr;
    const char* z_name = nullptr;
    long long custom_entry = -1;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            c_name = argv[++i];
        } else if (strcmp(argv[i], "-z") == 0 && i + 1 < argc) {
            z_name = argv[++i];
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            if (!asm_parse_num(argv[++i], custom_entry) || custom_entry < 0 || custom_entry > 0xFFFF) {
                fprintf(stderr, "error: invalid -e entry address\n");
                return 1;
            }
        } else if (!src) {
            src = argv[i];
        } else {
            fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name] [-e entry_addr]\n", argv[0]);
            return 1;
        }
    }

    if (!src || (c_name && z_name)) {
        fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name] [-e entry_addr]\n", argv[0]);
        return 1;
    }

    uint16_t org = 0x20;
    auto words = asm_assemble_file(src, &org);
    if (words.empty()) return 1;

    constexpr size_t MAX_ROM_WORDS = 4096;
    if (org >= MAX_ROM_WORDS || (size_t)org + words.size() > MAX_ROM_WORDS) {
        size_t last_addr = (size_t)org + words.size() - 1;
        fprintf(stderr, "%s: error: microcode range 0x%04X..0x%04zX (%zu words) exceeds ROM limit (0x0000..0x0FFF)\n",
                src, org, last_addr, words.size());
        return 1;
    }

    if (!c_name && !z_name) {
        for (auto w : words) printf("%08X\n", w);
        return 0;
    }

    uint16_t entry = (custom_entry >= 0) ? (uint16_t)custom_entry : org;

    std::vector<uint16_t> pk;
    pk.reserve(3 + words.size() * 2);
    pk.push_back((uint16_t)(2 * words.size())); /* word 0: load_words */
    pk.push_back(org);                          /* word 1: load_addr */
    pk.push_back(entry);                        /* word 2: entry_addr */
    for (uint32_t w : words) {
        pk.push_back((uint16_t)(w & 0xFFFF));
        pk.push_back((uint16_t)(w >> 16));
    }

    const char* slash = strrchr(src, '/');
    const char* base = slash ? slash + 1 : src;

    if (c_name) {
        printf("/* generado desde %s: %zu instrucciones (load=0x%04X, entry=0x%04X) */\n",
               base, words.size(), org, entry);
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
        printf("; generado desde %s: %zu instrucciones (load=0x%04X, entry=0x%04X)\n",
               base, words.size(), org, entry);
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
