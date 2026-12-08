// Settings file (%LOCALAPPDATA%\FastTerm\settings.json, or FASTTERM_SETTINGS=path), profiles
// and color schemes. Only the UI thread touches this.
#pragma once
#include <windows.h>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "background.h"
#include "json.h"
#include "terminal.h"

struct NamedScheme
{
    std::wstring name;
    Scheme colors;
};

// How a tab looks; every profile may override any of them.
struct Look
{
    std::wstring font = L"Cascadia Mono";
    int fontSize = 11;  // points
    std::wstring scheme = L"Campbell";
    int cursor = CURSOR_BLOCK;
    int history = 10000;
    BackImage image;
    Glass glass;
    bool operator==(const Look&) const = default;
};

struct Profile
{
    std::wstring id;       // stable: what defaultProfile refers to
    std::wstring name;
    std::wstring command;  // %VARIABLES% allowed
    std::wstring dir;      // starting folder; for WSL also ~ or a Linux path
    std::wstring icon;     // file with an icon, or empty: the program's own
    std::wstring source;   // "auto" = found by FastTerm
    bool hidden = false;
    bool missing = false;  // found earlier, not installed now: kept but not shown
    std::map<std::wstring, std::wstring> env;
    std::optional<std::wstring> font, scheme;
    std::optional<int> fontSize, cursor, history;
    std::optional<BackImage> image;
    std::optional<Glass> glass;
    Json raw;              // as read, to keep keys we do not know
};

struct IconImage
{
    int size = 0;
    std::vector<uint32_t> px;  // premultiplied BGRA
};
using Icon = std::shared_ptr<const IconImage>;

class Settings
{
public:
    std::wstring defaultProfile;
    int cols = 120, rows = 30;
    bool copyOnSelect = false;
    bool cursorBlink = true;  // unless a program asks for a steady one (DECSCUSR)
    bool programClipboard = true;  // programs may copy to the clipboard (OSC 52; never read it)
    int programResize = 1;         // a program asks for other rows/columns/font: 0 ignored, 1 asked in its pane
    int pasteWarning = 1;          // pasting several lines: 0 never asks, 1 if the program has no bracketed paste, 2 always
    bool largePasteWarning = true; // asks before pasting more than 5 KB
    Look defaults;
    std::vector<Profile> profiles;
    std::vector<NamedScheme> schemes;  // built in + the ones in the file
    std::wstring error;                // the file has a mistake: nothing is saved over it

    void Load();              // reads the file and adds the consoles found on this PC
    bool ReloadIfChanged();   // the file was edited by hand
    void Save();
    const std::wstring& Path() const { return _path; }

    const Profile* Find(const std::wstring& idOrName) const;
    const Profile* Default() const;
    Look Resolve(const Profile& p) const;
    const Scheme& SchemeByName(const std::wstring& name) const;
    std::wstring NewId() const;

private:
    void Read();
    void Detect();
    uint64_t FileTime() const;
    std::wstring _path;
    uint64_t _time = 0;
    Json _root;
};

std::wstring ToWide(const std::string& s);
std::string ToNarrow(const std::wstring& s);
std::wstring ExpandVars(const std::wstring& s);
std::wstring ExePath(const std::wstring& command);  // program of a command line, full path when found
Icon ProfileIcon(const Profile& p, int size);       // null when there is none
std::vector<std::wstring> MonospaceFonts();
// what to run: variables expanded, WSL starting folder added, environment block merged
struct Launch
{
    std::wstring command, dir, env;
};
Launch LaunchOf(const Profile& p);
