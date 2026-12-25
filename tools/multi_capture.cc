// Headless multi-interface capture: the same MultiSession the app and Clipforge
// use, driven from a terminal. Used to verify hardware (zero loss) without a GUI.
//   multi_capture list
//   multi_capture record <seconds> <outdir> [index ...]   (all devices if none)
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "multi.hh"
#include "usb_audio.h"

int main(int argc, char** argv) {
    auto devs = UsbAudioDriver::enumerateUsbAudioDevices(true);
    std::string cmd = argc > 1 ? argv[1] : "";
    if (cmd == "list") {
        for (size_t i = 0; i < devs.size(); ++i)
            std::printf("%zu  %04x:%04x  %s  bus %d addr %d  port %s  serial %s\n", i,
                        devs[i].vid, devs[i].pid, devs[i].name.c_str(), devs[i].bus,
                        devs[i].address, devs[i].port.c_str(), devs[i].serial.c_str());
        return 0;
    }
    if (cmd != "record" || argc < 4) {
        std::fprintf(stderr, "usage: %s list | record <seconds> <outdir> [index ...]\n", argv[0]);
        return 2;
    }
    const int secs = std::atoi(argv[2]);
    std::vector<rec::MultiDevice> sel;
    for (int a = 4; a < argc || (argc == 4 && sel.empty()); ++a) {
        if (argc == 4) {
            for (auto& d : devs) {
                rec::MultiDevice m;
                m.bus = d.bus; m.address = d.address; m.label = d.name; m.serial = d.serial; m.port = d.port;
                sel.push_back(m);
            }
            break;
        }
        size_t i = (size_t)std::atoi(argv[a]);
        if (i >= devs.size()) { std::fprintf(stderr, "no device %zu\n", i); return 2; }
        rec::MultiDevice m;
        m.bus = devs[i].bus; m.address = devs[i].address; m.label = devs[i].name;
        m.serial = devs[i].serial; m.port = devs[i].port;
        sel.push_back(m);
    }
    rec::MultiSession s;
    if (!s.start(argv[3], sel)) {
        for (auto& st : s.status()) std::fprintf(stderr, "%s: %s\n", st.label.c_str(), st.error.c_str());
        return 1;
    }
    std::this_thread::sleep_for(std::chrono::seconds(secs));
    auto st = s.status();
    auto files = s.stop();
    int bad = 0;
    for (auto& d : st) {
        std::printf("%s  %d Hz %d ch %d bit  frames %lld  lost %lld  bad %lld  %s\n", d.label.c_str(),
                    d.rate, d.channels, d.bits, (long long)d.frames, (long long)d.lostBytes,
                    (long long)d.badPackets, d.error.c_str());
        if (d.lostBytes || d.badPackets || !d.error.empty()) bad = 1;
    }
    for (auto& f : files) std::printf("file %s\n", f.c_str());
    std::printf("%s\n", bad ? "NOT bit-exact (loss or error)" : "loss counters zero");
    return bad;
}
