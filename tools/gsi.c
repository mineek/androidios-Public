// gsi: app/Gsi.c on the Mac, to make the app's image and for tests.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../app/Gsi.h"
static void show(double p) { static int last = -1; if ((int) (p * 100) != last) fprintf(stderr, "\r%3d%%", last = p * 100); }
int main(int argc, char **argv) {
    char error[300] = ""; bool ok = false;
    if (argc == 5 && !strcmp(argv[1], "install")) ok = gsi_install(argv[2], argv[3], argv[4], getenv("TMPDIR") ?: "/tmp", show, error, sizeof error), fputc('\n', stderr);
    else if (argc == 4 && !strcmp(argv[1], "update")) ok = gsi_update(argv[2], argv[3], error, sizeof error);
    else if (argc == 3 && !strcmp(argv[1], "fit")) ok = gsi_fit(argv[2], error, sizeof error);
    else if (argc == 3 && !strcmp(argv[1], "wipe")) ok = gsi_wipe(argv[2], error, sizeof error);
    else if (argc == 4 && !strcmp(argv[1], "root")) ok = gsi_root(argv[2], !strcmp(argv[3], "on"), error, sizeof error);
    else { fprintf(stderr, "usage: gsi install IMAGE PARTS OUT | update ROOT PARTS | fit ROOT | wipe ROOT | root ROOT on|off\n"); return 2; }
    if (!ok) fprintf(stderr, "gsi: %s\n", error);
    return !ok;
}
