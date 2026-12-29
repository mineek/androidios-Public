#include <dlfcn.h>
#include <stdio.h>
int main(int n, char **v) {
    int bad = 0;
    for (int i = 1; i < n; i++) {
        void *h = dlopen(v[i], RTLD_NOW); int (*f)(void) = h ? dlsym(h, "check") : 0; int r = f ? f() : -1;
        if (r) { bad++; printf("%s: %d %s\n", v[i], r, h ? "" : dlerror()); } else printf("%s: ok\n", v[i]);
    }
    return bad;
}
