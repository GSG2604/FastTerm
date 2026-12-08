// Reflow when the width changes: the text is the same, the cursor stays on its character.
// No window, no focus: tests\reflow_test.bat
#include <windows.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <string>

#include "../src/terminal.h"

static int g_ok = 0, g_bad = 0;

static void Check(const wchar_t* name, bool ok, const std::wstring& note = L"")
{
    (ok ? g_ok : g_bad)++;
    wprintf(L"%ls %ls%ls%ls\n", ok ? L"bien" : L"MAL ", name, note.empty() ? L"" : L"  -> ", note.c_str());
}

static void Put(Terminal& t, const std::string& s) { t.Write(s.data(), s.size()); }

// everything, history included, as the lines the program wrote
static std::wstring All(Terminal& t)
{
    int hist, view, cols, rows, gone;
    t.ViewInfo(hist, view, cols, rows, gone);
    std::wstring s = t.GetText(0, 0, cols - 1, hist + rows - 1);
    while (s.size() >= 2 && s.compare(s.size() - 2, 2, L"\r\n") == 0)
        s.resize(s.size() - 2);
    return s;
}

// the character under the cursor and the ones after it on screen (a few)
static std::wstring AtCursor(Terminal& t, int n = 6)
{
    int hist, view, cols, rows, gone, x, y;
    t.ViewInfo(hist, view, cols, rows, gone);
    t.GetCursor(x, y);
    return t.GetText(x, hist + y, x + n - 1, hist + y);
}

static std::string Repeat(const std::string& s, int n)
{
    std::string r;
    for (int i = 0; i < n; ++i)
        r += s;
    return r;
}

static std::string Alphabet(int n)
{
    std::string r;
    for (int i = 0; i < n; ++i)
        r += static_cast<char>('a' + i % 26);
    return r;
}

int main()
{
    _setmode(_fileno(stdout), _O_U8TEXT);
    {
        Terminal t(40, 10);
        const std::string longLine = Alphabet(100);
        Put(t, longLine + "\r\nsegunda\r\nPS> ");
        const std::wstring before = All(t);
        t.Resize(20, 10);
        Check(L"estrechar: el texto sigue entero", All(t) == before, All(t));
        t.Resize(80, 10);
        Check(L"ensanchar: el texto sigue entero", All(t) == before, All(t));
        int x, y;
        t.GetCursor(x, y);
        Check(L"el cursor sigue tras el prompt", x == 4, std::to_wstring(x) + L"," + std::to_wstring(y));
        t.Resize(100, 10);
        int hist, view, cols, rows, gone;
        t.ViewInfo(hist, view, cols, rows, gone);
        Check(L"a 100 columnas la línea larga cabe en una fila", t.GetText(0, hist, 99, hist).size() == 100,
              t.GetText(0, hist, 99, hist));
    }
    {
        Terminal t(80, 15);
        std::string s;
        for (int i = 0; i < 12; ++i)
            s += "fila " + std::to_string(i) + " " + Repeat("x", 50 + i) + "\r\n";
        Put(t, s);
        const std::wstring before = All(t);
        t.Resize(30, 15);
        t.Resize(17, 15);
        t.Resize(80, 15);
        Check(L"ida y vuelta 80 -> 30 -> 17 -> 80", All(t) == before);
    }
    {
        Terminal t(80, 10);
        for (int i = 0; i < 300; ++i)
            Put(t, "historial " + std::to_string(i) + " " + Repeat("y", 40) + "\r\n");
        const std::wstring before = All(t);
        t.Resize(25, 10);
        Check(L"historial: estrechar no pierde nada", All(t) == before);
        t.Resize(120, 10);
        Check(L"historial: ensanchar no pierde nada", All(t) == before);
    }
    {
        Terminal t(11, 6);  // odd width: a wide character does not fit at the edge
        std::string s;
        for (int i = 0; i < 9; ++i)
            s += "ab\xE4\xB8\xAD";  // ab + U+4E2D
        Put(t, s + "\r\n");
        const std::wstring before = All(t);
        t.Resize(8, 6);
        t.Resize(13, 6);
        t.Resize(11, 6);
        Check(L"caracteres anchos: nunca se parten ni sobran espacios", All(t) == before, All(t));
    }
    {
        Terminal t(20, 6);
        Put(t, "hola mundo que tal estamos todos\r\n");  // spaces fall on the edge at some widths
        const std::wstring before = All(t);
        for (int w : { 10, 5, 19, 4, 20 })
            t.Resize(w, 6);
        Check(L"los espacios en el borde se conservan", All(t) == before, All(t));
    }
    {
        Terminal t(30, 8);
        Put(t, Alphabet(70));
        Put(t, "\x1b[1;5H");  // cursor on the 5th character
        const std::wstring under = AtCursor(t);
        t.Resize(12, 8);
        Check(L"cursor en medio de una línea larga: mismo carácter (estrecho)", AtCursor(t) == under, AtCursor(t) + L" / " + under);
        t.Resize(50, 8);
        Check(L"cursor en medio de una línea larga: mismo carácter (ancho)", AtCursor(t) == under, AtCursor(t) + L" / " + under);
    }
    {
        Terminal t(20, 5);
        Put(t, Alphabet(20));  // exactly the width: the cursor waits at the edge
        t.Resize(30, 5);
        int x, y;
        t.GetCursor(x, y);
        Put(t, "Z");
        Check(L"escribir justo hasta el borde y ensanchar: lo siguiente va detrás", All(t) == L"abcdefghijklmnopqrstZ", All(t));
    }
    {
        Terminal t(20, 6);
        Put(t, Alphabet(50) + "\x1b[2J\x1b[Hcorto");
        t.Resize(40, 6);
        Check(L"tras borrar la pantalla no se une nada viejo", All(t) == L"corto", All(t));
    }
    {
        Terminal t(30, 6);
        Put(t, "principal " + Alphabet(40) + "\r\nPS> ");
        const std::wstring before = All(t);
        Put(t, "\x1b[?1049h");
        Put(t, "pantalla de vim");
        t.Resize(12, 6);
        Put(t, "\x1b[?1049l");
        Check(L"con la pantalla alternativa: la principal se reajusta igual", All(t) == before, All(t));
        int x, y;
        t.GetCursor(x, y);
        Check(L"y el cursor vuelve tras el prompt", x == 4, std::to_wstring(x));
    }
    {
        Terminal t(10, 4);
        Put(t, "uno dos tres cuatro");
        int hist, view, cols, rows, gone;
        t.ViewInfo(hist, view, cols, rows, gone);
        Check(L"copiar una línea partida la da entera, sin saltos", t.GetText(0, hist, 9, hist + 1) == L"uno dos tres cuatro",
              t.GetText(0, hist, 9, hist + 1));
    }
    {
        Terminal t(40, 10);
        Put(t, "a\r\nb\r\nc\r\nPS> ");
        t.Resize(40, 3);
        t.Resize(40, 10);
        Check(L"solo cambia la altura: como antes", All(t) == L"a\r\nb\r\nc\r\nPS>", All(t));
    }
    {
        Terminal t(80, 30);
        for (int i = 0; i < 10000; ++i)
            Put(t, "línea de historial bastante larga para que haya que partirla " + std::to_string(i) + "\r\n");
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&a);
        for (int w : { 60, 40, 100, 80 })
            t.Resize(w, 30);
        QueryPerformanceCounter(&b);
        const double ms = (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart / 4;
        Check(L"10.000 líneas de historial: cada cambio de ancho tarda poco", ms < 60, std::to_wstring(ms) + L" ms");
    }
    wprintf(L"\n%d/%d bien\n", g_ok, g_ok + g_bad);
    return g_bad ? 1 : 0;
}
