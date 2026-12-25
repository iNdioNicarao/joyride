// joyride launcher - the games: where they come from, how they are
// installed, and how London is made to run on GTA's 2002 executable.
#pragma once
#include <functional>
#include <string>
#include <vector>

namespace jl {

using Log = std::function<void(const std::string &)>;
using Progress = std::function<void(double)>;          // 0..1 of the current step

struct GameInfo {
    std::string id;           // gta1, london1969, london1961, gta2
    std::string title, subtitle;
    std::string needs;        // the game it is an expansion of ("" none)
    bool playable;            // joyride runs it
};
const std::vector<GameInfo> &games();
const GameInfo *game(const std::string &id);

// Text: UTF-8 throughout, paths too (std::filesystem takes a std::string as
// UTF-8 on Windows as well, MinGW's). What comes from Windows' "ANSI" calls
// (getenv, the A functions, a narrow fopen) is in the system's code page
// instead: é in it is an invalid UTF-8 path (std::filesystem throws), and a
// name the code page lacks is ????. So none of those: these instead.
std::string env(const char *name);                     // an environment variable, "" if unset
#ifdef _WIN32
std::string utf8(const wchar_t *w);
#endif

// Data root: --data-dir / JOYRIDE_DATA_DIR, else macOS
// ~/Library/Application Support/EnhancedJoyride (or XDG_DATA_HOME/enhanced-joyride)
void setDataRootOverride(const std::string &path);
std::string dataRoot();
std::string gameDir(const std::string &id);
// what a game is played from (the folder holding WINO/ and GTADATA/), "" if
// not installed; for GTA an install elsewhere may be used where it is
std::string playDir(const std::string &id);
bool installed(const std::string &id);
// GTA installs in Steam's libraries (libraryfolders.vdf), to offer
std::vector<std::string> steamGtaInstalls();           // GTA's (steamInstalls("gta1"))
std::vector<std::string> steamInstalls(const std::string &id);   // gta1 or gta2: Steam's copies of it
std::string gameExe(const std::string &id);            // the program joyride is made from (gta1, gta2), "" if not installed

// The 2002 executable joyride is a recompilation of
extern const char *const kGtaExeSha1;
std::string sha1File(const std::string &path);
// Strict verification of WINO/Grand Theft Auto.exe: returns false with an
// actionable errOut on SecuROM 2004, pure DOS 1997, or 1997 CD (.reloc) EXEs.
bool verifyGta1Exe(const std::string &exePath, std::string &sha1Out, std::string &errOut);

// Installing. `source` is a file or a folder of the player's own. Each
// returns false with `err` set; they write under gameDir(id).
//   gta1: the 2002 installer (GTAINSTALLER.exe), or an install folder
//         (Steam, or one made by the installer), used where it is
//   london1969: the disc as BIN/CUE or ISO, or a folder (a mounted disc)
//   london1961: its installer (GTAL1961.EXE)
bool install(const std::string &id, const std::string &source, std::string &err, const Log &log, const Progress &progress);
bool uninstall(const std::string &id, std::string &err);

// London's play folder from GTA's install and London's own files: GTA's
// files linked, London's under GTA's names over them, its mission script
// and text fitted to the 2002 executable's levels. Done by install(); again
// when GTA moves.
bool assembleLondon(const std::string &id, std::string &err, const Log &log);

}  // namespace jl
