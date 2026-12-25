#include "app_main.hh"
#include "host.hh"
#include "plat.hh"
#include "recorder_view.hh"

#include <cstdio>
#include <cstring>
#include <memory>

// Linux entry. app_shell's Wayland bootstrap owns main(): it sets up the log
// file, signal handling and the crash handler, then calls this.
int app_shell_main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--help") == 0) {
            std::puts("audio_recorder: record from USB audio interfaces, bit-exact, to FLAC.\n"
                      "Recordings go to ~/Music/Recordings. No options.");
            return 0;
        }
    }
    RecorderView app;   // create() hands the host to plat:: and calls plat::bind()
    if (!app.create(make_host())) return 1;
    app.run();
    plat::setHost(nullptr);
    return 0;
}
