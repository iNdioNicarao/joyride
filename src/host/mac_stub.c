/*
 * Enhanced Joyride for Mac — Clean-Room Bundle Entrypoint (mac_stub).
 *
 * Shipped as Contents/MacOS/enhanced-joyride in --clean-room (.app) bundles
 * where no lifted Rockstar game code is distributed inside the archive.
 *
 * Responsibilities:
 *   1. Resolve the bundle's Contents/MacOS, Contents/Frameworks, and
 *      Contents/Resources/runtime directories via _NSGetExecutablePath().
 *   2. Resolve <dataDir> (--data-dir > JOYRIDE_DATA_DIR > $XDG_DATA_HOME/enhanced-joyride
 *      > ~/Library/Application Support/EnhancedJoyride).
 *   3. Check <dataDir>/bin/enhanced-joyride-engine and compare build-id.txt
 *      against Contents/Resources/runtime/build-id.txt.
 *   4. If the locally linked engine is missing or stale:
 *      - If raw GTA 1 data already exists in <dataDir>/games/gta1/, verify
 *        Xcode CLT (/usr/bin/clang) and invoke Contents/MacOS/enhanced-joyride-setup
 *        prepare --data-dir <dataDir> automatically.
 *      - Otherwise display a clear native macOS setup dialog via SDL3.
 *   5. Ensure bundle Frameworks are reachable via DYLD_FALLBACK_LIBRARY_PATH /
 *      LC_RPATH (even if the .app moved after prepare) and execv() the engine.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <SDL3/SDL_messagebox.h>

static int is_headless(void) {
    const char *e = getenv("JOYRIDE_HEADLESS");
    return e && atoi(e) != 0;
}

static void show_box(Uint32 flags, const char *title, const char *msg) {
    fprintf(stderr, "[enhanced-joyride] %s: %s\n", title, msg);
    if (!is_headless()) {
        SDL_ShowSimpleMessageBox(flags, title, msg, NULL);
    }
}

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int find_entry_ci(const char *dir, const char *want, int want_dir, char *out, size_t out_n) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcasecmp(de->d_name, want)) {
            char cand[PATH_MAX];
            snprintf(cand, sizeof cand, "%s/%s", dir, de->d_name);
            struct stat st;
            if (stat(cand, &st) == 0 && (want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode))) {
                if (out && out_n) snprintf(out, out_n, "%s", cand);
                closedir(d);
                return 1;
            }
        }
    }
    closedir(d);
    return 0;
}

static int is_valid_gta1_dir(const char *dir) {
    char wino[PATH_MAX];
    if (!dir || !*dir || !is_dir(dir)) return 0;
    if (!find_entry_ci(dir, "WINO", 1, wino, sizeof wino)) return 0;
    if (!find_entry_ci(wino, "Grand Theft Auto.exe", 0, NULL, 0)) return 0;
    return find_entry_ci(dir, "GTADATA", 1, NULL, 0);
}

static int read_trimmed(const char *path, char *out, size_t n) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    if (!fgets(out, (int)n, f)) { fclose(f); return 0; }
    fclose(f);
    size_t len = strlen(out);
    while (len > 0 && (out[len - 1] == '\n' || out[len - 1] == '\r' || isspace((unsigned char)out[len - 1])))
        out[--len] = '\0';
    return len > 0;
}

static void write_line(const char *path, const char *val) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "%s\n", val);
    fclose(f);
}

static int has_raw_gta1_data(const char *datadir) {
    char cand[PATH_MAX], loc[PATH_MAX];
    snprintf(cand, sizeof cand, "%s/games/gta1/install", datadir);
    if (is_valid_gta1_dir(cand)) return 1;
    snprintf(loc, sizeof loc, "%s/games/gta1/location", datadir);
    if (read_trimmed(loc, cand, sizeof cand) && is_valid_gta1_dir(cand)) return 1;
    return 0;
}

static void resolve_data_dir(const char *cli_override, char *out, size_t n) {
    if (cli_override && *cli_override) {
        snprintf(out, n, "%s", cli_override);
        return;
    }
    const char *env_dir = getenv("JOYRIDE_DATA_DIR");
    if (env_dir && *env_dir) {
        snprintf(out, n, "%s", env_dir);
        return;
    }
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && *xdg) {
        snprintf(out, n, "%s/enhanced-joyride", xdg);
        return;
    }
    const char *home = getenv("HOME");
    snprintf(out, n, "%s/Library/Application Support/EnhancedJoyride", home && *home ? home : ".");
}

static int run_child(const char *exe, char *const argv[]) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        execv(exe, argv);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 1);
}

static void prepend_env_path(const char *var, const char *dir) {
    const char *cur = getenv(var);
    char buf[PATH_MAX * 2];
    if (cur && *cur) snprintf(buf, sizeof buf, "%s:%s", dir, cur);
    else snprintf(buf, sizeof buf, "%s", dir);
    setenv(var, buf, 1);
}

int main(int argc, char **argv) {
    char raw_exe[PATH_MAX], exe_path[PATH_MAX];
    uint32_t sz = (uint32_t)sizeof raw_exe;
    if (_NSGetExecutablePath(raw_exe, &sz) != 0 || !realpath(raw_exe, exe_path)) {
        show_box(SDL_MESSAGEBOX_ERROR, "Enhanced Joyride for Mac", "Could not resolve application bundle path.");
        return 1;
    }

    char exe_copy[PATH_MAX], contents_copy[PATH_MAX];
    snprintf(exe_copy, sizeof exe_copy, "%s", exe_path);
    const char *macos_dir_p = dirname(exe_copy);
    char macos_dir[PATH_MAX];
    snprintf(macos_dir, sizeof macos_dir, "%s", macos_dir_p);

    snprintf(contents_copy, sizeof contents_copy, "%s", macos_dir);
    const char *contents_dir_p = dirname(contents_copy);
    char contents_dir[PATH_MAX];
    snprintf(contents_dir, sizeof contents_dir, "%s", contents_dir_p);

    char frameworks_dir[PATH_MAX], resources_dir[PATH_MAX], setup_bin[PATH_MAX], bundle_stamp_path[PATH_MAX];
    snprintf(frameworks_dir, sizeof frameworks_dir, "%s/Frameworks", contents_dir);
    snprintf(resources_dir, sizeof resources_dir, "%s/Resources", contents_dir);
    snprintf(setup_bin, sizeof setup_bin, "%s/enhanced-joyride-setup", macos_dir);
    snprintf(bundle_stamp_path, sizeof bundle_stamp_path, "%s/runtime/build-id.txt", resources_dir);

    const char *cli_data_dir = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "-psn_", 5)) continue;
        if (!strcmp(argv[i], "--data-dir") && i + 1 < argc) {
            cli_data_dir = argv[++i];
        } else if (!strncmp(argv[i], "--data-dir=", 11)) {
            cli_data_dir = argv[i] + 11;
        }
    }

    char datadir[PATH_MAX];
    resolve_data_dir(cli_data_dir, datadir, sizeof datadir);

    char engine_bin[PATH_MAX], engine_stamp_path[PATH_MAX], fw_stamp_path[PATH_MAX];
    snprintf(engine_bin, sizeof engine_bin, "%s/bin/enhanced-joyride-engine", datadir);
    snprintf(engine_stamp_path, sizeof engine_stamp_path, "%s/bin/build-id.txt", datadir);
    snprintf(fw_stamp_path, sizeof fw_stamp_path, "%s/bin/frameworks-path.txt", datadir);

    char bundle_id[256] = "", engine_id[256] = "";
    int have_bundle_id = read_trimmed(bundle_stamp_path, bundle_id, sizeof bundle_id);
    int have_engine_id = read_trimmed(engine_stamp_path, engine_id, sizeof engine_id);
    int needs_build = (access(engine_bin, X_OK) != 0) ||
                      (have_bundle_id && (!have_engine_id || strcmp(bundle_id, engine_id) != 0));

    if (needs_build) {
        if (!has_raw_gta1_data(datadir)) {
            char msg[1024];
            snprintf(msg, sizeof msg,
                "Enhanced Joyride for Mac needs your copy of Grand Theft Auto before first launch.\n\n"
                "Run Easy Setup in Quiver Launcher, or run from Terminal:\n"
                "  \"%s\" prepare --source <GTAINSTALLER.exe or Steam GTA folder>\n\n"
                "Data directory:\n  %s",
                setup_bin, datadir);
            show_box(SDL_MESSAGEBOX_INFORMATION, "Enhanced Joyride for Mac — Setup Required", msg);
            return is_headless() ? 66 : 0;
        }

        if (access("/usr/bin/clang", X_OK) != 0 || system("/usr/bin/xcode-select -p >/dev/null 2>&1") != 0) {
            show_box(SDL_MESSAGEBOX_WARNING,
                "Enhanced Joyride for Mac — Xcode Command Line Tools Required",
                "Linking the local Enhanced Joyride engine requires Apple's /usr/bin/clang.\n\n"
                "Please install Xcode Command Line Tools by running:\n"
                "  xcode-select --install\n\n"
                "Then relaunch Enhanced Joyride for Mac.");
            return is_headless() ? 1 : 0;
        }

        if (access(setup_bin, X_OK) != 0) {
            show_box(SDL_MESSAGEBOX_ERROR, "Enhanced Joyride for Mac",
                     "Missing Contents/MacOS/enhanced-joyride-setup inside application bundle.");
            return 1;
        }

        fprintf(stderr, "[enhanced-joyride] Building/updating local engine binary via %s...\n", setup_bin);
        char *prep_argv[] = {
            setup_bin,
            "prepare",
            "--data-dir",
            datadir,
            NULL
        };
        int rc = run_child(setup_bin, prep_argv);
        if (rc != 0 || access(engine_bin, X_OK) != 0) {
            char err[512];
            snprintf(err, sizeof err,
                "Engine preparation failed (exit code %d).\n"
                "Run \"%s\" prepare --data-dir \"%s\" in Terminal for full diagnostic logs.",
                rc, setup_bin, datadir);
            show_box(SDL_MESSAGEBOX_ERROR, "Enhanced Joyride for Mac — Preparation Failed", err);
            return rc ? rc : 1;
        }
    }

    /* Keep Frameworks reachable even if Enhanced Joyride.app was moved after prepare. */
    prepend_env_path("DYLD_FALLBACK_LIBRARY_PATH", frameworks_dir);
    prepend_env_path("DYLD_FALLBACK_FRAMEWORK_PATH", frameworks_dir);

    char prev_fw[PATH_MAX] = "";
    if (!read_trimmed(fw_stamp_path, prev_fw, sizeof prev_fw) || strcmp(prev_fw, frameworks_dir) != 0) {
        char *rpath_argv[] = { "/usr/bin/install_name_tool", "-add_rpath", frameworks_dir, engine_bin, NULL };
        (void)run_child("/usr/bin/install_name_tool", rpath_argv);
        char *sign_argv[] = { "/usr/bin/codesign", "--force", "--sign", "-", engine_bin, NULL };
        if (run_child("/usr/bin/codesign", sign_argv) == 0) {
            write_line(fw_stamp_path, frameworks_dir);
        }
    }

    char **fwd = (char **)calloc((size_t)argc + 2, sizeof(char *));
    if (!fwd) return 1;
    int fi = 0;
    fwd[fi++] = engine_bin;
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "-psn_", 5)) continue;
        fwd[fi++] = argv[i];
    }
    fwd[fi] = NULL;

    execv(engine_bin, fwd);
    perror(engine_bin);
    free(fwd);
    return 127;
}
