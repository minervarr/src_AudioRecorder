// plat:: for Linux. libusb enumeration and hotplug polling, ALSA/JACK inputs,
// and ~/Music/Recordings instead of MediaStore.
#include "plat.hh"
#include "recorder_ctl.hh"

#include "app_paths.hh"
#include "host.hh"
#include "usb_audio.h"

#if RECORDER_HAVE_ALSA
#include "alsa_source.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>

namespace {

Host* g_host = nullptr;
std::string g_opened;
std::thread g_poll;
std::atomic<bool> g_pollRun{false};

struct Seen {
    std::string name;
    bool announced = false;
};
std::vector<Seen> g_seen;

std::string devName(const UsbAudioDeviceInfo& d) {
    return std::to_string((int)d.bus) + ":" + std::to_string((int)d.address);
}

std::string home() {
    const char* h = std::getenv("HOME");
    return h && *h ? h : "/tmp";
}

std::string recordingsDir() {
    std::string base = home() + "/Music";
    ::mkdir(base.c_str(), 0755);
    base += "/Recordings";
    ::mkdir(base.c_str(), 0755);
    return base;
}

std::string basename(const std::string& p) {
    auto i = p.find_last_of('/');
    return i == std::string::npos ? p : p.substr(i + 1);
}

std::string stripFileScheme(const std::string& uri) {
    return uri.rfind("file://", 0) == 0 ? uri.substr(7) : uri;
}

bool copyFile(const std::string& from, const std::string& to) {
    int in = ::open(from.c_str(), O_RDONLY);
    if (in < 0) return false;
    int out = ::open(to.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (out < 0) { ::close(in); return false; }
    char buf[1 << 16];
    ssize_t n;
    bool ok = true;
    while ((n = ::read(in, buf, sizeof buf)) > 0)
        if (::write(out, buf, (size_t)n) != n) { ok = false; break; }
    ::close(in);
    ::close(out);
    return ok && n == 0;
}

}  // namespace

namespace plat {

void setHost(Host* host) { g_host = host; }

void bind() {
    // Linux has no hotplug broadcast we can use without a udev dependency, so
    // watch the bus: a changed set of audio devices wakes the view.
    if (g_pollRun.exchange(true)) return;
    g_poll = std::thread([] {
        std::string last;
        while (g_pollRun.load()) {
            std::string now;
            for (const auto& d : UsbAudioDriver::enumerateUsbAudioDevices(true))
                now += devName(d) + ";";
            if (now != last) {
                last = now;
                rec_ui::onUsbSignal();
                if (g_host) g_host->postAppEvent(1);
            }
            for (int i = 0; i < 20 && g_pollRun.load(); ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    });
}

bool hasRecordAudio() { return true; }
bool hasNotifications() { return true; }
void requestMissingPermissions() {}

std::vector<UsbDev> usbDevices() {
    std::vector<UsbDev> out;
    auto devs = UsbAudioDriver::enumerateUsbAudioDevices(true);
    std::vector<Seen> now;
    for (const auto& d : devs) {
        UsbDev u;
        u.name = devName(d);
        u.label = d.name;
        u.serial = d.serial;
        u.port = d.port;
        u.vendor = d.vid;
        u.product = d.pid;
        u.permission = true;   // access is the udev rule's business; open() reports it
        bool known = false;
        for (const auto& s : g_seen)
            if (s.name == u.name) known = true;
        u.fresh = !known;
        now.push_back({u.name, true});
        out.push_back(std::move(u));
    }
    g_seen = std::move(now);
    return out;
}

void requestUsbPermission(const std::string&) {}

int attachUsb(const std::string& deviceName) {
    auto colon = deviceName.find(':');
    if (colon == std::string::npos) return 1;
    int bus = std::atoi(deviceName.substr(0, colon).c_str());
    int addr = std::atoi(deviceName.substr(colon + 1).c_str());
    int rc = rec::openUsbBusAddr(bus, addr);
    if (rc == 0) g_opened = deviceName;
    return rc;
}

bool multiTarget(const UsbDev& dev, rec::MultiDevice& out) {
    auto colon = dev.name.find(':');
    if (colon == std::string::npos) return false;
    out.fd = -1;
    out.bus = (uint8_t)std::atoi(dev.name.substr(0, colon).c_str());
    out.address = (uint8_t)std::atoi(dev.name.substr(colon + 1).c_str());
    out.label = dev.label;
    out.serial = dev.serial;
    out.port = dev.port;
    return true;
}

void closeMulti() {}

void closeUsb() {
    if (rec::usbOpen()) rec::closeUsb();
    g_opened.clear();
}

std::string openedUsb() { return g_opened; }

std::vector<Input> secondaryInputs() {
    std::vector<Input> out;
#if RECORDER_HAVE_ALSA
    for (const auto& a : AlsaSource::enumerateCaptureDevices()) {
        Input in;
        in.key = "alsa:" + a.deviceId;
        in.label = a.name;
        in.detail = "ALSA " + a.deviceId + ", straight to the hardware";
        in.route.backend = rec::Backend::Alsa;
        in.route.device = a.deviceId;
        in.rates = {44100, 48000, 88200, 96000, 176400, 192000};
        in.bits = {16, 24, 32};
        in.channels = {1, 2};
        in.monitorable = true;
        out.push_back(std::move(in));
    }
#endif
    return out;
}

rec::Route fallbackOutput() {
    rec::Route r;
#if RECORDER_HAVE_ALSA
    r.backend = rec::Backend::Alsa;
    r.device = "default";
#endif
    return r;
}

std::string fallbackOutputLabel() { return "System output"; }
std::string plugHint() { return "Plug in a USB audio interface"; }

std::string cacheDir() {
    std::string d = app_paths::stateDir() + "tmp";
    ::mkdir(d.c_str(), 0755);
    return d;
}

void beginForeground(const std::string&) {}
void updateForeground(const std::string&) {}
void endForeground() {}

std::string publishRecording(const std::string& path) {
    std::string dst = recordingsDir() + "/" + basename(path);
    if (!copyFile(path, dst)) return {};
    return "file://" + dst;
}

std::vector<Recording> queryRecordings() {
    std::vector<Recording> out;
    std::string dir = recordingsDir();
    DIR* d = ::opendir(dir.c_str());
    if (!d) return out;
    while (dirent* e = ::readdir(d)) {
        std::string name = e->d_name;
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".flac") != 0) continue;
        std::string full = dir + "/" + name;
        struct stat st{};
        if (::stat(full.c_str(), &st) != 0) continue;
        Recording r;
        r.uri = "file://" + full;
        r.name = name;
        r.sizeBytes = st.st_size;
        int fd = ::open(full.c_str(), O_RDONLY);
        if (fd >= 0) {
            r.durationMs = rec::probeDurationMs(fd);
            ::close(fd);
        }
        out.push_back(std::move(r));
    }
    ::closedir(d);
    std::sort(out.begin(), out.end(),
              [](const Recording& a, const Recording& b) { return a.name > b.name; });
    return out;
}

int openUri(const std::string& uri) {
    return ::open(stripFileScheme(uri).c_str(), O_RDONLY);
}

}  // namespace plat
