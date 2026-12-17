#include "apps.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <math.h>
#include <ctype.h>
#include <pwd.h>
#include <fcntl.h>

static void clean_exec_field(char *exec) {
    // Remove %f, %F, %u, %U, etc.
    char *p = exec;
    while (*p) {
        if (*p == '%' && *(p + 1) != '\0') {
            *p = ' ';
            *(p + 1) = ' ';
        }
        p++;
    }
    // Trim trailing spaces
    int len = strlen(exec);
    while (len > 0 && (exec[len - 1] == ' ' || exec[len - 1] == '\n' || exec[len - 1] == '\r')) {
        exec[len - 1] = '\0';
        len--;
    }
}

static aura_image_t *try_file(const char *path) {
    if (!path || access(path, R_OK) != 0) return NULL;
    if (strstr(path, ".svg") || strstr(path, ".SVG")) {
        return aura_image_from_file(path, 96, 96);
    }
    if (strstr(path, ".png") || strstr(path, ".PNG") ||
        strstr(path, ".jpg") || strstr(path, ".jpeg") || strstr(path, ".webp")) {
        return aura_image_from_file(path, 96, 96);
    }
    return NULL;
}

static aura_image_t *search_icon_name(const char *name) {
    if (!name || !*name) return NULL;

    // Direct absolute path?
    if (name[0] == '/') {
        aura_image_t *s = try_file(name);
        if (s) return s;
        char p[512];
        snprintf(p, sizeof(p), "%s.svg", name);
        s = try_file(p);
        if (s) return s;
        snprintf(p, sizeof(p), "%s.png", name);
        s = try_file(p);
        if (s) return s;
        return NULL;
    }

    const char *home = getenv("HOME");
    char user_local_icons[512] = {0};
    char user_flatpak_icons[512] = {0};
    if (home) {
        snprintf(user_local_icons, sizeof(user_local_icons), "%s/.local/share/icons", home);
        snprintf(user_flatpak_icons, sizeof(user_flatpak_icons), "%s/.local/share/flatpak/exports/share/icons", home);
    }

    // High-priority icon directories (WhiteSur active fluid theme, Papirus, hicolor, Adwaita, pixmaps)
    const char *search_dirs[] = {
        // WhiteSur (active fluid theme)
        "/usr/share/icons/WhiteSur-dark/apps/scalable",
        "/usr/share/icons/WhiteSur/apps/scalable",
        "/usr/share/icons/WhiteSur/apps/128x128",
        "/usr/share/icons/WhiteSur/apps/64x64",
        "/usr/share/icons/WhiteSur/apps/48x48",
        "/usr/share/icons/WhiteSur/apps/32x32",
        "/usr/share/icons/WhiteSur/categories/32",
        "/usr/share/icons/WhiteSur/preferences/scalable",
        "/usr/share/icons/WhiteSur/devices/scalable",

        // Papirus
        "/usr/share/icons/Papirus-Dark/64x64/apps",
        "/usr/share/icons/Papirus-Dark/48x48/apps",
        "/usr/share/icons/Papirus/64x64/apps",
        "/usr/share/icons/Papirus/48x48/apps",

        // Hicolor (standard Freedesktop system repository)
        "/usr/local/share/icons/hicolor/scalable/apps",
        "/usr/local/share/icons/hicolor/256x256/apps",
        "/usr/share/icons/hicolor/scalable/apps",
        "/usr/share/icons/hicolor/512x512/apps",
        "/usr/share/icons/hicolor/256x256/apps",
        "/usr/share/icons/hicolor/128x128/apps",
        "/usr/share/icons/hicolor/64x64/apps",
        "/usr/share/icons/hicolor/48x48/apps",
        "/usr/share/icons/hicolor/32x32/apps",

        // Flatpak icons
        "/var/lib/flatpak/exports/share/icons/hicolor/scalable/apps",
        "/var/lib/flatpak/exports/share/icons/hicolor/128x128/apps",
        "/var/lib/flatpak/exports/share/icons/hicolor/64x64/apps",

        // Adwaita
        "/usr/share/icons/Adwaita/48x48/apps",
        "/usr/share/icons/Adwaita/scalable/apps",
        "/usr/share/icons/Adwaita/scalable/ui",

        // Pixmaps legacy
        "/usr/share/pixmaps",
    };

    char full_path[512];

    static const char *hicolor_subdirs[] = {
        "scalable/apps", "256x256/apps", "128x128/apps", "64x64/apps",
        "48x48/apps", "32x32/apps", "16x16/apps"
    };

    // If icon name has extension already:
    if (strstr(name, ".png") || strstr(name, ".svg")) {
        for (size_t i = 0; i < sizeof(search_dirs) / sizeof(search_dirs[0]); i++) {
            snprintf(full_path, sizeof(full_path), "%s/%s", search_dirs[i], name);
            aura_image_t *s = try_file(full_path);
            if (s) return s;
        }
        if (home && user_local_icons[0]) {
            for (size_t k = 0; k < sizeof(hicolor_subdirs) / sizeof(hicolor_subdirs[0]); k++) {
                snprintf(full_path, sizeof(full_path), "%s/hicolor/%s/%s", user_local_icons, hicolor_subdirs[k], name);
                aura_image_t *s = try_file(full_path);
                if (s) return s;
                snprintf(full_path, sizeof(full_path), "%s/hicolor/%s/%s", user_flatpak_icons, hicolor_subdirs[k], name);
                s = try_file(full_path);
                if (s) return s;
            }
        }
    }

    // Try .svg first (high resolution scalable vector graphics), then .png
    for (size_t i = 0; i < sizeof(search_dirs) / sizeof(search_dirs[0]); i++) {
        snprintf(full_path, sizeof(full_path), "%s/%s.svg", search_dirs[i], name);
        aura_image_t *s = try_file(full_path);
        if (s) return s;

        snprintf(full_path, sizeof(full_path), "%s/%s.png", search_dirs[i], name);
        s = try_file(full_path);
        if (s) return s;
    }

    if (home && user_local_icons[0]) {
        const char *user_roots[2] = { user_local_icons, user_flatpak_icons };
        for (int r = 0; r < 2; r++) {
            for (size_t k = 0; k < sizeof(hicolor_subdirs) / sizeof(hicolor_subdirs[0]); k++) {
                snprintf(full_path, sizeof(full_path), "%s/hicolor/%s/%s.png", user_roots[r], hicolor_subdirs[k], name);
                aura_image_t *s = try_file(full_path);
                if (s) return s;
                snprintf(full_path, sizeof(full_path), "%s/hicolor/%s/%s.svg", user_roots[r], hicolor_subdirs[k], name);
                s = try_file(full_path);
                if (s) return s;
                snprintf(full_path, sizeof(full_path), "%s/hicolor/%s/%s", user_roots[r], hicolor_subdirs[k], name);
                s = try_file(full_path);
                if (s) return s;
            }
        }
    }

    return NULL;
}

static aura_image_t *try_load_icon(const char *icon_name) {
    if (!icon_name || !*icon_name) return NULL;

    aura_image_t *s = search_icon_name(icon_name);
    if (s) return s;

    // Lowercase fallback (e.g. Firefox -> firefox, Foot -> foot)
    char lower[128];
    strncpy(lower, icon_name, sizeof(lower) - 1);
    lower[sizeof(lower) - 1] = '\0';
    for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (strcmp(lower, icon_name) != 0) {
        s = search_icon_name(lower);
        if (s) return s;
    }

    // GNOME / Reverse-DNS prefix stripped fallback (e.g. org.gnome.Nautilus -> nautilus, ai.user.aurade.settings -> settings)
    if (strchr(icon_name, '.')) {
        const char *dot = strrchr(icon_name, '.');
        if (dot && *(dot + 1)) {
            const char *short_name = dot + 1;
            s = search_icon_name(short_name);
            if (s) return s;

            char lower_short[128];
            strncpy(lower_short, short_name, sizeof(lower_short) - 1);
            lower_short[sizeof(lower_short) - 1] = '\0';
            for (char *p = lower_short; *p; p++) *p = (char)tolower((unsigned char)*p);
            s = search_icon_name(lower_short);
            if (s) return s;

            char prefixed[256];
            snprintf(prefixed, sizeof(prefixed), "gnome-%s", lower_short);
            s = search_icon_name(prefixed);
            if (s) return s;
        }
    }

    // Common category fallbacks for system utilities
    if (strcasestr(icon_name, "settings") || strcasestr(icon_name, "preferences") || strcasestr(icon_name, "control-center")) {
        s = search_icon_name("preferences-system");
        if (s) return s;
        s = search_icon_name("system-settings");
        if (s) return s;
        s = search_icon_name("org.gnome.Settings");
        if (s) return s;
    }
    if (strcasestr(icon_name, "terminal") || strcasestr(icon_name, "alacritty") || strcasestr(icon_name, "kitty") || strcasestr(icon_name, "foot")) {
        s = search_icon_name("utilities-terminal");
        if (s) return s;
    }
    if (strcasestr(icon_name, "files") || strcasestr(icon_name, "nautilus") || strcasestr(icon_name, "thunar")) {
        s = search_icon_name("system-file-manager");
        if (s) return s;
    }
    if (strcasestr(icon_name, "browser")) {
        s = search_icon_name("web-browser");
        if (s) return s;
    }

    return NULL;
}

static void parse_desktop_file(const char *filepath, desktop_app_t *app) {
    FILE *f = fopen(filepath, "r");
    if (!f) return;

    char line[512];
    bool in_desktop_entry = false;
    bool no_display = false;
    bool is_type_application = false;

    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[') {
            if (strncmp(line, "[Desktop Entry]", 15) == 0) in_desktop_entry = true;
            else in_desktop_entry = false;
            continue;
        }
        if (!in_desktop_entry) continue;

        if (strncmp(line, "Type=", 5) == 0) {
            if (strstr(line, "Application")) is_type_application = true;
        } else if (strncmp(line, "NoDisplay=true", 14) == 0) {
            no_display = true;
        } else if (strncmp(line, "Name=", 5) == 0 && app->name[0] == '\0') {
            snprintf(app->name, sizeof(app->name), "%.*s", (int)(sizeof(app->name) - 1), line + 5);
            char *nl = strchr(app->name, '\n'); if (nl) *nl = '\0';
        } else if (strncmp(line, "Exec=", 5) == 0 && app->exec[0] == '\0') {
            snprintf(app->exec, sizeof(app->exec), "%.*s", (int)(sizeof(app->exec) - 1), line + 5);
            clean_exec_field(app->exec);
        } else if (strncmp(line, "Icon=", 5) == 0 && app->icon_name[0] == '\0') {
            snprintf(app->icon_name, sizeof(app->icon_name), "%.*s", (int)(sizeof(app->icon_name) - 1), line + 5);
            char *nl = strchr(app->icon_name, '\n'); if (nl) *nl = '\0';
        } else if (strncmp(line, "GenericName=", 12) == 0 && app->generic_name[0] == '\0') {
            snprintf(app->generic_name, sizeof(app->generic_name), "%.*s", (int)(sizeof(app->generic_name) - 1), line + 12);
            char *nl = strchr(app->generic_name, '\n'); if (nl) *nl = '\0';
        }
    }
    fclose(f);

    if (no_display || !is_type_application || app->name[0] == '\0' || app->exec[0] == '\0') {
        app->name[0] = '\0';
        return;
    }

    app->icon_surface = try_load_icon(app->icon_name);
}

static void scan_desktop_dir(desktop_apps_t *list, const char *dir_path, bool recursive, int depth) {
    if (!list || !dir_path || depth > 8 || list->count >= MAX_APPS) return;
    DIR *dir = opendir(dir_path);
    if (!dir) return;

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        if (list->count >= MAX_APPS) break;

        char full_path[1024];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            if (recursive) {
                scan_desktop_dir(list, full_path, true, depth + 1);
            }
        } else if (S_ISREG(st.st_mode) && strstr(entry->d_name, ".desktop")) {
            desktop_app_t app = {0};
            parse_desktop_file(full_path, &app);
            if (app.name[0] != '\0') {
                // Check duplicate name or exec
                bool dup = false;
                for (int i = 0; i < list->count; i++) {
                    if (strcmp(list->apps[i].name, app.name) == 0 ||
                        strcmp(list->apps[i].exec, app.exec) == 0) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    list->apps[list->count++] = app;
                } else if (app.icon_surface) {
                    aura_image_unref(app.icon_surface);
                }
            }
        }
    }
    closedir(dir);
}

desktop_apps_t *apps_scanner_load(void) {
    desktop_apps_t *list = calloc(1, sizeof(*list));
    if (!list) return NULL;

    char user_app_dir[512] = {0};
    char user_flatpak_dir[512] = {0};
    char wine_programs_dir[512] = {0};

    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
    }

    if (home) {
        snprintf(user_app_dir, sizeof(user_app_dir), "%s/.local/share/applications", home);
        snprintf(user_flatpak_dir, sizeof(user_flatpak_dir), "%s/.local/share/flatpak/exports/share/applications", home);
        snprintf(wine_programs_dir, sizeof(wine_programs_dir), "%s/.local/share/applications/wine/Programs", home);
    }

    scan_desktop_dir(list, "/usr/share/applications", false, 0);
    scan_desktop_dir(list, "/usr/local/share/applications", false, 0);
    scan_desktop_dir(list, "/var/lib/flatpak/exports/share/applications", false, 0);

    if (user_flatpak_dir[0]) {
        scan_desktop_dir(list, user_flatpak_dir, false, 0);
    }
    if (user_app_dir[0]) {
        scan_desktop_dir(list, user_app_dir, false, 0);
    }

    // Scan Wine Programs directory and all its subdirectories recursively
    if (wine_programs_dir[0]) {
        scan_desktop_dir(list, wine_programs_dir, true, 0);
    }

    return list;
}

void apps_scanner_free(desktop_apps_t *list) {
    if (!list) return;
    for (int i = 0; i < list->count; i++) {
        if (list->apps[i].icon_surface) {
            aura_image_unref(list->apps[i].icon_surface);
        }
    }
    free(list);
}

static void app_prepare_child(const char *cwd) {
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        dup2(devnull, STDIN_FILENO);
        dup2(devnull, STDOUT_FILENO);
        dup2(devnull, STDERR_FILENO);
        if (devnull > 2) close(devnull);
    }
    if (cwd && *cwd) {
        if (chdir(cwd) != 0) { /* ignore */ }
    }
    setenv("XCURSOR_THEME", "Aura-Circle", 0);
    setenv("XCURSOR_SIZE", "24", 0);
}

bool app_launch_command(const char *command) {
    if (!command || !*command) return false;

    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid == 0) {
            app_prepare_child(NULL);
            execl("/bin/sh", "sh", "-c", command, (char *)NULL);
            _exit(127);
        }
        _exit(gpid < 0 ? 1 : 0);
    }
    waitpid(pid, NULL, 0);
    return true;
}

bool app_launch_argv_in_dir(const char *const argv[], const char *cwd) {
    if (!argv || !argv[0] || !argv[0][0]) return false;

    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid == 0) {
            app_prepare_child(cwd);
            execvp(argv[0], (char *const *)argv);
            _exit(127);
        }
        _exit(gpid < 0 ? 1 : 0);
    }
    waitpid(pid, NULL, 0);
    return true;
}

bool app_launch_argv(const char *const argv[]) {
    return app_launch_argv_in_dir(argv, NULL);
}

bool app_launch_settings(const char *page) {
    char cmd[1024];
    char bin_path[1024] = {0};

    // 1. Check relative to current working directory
    if (access("settings/aurade-settings", X_OK) == 0) {
        snprintf(bin_path, sizeof(bin_path), "settings/aurade-settings");
    } else {
        // 2. Check relative to running executable (/proc/self/exe)
        char exe[512];
        ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (len > 0) {
            exe[len] = '\0';
            char *last_slash = strrchr(exe, '/');
            if (last_slash) {
                *last_slash = '\0';
                char candidate[1024];
                snprintf(candidate, sizeof(candidate), "%s/settings/aurade-settings", exe);
                if (access(candidate, X_OK) == 0) {
                    snprintf(bin_path, sizeof(bin_path), "%s", candidate);
                }
            }
        }
    }

    // 3. Check system install paths
    if (!bin_path[0]) {
        if (access("/usr/bin/aurade-settings", X_OK) == 0) {
            snprintf(bin_path, sizeof(bin_path), "/usr/bin/aurade-settings");
        } else if (access("/usr/local/bin/aurade-settings", X_OK) == 0) {
            snprintf(bin_path, sizeof(bin_path), "/usr/local/bin/aurade-settings");
        }
    }

    if (bin_path[0]) {
        if (page && *page) {
            snprintf(cmd, sizeof(cmd), "\"%s\" %s >/dev/null 2>&1 &", bin_path, page);
        } else {
            snprintf(cmd, sizeof(cmd), "\"%s\" >/dev/null 2>&1 &", bin_path);
        }
    } else {
        // Fallback to PATH
        if (page && *page) {
            snprintf(cmd, sizeof(cmd), "aurade-settings %s >/dev/null 2>&1 &", page);
        } else {
            snprintf(cmd, sizeof(cmd), "aurade-settings >/dev/null 2>&1 &");
        }
    }

    return app_launch_command(cmd);
}

bool app_launch_aura_connect(void) {
    char cmd[1024];
    char bin_path[1024] = {0};

    if (access("../aura-connect/linux/aura_connect", X_OK) == 0) {
        snprintf(bin_path, sizeof(bin_path), "../aura-connect/linux/aura_connect");
    } else {
        char exe[512];
        ssize_t len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (len > 0) {
            exe[len] = '\0';
            char *last_slash = strrchr(exe, '/');
            if (last_slash) {
                *last_slash = '\0';
                char candidate[1024];
                snprintf(candidate, sizeof(candidate), "%s/../aura-connect/linux/aura_connect", exe);
                if (access(candidate, X_OK) == 0) {
                    snprintf(bin_path, sizeof(bin_path), "%s", candidate);
                }
            }
        }
    }

    if (bin_path[0]) {
        snprintf(cmd, sizeof(cmd), "\"%s\" >/dev/null 2>&1 &", bin_path);
    } else if (access("/usr/local/bin/aura_connect", X_OK) == 0) {
        snprintf(cmd, sizeof(cmd), "/usr/local/bin/aura_connect >/dev/null 2>&1 &");
    } else {
        snprintf(cmd, sizeof(cmd), "(aura_connect || aura-connect) >/dev/null 2>&1 &");
    }
    return app_launch_command(cmd);
}

static void apps_extract_bin(const char *exec, char *out, size_t cap) {
    out[0] = '\0';
    if (!exec || !*exec) return;
    while (*exec == ' ' || *exec == '\t') exec++;
    const char *end = exec;
    while (*end && *end != ' ' && *end != '\t') end++;
    const char *slash = NULL;
    for (const char *p = exec; p < end; p++) {
        if (*p == '/') slash = p;
    }
    const char *start = slash ? slash + 1 : exec;
    size_t len = (size_t)(end - start);
    if (len >= cap) len = cap - 1;
    memcpy(out, start, len);
    out[len] = '\0';
}

static void apps_norm_alnum(const char *src, char *out, size_t cap) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            out[j++] = (char)c;
        } else if (c >= 'A' && c <= 'Z') {
            out[j++] = (char)(c + ('a' - 'A'));
        }
    }
    out[j] = '\0';
}

static bool apps_is_generic_rdns_seg(const char *seg) {
    static const char *const skip[] = {
        "org", "com", "net", "io", "app", "desktop", "gtk", "kde", "gnome",
        "freedesktop", "linux", "github", "gitlab", "flatpak", "client", NULL
    };
    for (int i = 0; skip[i]; i++) {
        if (strcasecmp(seg, skip[i]) == 0) return true;
    }
    return false;
}

desktop_app_t *apps_find(desktop_apps_t *list, const char *name) {
    if (!list || !name || !*name) return NULL;

    // Pass 1: exact match on name, icon_name, or exec binary
    for (int i = 0; i < list->count; i++) {
        desktop_app_t *a = &list->apps[i];
        char bin[64];
        apps_extract_bin(a->exec, bin, sizeof(bin));
        if (strcasecmp(a->name, name) == 0 ||
            (a->icon_name[0] && strcasecmp(a->icon_name, name) == 0) ||
            (bin[0] && strcasecmp(bin, name) == 0)) {
            return a;
        }
    }

    // Pass 2: direct substring match on name, exec, or icon_name
    for (int i = 0; i < list->count; i++) {
        desktop_app_t *a = &list->apps[i];
        if (strcasestr(a->name, name) ||
            strcasestr(a->exec, name) ||
            (a->icon_name[0] && strcasestr(a->icon_name, name))) {
            return a;
        }
    }

    // Pass 3: reverse containment (e.g. query="org.telegram.desktop" contains "telegram")
    for (int i = 0; i < list->count; i++) {
        desktop_app_t *a = &list->apps[i];
        char bin[64];
        apps_extract_bin(a->exec, bin, sizeof(bin));
        if ((strlen(a->name) >= 3 && strcasestr(name, a->name)) ||
            (strlen(a->icon_name) >= 3 && strcasestr(name, a->icon_name)) ||
            (strlen(bin) >= 3 && strcasestr(name, bin))) {
            return a;
        }
    }

    // Pass 4: reverse-DNS dot segments (e.g. "org.telegram.desktop" -> "telegram")
    if (strchr(name, '.')) {
        char copy[256];
        snprintf(copy, sizeof(copy), "%s", name);
        char *saveptr = NULL;
        for (char *tok = strtok_r(copy, ".", &saveptr); tok; tok = strtok_r(NULL, ".", &saveptr)) {
            if (strlen(tok) < 3 || apps_is_generic_rdns_seg(tok)) continue;
            for (int i = 0; i < list->count; i++) {
                desktop_app_t *a = &list->apps[i];
                char bin[64];
                apps_extract_bin(a->exec, bin, sizeof(bin));
                if (strcasestr(a->name, tok) ||
                    (a->icon_name[0] && strcasestr(a->icon_name, tok)) ||
                    (bin[0] && strcasestr(bin, tok))) {
                    return a;
                }
            }
        }
    }

    // Pass 5: normalized alphanumeric match (e.g. "TelegramDesktop" vs "telegram-desktop")
    char qnorm[128];
    apps_norm_alnum(name, qnorm, sizeof(qnorm));
    if (strlen(qnorm) >= 3) {
        for (int i = 0; i < list->count; i++) {
            desktop_app_t *a = &list->apps[i];
            char nn[128], in[128], bn[64], bin[64];
            apps_extract_bin(a->exec, bin, sizeof(bin));
            apps_norm_alnum(a->name, nn, sizeof(nn));
            apps_norm_alnum(a->icon_name, in, sizeof(in));
            apps_norm_alnum(bin, bn, sizeof(bn));
            if ((nn[0] && (strstr(nn, qnorm) || (strlen(nn) >= 3 && strstr(qnorm, nn)))) ||
                (in[0] && (strstr(in, qnorm) || (strlen(in) >= 3 && strstr(qnorm, in)))) ||
                (bn[0] && (strstr(bn, qnorm) || (strlen(bn) >= 3 && strstr(qnorm, bn))))) {
                return a;
            }
        }
    }

    return NULL;
}

aura_image_t *apps_load_icon(const char *name) {
    return try_load_icon(name);
}

