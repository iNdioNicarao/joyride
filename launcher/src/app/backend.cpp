// joyride launcher - the backend.
#include "backend.h"

#include "../core/games.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QScreen>
#include <QDirIterator>
#include <QGuiApplication>
#include <QStandardPaths>
#include <QThread>
#include <QTimer>
#include <QUrl>

#ifndef JOYRIDE_SOURCE_DIR
#define JOYRIDE_SOURCE_DIR ""
#endif

static std::string s(const QString &q) { return q.toStdString(); }
static QString q(const std::string &s) { return QString::fromStdString(s); }

Backend::Backend(QObject *parent) : QObject(parent) {}

QString Backend::homeDir() const { return QDir::homePath(); }

// joyride's source: JOYRIDE_SOURCE_DIR; from a release (the AppImage, the
// Windows bundle), a copy of the one it carries in joyride's data folder
// (the AppImage is read-only, and the build happens there); else the
// checkout this launcher was built from
QString Backend::sourceDir() const {
    QString e = qEnvironmentVariable("JOYRIDE_SOURCE_DIR");
    if (!e.isEmpty()) return e;
    if (!bundledSource().isEmpty()) return q(jl::dataRoot()) + "/src";
    return QString(JOYRIDE_SOURCE_DIR);
}
// A release's layout:
//   the AppImage ($APPDIR/usr)       the Windows bundle (the launcher's folder)
//   share/joyride/src                src/
//   lib/joyride (the runtime)        runtime/
//   lib/joyride/python/bin/python3   python/python.exe
//   lib/joyride/cc/joyride-cc        runtime/cc/bin/gcc.exe
static QString releaseDir() {
#ifdef _WIN32
    return QCoreApplication::applicationDirPath();
#else
    QString app = qEnvironmentVariable("APPDIR");
    return app.isEmpty() ? QString() : app + "/usr";
#endif
}
QString Backend::bundledSource() const {
    QString r = releaseDir();
#ifdef _WIN32
    QString b = r + "/src";
#else
    QString b = r + "/share/joyride/src";
#endif
    return !r.isEmpty() && QFileInfo::exists(b + "/tools/lift.py") ? b : QString();
}
// the AppImage's source copied out when it is not there or not this
// version's; what was made in it (gen/, build/, .venv/) stays
bool Backend::syncSource() {
    QString from = bundledSource();
    if (from.isEmpty()) return true;
    QString to = sourceDir();
    QFile stampIn(from + "/.joyride-version"), stampOut(to + "/.joyride-version");
    QByteArray want = stampIn.open(QIODevice::ReadOnly) ? stampIn.readAll() : QByteArray();
    if (!want.isEmpty() && stampOut.open(QIODevice::ReadOnly) && stampOut.readAll() == want) return true;
    stampOut.close();
    addLog("Copying joyride's source to " + to);
    QDirIterator it(from, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QString f = it.next(), rel = QDir(from).relativeFilePath(f), dst = to + "/" + rel;
        QDir().mkpath(QFileInfo(dst).path());
        QFile::remove(dst);
        if (!QFile::copy(f, dst)) { addLog("cannot copy " + rel); return false; }
        QFile::setPermissions(dst, QFile::permissions(f) | QFileDevice::WriteOwner | QFileDevice::ReadOwner);
    }
    return true;
}

// what a release's game is linked to (its prebuilt runtime), and the
// Python and compiler its tools run with; empty when not a release
QString Backend::runtimeDir() const {
    if (bundledSource().isEmpty()) return QString();
#ifdef _WIN32
    return releaseDir() + "/runtime";
#else
    return releaseDir() + "/lib/joyride";
#endif
}
QString Backend::compiler() const {
#ifdef _WIN32
    return runtimeDir() + "/cc/bin/gcc.exe";
#else
    return runtimeDir() + "/cc/joyride-cc";
#endif
}
QString Backend::python() const {
    if (bundledSource().isEmpty()) {
#ifdef _WIN32
        return sourceDir() + "/.venv/Scripts/python.exe";
#else
        return sourceDir() + "/.venv/bin/python";
#endif
    }
#ifdef _WIN32
    return releaseDir() + "/python/python.exe";
#else
    return runtimeDir() + "/python/bin/python3";
#endif
}
// what the steps and the game run with: the AppImage's libraries (on
// Windows the game's are beside it), the release's Python and compiler
QProcessEnvironment Backend::toolEnv() const {
    QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
    // Python's text in UTF-8, as the launcher reads it (runSteps), not the
    // code page: on Windows printing a path beyond it (a Cyrillic user name
    // under a Western one) stopped lift.py
    env.insert("PYTHONUTF8", "1"), env.insert("PYTHONIOENCODING", "utf-8");
    if (runtimeDir().isEmpty()) return env;
#ifndef _WIN32
    QString ld = env.value("LD_LIBRARY_PATH");
    env.insert("LD_LIBRARY_PATH", releaseDir() + "/lib" + (ld.isEmpty() ? "" : ":" + ld));
#endif
    env.insert("JOYRIDE_PYTHON", python());
    env.insert("CC", compiler());
    env.remove("PYTHONHOME"), env.remove("PYTHONPATH");
    return env;
}

// Each game its own program (the generated code differs): GTA's (London
// too) build/joyride, GTA2's build/joyride-gta2 (link_game.py) or, built
// with CMake outside a release, build-gta2/joyride
static QString baseOf(const QString &id) { return id == "gta2" ? "gta2" : "gta1"; }
QString Backend::joyrideBinary(const QString &base) const {
#ifdef _WIN32
    const QString ext = ".exe";
#else
    const QString ext = "";
#endif
    if (base == "gta2") return sourceDir() + (runtimeDir().isEmpty() ? "/build-gta2/joyride" : "/build/joyride-gta2") + ext;
    return sourceDir() + "/build/joyride" + ext;
}
// A release's game is made again when the release changes (its runtime is
// new): the version it was made at, beside it
QString Backend::sourceStamp() const {
    if (bundledSource().isEmpty()) return QString();
    QFile f(bundledSource() + "/.joyride-version");
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
}
QString Backend::stampPath(const QString &base) const { return sourceDir() + "/build/.made-" + base; }
bool Backend::ready(const QString &id) const {
    QString base = baseOf(id);
    if (!QFileInfo(joyrideBinary(base)).isExecutable()) return false;
    QString want = sourceStamp();
    if (want.isEmpty()) return true;
    QFile f(stampPath(base));
    return f.open(QIODevice::ReadOnly) && QString::fromUtf8(f.readAll()).trimmed() == want;
}
bool Backend::joyrideReady() const {
    bool any = false;
    for (const char *b : { "gta1", "gta2" })
        if (jl::installed(b)) {
            any = true;
            if (!ready(b)) return false;
        }
    return any;
}
bool Backend::canPrepare() const { return jl::installed("gta1") || jl::installed("gta2"); }
QString Backend::cfgPath() const { return q(jl::dataRoot()) + "/enhanced-joyride.cfg"; }

QStringList Backend::steamInstalls() const { return steamInstallsFor("gta1"); }
QStringList Backend::steamInstallsFor(const QString &id) const {
    QStringList out;
    if (id != "gta1" && id != "gta2") return out;
    for (auto &p : jl::steamInstalls(s(id))) out << q(p);
    return out;
}

QVariantList Backend::games() const {
    QVariantList out;
    for (auto &g : jl::games()) {
        QVariantMap m;
        m["id"] = q(g.id), m["title"] = q(g.title), m["subtitle"] = q(g.subtitle);
        m["installed"] = jl::installed(g.id);
        m["playDir"] = q(jl::playDir(g.id));
        m["playable"] = g.playable;
        m["ready"] = ready(q(g.id));
        m["needs"] = q(g.needs);
        const jl::GameInfo *n = g.needs.empty() ? nullptr : jl::game(g.needs);
        m["needsTitle"] = n ? q(n->title) : QString();
        m["needsMet"] = g.needs.empty() || jl::installed(g.needs);
        out << m;
    }
    return out;
}

// ---- tasks -------------------------------------------------------------------

void Backend::begin(const QString &task) {
    qInfo().noquote() << "==" << task;
    task_ = task, error_.clear(), progress_ = 0;
    log_.clear();
    emit logChanged();
    emit busyChanged();
    emit progressChanged();
}
void Backend::end(bool ok, const QString &message) {
    if (!ok) error_ = message;
    addLog(ok ? "Done." : "Failed: " + message);
    task_.clear();
    emit busyChanged();
    emit changed();
    emit finished(ok, message);
}
void Backend::addLog(const QString &line) {
    for (const QString &l : line.split('\n', Qt::SkipEmptyParts)) log_ << l, qInfo().noquote() << l;   // and in launcher.log (main.cpp)
    while (log_.size() > 400) log_.removeFirst();
    emit logChanged();
}
void Backend::setProgress(double p) {
    progress_ = p;
    emit progressChanged();
}
// an error shown without a task's log: in launcher.log all the same
void Backend::setError(const QString &message) {
    error_ = message;
    qWarning().noquote() << message;
}
void Backend::clearError() {
    error_.clear();
    emit busyChanged();
}

void Backend::installFrom(const QString &id, const QString &path) {
    if (busy()) return;
    const jl::GameInfo *g = jl::game(s(id));
    begin("Installing " + (g ? q(g->title) : id));
    runInstall(id, path);
}

// the installing itself, off the interface's thread
void Backend::runInstall(const QString &id, const QString &path) {
    double base = 0, span = 1;
    QThread *t = QThread::create([this, id, path, base, span] {
        std::string err;
        auto log = [this](const std::string &l) { QMetaObject::invokeMethod(this, [this, l] { addLog(q(l)); }); };
        auto prog = [this, base, span](double p) { QMetaObject::invokeMethod(this, [this, p, base, span] { setProgress(base + span * p); }); };
        bool ok = jl::install(s(id), s(path), err, log, prog);
        QMetaObject::invokeMethod(this, [this, ok, err] { end(ok, q(err)); });
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start();
}

void Backend::uninstall(const QString &id) {
    if (busy()) return;
    std::string err;
    if (!jl::uninstall(s(id), err)) setError(q(err));
    // what was built on it goes too
    for (auto &g : jl::games())
        if (g.needs == s(id)) jl::uninstall(g.id, err);
    emit changed();
    emit busyChanged();
}

void Backend::cancel() {
    if (proc_) proc_->kill();
}

// ---- preparing joyride -----------------------------------------------------------
//
// joyride is made on this computer from GTA's own executable (the code it
// generates may not be shared): tools/lift.sh, then the build. The Python
// tools want their environment first.

void Backend::prepare() {
    if (busy()) return;
    QString src = sourceDir();
    QStringList bases;                                   // the games to make: those installed
    for (const char *b : { "gta1", "gta2" })
        if (jl::installed(b)) bases << b;
    if (bases.isEmpty()) { setError("Install Grand Theft Auto or GTA2 first"); emit busyChanged(); return; }
    bool app = !runtimeDir().isEmpty();         // a release: everything needed is in it
    if (!app) {
        // what the build needs on this computer (the libraries' development
        // files are CMake's to find: it says which in the log)
        QStringList missing;
        for (const char *t : { "python3", "cmake", "ninja", "pkg-config" })
            if (QStandardPaths::findExecutable(t).isEmpty()) missing << t;
        if (QStandardPaths::findExecutable("clang").isEmpty() && QStandardPaths::findExecutable("gcc").isEmpty())
            missing << "clang/gcc";
        if (!missing.isEmpty()) {
            setError("joyride is built on this computer, and it needs " + missing.join(", ") +
                     ". Install them (and the development files of SDL3, SDL3_ttf, ffmpeg and Vulkan), then try again.");
            emit busyChanged();
            return;
        }
    }
    begin("Preparing joyride");
    if (!syncSource()) { end(false, "cannot copy joyride's source to " + src); return; }
    if (!QFileInfo::exists(src + "/tools/lift.sh")) { end(false, "joyride's source folder was not found (set JOYRIDE_SOURCE_DIR)"); return; }
    steps_.clear();
    if (!app) {
        if (!QFileInfo::exists(src + "/external/pcrecomp/tools/__main__.py"))
            steps_ << qMakePair(QString("git"), QStringList{ "submodule", "update", "--init", "--recursive" });
        if (!QFileInfo::exists(src + "/.venv/bin/python"))
            steps_ << qMakePair(QString("python3"), QStringList{ "-m", "venv", ".venv" });
        steps_ << qMakePair(src + "/.venv/bin/pip", QStringList{ "install", "-q", "-r", "tools/requirements.txt" });   // new ones too
    }
    made_ = bases;
    for (const QString &b : bases) {
        QString exe = q(jl::gameExe(s(b)));
        if (app) {
            // the game made from its own executable, linked to the runtime the release carries
            steps_ << qMakePair(python(), QStringList{ "tools/lift.py", exe, "--cc", compiler() });
            steps_ << qMakePair(python(), QStringList{ "tools/link_game.py", runtimeDir(), "--game", b });
        } else {
            QString dir = b == "gta2" ? "build-gta2" : "build";
            steps_ << qMakePair(python(), QStringList{ "tools/lift.py", exe });
            if (!QFileInfo::exists(src + "/" + dir + "/build.ninja"))
                steps_ << qMakePair(QString("cmake"), b == "gta2"
                    ? QStringList{ "-S", ".", "-B", dir, "-G", "Ninja", "-DJOYRIDE_GEN_DIR=" + src + "/gen/gta2/recomp" }
                    : QStringList{ "-S", ".", "-B", dir, "-G", "Ninja" });
            steps_ << qMakePair(QString("cmake"), QStringList{ "--build", dir });
        }
    }
    // the pictures around the menus on wide screens, from each game's own
    steps_ << qMakePair(python(), QStringList{ "tools/backdrops.py", "--all", q(jl::dataRoot()) });
    setProgress(0.02);
    runSteps();
}

void Backend::runSteps() {
    static int total = 0;
    if (progress_ < 0.03) total = (int)steps_.size();
    if (steps_.isEmpty()) {
        QString want = sourceStamp();                    // the version each was made at
        for (const QString &b : made_) {
            QFile f(stampPath(b));
            if (!want.isEmpty() && f.open(QIODevice::WriteOnly | QIODevice::Truncate)) f.write(want.toUtf8() + "\n");
        }
        made_.clear();
        end(joyrideReady(), joyrideReady() ? "" : "the build gave no joyride");
        return;
    }
    const auto step = steps_.takeFirst();
    const QString prog = step.first;
    const QStringList args = step.second;
    addLog("$ " + QFileInfo(prog).fileName() + " " + args.join(' '));
    proc_ = new QProcess(this);
    proc_->setWorkingDirectory(sourceDir());
    proc_->setProcessEnvironment(toolEnv());
    proc_->setProcessChannelMode(QProcess::MergedChannels);
    connect(proc_, &QProcess::readyRead, this, [this] { addLog(QString::fromUtf8(proc_->readAll()).trimmed()); });   // (toolEnv: Python's in UTF-8)
    connect(proc_, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) {
        proc_->deleteLater(), proc_ = nullptr;
        if (st != QProcess::NormalExit || code != 0) { steps_.clear(); end(false, "a step failed (see the log)"); return; }
        setProgress(1.0 - (double)steps_.size() / std::max(1, total) * 0.98);
        runSteps();
    });
    connect(proc_, &QProcess::errorOccurred, this, [this, prog](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart) return;
        proc_->deleteLater(), proc_ = nullptr;
        steps_.clear();
        end(false, "cannot run " + prog + " (is it installed?)");
    });
    proc_->start(prog, args);
}

// ---- playing -------------------------------------------------------------------------

void Backend::play(const QString &id) {
    QString dir = q(jl::playDir(s(id))), bin = joyrideBinary(baseOf(id));
    if (dir.isEmpty() || !ready(id)) return;
    if (!qEnvironmentVariableIsEmpty("JOYRIDE_LAUNCHER_SHOT")) {   // checking the interface: start nothing
        qInfo("[launcher] would play %s from %s", qPrintable(id), qPrintable(dir));
        return;
    }
    // this game's picture around the menus, made the first time (a few seconds)
    QString pic = q(jl::dataRoot()) + "/extracted/menu/" + id + ".png", py = python();
    if (id != "gta2" && !QFileInfo::exists(pic) && QFileInfo::exists(py)) {   // (GTA2's menus fill the screen)
        QProcess mk;
        mk.setWorkingDirectory(sourceDir());
        mk.setProcessEnvironment(toolEnv());
        mk.start(py, { "tools/backdrops.py", id, dir + "/GTADATA", pic });
        if (!mk.waitForFinished(60000)) mk.kill();
    }
    QProcess p;                                          // its program, arguments and environment
    p.setProgram(bin);
    p.setArguments({ dir });
    QProcessEnvironment env = toolEnv();                  // an AppImage's libraries too
    env.insert("JOYRIDE_FROM_LAUNCHER", "1");
    if (id != "gta1") env.insert("JOYRIDE_PROFILE", id);    // London's saves and maps apart from GTA's
    p.setProcessEnvironment(env);
    auto *game = new QProcess(this);                     // the launcher steps aside while it runs
    game->setProgram(p.program()), game->setArguments(p.arguments());
    game->setProcessEnvironment(env), game->setWorkingDirectory(sourceDir());
    connect(game, &QProcess::finished, this, [this, game](int code, QProcess::ExitStatus st) {
        game->deleteLater();
        playing_ = false;
        emit playingChanged();
        emit settingsChanged();                          // the F1 menu may have changed them
        if (st == QProcess::NormalExit && code == 42) QCoreApplication::quit();
    });
    game->start();
    if (!game->waitForStarted(5000)) {
        setError("cannot start " + bin);
        game->deleteLater();
        emit busyChanged();
        return;
    }
    playing_ = true;
    emit playingChanged();
}

// ---- settings ------------------------------------------------------------------------

// the same defaults as joyride's own (overlay.c)
QMap<QString, QString> Backend::readCfg() const {
    QMap<QString, QString> m{ { "resolution", "desktop" }, { "filter", "xbr" }, { "scaling", "sharp" }, { "fullscreen", "1" },
                              { "smooth", "1" }, { "renderer", "gpu" }, { "crt", "trinitron" },
                              { "controller", "modern" }, { "rumble", "1" }, { "hud", "auto" },
                              { "radar", "corner" }, { "guidance", "1" }, { "autozoom", "1" },
                              { "aimassist", "1" }, { "mods", "1" },
                              { "driveby", "always" }, { "retry", "1" }, { "vsync", "1" },
                              { "gta2_language", "e" }, { "gta2_fps", "60" }, { "gta1_cheats", "" }, { "gta2_cheats", "" } };
    QFile f(cfgPath());
    if (f.open(QIODevice::ReadOnly | QIODevice::Text))
        for (const QString &line : QString::fromUtf8(f.readAll()).split('\n')) {
            int eq = line.indexOf('=');
            if (eq > 0 && !line.startsWith('#')) m[line.left(eq).trimmed()] = line.mid(eq + 1).trimmed();
        }
    if (m["filter"] == "2") m["filter"] = "sharp-hd";
    else if (m["filter"] == "3") m["filter"] = "xbr";
    if (m["radar"] == "0") m["radar"] = "off";
    else if (m["radar"] == "1") m["radar"] = "corner";
    else if (m["radar"] == "2") m["radar"] = "large";
    return m;
}

static QVariantMap opt(const QString &v, const QString &l) { return QVariantMap{ { "value", v }, { "label", l } }; }

// the desktop's size in pixels (the screen the launcher is on)
static QSize desktopSize() {
    QScreen *sc = QGuiApplication::primaryScreen();
    if (!sc) return {};
    return sc->size() * sc->devicePixelRatio();
}

QVariantList Backend::settingsModel() const {
    auto cfg = readCfg();
    QSize d = desktopSize();
    QString dname = d.isValid() ? QString("Desktop (%1×%2)").arg(d.width()).arg(d.height()) : QString("Desktop");
    QVariantList res{ opt("desktop", dname), opt("game", "The game's own (1024×768)") };
    for (const char *r : { "1280x720", "1280x800", "1366x768", "1600x900", "1680x1050", "1920x1080", "1920x1200",
                           "2560x1080", "2560x1440", "2560x1600", "3440x1440", "3840x2160" }) {
        QStringList wh = QString(r).split('x');
        if (d.isValid() && (wh[0].toInt() > d.width() || wh[1].toInt() > d.height())) continue;   // bigger than the screen
        res << opt(r, QString(r).replace('x', "×"));
    }
    bool known = false;                                  // a size set elsewhere (the F1 menu)
    for (auto &o : res) known |= o.toMap()["value"] == cfg["resolution"];
    if (!known) res << opt(cfg["resolution"], QString(cfg["resolution"]).replace('x', "×"));
    auto item = [&](const QString &group, const QString &key, const QString &label, const QVariantList &options) {
        return QVariantMap{ { "group", group }, { "key", key }, { "label", label }, { "options", options }, { "value", cfg.value(key) } };
    };
    // as the F1 menu has them: the picture, then the play
    return {
        item("Graphics", "resolution", "Screen size", res),
        item("Graphics", "fullscreen", "Fullscreen", { opt("1", "Yes"), opt("0", "No") }),
        item("Graphics", "scaling", "Scaling", { opt("sharp", "Sharp"), opt("smooth", "Smooth"), opt("nearest", "Nearest"), opt("integer", "Integer") }),
        item("Graphics", "crt", "CRT / Visuals", { opt("off", "Off (sharp modern)"), opt("scanlines", "Scanlines (480p)"), opt("trinitron", "Sony Trinitron"), opt("crt", "Arcade CRT (curved)"), opt("voodoo", "3dfx Voodoo (16-bit DAC)") }),
        item("Graphics", "renderer", "Renderer", { opt("gpu", "GPU (Metal, full speed)"), opt("software", "Software (as released)") }),
        item("Graphics", "filter", "Textures", { opt("xbr", "xBR pixel-art (Metal HD)"), opt("sharp-hd", "Sharp-HD (anti-aliased)"), opt("1", "Bilinear (classic 3dfx)"), opt("0", "Sharp (nearest)") }),
        item("Graphics", "smooth", "Motion", { opt("1", "Smooth (the display's rate)"), opt("0", "As released (23 fps)") }),
        item("Graphics", "hud", "HUD size", { opt("auto", "Auto"), opt("1", "×1"), opt("2", "×2"), opt("3", "×3"), opt("4", "×4") }),
        item("Gameplay", "controller", "Controller", { opt("modern", "Modern (DualShock 4 twin stick)"), opt("classic", "Classic (tank)") }),
        item("Gameplay", "rumble", "DS4 feedback", { opt("1", "Rumble + reactive lightbar"), opt("0", "Off") }),
        item("Gameplay", "radar", "Corner radar", { opt("corner", "Corner circular minimap"), opt("large", "Large circular minimap"), opt("off", "Off") }),
        item("Gameplay", "guidance", "Mission markers", { opt("1", "Beacons + live distance"), opt("0", "As released") }),
        item("Gameplay", "autozoom", "Speed auto-zoom", { opt("1", "On (zoom out at high speed)"), opt("0", "Off (manual zoom only)") }),
        item("Gameplay", "aimassist", "Aim assist", { opt("1", "Soft lock-on (±15° cone)"), opt("0", "Off") }),
        item("Gameplay", "mods", "Mods folder", { opt("1", "On (EnhancedJoyride/mods/)"), opt("0", "Off") }),
        item("Gameplay", "driveby", "Drive-bys", { opt("game", "Like in the game"), opt("always", "Always (online, the host's choice)") }),
        item("Gameplay", "retry", "Retry missions", { opt("1", "Yes (the phone rings again, the car is back)"), opt("0", "No (a failed one is lost)") }),
    };
}

void Backend::setSetting(const QString &key, const QString &value) {
    auto cfg = readCfg();
    cfg[key] = value;
    QDir().mkpath(QFileInfo(cfgPath()).path());
    QFile f(cfgPath());
    if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) { setError("cannot write " + cfgPath()); emit busyChanged(); return; }
    QString out = "# Enhanced Joyride for Mac settings (the F1 overlay writes this)\n";
    for (const char *k : { "resolution", "filter", "scaling", "fullscreen", "smooth", "renderer", "crt", "controller", "rumble", "hud", "radar", "guidance", "autozoom", "aimassist", "mods", "driveby", "retry", "vsync", "gta2_language", "gta2_fps", "gta1_cheats", "gta2_cheats" })
        out += QString(k) + "=" + cfg[k] + "\n";
    f.write(out.toUtf8());
    f.close();
    emit settingsChanged();
}

QStringList Backend::sourceFilters(const QString &id) const {
    if (id == "gta1") return { "*.exe", "*.EXE", "*.iso", "*.ISO" };
    if (id == "london1969") return { "*.cue", "*.CUE", "*.iso", "*.ISO" };
    if (id == "london1961") return { "*.exe", "*.EXE" };
    if (id == "gta2") return { "gta2.exe", "GTA2.EXE" };
    return {};
}
QString Backend::sourceHint(const QString &id) const {
    if (id == "gta1") return "GTAINSTALLER.exe (the 2002 Rockstar installer), or a folder holding WINO and GTADATA (Steam's, say): open the folder and choose “Use this folder”.";
    if (id == "london1969") return "Your London 1969 disc: a .cue (with its .bin beside it), an .iso, or the mounted disc's folder.";
    if (id == "london1961") return "GTAL1961.EXE, London 1961's installer.";
    if (id == "gta2") return "The folder GTA2 is installed in (holding gta2.exe and data): open it and choose “Use this folder”.";
    return "";
}
