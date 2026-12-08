// Snapshots that copy only the rows that changed (Snapshot::rowStamp) must equal a full copy, always.
// Feeds real TermRender frames (bench\frames, bench\make_frames.py) and VT that moves rows around (scroll,
// regions, insert/delete lines, alternate screen, erase, wide characters), in pieces that cut sequences,
// taking snapshots at uneven moments (also inside ?2026 frames) into two snapshots that keep being reused
// (as the window does) and comparing each with a fresh full one.
//   snapshot_test.bat
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../src/terminal.h"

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

// writes `data` in pieces of varying size; every few pieces, a snapshot into one of two reused ones (the
// terminal checks every partial fill against a full copy: Terminal::verifySnapshots)
static void Run(const char* name, int cols, int rows, const std::string& data, int seed, size_t maxPiece = 20000)
{
    Terminal term(cols, rows);
    Snapshot keep[2];
    uint64_t gen[2] = { 0, 0 };
    unsigned r = seed;
    size_t at = 0;
    int k = 0;
    const int c0 = Terminal::snapshotChecks, m0 = Terminal::snapshotMismatches;
    while (at < data.size())
    {
        r = r * 1103515245 + 12345;
        const size_t piece = std::min<size_t>(data.size() - at, 1 + (r >> 8) % maxPiece);
        term.Write(data.data() + at, piece);
        at += piece;
        if (((r >> 4) & 3) == 0 && at < data.size())
            continue;  // several writes between snapshots now and then
        const int i = (k++ >> 1) & 1;  // two snapshots in use, taking turns in pairs
        term.TakeSnapshot(gen[i], keep[i]);
    }
    printf("%-8s %4dx%-4d %5d copias parciales comprobadas, %d distintas\n", name, cols, rows,
           Terminal::snapshotChecks - c0, Terminal::snapshotMismatches - m0);
}

static std::string Vt()
{
    std::string s;
    char b[256];
    for (int i = 0; i < 3000; ++i)
    {
        switch (i % 12)
        {
        case 0: s += "linea " + std::to_string(i) + " texto que se desplaza abcdefghijklmnopqrstuvwxyz\r\n"; break;
        case 1: snprintf(b, sizeof b, "\x1b[%d;%dr\x1b[%d;1H\x1b[2L\x1b[r", 3 + i % 5, 20 + i % 7, 5 + i % 9); s += b; break;
        case 2: snprintf(b, sizeof b, "\x1b[%d;1H\x1b[3M", 2 + i % 17); s += b; break;
        case 3: s += "\x1b[38;2;200;100;50m\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e e\xcc\x81 \xf0\x9f\x98\x80\x1b[0m\r\n"; break;
        case 4: snprintf(b, sizeof b, "\x1b[%d;%dH\x1b[K\x1b[%d@xyz\x1b[2P", 1 + i % 23, 1 + i % 70, 1 + i % 4); s += b; break;
        case 5: if (i % 60 == 5) s += "\x1b[?1049h\x1b[2J\x1b[Halterna\r\n"; break;
        case 6: if (i % 60 == 6) s += "\x1b[?1049l"; break;
        case 7: snprintf(b, sizeof b, "\x1b[%dS\x1b[%dT", 1 + i % 3, i % 2); s += b; break;
        case 8: if (i % 100 == 8) s += "\x1b[2J\x1b[H"; break;
        case 9: snprintf(b, sizeof b, "\x1b[%d;%dH\x1b[1J\x1b[%dX", 1 + i % 23, 1 + i % 70, 1 + i % 9); s += b; break;
        case 10: s += "\x1b[?2026h"; for (int j = 0; j < 20; ++j) { snprintf(b, sizeof b, "\x1b[%d;%dH\x1b[48;2;%d;0;0m  ", 1 + j, 1 + (i + j) % 70, (i * 7 + j) % 256); s += b; } s += "\x1b[0m\x1b[?2026l"; break;
        case 11: s += std::string(200 + i % 300, 'a' + i % 26) + "\r\n"; break;  // wraps
        }
    }
    return s;
}

int main()
{
    Terminal::verifySnapshots = true;
    const std::string vt = Vt();
    Run("vt", 80, 24, vt, 1);
    Run("vt", 200, 50, vt, 2);
    std::string plain;
    for (int i = 0; i < 20000; ++i)
        plain += "La humanidad es asombrosa, 0123456789 abcdefghijklmnopqrstuvwxyz\r\n";
    Run("cat", 120, 30, plain, 3);
    char dir[MAX_PATH];
    GetModuleFileNameA(nullptr, dir, MAX_PATH);
    std::string d(dir);
    d = d.substr(0, d.find_last_of('\\'));
    for (const char* mode : { "noise", "plasma", "half", "bars" })
    {
        std::vector<uint8_t> data;
        if (!Load(d + "\\..\\..\\bench\\frames\\" + mode + ".bin", data))
        {
            printf("%-10s faltan los frames (bench\\make_frames.py)\n", mode);
            continue;
        }
        data.resize(std::min<size_t>(data.size(), 400u << 20));
        Run(mode, 1916, 482, std::string(reinterpret_cast<const char*>(data.data()), data.size()), 4, 16u << 20);
    }
    printf("%d copias parciales, %s\n", Terminal::snapshotChecks,
           Terminal::snapshotMismatches ? "HAY DISTINTAS" : "todas iguales a la copia entera");
    return Terminal::snapshotMismatches ? 1 : 0;
}
