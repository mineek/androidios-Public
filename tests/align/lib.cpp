// A library with everything that move_image() (tools/elfpack/align.h) has to follow.
#include <stdio.h>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>
struct Mine { int v; virtual ~Mine() {} virtual int f() { return v; } };
struct Child : Mine { int f() override { return v * 2; } };
struct Other { long x; };
thread_local int tls = 7; thread_local std::string ts = "tls";
int data[5000] = {1, 2, 3}; static int bss[100000]; const char *const names[] = {"a", "bb", "ccc", "dddd"};
int *inside = &data[4000]; int (*functions[])(const char *, ...) = {printf};
__attribute__((used, section(".text.zz"))) static const char padding[PAD + 4] = {1};
__attribute__((noinline)) int thrower(int k) {
    switch (k) {
        case 0: throw 5; case 1: throw std::runtime_error("one"); case 2: { Child c; c.v = 4; throw c; } case 3: throw Other{3};
        case 4: throw "text"; case 5: throw std::out_of_range("r"); case 6: return -6; case 7: throw 2.5;
    }
    return k;
}
extern "C" int check() {
    int bad = 0;
    for (int k = 0; k < 9; k++) {
        std::string got = "none";
        try {
            try { thrower(k); } catch (const std::out_of_range &) { got = "range"; } catch (Mine &m) { got = "mine" + std::to_string(m.f()); } catch (double d) { got = "double"; }
        } catch (int i) { got = "int"; } catch (const std::exception &e) { got = e.what(); } catch (const char *s) { got = s; } catch (...) { got = "any"; }
        static const char *const want[] = {"int", "one", "mine8", "any", "text", "range", "none", "double", "none"};
        if (got != want[k]) { printf("%d: %s, not %s\n", k, got.c_str(), want[k]); bad++; }
    }
    for (int i = 0; i < 100000; i++) if (bss[i]) bad++;
    data[4999] = 4;
    if (inside != data + 4000 || data[2] != 3 || tls != 7 || ts != "tls" || std::string(names[2]) != "ccc" || functions[0] != printf) bad++, printf("data\n");
    if (typeid(Child) == typeid(Mine)) bad++;
    std::vector<std::string> v; for (int i = 0; i < 1000; i++) v.push_back(std::to_string(i)); if (v[999] != "999") bad++;
    return bad;
}
