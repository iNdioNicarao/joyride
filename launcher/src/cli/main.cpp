// enhanced-joyride-setup: headless installer, London assembler, and clean-room
// engine preparation CLI for Enhanced Joyride for Mac / Quiver Launcher.
//
//   enhanced-joyride-setup prepare --source <GTAINSTALLER.exe|GTA1 dir>
//       [--london1969 <cue|iso|dir>] [--london1961 <GTAL1961.EXE>]
//       [--ambience <1997_cd_cue|zip|dir>] [--data-dir <path>] [--force]
//   enhanced-joyride-setup list [--data-dir <path>]
//   enhanced-joyride-setup install <game> <file or folder> [--data-dir <path>]
//   enhanced-joyride-setup assemble <london1969|london1961> [--data-dir <path>]
//   enhanced-joyride-setup cab <data1.cab> <dest>
#include "../core/games.h"
#include "../core/is5cab.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits.h>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

namespace fs = std::filesystem;

namespace {

std::string lowerStr(std::string s) {
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::string trimStr(std::string s) {
    while (!s.empty() && std::isspace((unsigned char)s.back())) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace((unsigned char)s[i])) i++;
    return s.substr(i);
}

std::string readTrimmedFile(const fs::path &p) {
    std::ifstream in(p);
    if (!in) return "";
    std::string line;
    std::getline(in, line);
    return trimStr(line);
}

bool writeTextFile(const fs::path &p, const std::string &content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << content;
    return (bool)out;
}

fs::path findEntryCI(const fs::path &dir, const std::string &name) {
    std::error_code ec;
    std::string want = lowerStr(name);
    for (auto &e : fs::directory_iterator(dir, ec)) {
        if (lowerStr(e.path().filename().string()) == want) return e.path();
    }
    return {};
}

bool isGta1Dir(const fs::path &dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    fs::path wino = findEntryCI(dir, "WINO");
    fs::path gtadata = findEntryCI(dir, "GTADATA");
    if (wino.empty() || gtadata.empty()) return false;
    return !findEntryCI(wino, "Grand Theft Auto.exe").empty();
}

bool isLondon69DiscDir(const fs::path &dir) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) return false;
    fs::path uk = findEntryCI(dir, "UK");
    fs::path setup = findEntryCI(dir, "SETUP");
    return !uk.empty() && !setup.empty() && !findEntryCI(setup, "DATA1.CAB").empty();
}

void emitProgress(double fraction, const std::string &msg) {
    if (fraction < 0.0) fraction = 0.0;
    if (fraction > 1.0) fraction = 1.0;
    std::printf("progress %.2f %s\n", fraction, msg.c_str());
    std::fflush(stdout);
}

void emitWrongInput(const std::string &inputId, const std::string &reason) {
    std::printf("wrong-input %s %s\n", inputId.c_str(), reason.c_str());
    std::fflush(stdout);
    std::fprintf(stderr, "error: %s\n", reason.c_str());
}

fs::path executableDir(const char *argv0) {
    std::error_code ec;
#ifdef __APPLE__
    char buf[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof buf;
    if (_NSGetExecutablePath(buf, &sz) == 0) {
        fs::path p = fs::canonical(buf, ec);
        if (!ec) return p.parent_path();
    }
#elif defined(__linux__)
    fs::path p = fs::canonical("/proc/self/exe", ec);
    if (!ec) return p.parent_path();
#endif
    if (argv0 && *argv0) {
        fs::path p = fs::weakly_canonical(argv0, ec);
        if (!ec) return p.parent_path();
    }
    return fs::current_path(ec);
}

#ifndef _WIN32
int runProcess(const std::string &exe, const std::vector<std::string> &args,
               const std::vector<std::pair<std::string, std::string>> &envOverrides = {}) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        for (const auto &kv : envOverrides) {
            if (kv.second.empty()) unsetenv(kv.first.c_str());
            else setenv(kv.first.c_str(), kv.second.c_str(), 1);
        }
        std::vector<char *> av;
        av.reserve(args.size() + 2);
        av.push_back(const_cast<char *>(exe.c_str()));
        for (const auto &a : args) av.push_back(const_cast<char *>(a.c_str()));
        av.push_back(nullptr);
        execv(exe.c_str(), av.data());
        std::fprintf(stderr, "error: execv(%s) failed: %s\n", exe.c_str(), std::strerror(errno));
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 1);
}

std::string findInPath(const std::string &name) {
    std::error_code ec;
    std::string pathEnv = jl::env("PATH");
    std::stringstream ss(pathEnv);
    std::string dir;
    while (std::getline(ss, dir, ':')) {
        if (dir.empty()) continue;
        fs::path cand = fs::path(dir) / name;
        if (fs::is_regular_file(cand, ec) && access(cand.c_str(), X_OK) == 0) return cand.string();
    }
    return "";
}
#endif

// Auto-detect whether --source is GTAINSTALLER.exe, WINO/Grand Theft Auto.exe,
// an unpacked GTA 1 install dir, or a parent folder holding one of those.
bool resolveGta1Source(const fs::path &raw, fs::path &resolvedOut, std::string &errOut) {
    std::error_code ec;
    if (!fs::exists(raw, ec)) {
        errOut = "Source path does not exist: " + raw.string();
        return false;
    }
    if (fs::is_regular_file(raw, ec)) {
        std::string fname = lowerStr(raw.filename().string());
        if (fname == "grand theft auto.exe") {
            fs::path parent = raw.parent_path();
            if (lowerStr(parent.filename().string()) == "wino" && isGta1Dir(parent.parent_path())) {
                resolvedOut = parent.parent_path();
                return true;
            }
            std::string sha, verr;
            if (!jl::verifyGta1Exe(raw.string(), sha, verr)) {
                errOut = verr;
                return false;
            }
            errOut = "Selected Grand Theft Auto.exe without an adjacent WINO/ and GTADATA/ layout.";
            return false;
        }
        resolvedOut = raw;
        return true;
    }
    if (!fs::is_directory(raw, ec)) {
        errOut = "Unsupported source path type: " + raw.string();
        return false;
    }
    if (isGta1Dir(raw)) {
        resolvedOut = raw;
        return true;
    }
    // Check 1 level deep for an unpacked GTA 1 directory or GTAINSTALLER.exe
    fs::path foundInstaller;
    for (auto &e : fs::directory_iterator(raw, ec)) {
        if (e.is_directory(ec)) {
            if (isGta1Dir(e.path())) {
                resolvedOut = e.path();
                return true;
            }
            // Check 2nd level (e.g. wrapper archive folder)
            for (auto &sub : fs::directory_iterator(e.path(), ec)) {
                if (sub.is_directory(ec) && isGta1Dir(sub.path())) {
                    resolvedOut = sub.path();
                    return true;
                }
                if (sub.is_regular_file(ec) && lowerStr(sub.path().filename().string()) == "gtainstaller.exe") {
                    foundInstaller = sub.path();
                }
            }
        } else if (e.is_regular_file(ec) && lowerStr(e.path().filename().string()) == "gtainstaller.exe") {
            foundInstaller = e.path();
        }
    }
    if (!foundInstaller.empty()) {
        resolvedOut = foundInstaller;
        return true;
    }
    // Give a specific actionable error for 1997 DOS / 1997 Windows CD layouts
    if (!findEntryCI(raw, "GTADOS").empty() || !findEntryCI(raw, "GTAWIN").empty()) {
        errOut = "Detected 1997 DOS/GTAWIN disc layout without 2002 WINO/Grand Theft Auto.exe. "
                 "Enhanced Joyride requires the 2002 Rockstar Classics GTAINSTALLER.exe or Steam Grand Theft Auto install.";
        return false;
    }
    errOut = "Could not find GTAINSTALLER.exe or a WINO/Grand Theft Auto.exe + GTADATA/ folder in: " + raw.string();
    return false;
}

fs::path findSiblingLondon69(const fs::path &sourcePath) {
    std::error_code ec;
    fs::path dir = fs::is_directory(sourcePath, ec) ? sourcePath.parent_path() : sourcePath.parent_path();
    if (dir.empty() || !fs::is_directory(dir, ec)) return {};
    fs::path isoCandidate;
    for (auto &e : fs::directory_iterator(dir, ec)) {
        std::string name = lowerStr(e.path().filename().string());
        if (e.is_directory(ec) && isLondon69DiscDir(e.path())) return e.path();
        if (e.is_regular_file(ec) && name.find("london") != std::string::npos && name.find("61") == std::string::npos) {
            std::string ext = lowerStr(e.path().extension().string());
            if (ext == ".cue") return e.path();
            if (ext == ".iso" && isoCandidate.empty()) isoCandidate = e.path();
        }
    }
    return isoCandidate;
}

fs::path findSiblingLondon61(const fs::path &sourcePath) {
    std::error_code ec;
    fs::path dir = sourcePath.parent_path();
    if (dir.empty() || !fs::is_directory(dir, ec)) return {};
    for (auto &e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::string name = lowerStr(e.path().filename().string());
        if (name == "gtal1961.exe") return e.path();
    }
    return {};
}

int cmdPrepare(int argc, char **argv, const fs::path &exeDir) {
    std::string sourcePath, london69Path, london61Path, ambiencePath, dataDir;
    bool force = false;

    auto takeOpt = [&](int &idx, const char *flag, std::string &dest) -> bool {
        size_t flen = std::strlen(flag);
        if (std::strcmp(argv[idx], flag) == 0) {
            if (idx + 1 >= argc) {
                std::fprintf(stderr, "error: %s requires a value\n", flag);
                return false;
            }
            dest = argv[++idx];
            return true;
        }
        if (std::strncmp(argv[idx], flag, flen) == 0 && argv[idx][flen] == '=') {
            dest = argv[idx] + flen + 1;
            return true;
        }
        return false;
    };

    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        if (std::strcmp(a, "-h") == 0 || std::strcmp(a, "--help") == 0) {
            std::printf(
                "usage: enhanced-joyride-setup prepare \\\n"
                "  --source <GTAINSTALLER.exe or unpacked GTA 1 dir> \\\n"
                "  [--london1969 <cue|iso|dir>] \\\n"
                "  [--london1961 <GTAL1961.EXE>] \\\n"
                "  [--ambience <1997_cd_cue|zip|dir>] \\\n"
                "  [--data-dir <path>] [--force]\n");
            return 0;
        } else if (std::strcmp(a, "--force") == 0) {
            force = true;
        } else if (takeOpt(i, "--source", sourcePath) ||
                   takeOpt(i, "--london1969", london69Path) ||
                   takeOpt(i, "--london1961", london61Path) ||
                   takeOpt(i, "--ambience", ambiencePath) ||
                   takeOpt(i, "--data-dir", dataDir)) {
            continue;
        } else {
            std::fprintf(stderr, "error: unknown prepare option '%s'\n", a);
            return 64;
        }
    }

    if (!dataDir.empty()) jl::setDataRootOverride(dataDir);
    std::string activeDataDir = jl::dataRoot();
    std::error_code ec;
    fs::create_directories(activeDataDir, ec);

    auto log = [](const std::string &s) { std::printf("[prepare] %s\n", s.c_str()); std::fflush(stdout); };
    std::string err;

    emitProgress(0.05, "Checking Grand Theft Auto game data...");
    if (!sourcePath.empty()) {
        fs::path resolved;
        if (!resolveGta1Source(sourcePath, resolved, err)) {
            emitWrongInput("game", err);
            return 2;
        }
        log("Resolved GTA 1 source: " + resolved.string());
        auto prog = [](double p) { emitProgress(0.05 + 0.30 * p, "Installing Grand Theft Auto files..."); };
        if (!jl::install("gta1", resolved.string(), err, log, prog)) {
            emitWrongInput("game", err);
            return 2;
        }
    } else if (!jl::installed("gta1")) {
        std::fprintf(stderr, "error: --source is required when Grand Theft Auto is not yet installed in %s\n", activeDataDir.c_str());
        return 64;
    }

    // Strict verification of WINO/Grand Theft Auto.exe
    std::string gtaPlay = jl::playDir("gta1");
    fs::path winoDir = findEntryCI(gtaPlay, "WINO");
    fs::path gtaExe = winoDir.empty() ? fs::path() : findEntryCI(winoDir, "Grand Theft Auto.exe");
    if (gtaExe.empty()) {
        emitWrongInput("game", "Prepared GTA 1 install is missing WINO/Grand Theft Auto.exe.");
        return 2;
    }
    std::string exeSha1;
    if (!jl::verifyGta1Exe(gtaExe.string(), exeSha1, err)) {
        emitWrongInput("game", err);
        return 2;
    }
    if (exeSha1 == jl::kGtaExeSha1) {
        log("Verified WINO/Grand Theft Auto.exe SHA-1: " + exeSha1 + " (2002 Rockstar Classics / Steam)");
    } else {
        log("Warning: WINO/Grand Theft Auto.exe SHA-1 (" + exeSha1 + ") differs from 2002 reference " + jl::kGtaExeSha1);
    }

    // Optional or sibling-discovered London 1969
    bool l69Explicit = !london69Path.empty();
    if (!l69Explicit && !sourcePath.empty() && !jl::installed("london1969")) {
        fs::path sib = findSiblingLondon69(sourcePath);
        if (!sib.empty()) {
            log("Auto-discovered GTA: London 1969 source: " + sib.string());
            london69Path = sib.string();
        }
    }
    if (!london69Path.empty()) {
        emitProgress(0.38, "Installing and assembling GTA: London 1969...");
        auto prog = [](double p) { emitProgress(0.38 + 0.12 * p, "Installing GTA: London 1969..."); };
        if (!jl::install("london1969", london69Path, err, log, prog)) {
            if (l69Explicit) {
                emitWrongInput("dlc1", err);
                return 3;
            }
            log("Skipping auto-discovered London 1969 (" + err + ")");
        }
    }

    // Optional or sibling-discovered London 1961
    bool l61Explicit = !london61Path.empty();
    if (!l61Explicit && !sourcePath.empty() && jl::installed("london1969") && !jl::installed("london1961")) {
        fs::path sib = findSiblingLondon61(sourcePath);
        if (!sib.empty()) {
            log("Auto-discovered GTA: London 1961 installer: " + sib.string());
            london61Path = sib.string();
        }
    }
    if (!london61Path.empty()) {
        if (!jl::installed("london1969")) {
            emitWrongInput("dlc2", "GTA: London 1961 requires GTA: London 1969 to be installed first.");
            return 4;
        }
        emitProgress(0.52, "Installing and assembling GTA: London 1961...");
        auto prog = [](double p) { emitProgress(0.52 + 0.06 * p, "Installing GTA: London 1961..."); };
        if (!jl::install("london1961", london61Path, err, log, prog)) {
            if (l61Explicit) {
                emitWrongInput("dlc2", err);
                return 4;
            }
            log("Skipping auto-discovered London 1961 (" + err + ")");
        }
    }

#ifndef _WIN32
    // Locate clean-room runtime & Python (bundled inside .app or dev checkout)
    fs::path runtimeDir;
    if (std::string envRt = jl::env("JOYRIDE_RUNTIME_DIR"); !envRt.empty() && fs::exists(fs::path(envRt) / "link.json", ec)) {
        runtimeDir = fs::canonical(envRt, ec);
    } else if (fs::path cand = exeDir / ".." / "Resources" / "runtime";
               fs::exists(cand / "libjoyride_runtime.a", ec) && fs::exists(cand / "link.json", ec)) {
        runtimeDir = fs::canonical(cand, ec);
    }

    fs::path bundledPyHome = exeDir / ".." / "Resources" / "python";
    fs::path bundledPy = bundledPyHome / "bin" / "python3";
    std::string pyExe;
    std::vector<std::pair<std::string, std::string>> pyEnv = {
        { "PYTHONDONTWRITEBYTECODE", "1" },
        { "PYTHONNOUSERSITE", "1" },
        { "JOYRIDE_DATA_DIR", activeDataDir },
    };
    if (fs::is_regular_file(bundledPy, ec) && access(bundledPy.c_str(), X_OK) == 0) {
        pyExe = fs::canonical(bundledPy, ec).string();
        pyEnv.push_back({ "PYTHONHOME", fs::canonical(bundledPyHome, ec).string() });
    } else {
        fs::path devVenv = exeDir / ".." / ".venv" / "bin" / "python3";
        if (fs::is_regular_file(devVenv, ec) && access(devVenv.c_str(), X_OK) == 0) {
            pyExe = devVenv.string();
        } else {
            pyExe = findInPath("python3");
        }
    }

    // Optional 1997 CD street ambience restoration
    if (!ambiencePath.empty()) {
        emitProgress(0.60, "Restoring 1997 GTA 1 street ambience audio...");
        fs::path ambScript;
        if (!runtimeDir.empty() && fs::is_regular_file(runtimeDir / "tools" / "restore-gta1-ambience.py", ec)) {
            ambScript = runtimeDir / "tools" / "restore-gta1-ambience.py";
        } else if (fs::is_regular_file(exeDir / ".." / "tools" / "restore-gta1-ambience.py", ec)) {
            ambScript = fs::canonical(exeDir / ".." / "tools" / "restore-gta1-ambience.py", ec);
        }
        if (pyExe.empty() || ambScript.empty()) {
            emitWrongInput("ambience", "Python or restore-gta1-ambience.py not found to extract 1997 CD ambience.");
            return 5;
        }
        int rc = runProcess(pyExe, { "-B", ambScript.string(), "--data-dir", activeDataDir, ambiencePath }, pyEnv);
        if (rc != 0) {
            emitWrongInput("ambience", "Failed to extract 1997 CD ambience track (exit code " + std::to_string(rc) + ").");
            return rc;
        }
    }

    // Clean-Room Lift & Link step when runtime archive + link.json are bundled
    if (!runtimeDir.empty()) {
        fs::path binDir = fs::path(activeDataDir) / "bin";
        fs::path engineOut = binDir / "enhanced-joyride-engine";
        fs::path stampOut = binDir / "build-id.txt";
        fs::path shaOut = binDir / "exe-sha1.txt";
        fs::path fwStampOut = binDir / "frameworks-path.txt";
        std::string bundleBuildId = readTrimmedFile(runtimeDir / "build-id.txt");
        if (bundleBuildId.empty()) bundleBuildId = "dev";

        bool upToDate = !force &&
                        fs::is_regular_file(engineOut, ec) &&
                        access(engineOut.c_str(), X_OK) == 0 &&
                        readTrimmedFile(stampOut) == bundleBuildId &&
                        readTrimmedFile(shaOut) == exeSha1;

        if (upToDate) {
            log("Clean-room engine already up to date at " + engineOut.string() + " (build-id " + bundleBuildId + ")");
        } else {
            if (access("/usr/bin/clang", X_OK) != 0) {
                std::fprintf(stderr, "error: /usr/bin/clang is not available. Install Apple Xcode Command Line Tools via:\n  xcode-select --install\n");
                return 6;
            }
            if (pyExe.empty()) {
                std::fprintf(stderr, "error: Python 3 interpreter not found for clean-room static lifting.\n");
                return 6;
            }
            fs::path liftPy = runtimeDir / "tools" / "lift.py";
            fs::path linkPy = runtimeDir / "tools" / "link_game.py";
            if (!fs::is_regular_file(liftPy, ec) || !fs::is_regular_file(linkPy, ec)) {
                std::fprintf(stderr, "error: missing lifter scripts in %s\n", runtimeDir.string().c_str());
                return 6;
            }

            fs::path cacheRoot = fs::path(activeDataDir) / "cache";
            fs::path genOut = cacheRoot / "gen" / "wino";
            fs::path recompDir = genOut / "recomp";
            fs::path objDir = cacheRoot / "obj" / "wino";
            fs::create_directories(binDir, ec);
            fs::create_directories(cacheRoot, ec);

            emitProgress(0.65, "Lifting Grand Theft Auto.exe to C (1-2 minutes)...");
            log("Running static lifter with " + pyExe);
            int rc = runProcess(pyExe, { "-B", liftPy.string(), gtaExe.string(), "--cc", "/usr/bin/clang", "--out", genOut.string() }, pyEnv);
            if (rc != 0) {
                std::fprintf(stderr, "error: static lifting failed with exit code %d\n", rc);
                return rc;
            }

            emitProgress(0.85, "Compiling and linking local Enhanced Joyride engine...");
            rc = runProcess(pyExe, {
                "-B", linkPy.string(), runtimeDir.string(),
                "--game", "gta1",
                "--cc", "/usr/bin/clang",
                "--gen", recompDir.string(),
                "--objdir", objDir.string(),
                "-o", engineOut.string()
            }, pyEnv);
            if (rc != 0) {
                std::fprintf(stderr, "error: compiling/linking engine failed with exit code %d\n", rc);
                return rc;
            }

            emitProgress(0.95, "Ad-hoc signing local engine binary...");
            rc = runProcess("/usr/bin/codesign", { "--force", "--sign", "-", engineOut.string() });
            if (rc != 0) {
                std::fprintf(stderr, "error: codesign failed for %s (exit code %d)\n", engineOut.string().c_str(), rc);
                return rc;
            }

            writeTextFile(stampOut, bundleBuildId + "\n");
            writeTextFile(shaOut, exeSha1 + "\n");
            fs::path fwDir = fs::weakly_canonical(runtimeDir / ".." / ".." / "Frameworks", ec);
            if (!fwDir.empty()) writeTextFile(fwStampOut, fwDir.string() + "\n");
            log("Local clean-room engine ready: " + engineOut.string());
        }
    }
#endif

    writeTextFile(fs::path(activeDataDir) / "games" / "gta1" / "ready.stamp", exeSha1 + "\n");
    emitProgress(1.0, "Enhanced Joyride for Mac is ready to play.");
    return 0;
}

}  // namespace

int main(int argc, char **argv) {
#ifdef _WIN32
    static std::vector<std::string> u8;
    static std::vector<char *> av;
    if (wchar_t **w = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int i = 0; i < argc; i++) u8.push_back(jl::utf8(w[i]));
        for (auto &s : u8) av.push_back(s.data());
        av.push_back(nullptr);
        argv = av.data();
        LocalFree(w);
    }
    SetConsoleOutputCP(CP_UTF8);
#endif
    fs::path exeDir = executableDir(argc > 0 ? argv[0] : nullptr);

    if (argc >= 2 && std::strcmp(argv[1], "prepare") == 0) {
        return cmdPrepare(argc, argv, exeDir);
    }

    // Backwards-compatible subcommands (also supporting --data-dir anywhere)
    std::vector<std::string> pos;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            jl::setDataRootOverride(argv[++i]);
        } else if (std::strncmp(argv[i], "--data-dir=", 11) == 0) {
            jl::setDataRootOverride(argv[i] + 11);
        } else {
            pos.emplace_back(argv[i]);
        }
    }

    auto log = [](const std::string &s) { std::printf("%s\n", s.c_str()); std::fflush(stdout); };
    auto prog = [](double) {};
    std::string err;

    if (!pos.empty() && pos[0] == "list") {
        for (auto &g : jl::games())
            std::printf("%-11s %-28s %s\n", g.id.c_str(), g.title.c_str(), jl::installed(g.id) ? jl::playDir(g.id).c_str() : "-");
        for (auto &s : jl::steamGtaInstalls()) std::printf("steam: %s\n", s.c_str());
        for (auto &s : jl::steamInstalls("gta2")) std::printf("steam (gta2): %s\n", s.c_str());
        return 0;
    }
    if (pos.size() == 3 && pos[0] == "install") {
        if (!jl::install(pos[1], pos[2], err, log, prog)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        return 0;
    }
    if (pos.size() == 2 && pos[0] == "assemble") {
        if (!jl::assembleLondon(pos[1], err, log)) { std::fprintf(stderr, "error: %s\n", err.c_str()); return 1; }
        return 0;
    }
    if (pos.size() == 3 && pos[0] == "cab") {
        jl::Is5Cab c;
        if (!c.open(pos[1]) || !c.extractAll(pos[2])) { std::fprintf(stderr, "error: %s\n", c.error().c_str()); return 1; }
        std::printf("%zu files\n", c.files().size());
        return 0;
    }
    std::fprintf(stderr,
        "usage:\n"
        "  enhanced-joyride-setup prepare --source <GTAINSTALLER.exe|dir> [--london1969 <src>] [--london1961 <exe>] [--ambience <src>] [--data-dir <path>]\n"
        "  enhanced-joyride-setup list | install <game> <source> | assemble <london1969|london1961> | cab <data1.cab> <dest>\n");
    return 64;
}
