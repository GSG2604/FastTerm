#include "settings.h"

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cwctype>
#include <set>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
    NamedScheme Make(const wchar_t* name, uint32_t fg, uint32_t bg, std::initializer_list<uint32_t> c)
    {
        NamedScheme s{ name, {} };
        s.colors.fg = fg;
        s.colors.bg = bg;
        std::copy(c.begin(), c.end(), s.colors.c);
        s.colors.Derive();
        return s;
    }

    std::vector<NamedScheme> BuiltIn()
    {
        return {
            { L"Campbell", Scheme{} },
            Make(L"One Half Dark", 0xDCDFE4, 0x282C34,
                 { 0x282C34, 0xE06C75, 0x98C379, 0xE5C07B, 0x61AFEF, 0xC678DD, 0x56B6C2, 0xDCDFE4, 0x5A6374, 0xE06C75,
                   0x98C379, 0xE5C07B, 0x61AFEF, 0xC678DD, 0x56B6C2, 0xDCDFE4 }),
            Make(L"One Half Light", 0x383A42, 0xFAFAFA,
                 { 0x383A42, 0xE45649, 0x50A14F, 0xC18301, 0x0184BC, 0xA626A4, 0x0997B3, 0xFAFAFA, 0x4F525D, 0xDF6C75,
                   0x98C379, 0xE4C07A, 0x61AFEF, 0xC577DD, 0x56B5C1, 0xFFFFFF }),
            Make(L"Solarized Dark", 0x839496, 0x002B36,
                 { 0x002B36, 0xDC322F, 0x859900, 0xB58900, 0x268BD2, 0xD33682, 0x2AA198, 0xEEE8D5, 0x073642, 0xCB4B16,
                   0x586E75, 0x657B83, 0x839496, 0x6C71C4, 0x93A1A1, 0xFDF6E3 }),
            Make(L"Tango Dark", 0xD3D7CF, 0x000000,
                 { 0x000000, 0xCC0000, 0x4E9A06, 0xC4A000, 0x3465A4, 0x75507B, 0x06989A, 0xD3D7CF, 0x555753, 0xEF2929,
                   0x8AE234, 0xFCE94F, 0x729FCF, 0xAD7FA8, 0x34E2E2, 0xEEEEEC }),
            Make(L"Vintage", 0xC0C0C0, 0x000000,
                 { 0x000000, 0x800000, 0x008000, 0x808000, 0x000080, 0x800080, 0x008080, 0xC0C0C0, 0x808080, 0xFF0000,
                   0x00FF00, 0xFFFF00, 0x0000FF, 0xFF00FF, 0x00FFFF, 0xFFFFFF }),
        };
    }

    const char* const CURSOR_NAMES[] = { "block", "underline", "bar" };
    const char* const COLOR_KEYS[16] = { "black", "red", "green", "yellow", "blue", "purple", "cyan", "white",
                                         "brightBlack", "brightRed", "brightGreen", "brightYellow", "brightBlue",
                                         "brightPurple", "brightCyan", "brightWhite" };

    std::wstring Str(const Json& j, const char* key)
    {
        const Json* v = j.Find(key);
        return v && v->type == Json::String ? ToWide(v->s) : std::wstring();
    }
    int Int(const Json& j, const char* key, int def, int lo, int hi)
    {
        const Json* v = j.Find(key);
        return v && v->type == Json::Number ? static_cast<int>(std::clamp(v->n, double(lo), double(hi))) : def;
    }
    bool Flag(const Json& j, const char* key, bool def)
    {
        const Json* v = j.Find(key);
        return v && v->type == Json::Bool ? v->b : def;
    }
    bool Color(const Json& j, const char* key, uint32_t& out)
    {
        const Json* v = j.Find(key);
        if (!v || v->type != Json::String || v->s.size() != 7 || v->s[0] != '#')
            return false;
        out = strtoul(v->s.c_str() + 1, nullptr, 16) & 0xFFFFFF;
        return true;
    }
    int CursorOf(const Json& j, int def)
    {
        const Json* v = j.Find("cursorShape");
        if (v && v->type == Json::String)
            for (int i = 0; i < 3; ++i)
                if (v->s == CURSOR_NAMES[i])
                    return i + 1;
        return def;
    }

    const char* const FIT_NAMES[] = { "cover", "contain", "stretch" };
    const char* const MATERIAL_NAMES[] = { "opaque", "clear", "acrylic", "mica" };
    int Named(const Json& j, const char* key, const char* const* names, int n, int def)
    {
        const Json* v = j.Find(key);
        if (v && v->type == Json::String)
            for (int i = 0; i < n; ++i)
                if (v->s == names[i])
                    return i + 1;
        return def;
    }
    bool ReadImage(const Json& j, BackImage& b)
    {
        const Json* o = j.Find("backgroundImage");
        if (!o || o->type != Json::Object)
            return false;
        b.file = Str(*o, "file");
        b.fit = Named(*o, "fit", FIT_NAMES, 3, FIT_COVER);
        b.zoom = Int(*o, "zoom", b.zoom, 5, 1000);
        b.x = Int(*o, "x", b.x, 0, 100);
        b.y = Int(*o, "y", b.y, 0, 100);
        b.opacity = Int(*o, "opacity", b.opacity, 0, 100);
        return true;
    }
    bool ReadGlass(const Json& j, Glass& g)
    {
        const Json* o = j.Find("glass");
        if (!o || o->type != Json::Object)
            return false;
        g.material = Named(*o, "material", MATERIAL_NAMES, 4, MATERIAL_OPAQUE);
        g.opacity = Int(*o, "opacity", g.opacity, 0, 100);
        return true;
    }
    void WriteImage(Json& j, const BackImage& b)
    {
        Json& o = j.At("backgroundImage");
        o.At("file") = Json::Of(ToNarrow(b.file));
        o.At("fit") = Json::Of(std::string(FIT_NAMES[b.fit - 1]));
        o.At("zoom") = Json::Of(b.zoom);
        o.At("x") = Json::Of(b.x);
        o.At("y") = Json::Of(b.y);
        o.At("opacity") = Json::Of(b.opacity);
    }
    void WriteGlass(Json& j, const Glass& g)
    {
        Json& o = j.At("glass");
        o.At("material") = Json::Of(std::string(MATERIAL_NAMES[g.material - 1]));
        o.At("opacity") = Json::Of(g.opacity);
    }

    std::wstring RegString(HKEY root, const std::wstring& key, const wchar_t* value)
    {
        wchar_t buf[1024];
        DWORD size = sizeof(buf);
        return RegGetValueW(root, key.c_str(), value, RRF_RT_REG_SZ, nullptr, buf, &size) == ERROR_SUCCESS ? buf : L"";
    }
    bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
    std::wstring Lower(std::wstring s)
    {
        for (auto& c : s)
            c = static_cast<wchar_t>(towlower(c));
        return s;
    }
}

std::wstring ToWide(const std::string& s)
{
    if (s.empty())
        return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string ToNarrow(const std::wstring& s)
{
    if (s.empty())
        return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    std::string o(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), o.data(), n, nullptr, nullptr);
    return o;
}

std::wstring ExpandVars(const std::wstring& s)
{
    if (s.empty())
        return s;
    const DWORD n = ExpandEnvironmentStringsW(s.c_str(), nullptr, 0);
    std::wstring o(n, L'\0');
    ExpandEnvironmentStringsW(s.c_str(), o.data(), n);
    o.resize(n ? n - 1 : 0);
    return o;
}

std::wstring ExePath(const std::wstring& command)
{
    const std::wstring c = ExpandVars(command);
    std::wstring exe;
    if (!c.empty() && c[0] == L'"')
    {
        const auto e = c.find(L'"', 1);
        exe = c.substr(1, e == std::wstring::npos ? std::wstring::npos : e - 1);
    }
    else
    {
        // without quotes the path may have spaces: the longest prefix that exists
        for (size_t e = c.size(); e != std::wstring::npos && e > 0; e = c.rfind(L' ', e - 1))
        {
            const auto cand = c.substr(0, e);
            if (cand.find(L'\\') != std::wstring::npos && Exists(cand))
            {
                exe = cand;
                break;
            }
            if (e == 0)
                break;
        }
        if (exe.empty())
            exe = c.substr(0, c.find(L' '));
    }
    if (exe.find(L'\\') == std::wstring::npos && !exe.empty())
    {
        wchar_t buf[MAX_PATH];
        if (SearchPathW(nullptr, exe.c_str(), L".exe", MAX_PATH, buf, nullptr))
            return buf;
    }
    return exe;
}

Launch LaunchOf(const Profile& p)
{
    Launch l;
    l.command = ExpandVars(p.command);
    const std::wstring exe = Lower(ExePath(p.command));
    const bool wsl = exe.size() >= 7 && exe.compare(exe.size() - 7, 7, L"wsl.exe") == 0;
    if (wsl && !p.dir.empty() && (p.dir[0] == L'~' || p.dir[0] == L'/'))
    {
        if (l.command.find(L"--cd") == std::wstring::npos)
        {
            // options go before the command wsl may run ("wsl -d X -- cmd")
            const auto dash = l.command.find(L" -- ");
            const std::wstring q = p.dir.find(L' ') != std::wstring::npos ? L"\"" : L"";  // wsl does not take "~"
            const std::wstring cd = L" --cd " + q + p.dir + q;
            l.command.insert(dash == std::wstring::npos ? l.command.size() : dash, cd);
        }
    }
    else
    {
        l.dir = ExpandVars(p.dir);
        const DWORD a = l.dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(l.dir.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY))
            l.dir.clear();
    }
    if (!p.env.empty())
    {
        // a block must be sorted by name, ignoring case
        struct Less
        {
            bool operator()(const std::wstring& a, const std::wstring& b) const
            {
                return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE) == CSTR_LESS_THAN;
            }
        };
        std::map<std::wstring, std::wstring, Less> vars;
        wchar_t* all = GetEnvironmentStringsW();
        for (const wchar_t* e = all; *e; e += wcslen(e) + 1)
        {
            const std::wstring line = e;
            const auto eq = line.find(L'=', 1);  // "=C:=C:\..." entries start with =
            if (eq != std::wstring::npos)
                vars[line.substr(0, eq)] = line.substr(eq + 1);
        }
        FreeEnvironmentStringsW(all);
        for (const auto& [k, v] : p.env)
            if (k.empty())
                continue;
            else if (v.empty())
                vars.erase(k);  // empty: removed
            else
                vars[k] = ExpandVars(v);
        for (const auto& [k, v] : vars)
            l.env += k + L"=" + v + L'\0';
        l.env += L'\0';
    }
    return l;
}

// ---------------------------------------------------------------- file
uint64_t Settings::FileTime() const
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(_path.c_str(), GetFileExInfoStandard, &d))
        return 0;
    return (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
}

void Settings::Load()
{
    wchar_t buf[MAX_PATH];
    if (GetEnvironmentVariableW(L"FASTTERM_SETTINGS", buf, MAX_PATH))
        _path = buf;
    else
        _path = ExpandVars(L"%LOCALAPPDATA%\\FastTerm\\settings.json");
    const bool first = !FileTime();
    Read();
    Detect();
    if (first)
        Save();
}

bool Settings::ReloadIfChanged()
{
    const uint64_t t = FileTime();
    if (!t || t == _time)
        return false;
    Read();
    Detect();
    return true;
}

void Settings::Read()
{
    error.clear();
    std::string text;
    _time = FileTime();
    HANDLE f = CreateFileW(_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f != INVALID_HANDLE_VALUE)
    {
        char chunk[16384];
        DWORD n = 0;
        while (ReadFile(f, chunk, sizeof(chunk), &n, nullptr) && n)
            text.append(chunk, n);
        CloseHandle(f);
    }
    else if (_time)
    {
        error = L"no se pudo abrir el archivo";
        return;
    }
    Json root = Json::MakeObject();
    if (!text.empty())
    {
        std::string e;
        if (!Json::Parse(text, root, e) || root.type != Json::Object)
        {
            error = e.empty() ? L"el archivo no es un objeto JSON" : L"línea " + ToWide(e);
            if (schemes.empty())
                schemes = BuiltIn();
            return;  // keep what was loaded before
        }
    }
    _root = std::move(root);

    schemes = BuiltIn();
    if (const Json* list = _root.Find("schemes"))
        for (const auto& j : list->items)
        {
            NamedScheme s;
            s.name = Str(j, "name");
            if (s.name.empty())
                continue;
            for (int i = 0; i < 16; ++i)
                Color(j, COLOR_KEYS[i], s.colors.c[i]);
            Color(j, "foreground", s.colors.fg);
            Color(j, "background", s.colors.bg);
            s.colors.Derive();
            Color(j, "selectionBackground", s.colors.selection);
            Color(j, "cursorColor", s.colors.cursor);
            const auto it = std::find_if(schemes.begin(), schemes.end(), [&](auto& x) { return x.name == s.name; });
            if (it != schemes.end())
                *it = s;
            else
                schemes.push_back(s);
        }

    defaultProfile = Str(_root, "defaultProfile");
    copyOnSelect = Flag(_root, "copyOnSelect", false);
    cursorBlink = Flag(_root, "cursorBlink", true);
    programClipboard = Flag(_root, "programClipboard", true);
    programResize = Int(_root, "programResize", 1, 0, 1);
    pasteWarning = Int(_root, "pasteWarning", 1, 0, 2);
    largePasteWarning = Flag(_root, "largePasteWarning", true);
    cols = rows = 0;
    if (const Json* w = _root.Find("window"))
        cols = Int(*w, "cols", 0, 10, 1000), rows = Int(*w, "rows", 0, 3, 500);
    cols = cols ? cols : 120;
    rows = rows ? rows : 30;
    defaults = Look{};
    profiles.clear();
    if (const Json* p = _root.Find("profiles"))
    {
        if (const Json* d = p->Find("defaults"))
        {
            if (const auto s = Str(*d, "font"); !s.empty())
                defaults.font = s;
            if (const auto s = Str(*d, "colorScheme"); !s.empty())
                defaults.scheme = s;
            defaults.fontSize = Int(*d, "fontSize", defaults.fontSize, 1, 72);
            defaults.history = Int(*d, "historyLines", defaults.history, 0, 1000000);
            defaults.cursor = CursorOf(*d, defaults.cursor);
            ReadImage(*d, defaults.image);
            ReadGlass(*d, defaults.glass);
        }
        if (const Json* list = p->Find("list"))
            for (const auto& j : list->items)
            {
                Profile q;
                q.raw = j;
                q.id = Str(j, "id");
                q.name = Str(j, "name");
                q.command = Str(j, "command");
                q.dir = Str(j, "startingDirectory");
                q.icon = Str(j, "icon");
                q.source = Str(j, "source");
                q.hidden = Flag(j, "hidden", false);
                if (const Json* e = j.Find("env"))
                    for (const auto& [k, v] : e->members)
                        if (v.type == Json::String)
                            q.env[ToWide(k)] = ToWide(v.s);
                if (const auto s = Str(j, "font"); !s.empty())
                    q.font = s;
                if (const auto s = Str(j, "colorScheme"); !s.empty())
                    q.scheme = s;
                if (j.Find("fontSize"))
                    q.fontSize = Int(j, "fontSize", defaults.fontSize, 1, 72);
                if (j.Find("historyLines"))
                    q.history = Int(j, "historyLines", defaults.history, 0, 1000000);
                if (BackImage b; ReadImage(j, b))
                    q.image = b;
                if (Glass g; ReadGlass(j, g))
                    q.glass = g;
                if (const int c = CursorOf(j, 0))
                    q.cursor = c;
                if (q.id.empty())
                    q.id = q.name.empty() ? NewId() : q.name;
                if (q.name.empty())
                    q.name = q.id;
                profiles.push_back(std::move(q));
            }
    }
}

void Settings::Save()
{
    if (!error.empty())
        return;
    _root.At("defaultProfile") = Json::Of(ToNarrow(defaultProfile));
    _root.At("copyOnSelect") = Json::Of(copyOnSelect);
    _root.At("cursorBlink") = Json::Of(cursorBlink);
    _root.At("programClipboard") = Json::Of(programClipboard);
    _root.At("programResize") = Json::Of(programResize);
    _root.At("pasteWarning") = Json::Of(pasteWarning);
    _root.At("largePasteWarning") = Json::Of(largePasteWarning);
    Json& w = _root.At("window");
    w.At("cols") = Json::Of(cols);
    w.At("rows") = Json::Of(rows);
    Json& p = _root.At("profiles");
    Json& d = p.At("defaults");
    d.At("font") = Json::Of(ToNarrow(defaults.font));
    d.At("fontSize") = Json::Of(defaults.fontSize);
    d.At("colorScheme") = Json::Of(ToNarrow(defaults.scheme));
    d.At("cursorShape") = Json::Of(std::string(CURSOR_NAMES[defaults.cursor - 1]));
    d.At("historyLines") = Json::Of(defaults.history);
    WriteImage(d, defaults.image);
    WriteGlass(d, defaults.glass);
    Json list = Json::MakeArray();
    for (auto& q : profiles)
    {
        Json j = q.raw.type == Json::Object ? q.raw : Json::MakeObject();
        auto text = [&](const char* key, const std::wstring& v) {
            if (v.empty())
                j.Remove(key);
            else
                j.At(key) = Json::Of(ToNarrow(v));
        };
        j.At("id") = Json::Of(ToNarrow(q.id));
        j.At("name") = Json::Of(ToNarrow(q.name));
        j.At("command") = Json::Of(ToNarrow(q.command));
        text("startingDirectory", q.dir);
        text("icon", q.icon);
        text("source", q.source);
        j.At("hidden") = Json::Of(q.hidden);
        text("font", q.font.value_or(L""));
        text("colorScheme", q.scheme.value_or(L""));
        if (q.fontSize)
            j.At("fontSize") = Json::Of(*q.fontSize);
        else
            j.Remove("fontSize");
        if (q.history)
            j.At("historyLines") = Json::Of(*q.history);
        else
            j.Remove("historyLines");
        if (q.cursor)
            j.At("cursorShape") = Json::Of(std::string(CURSOR_NAMES[*q.cursor - 1]));
        else
            j.Remove("cursorShape");
        if (q.image)
            WriteImage(j, *q.image);
        else
            j.Remove("backgroundImage");
        if (q.glass)
            WriteGlass(j, *q.glass);
        else
            j.Remove("glass");
        q.raw = j;
        list.items.push_back(std::move(j));
    }
    p.At("list") = std::move(list);

    const auto slash = _path.find_last_of(L"\\/");
    if (slash != std::wstring::npos)
        SHCreateDirectoryExW(nullptr, _path.substr(0, slash).c_str(), nullptr);
    const std::string text = _root.Dump() + "\n";
    const std::wstring tmp = _path + L".tmp";  // never leave half a file
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return;
    DWORD n = 0;
    const bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &n, nullptr) && n == text.size();
    CloseHandle(f);
    if (ok)
        MoveFileExW(tmp.c_str(), _path.c_str(), MOVEFILE_REPLACE_EXISTING);
    _time = FileTime();
}

// ---------------------------------------------------------------- consoles on this PC
void Settings::Detect()
{
    std::vector<Profile> found;
    auto add = [&](const std::wstring& id, const std::wstring& name, const std::wstring& command, const std::wstring& dir,
                   const std::wstring& icon = L"") {
        Profile p;
        p.id = id;
        p.name = name;
        p.command = command;
        p.dir = dir;
        p.icon = icon;
        p.source = L"auto";
        found.push_back(std::move(p));
    };
    const std::wstring home = L"%USERPROFILE%";
    for (const wchar_t* v : { L"7", L"7-preview" })
    {
        const std::wstring exe = std::wstring(L"%ProgramFiles%\\PowerShell\\") + v + L"\\pwsh.exe";
        if (Exists(ExpandVars(exe)))
            add(std::wstring(L"pwsh-") + v, std::wstring(L"PowerShell ") + v, L"\"" + exe + L"\"", home);
    }
    add(L"powershell", L"Windows PowerShell", L"%SystemRoot%\\System32\\WindowsPowerShell\\v1.0\\powershell.exe", home);
    add(L"cmd", L"Símbolo del sistema", L"%SystemRoot%\\System32\\cmd.exe", home);
    HKEY lxss;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss", 0, KEY_READ, &lxss) ==
        ERROR_SUCCESS)
    {
        wchar_t sub[256];
        for (DWORD i = 0;; ++i)
        {
            DWORD len = 256;
            if (RegEnumKeyExW(lxss, i, sub, &len, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
                break;
            const std::wstring key = std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\Lxss\\") + sub;
            const auto name = RegString(HKEY_CURRENT_USER, key, L"DistributionName");
            if (name.empty() || name.rfind(L"docker-desktop", 0) == 0)  // Docker's own, not for people
                continue;
            auto ico = RegString(HKEY_CURRENT_USER, key, L"BasePath") + L"\\shortcut.ico";
            if (ico.rfind(L"\\\\?\\", 0) == 0)
                ico = ico.substr(4);
            add(L"wsl-" + name, name + L" (WSL)", L"%SystemRoot%\\System32\\wsl.exe -d " + name, L"~",
                Exists(ico) ? ico : L"");
        }
        RegCloseKey(lxss);
    }
    auto git = RegString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\GitForWindows", L"InstallPath");
    if (git.empty())
        git = RegString(HKEY_CURRENT_USER, L"SOFTWARE\\GitForWindows", L"InstallPath");
    if (git.empty())
        git = ExpandVars(L"%ProgramFiles%\\Git");
    if (Exists(git + L"\\bin\\bash.exe"))
        add(L"git-bash", L"Git Bash", L"\"" + git + L"\\bin\\bash.exe\" -i -l", home,
            Exists(git + L"\\mingw64\\share\\git\\git-for-windows.ico") ? git + L"\\mingw64\\share\\git\\git-for-windows.ico" : L"");

    for (auto& p : profiles)
        p.missing = p.source == L"auto" &&
                    std::none_of(found.begin(), found.end(), [&](auto& f) { return f.id == p.id; });
    for (auto& f : found)
        if (std::none_of(profiles.begin(), profiles.end(), [&](auto& p) { return p.id == f.id; }))
            profiles.push_back(std::move(f));
    const Profile* d = Find(defaultProfile);
    if (!d || d->missing)
        for (const auto& p : profiles)
            if (!p.missing)
            {
                defaultProfile = p.id;
                break;
            }
}

const Profile* Settings::Find(const std::wstring& key) const
{
    for (const auto& p : profiles)
        if (p.id == key)
            return &p;
    for (const auto& p : profiles)
        if (CompareStringOrdinal(p.name.c_str(), -1, key.c_str(), -1, TRUE) == CSTR_EQUAL)
            return &p;
    return nullptr;
}

const Profile* Settings::Default() const
{
    if (const Profile* p = Find(defaultProfile))
        return p;
    return profiles.empty() ? nullptr : &profiles[0];
}

Look Settings::Resolve(const Profile& p) const
{
    Look l = defaults;
    l.font = p.font.value_or(l.font);
    l.fontSize = p.fontSize.value_or(l.fontSize);
    l.scheme = p.scheme.value_or(l.scheme);
    l.cursor = p.cursor.value_or(l.cursor);
    l.history = p.history.value_or(l.history);
    l.image = p.image.value_or(l.image);
    l.glass = p.glass.value_or(l.glass);
    return l;
}

const Scheme& Settings::SchemeByName(const std::wstring& name) const
{
    static const Scheme campbell;
    for (const auto& s : schemes)
        if (s.name == name)
            return s.colors;
    return campbell;
}

std::wstring Settings::NewId() const
{
    for (int n = 1;; ++n)
    {
        const auto id = L"profile-" + std::to_wstring(n);
        if (std::none_of(profiles.begin(), profiles.end(), [&](auto& p) { return p.id == id; }))
            return id;
    }
}

// ---------------------------------------------------------------- icons, fonts
Icon ProfileIcon(const Profile& p, int size)
{
    static std::map<std::pair<std::wstring, int>, Icon> cache;
    const std::wstring file = p.icon.empty() ? ExePath(p.command) : ExpandVars(p.icon);
    const auto key = std::make_pair(file, size);
    const auto it = cache.find(key);
    if (it != cache.end())
        return it->second;
    Icon result;
    HICON icon = nullptr;
    if (!file.empty() && SHDefExtractIconW(file.c_str(), 0, 0, &icon, nullptr, size) == S_OK && icon)
    {
        auto img = std::make_shared<IconImage>();
        img->size = size;
        img->px.resize(static_cast<size_t>(size) * size);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = size;
        bi.bmiHeader.biHeight = -size;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        const HGDIOBJ old = SelectObject(dc, bmp);
        DrawIconEx(dc, 0, 0, icon, size, size, 0, nullptr, DI_NORMAL);
        GdiFlush();
        memcpy(img->px.data(), bits, img->px.size() * 4);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
        bool alpha = false;
        for (const auto v : img->px)
            alpha |= (v >> 24) != 0;
        if (!alpha)  // old icon without alpha
            for (auto& v : img->px)
                v |= 0xFF000000;
        result = img;
        DestroyIcon(icon);
    }
    cache[key] = result;
    return result;
}

std::vector<std::wstring> MonospaceFonts()
{
    std::set<std::wstring> names;
    LOGFONTW lf{};
    lf.lfCharSet = DEFAULT_CHARSET;
    HDC dc = CreateCompatibleDC(nullptr);
    EnumFontFamiliesExW(
        dc, &lf,
        [](const LOGFONTW* f, const TEXTMETRICW*, DWORD type, LPARAM p) -> int {
            if ((f->lfPitchAndFamily & 3) == FIXED_PITCH && type == TRUETYPE_FONTTYPE && f->lfFaceName[0] != L'@' &&
                f->lfCharSet != SYMBOL_CHARSET)
                reinterpret_cast<std::set<std::wstring>*>(p)->insert(f->lfFaceName);
            return 1;
        },
        reinterpret_cast<LPARAM>(&names), 0);
    DeleteDC(dc);
    return { names.begin(), names.end() };
}
