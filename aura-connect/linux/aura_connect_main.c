#include <string.h>

int aura_daemon_main(void);
int aura_ui_main(int argc, char **argv);
int aura_screen_mirror_main(int argc, char **argv);

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--daemon") == 0 || strcmp(argv[i], "-d") == 0) {
            return aura_daemon_main();
        }
        if (strcmp(argv[i], "--screen-mirror") == 0) {
            return aura_screen_mirror_main(argc, argv);
        }
    }
    return aura_ui_main(argc, argv);
}
