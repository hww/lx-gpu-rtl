// gpuprobe — отладочный запуск шейдеров LX-GPU на ВАШЕМ ассемблере и ВАШЕМ эмуляторе.
//
//   gpuprobe <main.asm> --entry <метка|адрес> [опции]
//
// Что делает: ассемблирует прошивку (asm.h, с .include), загружает в ROM эмулятора,
// записывает аргументы шейдера по адресу 0x0FE0, кладёт в память данные (таблицы, банк),
// запускает с указанной точки и печатает лог. Ничего не меняет в исходниках эмулятора.
//
// Подробности и примеры: README.txt
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <fstream>
#include <sstream>

// Нужен доступ к внутреннему состоянию эмулятора (регистры, каналы). Заголовки STL
// подключаем ДО хака, чтобы он их не затронул.
#include <cstddef>
#include <iostream>
#define private public
#include "gpu_top.h"
#undef private
#include "asm.h"

using namespace lx;

// ------------------------------------------------------------------ утилиты
static bool parse_num(const std::string& s, long long& v) {
    std::string t = s;
    if (t.empty()) return false;
    char* end = nullptr;
    int base = 10;
    const char* p = t.c_str();
    bool neg = false;
    if (*p == '-') { neg = true; ++p; }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) { base = 16; p += 2; }
    else if (p[0] == '$') { base = 16; p += 1; }
    else if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) { base = 2; p += 2; }
    v = strtoll(p, &end, base);
    if (*end) return false;
    if (neg) v = -v;
    return true;
}
static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> o; std::string c;
    for (char ch : s) { if (ch == sep) { o.push_back(c); c.clear(); } else c += ch; }
    o.push_back(c); return o;
}
static std::string up(std::string s) { for (auto& c : s) c = (char)toupper((unsigned char)c); return s; }

static void usage() {
    puts(
"gpuprobe <main.asm> --entry <метка|адрес> [опции]\n"
"\n"
"Запуск:\n"
"  --entry X          точка входа: метка (sh_triangles) или адрес (0x0123)\n"
"  --args k=v,...     слова аргументов шейдера (пишутся в ROM 0x0FE0):\n"
"                     table viewport first count param flags fb tpage\n"
"                     пример: --args table=2,viewport=0,first=0,count=16,fb=0xC4,tpage=0xC6\n"
"  --reg R10=0,R11=319   начальные значения регистров (после запуска, до первой команды)\n"
"  --max-steps N      лимит инструкций (по умолчанию 20000000)\n"
"\n"
"Память (адрес = страница*65536 + смещение в байтах):\n"
"  --load PAGE:OFF=файл        загрузить бинарный файл\n"
"  --poke PAGE:OFF=w,w,...     записать 16-битные слова (little-endian)\n"
"\n"
"Лог:\n"
"  --trace            печатать КАЖДУЮ инструкцию: метка+смещение, строка исходника, изменённые регистры\n"
"  --trace-from МЕТКА включить трассу только после первого попадания в метку\n"
"  --trace-n N        максимум строк трассы (по умолчанию 2000)\n"
"  --log МЕТКА[:R1,R2]  при каждом попадании в метку напечатать регистры\n"
"  --break МЕТКА[:n]  остановиться на n-м попадании (по умолчанию 1) и показать состояние\n"
"  --pix[=CH]         логировать каждую запись в DATAn (по умолчанию канал 1): x,y,внутри ли окна\n"
"\n"
"Результат:\n"
"  --regs             напечатать все регистры в конце\n"
"  --fb PAGE:файл.ppm сохранить кадр 320x200 (страница PAGE) в PPM; --fmt 1 (8bpp, по умолч.)\n"
"  --pal 0=000,1=001  палитра 0xRGB для PPM (иначе серая шкала)\n"
"  --ascii X0,Y0,X1,Y1  вывести область кадра цифрами (нужен --fb-страница через --fb)\n"
"  --syms             напечатать таблицу меток и выйти\n"
"  --list             напечатать адреса и исходник всей прошивки и выйти\n");
}

// ------------------------------------------------------------------ состояние
struct Opt {
    std::string asm_path, entry;
    std::map<std::string,long long> args;
    std::vector<std::pair<int,long long>> regs;
    uint64_t max_steps = 20000000;
    struct Load { uint32_t addr; std::string file; };
    struct Poke { uint32_t addr; std::vector<uint16_t> w; };
    std::vector<Load> loads; std::vector<Poke> pokes;
    bool trace=false; std::string trace_from; int trace_n=2000;
    struct Log { std::string label; std::vector<int> regs; };
    std::vector<Log> logs;
    std::string brk_label; int brk_n=1;
    int pix_ch=-1;
    bool regs_out=false, syms=false, list=false;
    int fb_page=-1; std::string fb_file; int fmt=1;
    std::map<int,int> pal; bool have_ascii=false; int ax0=0,ay0=0,ax1=79,ay1=24;
};

static bool parse_addr(const std::string& s, uint32_t& a) {
    auto p = split(s, ':');
    if (p.size() != 2) return false;
    long long pg, off;
    if (!parse_num(p[0], pg) || !parse_num(p[1], off)) return false;
    a = (uint32_t)((pg << 16) | (off & 0xFFFF));
    return true;
}

// ------------------------------------------------------------------ карта pc -> исходник
struct SrcMap {
    std::vector<std::string> text;                // исходная строка
    std::vector<std::string> where;               // файл:строка
    std::map<int,int> pc2line;                    // pc -> индекс в text
    std::map<int,std::string> pc2label;           // pc -> метка (если стоит на этом pc)
    int end_pc = 0;
};

static void build_srcmap(const std::vector<std::string>& lines,
                         const std::vector<AsmSourceLoc>& srcs, SrcMap& m) {
    int pc = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::vector<std::string> labs; bool bad = false;
        std::string body = asm_peel_labels(lines[i], labs, bad);
        for (auto& l : labs) m.pc2label.emplace(pc, l);
        if (body.empty()) continue;
        if (body[0] == '.') {
            size_t sp = body.find_first_of(" \t");
            std::string dir = asm_upper(sp == std::string::npos ? body : body.substr(0, sp));
            std::string arg = sp == std::string::npos ? "" : asm_trim(body.substr(sp + 1));
            if (dir == ".ORG") { long long v; if (asm_parse_num(arg, v)) pc = (int)v; }
            else if (dir == ".WORD" || dir == ".DD") pc += (int)asm_split(arg, ',').size();
            else if (dir == ".DW") pc += (int)((asm_split(arg, ',').size() + 1) / 2);
            else if (dir == ".DB") { std::vector<uint8_t> t; asm_parse_db_items(nullptr, arg, t); pc += (int)((t.size() + 3) / 4); }
            continue;
        }
        int idx = (int)m.text.size();
        m.text.push_back(asm_trim(asm_strip_comment(lines[i])));
        char buf[256];
        snprintf(buf, sizeof buf, "%s:%d", i < srcs.size() ? srcs[i].file.c_str() : "?", i < srcs.size() ? srcs[i].line : 0);
        m.where.push_back(buf);
        m.pc2line[pc] = idx;
        ++pc;
    }
    m.end_pc = pc;
}

// метка+смещение для pc
struct SymTab {
    std::map<std::string, long long> by_name;
    std::vector<std::pair<long long,std::string>> by_addr;
    void add(const std::string& n, long long v) { by_name[n] = v; by_addr.push_back({v, n}); }
    void finish() { std::sort(by_addr.begin(), by_addr.end()); }
    std::string where(int pc) const {
        std::string best; long long bv = -1;
        for (auto& p : by_addr) { if (p.first <= pc) { best = p.second; bv = p.first; } else break; }
        if (best.empty()) { char b[16]; snprintf(b, sizeof b, "%03X", pc); return b; }
        char b[160]; if (pc == bv) snprintf(b, sizeof b, "%s", best.c_str());
        else snprintf(b, sizeof b, "%s+%d", best.c_str(), (int)(pc - bv));
        return b;
    }
};

// ------------------------------------------------------------------ main
int main(int argc, char** argv) {
    if (argc < 2) { usage(); return 1; }
    Opt o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const char* nm) -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "%s требует значение\n", nm); exit(1); }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") { usage(); return 0; }
        else if (a == "--entry") o.entry = need("--entry");
        else if (a == "--args") {
            for (auto& kv : split(need("--args"), ',')) {
                auto p = split(kv, '='); long long v;
                if (p.size() != 2 || !parse_num(p[1], v)) { fprintf(stderr, "плохой --args: %s\n", kv.c_str()); return 1; }
                o.args[p[0]] = v;
            }
        }
        else if (a == "--reg") {
            for (auto& kv : split(need("--reg"), ',')) {
                auto p = split(kv, '='); long long v;
                std::string r = up(p[0]);
                if (p.size() != 2 || r.size() < 2 || r[0] != 'R' || !parse_num(p[1], v)) { fprintf(stderr, "плохой --reg: %s\n", kv.c_str()); return 1; }
                o.regs.push_back({atoi(r.c_str() + 1), v});
            }
        }
        else if (a == "--max-steps") { long long v; parse_num(need("--max-steps"), v); o.max_steps = (uint64_t)v; }
        else if (a == "--load") {
            std::string s = need("--load"); size_t e = s.find('=');
            Opt::Load l; if (e == std::string::npos || !parse_addr(s.substr(0, e), l.addr)) { fprintf(stderr, "плохой --load: %s\n", s.c_str()); return 1; }
            l.file = s.substr(e + 1); o.loads.push_back(l);
        }
        else if (a == "--poke") {
            std::string s = need("--poke"); size_t e = s.find('=');
            Opt::Poke p; if (e == std::string::npos || !parse_addr(s.substr(0, e), p.addr)) { fprintf(stderr, "плохой --poke: %s\n", s.c_str()); return 1; }
            for (auto& w : split(s.substr(e + 1), ',')) { long long v; if (!parse_num(w, v)) { fprintf(stderr, "плохое слово: %s\n", w.c_str()); return 1; } p.w.push_back((uint16_t)v); }
            o.pokes.push_back(p);
        }
        else if (a == "--trace") o.trace = true;
        else if (a == "--trace-from") { o.trace = true; o.trace_from = need("--trace-from"); }
        else if (a == "--trace-n") { long long v; parse_num(need("--trace-n"), v); o.trace_n = (int)v; }
        else if (a == "--log") {
            std::string s = need("--log"); Opt::Log l; auto p = split(s, ':'); l.label = p[0];
            if (p.size() > 1) for (auto& r : split(p[1], ',')) { std::string u = up(r); if (u.size() > 1 && u[0] == 'R') l.regs.push_back(atoi(u.c_str() + 1)); }
            o.logs.push_back(l);
        }
        else if (a == "--break") { std::string s = need("--break"); auto p = split(s, ':'); o.brk_label = p[0]; if (p.size() > 1) o.brk_n = atoi(p[1].c_str()); }
        else if (a == "--pix") o.pix_ch = 1;
        else if (a.rfind("--pix=", 0) == 0) o.pix_ch = atoi(a.c_str() + 6) & 3;
        else if (a == "--regs") o.regs_out = true;
        else if (a == "--syms") o.syms = true;
        else if (a == "--list") o.list = true;
        else if (a == "--fb") {
            std::string s = need("--fb"); size_t c = s.find(':');
            long long pg; if (c == std::string::npos || !parse_num(s.substr(0, c), pg)) { fprintf(stderr, "плохой --fb: %s\n", s.c_str()); return 1; }
            o.fb_page = (int)pg; o.fb_file = s.substr(c + 1);
        }
        else if (a == "--fmt") { long long v; parse_num(need("--fmt"), v); o.fmt = (int)v; }
        else if (a == "--pal") {
            for (auto& kv : split(need("--pal"), ',')) { auto p = split(kv, '='); if (p.size() == 2) o.pal[atoi(p[0].c_str())] = (int)strtol(p[1].c_str(), nullptr, 16); }
        }
        else if (a == "--ascii") {
            auto p = split(need("--ascii"), ','); if (p.size() == 4) { o.have_ascii = true; o.ax0 = atoi(p[0].c_str()); o.ay0 = atoi(p[1].c_str()); o.ax1 = atoi(p[2].c_str()); o.ay1 = atoi(p[3].c_str()); }
        }
        else if (a[0] != '-' && o.asm_path.empty()) o.asm_path = a;
        else { fprintf(stderr, "неизвестная опция: %s\n", a.c_str()); usage(); return 1; }
    }
    if (o.asm_path.empty()) { usage(); return 1; }

    // ---- ассемблирование (как в вашем main_top.cpp, но с картой исходника)
    std::vector<std::string> lines; std::vector<AsmSourceLoc> srcs;
    if (!asm_expand_includes_impl(o.asm_path, lines, srcs, {}, 0)) return 2;
    AsmResult r;
    if (!asm_assemble_ex(lines, o.asm_path.c_str(), r, stderr, &srcs)) return 2;
    SrcMap sm; build_srcmap(lines, srcs, sm);
    if ((size_t)sm.end_pc != r.words.size())
        fprintf(stderr, "предупреждение: карта исходника (%d слов) не совпала с размером прошивки (%zu); подписи строк могут быть неточными\n", sm.end_pc, r.words.size());
    SymTab st;
    for (auto& kv : r.symbols) if (kv.second.kind == AsmSym::LABEL) st.add(kv.first, kv.second.value);
    st.finish();
    printf("прошивка: %zu слов (0x%04zX), меток: %zu%s\n", r.words.size(), r.words.size(), st.by_name.size(),
           r.words.size() > 0x0FE0 ? "  !!! ПЕРЕКРЫВАЕТ область аргументов 0x0FE0 !!!" : "");

    if (o.syms) { for (auto& p : st.by_addr) printf("%04llX  %s\n", p.first, p.second.c_str()); return 0; }
    if (o.list) {
        for (auto& p : sm.pc2line) { auto it = sm.pc2label.find(p.first); printf("%04X %-22s %s\n", p.first, it == sm.pc2label.end() ? "" : it->second.c_str(), sm.text[p.second].c_str()); }
        return 0;
    }
    if (o.entry.empty()) { fprintf(stderr, "нужен --entry\n"); return 1; }
    long long entry;
    if (!parse_num(o.entry, entry)) {
        auto it = st.by_name.find(o.entry);
        if (it == st.by_name.end()) { fprintf(stderr, "нет метки '%s' (см. --syms)\n", o.entry.c_str()); return 1; }
        entry = it->second;
    }

    // ---- эмулятор
    Memory16 mem(0x1000000);
    GpuTop gpu(mem);
    for (size_t i = 0; i < r.words.size() && i < GpuTop::ROM_DEPTH; ++i) gpu.write_rom((uint16_t)i, r.words[i]);

    // аргументы шейдера (как p3d_call: 16 байт = 8 слов в ROM 0x0FE0..)
    {
        auto g = [&](const char* k, long long d = 0) { auto it = o.args.find(k); return it == o.args.end() ? d : it->second; };
        uint16_t w[8] = {
            (uint16_t)((g("table") & 0xFF) | ((g("viewport") & 0xFF) << 8)),
            (uint16_t)g("first"), (uint16_t)g("count"), (uint16_t)g("param"),
            (uint16_t)((g("flags") & 0xFF) | ((g("fb") & 0xFF) << 8)),
            (uint16_t)g("tpage"), 0, 0 };
        for (int k = 0; k < 4; ++k) gpu.write_rom((uint16_t)(0x0FE0 + k), (uint32_t)w[2 * k] | ((uint32_t)w[2 * k + 1] << 16));
    }
    for (auto& l : o.loads) {
        std::ifstream f(l.file, std::ios::binary);
        if (!f) { fprintf(stderr, "не открыть %s\n", l.file.c_str()); return 1; }
        std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
        for (size_t k = 0; k < b.size(); ++k) mem.write8(l.addr + (uint32_t)k, (uint8_t)b[k]);
        printf("загружено %zu байт в 0x%06X\n", b.size(), l.addr);
    }
    for (auto& p : o.pokes) for (size_t k = 0; k < p.w.size(); ++k) mem.write16(p.addr + (uint32_t)(2 * k), p.w[k]);

    // Состояние каналов, как после загрузки прошивки (gpu_start: CH0 линейный, DXI0=1),
    // затем переход на нужную точку входа — так же вызывает шейдер реальный p3d_call.
    gpu.gpu_start(0);
    gpu.start((uint16_t)entry);
    for (auto& rv : o.regs) gpu.r_[rv.first & 31] = (uint16_t)rv.second;

    // ---- решаем, какие pc интересны
    std::map<int,Opt::Log*> logat; std::map<int,int> hits;
    for (auto& l : o.logs) { auto it = st.by_name.find(l.label); if (it == st.by_name.end()) { fprintf(stderr, "нет метки %s\n", l.label.c_str()); return 1; } logat[(int)it->second] = &l; }
    int brk_pc = -1;
    if (!o.brk_label.empty()) { auto it = st.by_name.find(o.brk_label); if (it == st.by_name.end()) { fprintf(stderr, "нет метки %s\n", o.brk_label.c_str()); return 1; } brk_pc = (int)it->second; }
    int tr_pc = -1; bool tracing = o.trace;
    if (!o.trace_from.empty()) { auto it = st.by_name.find(o.trace_from); if (it == st.by_name.end()) { fprintf(stderr, "нет метки %s\n", o.trace_from.c_str()); return 1; } tr_pc = (int)it->second; tracing = false; }

    auto print_regs = [&](const char* title) {
        printf("--- %s: pc=%03X (%s) flags Z%dN%dC%dV%d  MHI=%04X SHADOW=%04X LOOP_CNT=%u\n", title, gpu.pc_, st.where(gpu.pc_).c_str(),
               gpu.z_, gpu.n_, gpu.c_, gpu.v_, gpu.mhi_, gpu.shadow_, gpu.loop_cnt_);
        for (int k = 0; k < 32; ++k) { printf("R%-2d=%04X(%6d) ", k, gpu.r_[k], (int16_t)gpu.r_[k]); if (k % 4 == 3) printf("\n"); }
    };

    uint64_t steps = 0, pixw = 0, pixin = 0; int trace_lines = 0; bool broke = false;
    while (!gpu.halted_ && steps < o.max_steps) {
        int pc = gpu.pc_ & 0xFFF;
        uint32_t ins = gpu.rom_[pc];
        if (pc == tr_pc) tracing = true;
        auto lg = logat.find(pc);
        if (lg != logat.end()) {
            int n = ++hits[pc];
            printf("[лог] %s #%d (шаг %llu)", lg->second->label.c_str(), n, (unsigned long long)steps);
            for (int rr : lg->second->regs) printf("  R%d=%d", rr, (int16_t)gpu.r_[rr & 31]);
            printf("  Z%dN%dC%dV%d\n", gpu.z_, gpu.n_, gpu.c_, gpu.v_);
        }
        if (pc == brk_pc && ++hits[-1 - pc] >= o.brk_n) { printf("[стоп] %s, попадание #%d, шаг %llu\n", o.brk_label.c_str(), hits[-1 - pc], (unsigned long long)steps); print_regs("состояние"); broke = true; break; }

        // запись пикселя?
        std::string pixnote;
        uint8_t cls = (ins >> 29) & 3; bool is_ctrl = cls == 2;
        uint8_t dst = (ins >> 17) & 0x3F; bool wr = cls == 1 || ((ins >> 24) & 1);
        bool cond_ok = CoreAlu::check_cond((ins >> 25) & 0xF, gpu.flags());
        bool is_pixw = !is_ctrl && wr && cond_ok && dst >= 44 && dst <= 47 && (o.pix_ch < 0 || (int)(dst & 3) == o.pix_ch);
        int pch = dst & 3;
        if (is_pixw) {
            bool inside = gpu.addr_gen_.inside(pch);
            int16_t x = (int16_t)gpu.addr_gen_.xi_[pch], y = (int16_t)gpu.addr_gen_.yi_[pch];
            if (pch == 1 || o.pix_ch >= 0) {
                ++pixw; if (inside && !gpu.addr_gen_.page_ovf(pch)) ++pixin;
            }
            if (o.pix_ch >= 0) {
                char b[160]; snprintf(b, sizeof b, "PIX ch%d x=%d y=%d %s B=%04X", pch, x, y, inside ? "внутри" : "ВНЕ ОКНА", gpu.addr_gen_.b_[pch]);
                pixnote = b;
            }
        }

        uint16_t rb[32]; memcpy(rb, gpu.r_, sizeof rb);
        uint8_t fb = gpu.flags(); uint16_t mb = gpu.mhi_, sb = gpu.shadow_;
        gpu.step(); ++steps;

        if ((tracing && trace_lines < o.trace_n) || (!pixnote.empty() && o.pix_ch >= 0)) {
            auto it = sm.pc2line.find(pc);
            std::string src = it == sm.pc2line.end() ? "(данные)" : sm.text[it->second];
            std::string diff;
            for (int k = 0; k < 32; ++k) if (rb[k] != gpu.r_[k]) { char b[48]; snprintf(b, sizeof b, " R%d:%04X>%04X", k, rb[k], gpu.r_[k]); diff += b; }
            if (fb != gpu.flags()) { char b[40]; snprintf(b, sizeof b, " Z%dN%dC%dV%d", gpu.z_, gpu.n_, gpu.c_, gpu.v_); diff += b; }
            if (mb != gpu.mhi_) { char b[32]; snprintf(b, sizeof b, " MHI:%04X", gpu.mhi_); diff += b; }
            if (sb != gpu.shadow_) { char b[32]; snprintf(b, sizeof b, " SHADOW:%04X", gpu.shadow_); diff += b; }
            if (tracing && trace_lines < o.trace_n) {
                printf("%7llu %03X %-18s | %-34s|%s%s%s\n", (unsigned long long)steps, pc, st.where(pc).c_str(), src.c_str(), diff.c_str(),
                       pixnote.empty() ? "" : "   <", pixnote.empty() ? "" : (pixnote + ">").c_str());
                ++trace_lines;
                if (trace_lines == o.trace_n) printf("... трасса обрезана (--trace-n)\n");
            } else if (!pixnote.empty()) {
                printf("%7llu %03X %-18s %s\n", (unsigned long long)steps, pc, st.where(pc).c_str(), pixnote.c_str());
            }
        }
    }

    // ---- итог
    printf("\n=== итог ===\n");
    printf("шагов: %llu\n", (unsigned long long)steps);
    if (broke) printf("остановка по --break\n");
    else if (gpu.halted_) {
        const char* why = gpu.halt_code_ == 0 ? "нормальный HALT" :
                          gpu.halt_code_ == 1 ? "ОШИБКА: запись в защищённые слова ROM 0..31" :
                          gpu.halt_code_ == 2 ? "ОШИБКА: выход канала за границу страницы (доступ внутри окна)" : "HALT с кодом";
        printf("останов: код %u — %s, pc=%03X (%s)\n", gpu.halt_code_, why, gpu.pc_, st.where(gpu.pc_).c_str());
    } else printf("ЛИМИТ ШАГОВ достигнут (зациклилось?), pc=%03X (%s)\n", gpu.pc_, st.where(gpu.pc_).c_str());
    if (o.pix_ch >= 0 || pixw) printf("записей в DATA%d: %llu, из них внутри окна: %llu\n", o.pix_ch < 0 ? 1 : o.pix_ch, (unsigned long long)pixw, (unsigned long long)pixin);
    if (o.regs_out) print_regs("регистры");

    for (int ch = 0; ch < 4; ++ch) gpu.cache_.flush((uint8_t)ch);

    if (o.fb_page >= 0) {
        std::vector<uint8_t> img(320 * 200 * 3);
        FmtInfo f = get_fmt_info((uint8_t)o.fmt);
        std::vector<int> idxs(320 * 200);
        for (int y = 0; y < 200; ++y) for (int x = 0; x < 320; ++x) {
            uint32_t pi = (uint32_t)(y * 320 + x);
            uint32_t sh_in = pi << 4; int32_t sh_out = (int32_t)sh_in >> f.k;
            uint16_t word = mem.read16(((uint32_t)o.fb_page << 16) | (((sh_out >> 4) & 0x7FFF) << 1));
            uint16_t pix = ChBlender::unpack(word, (uint8_t)o.fmt, (uint8_t)(sh_out & 0xF));
            idxs[y * 320 + x] = pix;
            int R, G, B;
            auto it = o.pal.find(pix);
            if (it != o.pal.end()) { R = ((it->second >> 8) & 15) * 17; G = ((it->second >> 4) & 15) * 17; B = (it->second & 15) * 17; }
            else { R = G = B = (pix & 15) * 17; }
            uint8_t* p = &img[(y * 320 + x) * 3]; p[0] = (uint8_t)R; p[1] = (uint8_t)G; p[2] = (uint8_t)B;
        }
        FILE* fo = fopen(o.fb_file.c_str(), "wb");
        if (!fo) { fprintf(stderr, "не записать %s\n", o.fb_file.c_str()); return 1; }
        fprintf(fo, "P6\n320 200\n255\n"); fwrite(img.data(), 1, img.size(), fo); fclose(fo);
        printf("кадр сохранён: %s\n", o.fb_file.c_str());
        if (o.have_ascii) {
            for (int y = o.ay0; y <= o.ay1 && y < 200; ++y) {
                for (int x = o.ax0; x <= o.ax1 && x < 320; ++x) { int v = idxs[y * 320 + x] & 255; putchar(v == 0 ? '.' : "0123456789ABCDEF"[v & 15]); }
                putchar('\n');
            }
        }
    }
    return gpu.halted_ && gpu.halt_code_ >= 1 && gpu.halt_code_ <= 2 ? 3 : 0;
}