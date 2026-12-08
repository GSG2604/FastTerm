// Parser speed on real frames (bench\make_frames.py): feeds each mode's frames to Terminal::Write in 4 MB pieces,
// as TermRender writes them now, with no window. Prints MB/s, ms per frame and ns per cell, and what the text is
// made of (SGR, cursor moves, glyphs), so a change to the parser can be measured on its own.
//   parse_bench.bat [mode...]      (default: noise plasma half bars)
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/terminal.h"

static double Now()
{
    static LARGE_INTEGER f = [] { LARGE_INTEGER x; QueryPerformanceFrequency(&x); return x; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return double(t.QuadPart) / f.QuadPart;
}

static bool Load(const std::string& path, std::vector<uint8_t>& out)
{
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    const long long n = _ftelli64(f);
    fseek(f, 0, SEEK_SET);
    out.resize(static_cast<size_t>(n));
    const bool ok = fread(out.data(), 1, out.size(), f) == out.size();
    fclose(f);
    return ok;
}

struct Mix
{
    size_t sgr = 0, cuf = 0, cup = 0, otherCsi = 0, glyphs3 = 0, ascii = 0;
};

// what the text is made of (outside of the timing)
static Mix Count(const uint8_t* p, size_t n)
{
    Mix m;
    for (size_t i = 0; i < n;)
    {
        if (p[i] == 0x1B && i + 1 < n && p[i + 1] == '[')
        {
            size_t j = i + 2;
            while (j < n && ((p[j] >= '0' && p[j] <= '9') || p[j] == ';' || p[j] == '?'))
                ++j;
            if (j >= n)
                break;
            const uint8_t f = p[j];
            if (f == 'm')
                ++m.sgr;
            else if (f == 'C')
                ++m.cuf;
            else if (f == 'H')
                ++m.cup;
            else
                ++m.otherCsi;
            i = j + 1;
        }
        else if (p[i] >= 0xE0 && p[i] < 0xF0)
        {
            ++m.glyphs3;
            i += 3;
        }
        else
        {
            if (p[i] >= 0x20 && p[i] < 0x7F)
                ++m.ascii;
            ++i;
        }
    }
    return m;
}

int main(int argc, char** argv)
{
    const int COLS = 1916, ROWS = 482;
    const size_t PIECE = 4u << 20;
    std::vector<std::string> modes;
    for (int i = 1; i < argc; ++i)
        modes.push_back(argv[i]);
    if (modes.empty())
        modes = { "noise", "plasma", "half", "bars" };
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir(exe);
    dir = dir.substr(0, dir.find_last_of("\\/"));  // build\tests
    const std::string frames = dir + "\\..\\..\\bench\\frames\\";
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    int failures = 0;
    printf("%-7s %-6s %8s %8s %9s %9s %8s | %6s %6s %6s %6s %7s\n", "modo", "camino", "MB", "MB/s", "ms/frame",
           "ns/celda", "B/celda", "SGR%", "CUF%", "CUP%", "otro", "glifos");
    for (const auto& mode : modes)
    {
        std::vector<uint8_t> data, idx;
        if (!Load(frames + mode + ".bin", data) || !Load(frames + mode + ".idx", idx))
        {
            printf("%-7s faltan los frames: ejecuta bench\\make_frames.py\n", mode.c_str());
            continue;
        }
        const size_t nFrames = idx.size() / 4;
        std::vector<uint32_t> sizes(nFrames);
        memcpy(sizes.data(), idx.data(), nFrames * 4);
        // the first frame draws the whole screen: it goes first, untimed, so every timed one is a delta
        const size_t skip = sizes[0];
        const uint8_t* body = data.data() + skip;
        const size_t bodyLen = data.size() - skip;
        const Mix mix = Count(body, bodyLen);

        double best[2] = { 1e9, 1e9 };
        Snapshot shot[2];
        for (int fast = 0; fast < 2; ++fast)
        {
            Terminal::fastRun = fast != 0;
            for (int rep = 0; rep < 3; ++rep)
            {
                Terminal term(COLS, ROWS);
                term.Write(reinterpret_cast<const char*>(data.data()), skip);
                const double t0 = Now();
                for (size_t off = 0; off < bodyLen; off += PIECE)
                    term.Write(reinterpret_cast<const char*>(body + off), std::min(PIECE, bodyLen - off));
                best[fast] = std::min(best[fast], Now() - t0);
                if (rep == 0)
                {
                    uint64_t gen = 0;
                    term.TakeSnapshot(gen, shot[fast]);
                }
            }
        }
        // the same screen with and without the fast path: every cell (glyph, colors) and the cursor
        const Snapshot &a = shot[0], &b = shot[1];
        size_t diff = 0;
        for (size_t k = 0; k < a.cells.size() && k < b.cells.size(); ++k)
            if (a.cells[k].ch != b.cells[k].ch || a.cells[k].fg != b.cells[k].fg || a.cells[k].bg != b.cells[k].bg)
                ++diff;
        const bool same = diff == 0 && a.cells.size() == b.cells.size() && a.cursorX == b.cursorX && a.cursorY == b.cursorY;
        const double mb = bodyLen / 1e6;
        const double cells = static_cast<double>(mix.glyphs3 + mix.ascii);
        const double frames_ = static_cast<double>(nFrames - 1);
        for (int fast = 0; fast < 2; ++fast)
            printf("%-7s %-6s %8.1f %8.0f %9.2f %9.1f %8.1f | %6.2f %6.2f %6.2f %6zu %7.0f\n", mode.c_str(),
                   fast ? "rapido" : "normal", mb, mb / best[fast], best[fast] * 1000 / frames_,
                   best[fast] * 1e9 / std::max(1.0, cells), bodyLen / std::max(1.0, cells),
                   100.0 * mix.sgr / std::max(1.0, cells), 100.0 * mix.cuf / std::max(1.0, cells),
                   100.0 * mix.cup / std::max(1.0, cells), mix.otherCsi, cells / frames_);
        printf("%-7s x%.2f  pantalla %s", mode.c_str(), best[0] / best[1], same ? "IGUAL" : "DISTINTA");
        if (!same)
            printf(" (%zu celdas distintas, cursor %d,%d vs %d,%d)", diff, a.cursorX, a.cursorY, b.cursorX, b.cursorY);
        printf("\n\n");
        failures += same ? 0 : 1;
    }
    printf("SGR%%/CUF%%/CUP%%: secuencias de color / saltos de cursor por celda / posiciones de fila, por cada 100 celdas;\n"
           "glifos: celdas escritas por frame. Mejor de 3 pasadas, frames tras el primero, en trozos de 4 MB.\n"
           "normal = sin FastRun, rapido = con FastRun; la pantalla final tiene que salir IGUAL.\n");
    return failures;
}
