#include "multi.hh"
#include "meter.hh"

#include "usb_audio.h"

#include "core/audio_format.h"
#include "flac_encoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>

#if defined(__ANDROID__)
#include <android/log.h>
#define MLOG(...) __android_log_print(ANDROID_LOG_INFO, "RecorderMulti", __VA_ARGS__)
#else
#define MLOG(...) (std::fprintf(stderr, "[multi] " __VA_ARGS__), std::fputc('\n', stderr))
#endif

namespace rec {
namespace {

constexpr int kFlacMaxChannels = 8;

int64_t nowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
}

std::string sanitize(const std::string& in) {
    std::string out;
    for (char c : in) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            out.push_back(c);
        else if (!out.empty() && out.back() != '_')
            out.push_back('_');
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out.empty() ? "device" : out;
}

std::string jsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\t': o += "\\t"; break;
        default:
            if ((unsigned char)c < 0x20) o += ' ';
            else o.push_back(c);
        }
    }
    return o;
}

// One output file: a contiguous run of at most 8 of the device's channels.
struct Track {
    int firstCh = 0;   // 0-based
    int numCh = 0;
    std::string path;
    std::unique_ptr<ae::FlacEncoder> enc;
    std::vector<uint8_t> slice;   // de-interleaved scratch when the device has >8 channels
};

struct Device {
    MultiDevice req;
    UsbAudioDriver usb;
    std::vector<Track> tracks;
    std::thread th;
    std::atomic<bool> run{false};
    std::atomic<bool> running{false};

    int rate = 0, ch = 0, bits = 0, sub = 0;
    std::atomic<int64_t> frames{0};
    PeakMeter meter;
    std::atomic<int64_t> lostBytes{0};
    std::atomic<int64_t> badPackets{0};
    int64_t startNs = 0;
    std::atomic<int64_t> endNs{0};

    mutable std::mutex errMu;
    std::string error;

    void setError(const std::string& e) {
        std::lock_guard<std::mutex> l(errMu);
        if (error.empty()) error = e;
    }
    std::string getError() const {
        std::lock_guard<std::mutex> l(errMu);
        return error;
    }
};

void captureLoop(Device* d) {
    std::vector<uint8_t> buf(32 * 1024);
    const int frameBytes = d->sub * d->ch;
    auto pump = [&](int n) -> bool {
        int frames = frameBytes > 0 ? n / frameBytes : 0;
        if (frames <= 0) return true;
        const int used = frames * frameBytes;
        d->meter.record(peakOf(buf.data(), used, d->sub));
        for (Track& t : d->tracks) {
            const uint8_t* src = buf.data();
            int len = used;
            if (t.numCh != d->ch) {
                const int tb = t.numCh * d->sub;
                t.slice.resize((size_t)frames * tb);
                for (int f = 0; f < frames; ++f)
                    std::memcpy(t.slice.data() + (size_t)f * tb,
                                buf.data() + (size_t)f * frameBytes + (size_t)t.firstCh * d->sub,
                                (size_t)tb);
                src = t.slice.data();
                len = frames * tb;
            }
            if (!t.enc->encode(src, len)) return false;
        }
        d->frames.fetch_add(frames, std::memory_order_relaxed);
        return true;
    };
    auto stats = [&]() {
        auto cs = d->usb.captureStats();
        d->lostBytes.store(cs.overrunBytes, std::memory_order_relaxed);
        d->badPackets.store(cs.badPackets, std::memory_order_relaxed);
    };

    while (d->run.load(std::memory_order_relaxed)) {
        int n = d->usb.readCapture(buf.data(), (int)buf.size());
        stats();
        if (n < 0) {
            d->setError("capture stopped: the device went away");
            break;
        }
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        if (!pump(n)) {
            d->setError("could not write the FLAC file");
            break;
        }
    }
    // Drain what the device already delivered, so the end stamp and the frame
    // count describe the same instant for every device.
    for (;;) {
        int n = d->usb.readCapture(buf.data(), (int)buf.size());
        if (n <= 0 || !pump(n)) break;
    }
    stats();
    d->endNs.store(nowNs());
    d->running.store(false);
}

}  // namespace

CaptureFormat bestOf(const std::vector<int>& t) {
    std::vector<CaptureFormat> all;
    for (size_t i = 0; i + 2 < t.size(); i += 3) all.push_back({t[i], t[i + 1], t[i + 2]});
    if (all.empty()) return {};
    std::sort(all.begin(), all.end(), [](const CaptureFormat& a, const CaptureFormat& b) {
        if (a.rate != b.rate) return a.rate > b.rate;
        if (a.bits != b.bits) return a.bits > b.bits;
        return a.channels > b.channels;
    });
    CaptureFormat best{all.front().rate, 0, all.front().bits};
    for (const auto& f : all) {
        if (f.rate != best.rate || f.bits != best.bits) continue;
        if (f.channels == 2) return f;
        if (f.channels <= kFlacMaxChannels && f.channels > best.channels) best.channels = f.channels;
    }
    if (best.channels == 0) best.channels = all.front().channels;
    return best;
}

struct MultiSession::Impl {
    std::vector<std::unique_ptr<Device>> devices;
    std::string session;
    std::string sidecar;
    std::vector<std::string> files;
    bool active = false;
    mutable std::mutex mu;
};

MultiSession::MultiSession() : impl_(new Impl) {}
MultiSession::~MultiSession() { stop(); }

std::string MultiSession::channelLabel(int ch, int total) {
    if (total == 1) return "Mono";
    if (total == 2) return ch == 1 ? "Left" : "Right";
    return "Input " + std::to_string(ch);
}

bool MultiSession::start(const std::string& dir, const std::vector<MultiDevice>& reqs,
                         const std::string& sessionName) {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (impl_->active) return false;
    impl_->devices.clear();
    impl_->files.clear();

    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char sid[48];
    std::strftime(sid, sizeof sid, "session-%Y%m%d-%H%M%S", &tm);
    // A caller that records many short takes (Clipforge) names the session itself, so two takes
    // started in the same second cannot share a file name.
    impl_->session = sessionName.empty() ? std::string(sid) : sanitize(sessionName);
    impl_->sidecar = dir + "/" + impl_->session + ".json";

    int started = 0;
    int index = 0;
    std::vector<std::pair<Device*, int>> armed;
    for (const MultiDevice& r : reqs) {
        ++index;
        auto d = std::make_unique<Device>();
        d->req = r;
        Device* dp = d.get();
        impl_->devices.push_back(std::move(d));

        bool opened = r.fd >= 0 ? dp->usb.open(r.fd) : dp->usb.open(r.bus, r.address);
        if (!opened) { dp->setError("could not open the USB device"); continue; }
        if (!dp->usb.parseDescriptors()) { dp->setError("could not read the device descriptors"); continue; }
        MultiDevice want = r;
        if (want.rate <= 0) {
            CaptureFormat b = bestOf(dp->usb.getCaptureFormatTuples());
            want.rate = b.rate;
            want.channels = b.channels;
            want.bits = b.bits;
            dp->req.rate = b.rate;
            dp->req.channels = b.channels;
            dp->req.bits = b.bits;
        }
        if (!dp->usb.configureCapture(want.rate, want.channels, want.bits)) {
            dp->setError("the device offers no such capture format");
            continue;
        }
        dp->rate = dp->usb.getConfiguredCaptureRate();
        dp->ch = dp->usb.getConfiguredCaptureChannels();
        dp->bits = dp->usb.getConfiguredCaptureBitDepth();
        dp->sub = dp->usb.getConfiguredCaptureSubslotSize();
        if (dp->sub <= 0) dp->sub = (dp->bits + 7) / 8;

        // One file per run of up to 8 channels (FLAC's limit).
        const std::string base = dir + "/" + impl_->session + "-" + std::to_string(index) + "-" +
                                 sanitize(r.label);
        for (int first = 0; first < dp->ch; first += kFlacMaxChannels) {
            Track t;
            t.firstCh = first;
            t.numCh = std::min(kFlacMaxChannels, dp->ch - first);
            t.path = base + (dp->ch > kFlacMaxChannels
                                     ? "-ch" + std::to_string(first + 1) + "-" +
                                               std::to_string(first + t.numCh)
                                     : std::string()) + ".flac";
            dp->tracks.push_back(std::move(t));
        }
        bool fileOk = true;
        for (Track& t : dp->tracks) {
            int fd = ::open(t.path.c_str(), O_CREAT | O_EXCL | O_RDWR, 0644);
            if (fd < 0) { fileOk = false; break; }
            t.enc.reset(new ae::FlacEncoder());
            std::vector<std::pair<std::string, std::string>> tags = {
                {"SESSION_ID", impl_->session},
                {"DEVICE", r.label},
                {"DEVICE_SERIAL", r.serial},
                {"USB_PORT", r.port},
                {"SAMPLE_RATE", std::to_string(dp->rate)},
                {"BIT_DEPTH", std::to_string(dp->bits)},
                {"DEVICE_CHANNELS", std::to_string(dp->ch)},
                {"CLOCK", "CLOCK_MONOTONIC"},
            };
            for (int k = 0; k < t.numCh; ++k)
                tags.push_back({"CHANNEL_" + std::to_string(t.firstCh + k + 1),
                                channelLabel(t.firstCh + k + 1, dp->ch)});
            if (t.numCh == 2) tags.push_back({"WAVEFORMATEXTENSIBLE_CHANNEL_MASK", "0x3"});
            else if (t.numCh == 1) tags.push_back({"WAVEFORMATEXTENSIBLE_CHANNEL_MASK", "0x4"});
            t.enc->setTags(std::move(tags));
            ae::AudioFormat fmt;
            fmt.sampleRate = dp->rate;
            fmt.channels = t.numCh;
            fmt.bitDepth = dp->bits;
            fmt.subslotBytes = dp->sub;
            bool ok = t.enc->open(fd, fmt);
            ::close(fd);
            if (!ok) { fileOk = false; break; }
        }
        if (!fileOk) {
            dp->setError("could not create the FLAC file (it may already exist: files are never overwritten)");
            for (Track& t : dp->tracks) {
                t.enc.reset();
                std::remove(t.path.c_str());
            }
            dp->tracks.clear();
            continue;
        }
        armed.emplace_back(dp, index);
    }

    // Phase 2: every device is open, configured and has its file. Start them back to back so the
    // devices begin within microseconds of each other, not a device-open apart. Each device's own
    // start stamp is still recorded; this only keeps the offsets small for the aligner.
    for (auto& [dp, idx] : armed) {
        if (!dp->usb.startCapture()) {
            dp->setError("the device would not start capturing");
            for (Track& t : dp->tracks) {
                t.enc.reset();
                std::remove(t.path.c_str());
            }
            dp->tracks.clear();
            dp->usb.close();
            continue;
        }
        dp->startNs = nowNs();
        dp->run.store(true);
        dp->running.store(true);
        dp->th = std::thread(captureLoop, dp);
        ++started;
        MLOG("device %d: %d Hz / %d-bit / %d ch", idx, dp->rate, dp->bits, dp->ch);
    }
    impl_->active = started > 0;
    return impl_->active;
}

std::vector<std::string> MultiSession::stop() {
    std::lock_guard<std::mutex> lock(impl_->mu);
    if (!impl_->active) return {};

    // Signal everyone first, then join, so the end stamps land close together.
    for (auto& d : impl_->devices) d->run.store(false);
    for (auto& d : impl_->devices)
        if (d->th.joinable()) d->th.join();
    for (auto& d : impl_->devices) {
        if (d->tracks.empty()) continue;
        d->usb.stopCapture();
        const int64_t frames = d->frames.load();
        const int64_t endNs = d->endNs.load();
        double driftPpm = 0.0;
        if (frames > 0 && d->rate > 0 && endNs > d->startNs) {
            const double wall = (double)(endNs - d->startNs) * 1e-9;
            driftPpm = ((double)frames / (double)d->rate - wall) / wall * 1e6;
        }
        for (Track& t : d->tracks) {
            t.enc->close();
            if (frames == 0) {
                std::remove(t.path.c_str());
                continue;
            }
            char ppm[32];
            std::snprintf(ppm, sizeof ppm, "%.2f", driftPpm);
            ae::FlacEncoder::appendTags(
                    t.path,
                    {{"START_TIME_NS", std::to_string(d->startNs)},
                     {"END_TIME_NS", std::to_string(endNs)},
                     {"FRAMES", std::to_string(frames)},
                     {"DRIFT_PPM", ppm},
                     {"LOST_BYTES", std::to_string(d->lostBytes.load())},
                     {"BAD_PACKETS", std::to_string(d->badPackets.load())},
                     {"BIT_EXACT", d->lostBytes.load() == 0 && d->badPackets.load() == 0
                                           ? "yes" : "no"}});
            impl_->files.push_back(t.path);
        }
        d->usb.close();
    }

    // Sidecar: everything a mixdown needs to align the files without touching them.
    if (FILE* f = std::fopen(impl_->sidecar.c_str(), "w")) {
        std::fprintf(f, "{\n  \"session\": \"%s\",\n  \"clock\": \"CLOCK_MONOTONIC\",\n  \"devices\": [\n",
                     jsonEscape(impl_->session).c_str());
        bool firstDev = true;
        for (auto& dv : impl_->devices) {
            Device& d = *dv;
            const int64_t frames = d.frames.load();
            double driftPpm = 0.0;
            const int64_t endNs = d.endNs.load();
            if (frames > 0 && d.rate > 0 && endNs > d.startNs) {
                const double wall = (double)(endNs - d.startNs) * 1e-9;
                const double audio = (double)frames / (double)d.rate;
                driftPpm = (audio - wall) / wall * 1e6;
            }
            std::fprintf(f, "%s    {\n      \"label\": \"%s\",\n      \"serial\": \"%s\",\n"
                            "      \"port\": \"%s\",\n      \"rate\": %d,\n      \"bits\": %d,\n"
                            "      \"channels\": %d,\n      \"start_ns\": %lld,\n"
                            "      \"end_ns\": %lld,\n      \"frames\": %lld,\n"
                            "      \"drift_ppm\": %.2f,\n      \"lost_bytes\": %lld,\n"
                            "      \"bad_packets\": %lld,\n      \"error\": \"%s\",\n"
                            "      \"files\": [",
                         firstDev ? "" : ",\n", jsonEscape(d.req.label).c_str(),
                         jsonEscape(d.req.serial).c_str(), jsonEscape(d.req.port).c_str(), d.rate,
                         d.bits, d.ch, (long long)d.startNs, (long long)endNs, (long long)frames,
                         driftPpm, (long long)d.lostBytes.load(), (long long)d.badPackets.load(),
                         jsonEscape(d.getError()).c_str());
            bool firstFile = true;
            for (Track& t : d.tracks) {
                std::fprintf(f, "%s{\"path\": \"%s\", \"first_channel\": %d, \"channels\": %d}",
                             firstFile ? "" : ", ", jsonEscape(t.path).c_str(), t.firstCh + 1,
                             t.numCh);
                firstFile = false;
            }
            std::fprintf(f, "]\n    }");
            firstDev = false;
        }
        std::fprintf(f, "\n  ]\n}\n");
        std::fclose(f);
        impl_->files.push_back(impl_->sidecar);
    }
    impl_->active = false;
    return impl_->files;
}

bool MultiSession::running() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->active;
}

std::vector<MultiStatus> MultiSession::status() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    std::vector<MultiStatus> out;
    for (auto& dv : impl_->devices) {
        const Device& d = *dv;
        MultiStatus s;
        s.label = d.req.label;
        s.running = d.running.load();
        s.rate = d.rate;
        s.channels = d.ch;
        s.bits = d.bits;
        s.formatDiffers = d.rate > 0 && (d.rate != d.req.rate || d.ch != d.req.channels ||
                                         d.bits != d.req.bits);
        s.frames = d.frames.load();
        s.peak = const_cast<Device&>(d).meter.take();
        s.lostBytes = d.lostBytes.load();
        s.badPackets = d.badPackets.load();
        s.error = d.getError();
        out.push_back(std::move(s));
    }
    return out;
}

std::string MultiSession::sessionId() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->session;
}

std::string MultiSession::sidecarPath() const {
    std::lock_guard<std::mutex> lock(impl_->mu);
    return impl_->sidecar;
}

}  // namespace rec
