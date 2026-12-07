// tools/asm.cpp — CLI: asm file.asm [-c array_name | -z label_name] [-e entry_addr]
#include "asm.h"
#include <cstdio>
#include <cstring>

int main(int argc, char** argv) {
    const char* src = nullptr;
    const char* c_name = nullptr;
    const char* z_name = nullptr;
    const char* syms_inc = nullptr;   // -sz <file>: emit .inc with symbols
    const char* syms_h   = nullptr;   // -sc <file>: emit .h with symbols
    const char* syms_ns  = nullptr;   // -n <namespace>: namespace for .h
    long long custom_entry = -1;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
            c_name = argv[++i];
        } else if (strcmp(argv[i], "-z") == 0 && i + 1 < argc) {
            z_name = argv[++i];
        } else if (strcmp(argv[i], "-sz") == 0 && i + 1 < argc) {
            syms_inc = argv[++i];
        } else if (strcmp(argv[i], "-sc") == 0 && i + 1 < argc) {
            syms_h = argv[++i];
        } else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) {
            syms_ns = argv[++i];
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            if (!asm_parse_num(argv[++i], custom_entry) || custom_entry < 0 || custom_entry > 0xFFFF) {
                fprintf(stderr, "error: invalid -e entry address\n");
                return 1;
            }
        } else if (!src) {
            src = argv[i];
        } else {
            fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name] "
                            "[-sz syms.inc] [-sc syms.h] [-n ns] [-e entry_addr]\n", argv[0]);
            return 1;
        }
    }

    if (!src || (c_name && z_name)) {
        fprintf(stderr, "usage: %s file.asm [-c array_name | -z label_name] "
                        "[-sz syms.inc] [-sc syms.h] [-n ns] [-e entry_addr]\n", argv[0]);
        return 1;
    }

    // Symbol-only mode: -sz/-sc without -c/-z/-e means "assemble, emit
    // symbols, don't print the hex". Plain `asm file.asm` still prints hex.
    bool symbols_only = (syms_inc || syms_h) && !c_name && !z_name && custom_entry < 0;

    AsmFileResult fr;
    if (!asm_assemble_file_ex(src, fr)) return 1;
    uint16_t org = fr.org ? fr.org : 0x20;   // 0 is valid, but default is 0x20
    // asm_assemble_file_ex sets fr.org = 0 if there was no .org; keep the
    // historical default of 0x20 for the hex/array path.
    if (fr.org == 0) org = 0x20;
    auto& words = fr.words;

    constexpr size_t MAX_ROM_WORDS = 4096;
    if (org >= MAX_ROM_WORDS || (size_t)org + words.size() > MAX_ROM_WORDS) {
        size_t last_addr = (size_t)org + words.size() - 1;
        fprintf(stderr, "%s: error: microcode range 0x%04X..0x%04zX (%zu words) exceeds ROM limit (0x0000..0x0FFF)\n",
                src, org, last_addr, words.size());
        return 1;
    }

    // Emit symbol files first (independent of the hex / array output).
    if (syms_inc) {
        FILE* f = fopen(syms_inc, "w");
        if (!f) { fprintf(stderr, "error: cannot create '%s'\n", syms_inc); return 1; }
        asm_emit_inc(f, fr.symbols, src);
        fclose(f);
    }
    if (syms_h) {
        FILE* f = fopen(syms_h, "w");
        if (!f) { fprintf(stderr, "error: cannot create '%s'\n", syms_h); return 1; }
        asm_emit_h(f, fr.symbols, src, syms_ns);
        fclose(f);
    }

    if (!c_name && !z_name) {
        if (!symbols_only) {
            for (auto w : words) printf("%08X\n", w);
        }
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
        printf("/* generated from %s: %zu instructions (load=0x%04X, entry=0x%04X) */\n",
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
        printf("; generated from %s: %zu instructions (load=0x%04X, entry=0x%04X)\n",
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
