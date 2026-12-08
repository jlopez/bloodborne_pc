// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the build without online play (CMake BB_NET=OFF, the default on macOS). bbnet_glue.cpp's
// entry points do nothing here: no network or PSN library is registered, so the game's PSN and
// network imports resolve to the runtime's offline functions (runtime_services.c: signed out),
// as before online play existed.
#include <cstdio>

extern "C" void bbnet_configure(const char* app0, const char* serial, const char* title,
                                const char* app_ver) {
    (void)app0;
    (void)title;
    (void)app_ver;
    std::printf("Co-op: %s, online play not built (BB_NET=OFF)\n", serial ? serial : "?");
}

extern "C" void bbnet_initialize(void) {}

extern "C" void bbnet_register(void) {}
