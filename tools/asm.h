// tools/asm.h — LX-GPU assembler (depends only on tools/isa.h).
//
// Source syntax (case-insensitive except for labels):
//   [label:] [L] MNEMONIC[.COND][.L] operands [!w] [!f] [!nf]   ; comment
//   MOV  Rd, Rs | #imm        reg-reg / reg-imm11 (imm: -1024..2047)
//   ADD/SUB/ADC/SBC/AND/BIC/OR/ORN/XOR/XNOR/MVN/ROR/SHR/SAR/MUL  (same forms)
//   CMP, TST                  pseudo: SUB / AND with !w and F=1
//   LDI  Rd, #imm16           (-32768..65535)
//   JMP  label|addr|Rn        CALL label|addr     RET   NOP
//   HALT [0..127]   IRQ [0..255]   FLUSH 0..3 | CH0..CH3
//   .org N   .word v[, v...]
// Modifiers: !w  do not write the result,  !f  force F=1,  !nf  force F=0.
// Default F: set for every ALU op except MOV/MVN (isa::alu_default_f).
// Numbers: decimal, 0x.., 0b..; an immediate may also be a label (its address).
//
// Errors are reported as "file:line: error: message" followed by the source
// line. On any error the assemble functions return an empty vector.
#pragma once
#include "isa.h"
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <utility>
#include <vector>

// ---------- string utils ----------
static inline std::string asm_trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static inline std::string asm_strip_comment(const std::string& s) {
    size_t p = s.find(';');
    return (p == std::string::npos) ? s : s.substr(0, p);
}

static inline std::string asm_upper(const std::string& s) { return isa::to_upper(s); }

static inline std::vector<std::string> asm_split(const std::string& s, char sep) {
    std::vector<std::string> out;
    std::string cur;
    for (char ch : s) {
        if (ch == sep) { out.push_back(cur); cur.clear(); }
        else cur += ch;
    }
    out.push_back(cur);
    return out;
}

// Strict number parser: [+-] (0x hex | 0b binary | decimal). A leading zero
// does NOT mean octal. Returns false on any stray character.
static inline bool asm_parse_num(const std::string& str, long long& out) {
    std::string t = asm_trim(str);
    size_t i = 0;
    bool neg = false;
    if (i < t.size() && (t[i] == '+' || t[i] == '-')) { neg = (t[i] == '-'); i++; }
    if (i >= t.size()) return false;
    int base = 10;
    if (t[i] == '0' && i + 1 < t.size() && (t[i + 1] == 'x' || t[i + 1] == 'X')) { base = 16; i += 2; }
    else if (t[i] == '0' && i + 1 < t.size() && (t[i + 1] == 'b' || t[i + 1] == 'B')) { base = 2; i += 2; }
    if (i >= t.size()) return false;
    unsigned long long v = 0;
    for (; i < t.size(); i++) {
        char ch = t[i];
        int d;
        if (ch >= '0' && ch <= '9')      d = ch - '0';
        else if (ch >= 'a' && ch <= 'f') d = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') d = ch - 'A' + 10;
        else return false;
        if (d >= base) return false;
        if (v > (1ULL << 40)) return false;          // far beyond any field
        v = v * (unsigned)base + (unsigned)d;
    }
    out = neg ? -(long long)v : (long long)v;
    return true;
}

// Legacy helper: 0 on error.
static inline long asm_parse_int(const std::string& s) {
    long long v = 0;
    return asm_parse_num(s, v) ? (long)v : 0;
}

// ---------- diagnostics ----------
// include_sites contains the chain of include directives, from the root file
// to the file that directly included this source file.
struct AsmSourceLoc {
    std::string file;
    int line = 0;
    std::vector<std::pair<std::string, int>> include_sites;
};

// A symbol that can be exported to .inc / .h.
struct AsmSym {
    enum Kind { LABEL, CONST } kind = LABEL;
    long long value      = 0;      // address (LABEL) or value (CONST)
    bool      is_public  = false;
    bool      is_jumptab = false;  // name began with "__"
    int       line       = 0;      // for diagnostics
};

struct AsmCtx {
    const char*                     file  = "<asm>";
    FILE*                           err   = stderr;     // nullptr = silent
    const std::vector<std::string>* lines = nullptr;
    const std::vector<AsmSourceLoc>* sources = nullptr;
    int                             cur_line = 0;       // 1-based expanded-line index
    int                             errors   = 0;
    std::map<std::string, int>      labels;
    std::map<std::string, int>      label_line;
    std::map<std::string, AsmSym>   symbols;            // all named symbols (labels + .equ)
};

static inline void asm_print_include_trace(FILE* err,
        const std::vector<std::pair<std::string, int>>& sites) {
    for (size_t i = 0; i < sites.size(); ++i) {
        const auto& site = sites[i];
        fprintf(err, "%s%s:%d%s\n", i ? "                 from " : "In file included from ",
                site.first.c_str(), site.second, i + 1 == sites.size() ? ":" : ",");
    }
}

static inline void asm_error(AsmCtx& cx, const char* fmt, ...) {
    cx.errors++;
    if (!cx.err) return;
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    std::string file = cx.file ? cx.file : "<asm>";
    int line = cx.cur_line;
    const AsmSourceLoc* src = nullptr;
    if (cx.sources && cx.cur_line >= 1 && cx.cur_line <= (int)cx.sources->size()) {
        src = &(*cx.sources)[cx.cur_line - 1];
        file = src->file;
        line = src->line;
        asm_print_include_trace(cx.err, src->include_sites);
    }
    fprintf(cx.err, "%s:%d: error: %s\n", file.c_str(), line, msg);
    if (cx.lines && cx.cur_line >= 1 && cx.cur_line <= (int)cx.lines->size()) {
        std::string s = asm_trim(asm_strip_comment((*cx.lines)[cx.cur_line - 1]));
        fprintf(cx.err, "    | %s\n", s.c_str());
    }
}

// ---------- labels ----------
static inline bool asm_is_ident(const std::string& s) {
    if (s.empty()) return false;
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return false;
    for (char ch : s)
        if (!(isalnum((unsigned char)ch) || ch == '_')) return false;
    return true;
}

// A leading '_' makes a symbol public even outside a .public section.
static inline bool asm_is_public_name(const std::string& n) {
    return !n.empty() && n[0] == '_';
}
// A leading "__" marks a jump-table symbol (exported to .h with one '_' kept).
static inline bool asm_is_jumptab_name(const std::string& n) {
    return n.size() >= 2 && n[0] == '_' && n[1] == '_';
}

// Strips the comment and any leading "label:" prefixes. bad = a ':' was found
// that does not follow an identifier.
static inline std::string asm_peel_labels(const std::string& raw,
                                          std::vector<std::string>& labs, bool& bad) {
    std::string line = asm_trim(asm_strip_comment(raw));
    for (;;) {
        size_t colon = line.find(':');
        if (colon == std::string::npos) break;
        std::string name = asm_trim(line.substr(0, colon));
        if (!asm_is_ident(name)) { bad = true; break; }
        labs.push_back(name);
        line = asm_trim(line.substr(colon + 1));
    }
    return line;
}

// number or label -> value
static inline bool asm_eval(AsmCtx& cx, const std::string& tok, long long& v) {
    std::string t = asm_trim(tok);
    if (t.empty()) { asm_error(cx, "missing value"); return false; }
    if (asm_parse_num(t, v)) return true;
    if (asm_is_ident(t)) {
        auto it = cx.labels.find(t);
        if (it != cx.labels.end()) { v = it->second; return true; }
        auto si = cx.symbols.find(t);
        if (si != cx.symbols.end()) { v = si->second.value; return true; }
        asm_error(cx, "undefined symbol '%s'", t.c_str());
        return false;
    }
    asm_error(cx, "bad number '%s'", t.c_str());
    return false;
}

// ---------- one instruction ----------
static inline bool asm_insn(AsmCtx& cx, const std::string& body_in, uint32_t& out) {
    using namespace isa;
    Insn c;
    std::string body = body_in;

    // "L" prefix = loop bit
    {
        size_t sp = body.find_first_of(" \t");
        if (sp != std::string::npos) {
            std::string first = body.substr(0, sp);
            if (first == "L" || first == "l") { c.l = 1; body = asm_trim(body.substr(sp + 1)); }
        }
    }

    // MNEMONIC[.COND][.L]  operands
    size_t sp = body.find_first_of(" \t");
    std::string head = (sp == std::string::npos) ? body : body.substr(0, sp);
    std::string rest = (sp == std::string::npos) ? "" : asm_trim(body.substr(sp + 1));

    std::vector<std::string> parts = asm_split(head, '.');
    std::string mn = asm_upper(parts[0]);
    if (mn.empty()) { asm_error(cx, "missing mnemonic"); return false; }

    bool have_cond = false, ok = true;
    for (size_t k = 1; k < parts.size(); k++) {
        std::string s = asm_upper(parts[k]);
        if (s == "L") {
            if (c.l) { asm_error(cx, "loop bit given twice"); ok = false; }
            c.l = 1;
        } else {
            int cc = cond_code(s);
            if (cc < 0)          { asm_error(cx, "unknown condition '%s'", parts[k].c_str()); ok = false; }
            else if (have_cond)  { asm_error(cx, "condition given twice"); ok = false; }
            else                 { c.cond = (uint32_t)cc; have_cond = true; }
        }
    }
    if (!ok) return false;

    // operands and trailing modifiers
    std::vector<std::string> args, mods;
    if (!rest.empty()) {
        args = asm_split(rest, ',');
        for (auto& a : args) a = asm_trim(a);
        std::string& last = args.back();
        size_t ws = last.find_first_of(" \t");
        if (ws != std::string::npos) {
            std::string tail = asm_trim(last.substr(ws + 1));
            last = last.substr(0, ws);
            size_t p = 0;
            while (p != std::string::npos && p < tail.size()) {
                size_t q = tail.find_first_of(" \t", p);
                if (q == std::string::npos) q = tail.size();
                mods.push_back(asm_upper(tail.substr(p, q - p)));
                p = tail.find_first_not_of(" \t", q);
            }
        }
        for (auto& a : args) {
            if (a.empty()) { asm_error(cx, "empty operand"); return false; }
            if (a.find_first_of(" \t") != std::string::npos) {
                asm_error(cx, "unexpected text in operand '%s'", a.c_str());
                return false;
            }
        }
    }

    auto need = [&](size_t n) -> bool {
        if (args.size() != n) {
            asm_error(cx, "%s expects %zu operand(s), got %zu", mn.c_str(), n, args.size());
            return false;
        }
        return true;
    };
    auto no_mods = [&]() -> bool {
        if (!mods.empty()) { asm_error(cx, "modifiers are not allowed for %s", mn.c_str()); return false; }
        return true;
    };
    auto reg = [&](const std::string& tok, uint32_t& code) -> bool {
        int r = reg_code(asm_upper(tok));
        if (r < 0) { asm_error(cx, "unknown register '%s'", tok.c_str()); return false; }
        code = (uint32_t)r;
        return true;
    };

    if (mn == "NOP" || mn == "RET") {
        if (!need(0) || !no_mods()) return false;
        c.cls = CLASS_CTRL;
        c.op  = (mn == "NOP") ? (uint32_t)CTRL_NOP : (uint32_t)CTRL_RET;

    } else if (mn == "JMP" || mn == "CALL") {
        if (!need(1) || !no_mods()) return false;
        c.cls = CLASS_CTRL;
        c.op  = (mn == "JMP") ? (uint32_t)CTRL_JMP : (uint32_t)CTRL_CALL;
        int rr = reg_code(asm_upper(args[0]));
        if (rr >= 0) {
            c.r = 1; c.src = (uint32_t)rr;
        } else {
            long long v;
            if (!asm_eval(cx, args[0], v)) return false;
            if (v < 0 || v >= ROM_WORDS) {
                asm_error(cx, "jump target %lld is outside the ROM (0..%d)", v, ROM_WORDS - 1);
                return false;
            }
            c.addr = (uint32_t)v;
        }

    } else if (mn == "HALT" || mn == "IRQ") {
        if (args.size() > 1 || !no_mods()) { asm_error(cx, "%s takes at most one number", mn.c_str()); return false; }
        long long v = 0;
        if (args.size() == 1 && !asm_parse_num(args[0], v)) {
            asm_error(cx, "%s expects a number, got '%s'", mn.c_str(), args[0].c_str());
            return false;
        }
        if (v < 0) { asm_error(cx, "%s code must not be negative", mn.c_str()); return false; }
        c.cls  = CLASS_CTRL;
        c.op   = (mn == "HALT") ? (uint32_t)CTRL_HALT : (uint32_t)CTRL_IRQ;
        c.addr = (uint32_t)(v > 0xFFFFF ? 0xFFFFF : v);    // validate() reports the range

    } else if (mn == "FLUSH") {
        if (!need(1) || !no_mods()) return false;
        std::string u = asm_upper(args[0]);
        long long v;
        bool good = (u.size() > 2 && u[0] == 'C' && u[1] == 'H') ? asm_parse_num(u.substr(2), v)
                                                                  : asm_parse_num(u, v);
        if (!good || v < 0) {
            asm_error(cx, "FLUSH expects a channel number 0..%d or CH0..CH%d, got '%s'",
                      NUM_CHANNELS - 1, NUM_CHANNELS - 1, args[0].c_str());
            return false;
        }
        c.cls  = CLASS_CTRL;
        c.op   = CTRL_FLUSH;
        c.addr = (uint32_t)(v > 0xFFFFF ? 0xFFFFF : v);

    } else if (mn == "LDI") {
        if (!need(2) || !no_mods()) return false;
        uint32_t dst;
        if (!reg(args[0], dst)) return false;
        if (args[1][0] != '#') { asm_error(cx, "LDI needs an immediate: LDI Rn, #value"); return false; }
        long long v;
        if (!asm_eval(cx, args[1].substr(1), v)) return false;
        if (v < IMM16_MIN || v > IMM16_MAX) {
            asm_error(cx, "constant %lld does not fit 16 bits (%d..%d)", v, IMM16_MIN, IMM16_MAX);
            return false;
        }
        c.cls = CLASS_LDI; c.write = 1; c.f = 0; c.dst = dst;
        c.imm16 = (uint32_t)(v & 0xFFFF);

    } else {
        // ALU, including the CMP / TST pseudo-ops
        bool is_cmp = (mn == "CMP"), is_tst = (mn == "TST");
        int op = is_cmp ? (int)ALU_SUB : is_tst ? (int)ALU_AND : alu_code(mn);
        if (op < 0) { asm_error(cx, "unknown mnemonic '%s'", mn.c_str()); return false; }
        if (!need(2)) return false;
        uint32_t dst;
        if (!reg(args[0], dst)) return false;
        c.op    = (uint32_t)op;
        c.dst   = dst;
        c.write = (is_cmp || is_tst) ? 0 : 1;
        c.f     = (is_cmp || is_tst || alu_default_f(op)) ? 1 : 0;

        bool f_set = false, nf_set = false;
        for (auto& m : mods) {
            if      (m == "!W")  c.write = 0;
            else if (m == "!F")  f_set = true;
            else if (m == "!NF") nf_set = true;
            else {
                asm_error(cx, "unknown modifier '%s' (expected !w, !f or !nf)", m.c_str());
                return false;
            }
        }
        if (f_set && nf_set) { asm_error(cx, "!f and !nf together"); return false; }
        if (f_set) c.f = 1;
        if (nf_set) {
            if (is_cmp || is_tst) { asm_error(cx, "%s always updates the flags", mn.c_str()); return false; }
            c.f = 0;
        }

        if (args[1][0] == '#') {
            long long v;
            if (!asm_eval(cx, args[1].substr(1), v)) return false;
            if (v < IMM11_MIN || v > IMM11_MAX) {
                asm_error(cx, "constant %lld does not fit the 11-bit immediate (%d..%d); use LDI for 16-bit constants",
                          v, IMM11_MIN, IMM11_MAX);
                return false;
            }
            c.cls = CLASS_IMM;
            if (v < 0) { c.sx = 1; c.imm11 = (uint32_t)(v & 0x7FF); }
            else       { c.sx = 0; c.imm11 = (uint32_t)v; }
        } else {
            uint32_t src;
            if (!reg(args[1], src)) return false;
            c.cls = CLASS_RR; c.src = src;
        }
    }

    std::string why;
    if (!validate(c, &why)) { asm_error(cx, "%s", why.c_str()); return false; }
    out = encode(c);
    return true;
}

// Разделяет список аргументов по запятой, игнорируя запятые внутри "..."
static inline std::vector<std::string> asm_split_args(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    bool in_str = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char ch = s[i];
        if (ch == '"' && (i == 0 || s[i - 1] != '\\')) {
            in_str = !in_str;
            cur += ch;
        } else if (ch == ',' && !in_str) {
            out.push_back(cur);
            cur.clear();
        } else {
            cur += ch;
        }
    }
    out.push_back(cur);
    return out;
}

// Разворачивает аргументы .db (числа/метки и строки "...") в массив байтов.
// Если cx != nullptr, проверяет значения и пишет ошибки; иначе только считает размер.
static inline bool asm_parse_db_items(AsmCtx* cx, const std::string& arg, std::vector<uint8_t>& bytes) {
    auto items = asm_split_args(arg);
    for (const auto& raw_item : items) {
        std::string item = asm_trim(raw_item);
        if (item.empty()) {
            if (cx) asm_error(*cx, "empty value in .db");
            return false;
        }
        if (item.size() >= 2 && item.front() == '"' && item.back() == '"') {
            for (size_t i = 1; i + 1 < item.size(); ++i) {
                char c = item[i];
                if (c == '\\' && i + 2 < item.size()) {
                    char next = item[++i];
                    if (next == 'n') c = '\n';
                    else if (next == 'r') c = '\r';
                    else if (next == 't') c = '\t';
                    else if (next == '0') c = '\0';
                    else c = next;
                }
                bytes.push_back((uint8_t)c);
            }
        } else {
            if (cx) {
                long long v;
                if (!asm_eval(*cx, item, v)) return false;
                if (v < -128 || v > 255) {
                    asm_error(*cx, ".db value %lld does not fit 8 bits (-128..255)", v);
                    return false;
                }
                bytes.push_back((uint8_t)(v & 0xFF));
            } else {
                bytes.push_back(0); // на 1-м проходе важен только подсчёт длины
            }
        }
    }
    return true;
}

// ---------- whole program ----------
struct AsmResult {
    std::vector<uint32_t>         words;     // starts at address 0 (padded by .org)
    std::map<std::string, AsmSym> symbols;   // labels + .equ, with visibility
    int                           first_org = -1;   // value of a leading .org, -1 if none
    bool                          ok = false;
};

struct AsmLine {
    enum Kind { INSN, SHL_IMM, WORD, DW, DB, ORG, EQU } kind = INSN;
    int         no = 0;
    int         pc = 0;
    long long   org = 0;
    std::string body;
    std::string name;       // for EQU: constant name
    bool        pub = false; // for EQU: visibility at declaration point
};

static inline bool asm_parse_shl(AsmCtx* cx, const std::string& body_in,
                                 std::string& l_pref, std::string& cond_suf,
                                 std::string& dst_reg, long long& shamt,
                                 std::string& mods_out) {
    std::string body = body_in;
    l_pref.clear();
    cond_suf.clear();

    // Сохраняем префикс "L " если есть
    size_t sp = body.find_first_of(" \t");
    if (sp != std::string::npos) {
        std::string first = body.substr(0, sp);
        if (first == "L" || first == "l") {
            l_pref = "L ";
            body = asm_trim(body.substr(sp + 1));
        }
    }

    sp = body.find_first_of(" \t");
    std::string head = (sp == std::string::npos) ? body : body.substr(0, sp);
    std::string rest = (sp == std::string::npos) ? "" : asm_trim(body.substr(sp + 1));

    auto parts = asm_split(head, '.');
    if (asm_upper(parts[0]) != "SHL") return false;

    for (size_t k = 1; k < parts.size(); ++k) {
        if (asm_upper(parts[k]) == "L") l_pref = "L ";
        else cond_suf += "." + parts[k];
    }

    auto args = asm_split(rest, ',');
    if (args.size() != 2) {
        if (cx) asm_error(*cx, "SHL expects 2 operands");
        return false;
    }
    dst_reg = asm_trim(args[0]);
    std::string op2 = asm_trim(args[1]);
    mods_out.clear();

    size_t ws = op2.find_first_of(" \t");
    if (ws != std::string::npos) {
        mods_out = " " + asm_trim(op2.substr(ws + 1));
        op2 = op2.substr(0, ws);
    }

    if (op2.empty() || op2[0] != '#') {
        if (cx) asm_error(*cx, "SHL requires an immediate shift count (#0..15)");
        return false;
    }
    if (!asm_parse_num(op2.substr(1), shamt) || shamt < 0 || shamt > 15) {
        if (cx) asm_error(*cx, "SHL shift count must be 0..15");
        return false;
    }
    return true;
}

// err = nullptr silences the diagnostics (used by tests).
static inline bool asm_assemble_ex(const std::vector<std::string>& lines, const char* name,
                                   AsmResult& res, FILE* err = stderr,
                                   const std::vector<AsmSourceLoc>* sources = nullptr) {
    AsmCtx cx;
    cx.file  = name;
    cx.err   = err;
    cx.lines = &lines;
    cx.sources = sources;
    res = AsmResult();

    std::vector<AsmLine> prog;
    int pc = 0;
    bool rom_reported = false;

    // ---- pass 1: labels, directives, addresses ----
    // ---- pass 1: labels, directives, addresses ----
    enum Vis { VIS_PRIVATE, VIS_PUBLIC };
    Vis vis = VIS_PRIVATE;
    std::string prev_file;

    // Reject duplicate names and clashes with registers / mnemonics.
    auto check_name_free = [&](const std::string& nm) -> bool {
        if (isa::reg_code(asm_upper(nm)) >= 0 || isa::alu_code(asm_upper(nm)) >= 0) {
            asm_error(cx, "symbol '%s' clashes with a register or mnemonic", nm.c_str());
            return false;
        }
        auto si = cx.symbols.find(nm);
        if (si != cx.symbols.end()) {
            asm_error(cx, "symbol '%s' already defined at line %d", nm.c_str(), si->second.line);
            return false;
        }
        return true;
    };

    auto add_symbol = [&](const std::string& nm, AsmSym::Kind kind,
                          long long value, bool forced_public) {
        AsmSym s;
        s.kind       = kind;
        s.value      = value;
        s.is_public  = forced_public || (vis == VIS_PUBLIC) || asm_is_public_name(nm);
        s.is_jumptab = asm_is_jumptab_name(nm);
        s.line       = cx.cur_line;
        cx.symbols[nm] = s;
        if (kind == AsmSym::LABEL) cx.label_line[nm] = cx.cur_line;
    };

    for (size_t n = 0; n < lines.size(); n++) {
        cx.cur_line = (int)n + 1;

        // Visibility is local to a file: reset when the source file changes
        // (including on return from an .include).
        std::string cur_file = cx.sources ? (*cx.sources)[n].file : std::string(name ? name : "<asm>");
        if (cur_file != prev_file) { vis = VIS_PRIVATE; prev_file = cur_file; }

        std::vector<std::string> labs;
        bool bad = false;
        std::string body = asm_peel_labels(lines[n], labs, bad);
        if (bad) asm_error(cx, "':' must follow a label name");
        if (body.empty()) {
            // Labels on a bare line are ordinary LABELs at the current PC.
            for (auto& l : labs) {
                if (!check_name_free(l)) continue;
                cx.labels[l] = pc;
                add_symbol(l, AsmSym::LABEL, pc, false);
            }
            continue;
        }

        // Directives that must be recognised *before* labels are registered:
        // .equ takes its name from the peeled labels; .public/.private change
        // the current visibility.
        bool is_equ = false;
        std::string dir_name;
        if (body[0] == '.') {
            size_t sp = body.find_first_of(" \t");
            dir_name = asm_upper(sp == std::string::npos ? body : body.substr(0, sp));
            if (dir_name == ".EQU") is_equ = true;
        }

        if (dir_name == ".PUBLIC") {
            if (!labs.empty()) asm_error(cx, ".public cannot have a label");
            std::string arg = asm_trim(body.substr(7));
            if (!arg.empty()) asm_error(cx, ".public takes no argument");
            vis = VIS_PUBLIC;
            continue;
        }
        if (dir_name == ".PRIVATE") {
            if (!labs.empty()) asm_error(cx, ".private cannot have a label");
            std::string arg = asm_trim(body.substr(8));
            if (!arg.empty()) asm_error(cx, ".private takes no argument");
            vis = VIS_PRIVATE;
            continue;
        }

        if (is_equ) {
            if (labs.size() != 1) {
                asm_error(cx, ".equ needs exactly one name before it");
                continue;
            }
            const std::string& nm = labs[0];
            if (!check_name_free(nm)) continue;
            AsmLine L;
            L.no   = cx.cur_line;
            L.pc   = pc;
            L.kind = AsmLine::EQU;
            L.name = nm;
            L.body = body;   // ".equ <value>"
            L.pub  = (vis == VIS_PUBLIC) || asm_is_public_name(nm);
            prog.push_back(L);
            continue;
        }

        // Ordinary line: labels attach to the current PC.
        for (auto& l : labs) {
            if (!check_name_free(l)) continue;
            cx.labels[l] = pc;
            add_symbol(l, AsmSym::LABEL, pc, false);
        }

        AsmLine L;
        L.no = cx.cur_line; L.pc = pc; L.body = body;

        if (body[0] == '.') {
            size_t sp = body.find_first_of(" \t");
            std::string dir = asm_upper(sp == std::string::npos ? body : body.substr(0, sp));
            std::string arg = sp == std::string::npos ? "" : asm_trim(body.substr(sp + 1));
            if (dir == ".ORG") {
                long long v;
                if (!asm_parse_num(arg, v) || v < 0 || v >= isa::ROM_WORDS)
                    asm_error(cx, ".org expects a number 0..%d", isa::ROM_WORDS - 1);
                else if (v < pc)
                    asm_error(cx, "backwards .org 0x%llX (current address is 0x%X)", v, pc);
                else { L.kind = AsmLine::ORG; L.org = v; pc = (int)v; prog.push_back(L); }
            } else if (dir == ".WORD" || dir == ".DD") {
                if (arg.empty()) asm_error(cx, "%s needs at least one value", dir.c_str());
                else { L.kind = AsmLine::WORD; pc += (int)asm_split(arg, ',').size(); prog.push_back(L); }
            } else if (dir == ".DW") {
                if (arg.empty()) asm_error(cx, ".dw needs at least one value");
                else {
                    size_t n = asm_split(arg, ',').size();
                    L.kind = AsmLine::DW;
                    pc += (int)((n + 1) / 2); // 2 полуслова на одно 32-битное слово ROM
                    prog.push_back(L);
                }
            } else if (dir == ".DB") {
                if (arg.empty()) asm_error(cx, ".db needs at least one value");
                else {
                    std::vector<uint8_t> tmp;
                    if (!asm_parse_db_items(&cx, arg, tmp)) {
                        // ошибка уже зафиксирована в cx
                    } else if (tmp.empty()) {
                        asm_error(cx, ".db produced 0 bytes");
                    } else {
                        L.kind = AsmLine::DB;
                        pc += (int)((tmp.size() + 3) / 4); // 4 байта на слово ROM
                        prog.push_back(L);
                    }
                }
            } else {
                asm_error(cx, "unknown directive '%s'", dir.c_str());
            }
        } else {
            std::string lp, cs, dst, mods;
            long long sh = 0;
            // Проверяем, является ли строка командой SHL
            size_t sp = body.find_first_of(" \t");
            std::string tok = (sp == std::string::npos) ? body : body.substr(0, sp);
            if (asm_upper(tok) == "L") {
                std::string r = (sp == std::string::npos) ? "" : asm_trim(body.substr(sp + 1));
                size_t sp2 = r.find_first_of(" \t");
                tok = (sp2 == std::string::npos) ? r : r.substr(0, sp2);
            }
            if (asm_upper(asm_split(tok, '.')[0]) == "SHL") {
                if (asm_parse_shl(&cx, body, lp, cs, dst, sh, mods)) {
                    L.kind = AsmLine::SHL_IMM;
                    pc += (sh == 0) ? 1 : 2;
                    prog.push_back(L);
                }
            } else {
                L.kind = AsmLine::INSN;
                pc += 1;
                prog.push_back(L);
            }
        }
        if (pc > isa::ROM_WORDS && !rom_reported) {
            asm_error(cx, "program does not fit the %d-word ROM", isa::ROM_WORDS);
            rom_reported = true;
        }
    }

    // ---- pass 2: encode ----
    bool seen_content = false;
    for (auto& L : prog) {
        cx.cur_line = L.no;
        switch (L.kind) {
        case AsmLine::ORG:
            if (!seen_content) res.first_org = (int)L.org;
            seen_content = true;
            while (res.words.size() < (size_t)L.org) res.words.push_back(0);
            break;
        case AsmLine::WORD: {
            seen_content = true;
            size_t sp = L.body.find_first_of(" \t");
            for (auto& item : asm_split(asm_trim(L.body.substr(sp)), ',')) {
                long long v;
                if (asm_trim(item).empty()) { asm_error(cx, "empty value in .word"); res.words.push_back(0); continue; }
                if (!asm_eval(cx, item, v)) { res.words.push_back(0); continue; }
                if (v < -2147483648LL || v > 4294967295LL) {
                    asm_error(cx, ".word value %lld does not fit 32 bits", v);
                    res.words.push_back(0);
                    continue;
                }
                res.words.push_back((uint32_t)(v & 0xFFFFFFFFLL));
            }
            break;
        }
        case AsmLine::DW: {
            seen_content = true;
            size_t sp = L.body.find_first_of(" \t");
            auto items = asm_split(asm_trim(L.body.substr(sp)), ',');
            std::vector<uint16_t> hwords;
            for (auto& item : items) {
                long long v;
                if (asm_trim(item).empty()) { asm_error(cx, "empty value in .dw"); hwords.push_back(0); continue; }
                if (!asm_eval(cx, item, v)) { hwords.push_back(0); continue; }
                if (v < -32768LL || v > 65535LL) {
                    asm_error(cx, ".dw value %lld does not fit 16 bits (-32768..65535)", v);
                    hwords.push_back(0);
                    continue;
                }
                hwords.push_back((uint16_t)(v & 0xFFFFLL));
            }
            for (size_t i = 0; i < hwords.size(); i += 2) {
                uint32_t lo = hwords[i];
                uint32_t hi = (i + 1 < hwords.size()) ? hwords[i + 1] : 0;
                res.words.push_back(lo | (hi << 16));
            }
            break;
        }
        case AsmLine::DB: {
            seen_content = true;
            size_t sp = L.body.find_first_of(" \t");
            std::string arg = asm_trim(L.body.substr(sp));
            std::vector<uint8_t> bytes;
            asm_parse_db_items(&cx, arg, bytes);
            for (size_t i = 0; i < bytes.size(); i += 4) {
                uint32_t w = 0;
                for (size_t b = 0; b < 4 && (i + b) < bytes.size(); ++b) {
                    w |= ((uint32_t)bytes[i + b]) << (b * 8);
                }
                res.words.push_back(w);
            }
            break;
        }        
        case AsmLine::INSN: {
            seen_content = true;
            uint32_t w = 0;
            if (!asm_insn(cx, L.body, w)) w = 0;
            res.words.push_back(w);
            break;
        }
        case AsmLine::EQU: {
            // Do NOT set seen_content: .equ does not emit a word and must not
            // make a subsequent .org count as "not first".
            size_t sp = L.body.find_first_of(" \t");
            std::string val = (sp == std::string::npos) ? "" : asm_trim(L.body.substr(sp + 1));
            if (val.empty()) { asm_error(cx, ".equ needs a value"); break; }
            long long v;
            if (!asm_eval(cx, val, v)) break;
            if (v < -2147483648LL || v > 4294967295LL) {
                asm_error(cx, ".equ value %lld does not fit 32 bits", v);
                break;
            }
            AsmSym s;
            s.kind       = AsmSym::CONST;
            s.value      = v;
            s.is_public  = L.pub;
            s.is_jumptab = asm_is_jumptab_name(L.name);
            s.line       = L.no;
            cx.symbols[L.name] = s;
            break;
        }
        case AsmLine::SHL_IMM: {
            seen_content = true;
            std::string lp, cs, dst, mods;
            long long sh = 0;
            asm_parse_shl(&cx, L.body, lp, cs, dst, sh, mods);

            uint32_t w1 = 0, w2 = 0;
            if (sh == 0) {
                if (!asm_insn(cx, lp + "MOV" + cs + " " + dst + ", " + dst + mods, w1)) w1 = 0;
                res.words.push_back(w1);
            } else if (sh <= 11) {
                int ror_amt = 16 - (int)sh;
                unsigned mask = (1u << sh) - 1u;
                // Первая команда без L и без изменения флагов (!nf), вторая завершает сдвиг
                if (!asm_insn(cx, "ROR" + cs + " " + dst + ", #" + std::to_string(ror_amt) + " !nf", w1)) w1 = 0;
                if (!asm_insn(cx, lp + "BIC" + cs + " " + dst + ", #" + std::to_string(mask) + mods, w2)) w2 = 0;
                res.words.push_back(w1);
                res.words.push_back(w2);
            } else {
                // Для 12..15: сначала обнуляем старшие биты маской (1<<(16-sh))-1, затем ROR
                int ror_amt = 16 - (int)sh;
                unsigned mask = (1u << ror_amt) - 1u;
                if (!asm_insn(cx, "AND" + cs + " " + dst + ", #" + std::to_string(mask) + " !nf", w1)) w1 = 0;
                if (!asm_insn(cx, lp + "ROR" + cs + " " + dst + ", #" + std::to_string(ror_amt) + mods, w2)) w2 = 0;
                res.words.push_back(w1);
                res.words.push_back(w2);
            }
            break;
        }                
        }
    }

    res.symbols = cx.symbols;
    res.ok = (cx.errors == 0);
    if (!res.ok && err) fprintf(err, "%s: %d error(s)\n", name, cx.errors);
    return res.ok;
}

// --- Recursive .include expansion. Every emitted line keeps its original
// file/line and the include chain needed for C/C++-style diagnostics. ---
static inline bool asm_expand_includes_impl(
        const std::string& path,
        std::vector<std::string>& out_lines,
        std::vector<AsmSourceLoc>& out_sources,
        const std::vector<std::pair<std::string, int>>& include_sites,
        int depth) {
    if (depth > 16) {
        asm_print_include_trace(stderr, include_sites);
        fprintf(stderr, "%s: error: .include depth limit exceeded\n", path.c_str());
        return false;
    }
    std::ifstream in(path);
    if (!in) {
        asm_print_include_trace(stderr, include_sites);
        fprintf(stderr, "%s: error: cannot open included file\n", path.c_str());
        return false;
    }

    size_t slash = path.find_last_of("/\\");
    std::string base_dir = (slash == std::string::npos) ? "" : path.substr(0, slash + 1);
    std::string raw;
    int line_no = 0;
        while (std::getline(in, raw)) {
        ++line_no;
        std::vector<std::string> labs;
        bool bad = false;
        std::string body = asm_peel_labels(raw, labs, bad);

        if (!bad && body.size() >= 8 && asm_upper(body.substr(0, 8)) == ".INCLUDE" &&
            (body.size() == 8 || isspace((unsigned char)body[8]) || body[8] == '"')) {
            // Если перед .include были метки, сохраняем их как отдельную строку
            if (!labs.empty()) {
                std::string lab_line;
                for (const auto& l : labs) lab_line += l + ": ";
                out_lines.push_back(lab_line);
                AsmSourceLoc loc;
                loc.file = path;
                loc.line = line_no;
                loc.include_sites = include_sites;
                out_sources.push_back(loc);
            }

            std::string arg = asm_trim(body.substr(8));
            if (arg.size() >= 2 && arg.front() == '"' && arg.back() == '"')
                arg = arg.substr(1, arg.size() - 2);

            auto child_sites = include_sites;
            child_sites.push_back({path, line_no});
            if (!asm_expand_includes_impl(base_dir + arg, out_lines, out_sources,
                                          child_sites, depth + 1))
                return false;
        } else {
            out_lines.push_back(raw);
            AsmSourceLoc loc;
            loc.file = path;
            loc.line = line_no;
            loc.include_sites = include_sites;
            out_sources.push_back(loc);
        }
    }
    return true;
}

// Compatibility overload: expands text only, as before.
static inline bool asm_expand_includes(const std::string& path,
                                       std::vector<std::string>& out_lines,
                                       int depth = 0) {
    std::vector<AsmSourceLoc> unused_sources;
    return asm_expand_includes_impl(path, out_lines, unused_sources, {}, depth);
}

// ---------- public API (unchanged signatures) ----------
// Lines -> words. Empty vector on error. Leading .org padding is kept.
static inline std::vector<uint32_t> asm_assemble(const std::vector<std::string>& lines,
                                                 const char* name = "<asm>") {
    AsmResult r;
    if (!asm_assemble_ex(lines, name, r)) return {};
    return r.words;
}

// One line -> one word (kept for compatibility). labels is read and updated.
static inline uint32_t asm_line(const std::string& raw, std::map<std::string, int>& labels,
                                int cur_pc, int* ok) {
    *ok = 0;
    AsmCtx cx;
    cx.labels = labels;
    std::vector<std::string> labs;
    bool bad = false;
    std::string body = asm_peel_labels(raw, labs, bad);
    for (auto& l : labs) { labels[l] = cur_pc; cx.labels[l] = cur_pc; }
    if (bad || body.empty() || body[0] == '.') return 0;
    uint32_t w = 0;
    cx.lines = nullptr;
    cx.cur_line = 1;
    if (!asm_insn(cx, body, w)) return 0;
    *ok = 1;
    return w;
}

// ---------------------------------------------------------------------------
// Symbol export (.inc and .h)
// ---------------------------------------------------------------------------
// .inc: `name equ value`, names as-is (_func, __jumptab, _IMM).
// .h:   `constexpr uint16_t <name'> = value;` where <name'> has exactly one
//       leading '_' stripped (_func -> func, __jumptab -> _jumptab, _IMM -> IMM).
//       Public only. Private symbols are not emitted.

static inline std::string asm_h_public_name(const std::string& n) {
    // Strip exactly one leading '_' (matches the Mach-O `_foo` <-> `foo` rule
    // that the existing C side already relies on).
    if (!n.empty() && n[0] == '_') return n.substr(1);
    return n;
}

static inline void asm_emit_inc(FILE* out,
                                const std::map<std::string, AsmSym>& syms,
                                const char* src_name) {
    fprintf(out, "; AUTO-GENERATED FILE - DO NOT EDIT MANUALLY!\n");
    fprintf(out, "; from %s\n\n", src_name ? src_name : "<asm>");
    for (const auto& kv : syms) {
        const AsmSym& s = kv.second;
        if (!s.is_public) continue;
        if (s.value >= 0)
            fprintf(out, "%-24s equ 0x%04llX\n", kv.first.c_str(), (unsigned long long)s.value);
        else
            fprintf(out, "%-24s equ %lld\n", kv.first.c_str(), s.value);
    }
}

// C-only header. SDCC rejects <cstdint>, constexpr and namespace, so emit
// plain #defines guarded by an include guard. `ns` is accepted for API
// compatibility but ignored: C has no namespaces.
static inline void asm_emit_h(FILE* out,
                              const std::map<std::string, AsmSym>& syms,
                              const char* src_name,
                              const char* /*ns*/) {
    // Build an include guard from the source file name, e.g.
    // "gpu/main.asm" -> "GPU_MAIN_ASM_H".
    std::string guard;
    const char* s = src_name ? src_name : "asm";
    for (const char* p = s; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        guard += (isalnum(c) ? (char)toupper(c) : '_');
    }
    guard += "_H";

    fprintf(out, "/* AUTO-GENERATED FILE - DO NOT EDIT MANUALLY! */\n");
    fprintf(out, "/* from %s */\n", src_name ? src_name : "<asm>");
    fprintf(out, "#ifndef %s\n", guard.c_str());
    fprintf(out, "#define %s\n\n", guard.c_str());
    for (const auto& kv : syms) {
        const AsmSym& sym = kv.second;
        if (!sym.is_public) continue;
        std::string hn = asm_h_public_name(kv.first);
        if (sym.value >= 0)
            fprintf(out, "#define %-24s 0x%04llX\n",
                    hn.c_str(), (unsigned long long)sym.value);
        else
            fprintf(out, "#define %-24s %lld\n", hn.c_str(), sym.value);
    }
    fprintf(out, "\n#endif /* %s */\n", guard.c_str());
}

// Full result of assembling a file: words (post-.org strip) plus the symbol
// table (labels and .equ constants, public and private).
struct AsmFileResult {
    std::vector<uint32_t>             words;
    std::map<std::string, AsmSym>     symbols;
    uint16_t                          org = 0;
    bool                              ok  = false;
};

// .asm file -> { words, symbols }. A leading ".org N" is stripped: words
// start at address N and res.org receives N (also for N = 0).
static inline bool asm_assemble_file_ex(const char* path, AsmFileResult& res) {
    res = AsmFileResult();
    std::vector<std::string> lines;
    std::vector<AsmSourceLoc> sources;
    if (!asm_expand_includes_impl(path, lines, sources, {}, 0)) return false;

    AsmResult r;
    if (!asm_assemble_ex(lines, path, r, stderr, &sources)) return false;

    // The symbol table is filled by asm_assemble_ex into cx.symbols, but
    // AsmResult does not carry it yet. We re-read it from a fresh context:
    // simplest is to make asm_assemble_ex fill AsmResult::symbols too.
    // (See the AsmResult change below.)
    res.symbols = r.symbols;
    res.org     = 0;
    res.words   = r.words;

    if (r.first_org >= 0) {
        if ((size_t)r.first_org >= r.words.size()) {
            fprintf(stderr, "%s: error: no code after .org 0x%X\n", path, r.first_org);
            return false;
        }
        res.org = (uint16_t)r.first_org;
        res.words.erase(res.words.begin(), res.words.begin() + r.first_org);
    }
    res.ok = true;
    return true;
}

// Backward-compatible wrapper.
static inline std::vector<uint32_t> asm_assemble_file(const char* path, uint16_t* out_org = nullptr) {
    AsmFileResult r;
    if (!asm_assemble_file_ex(path, r)) return {};
    if (out_org) *out_org = r.org;
    return r.words;
}