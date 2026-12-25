#include "session.hh"
#include "meter.hh"
#include "multi.hh"

#include "usb_audio.h"

#if defined(__ANDROID__)
#include "aaudio_sink.h"
#include "aaudio_source.h"
#endif
#if RECORDER_HAVE_JACK
#include "jack_sink.h"
#include "jack_source.h"
#endif
#if RECORDER_HAVE_ALSA
#include "alsa_sink.h"
#include "alsa_source.h"
#endif

#if RECORDER_HAVE_FLAC
#include "flac_decoder.h"
#include "flac_encoder.h"
#endif

#if defined(__ANDROID__)
#include <android/log.h>
#else
#include <cstdio>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <mutex>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__ANDROID__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  "RecorderCore", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  "RecorderCore", __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "RecorderCore", __VA_ARGS__)
#else
// stderr, like the engine's own [AlsaSink]/[JackSink] lines: the desktop host
// points stdout and stderr at one log file when there is no terminal.
#define REC_LOG(level, ...) \
    do { std::fprintf(stderr, "[Recorder][" level "] " __VA_ARGS__); std::fputc('\n', stderr); } while (0)
#define LOGI(...) REC_LOG("INFO", __VA_ARGS__)
#define LOGW(...) REC_LOG("WARN", __VA_ARGS__)
#define LOGE(...) REC_LOG("ERROR", __VA_ARGS__)
#endif

namespace rec {
namespace {

constexpr double kDbFloor = -60.0;

float linearToGain(float linear) {
    if (linear <= 0.f) return 0.f;
    if (linear > 1.f) linear = 1.f;
    double db = kDbFloor * (1.0 - std::cbrt((double)linear));
    return (float)std::pow(10.0, db / 20.0);
}

int pickMonitorChannels(const std::vector<int>& outCh, int inCh) {
    if (outCh.empty()) return inCh;
    int best = 0;
    for (int c : outCh) {
        if (c == inCh) return c;
        if (c > inCh && (best == 0 || c < best)) best = c;
    }
    return best;
}

std::vector<int> sortedUnique(std::vector<int> v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

// Left-aligned subslot little-endian -> full-scale int32 (MSB at bit 31).
void unpackToInt32(const uint8_t* in, int samples, int subslot, int32_t* out) {
    int shift = (4 - subslot) * 8;
    if (shift < 0) shift = 0;
    for (int i = 0; i < samples; ++i) {
        uint32_t v = 0;
        for (int b = 0; b < subslot && b < 4; ++b)
            v |= (uint32_t)in[i * subslot + b] << (8 * b);
        if (shift) v <<= shift;
        out[i] = (int32_t)v;
    }
}

void expandChannels(const uint8_t* in, int frames, int inCh, int outCh, int sub,
                    std::vector<uint8_t>& out) {
    if (outCh <= inCh) {
        out.assign(in, in + (size_t)frames * inCh * sub);
        return;
    }
    out.resize((size_t)frames * outCh * sub);
    for (int f = 0; f < frames; ++f) {
        const uint8_t* src = in + (size_t)f * inCh * sub;
        uint8_t* dst = out.data() + (size_t)f * outCh * sub;
        std::memcpy(dst, src, (size_t)inCh * sub);
        for (int c = inCh; c < outCh; ++c)
            std::memcpy(dst + (size_t)c * sub, src, (size_t)sub);
    }
}

struct WavPcm {
    int rate = 0, channels = 0, bits = 0, subslot = 0;
    int64_t dataBytes = 0;
    int64_t dataOff = 0;
    int fd = -1;
};

bool parseWav(int fd, WavPcm& w) {
    uint8_t hdr[12];
    if (pread(fd, hdr, 12, 0) != 12) return false;
    if (std::memcmp(hdr, "RIFF", 4) || std::memcmp(hdr + 8, "WAVE", 4)) return false;
    off_t pos = 12;
    bool gotFmt = false, gotData = false;
    while (pos < 1024 * 1024) {
        uint8_t chunk[8];
        if (pread(fd, chunk, 8, pos) != 8) break;
        uint32_t sz = (uint32_t)chunk[4] | ((uint32_t)chunk[5] << 8) |
                      ((uint32_t)chunk[6] << 16) | ((uint32_t)chunk[7] << 24);
        pos += 8;
        if (std::memcmp(chunk, "fmt ", 4) == 0 && sz >= 16) {
            uint8_t fmt[16];
            if (pread(fd, fmt, 16, pos) != 16) return false;
            int audioFmt = fmt[0] | (fmt[1] << 8);
            if (audioFmt != 1) return false;
            w.channels = fmt[2] | (fmt[3] << 8);
            w.rate = fmt[4] | (fmt[5] << 8) | (fmt[6] << 16) | (fmt[7] << 24);
            int block = fmt[12] | (fmt[13] << 8);
            w.bits = fmt[14] | (fmt[15] << 8);
            w.subslot = w.channels > 0 ? block / w.channels : 0;
            gotFmt = w.rate > 0 && w.channels > 0 && w.subslot > 0;
        } else if (std::memcmp(chunk, "data", 4) == 0) {
            w.dataOff = pos;
            w.dataBytes = sz;
            gotData = true;
            break;
        }
        pos += sz + (sz & 1);
    }
    w.fd = fd;
    return gotFmt && gotData;
}


// ── PCM conversion for the non-USB paths ─────────────────────────────────────
//
// Integer samples are LEFT-aligned in their subslot (the UAC convention, and
// what every decoder here emits for 16/24-bit), so loading one is "put its
// bytes at the top of an int32". Float32 (JACK) is scaled by 2^31. Storing
// rounds to the target width. A sample whose dropped bits are already zero,
// such as same format in and out at unity gain, comes back unchanged.
struct Pcm {
    int sub = 2;
    bool isFloat = false;
};

inline int32_t loadSample(const uint8_t* p, const Pcm& f) {
    if (f.isFloat) {
        float x;
        std::memcpy(&x, p, 4);
        double d = (double)x * 2147483648.0;
        if (d >= 2147483647.0) return INT32_MAX;
        if (d <= -2147483648.0) return INT32_MIN;
        return (int32_t)std::lrint(d);
    }
    uint32_t v = 0;
    for (int b = 0; b < f.sub; ++b) v |= (uint32_t)p[b] << (8 * b);
    return (int32_t)(v << (32 - 8 * f.sub));
}

inline void storeSample(uint8_t* p, int64_t v, const Pcm& f) {
    if (v > INT32_MAX) v = INT32_MAX;
    if (v < INT32_MIN) v = INT32_MIN;
    if (f.isFloat) {
        float x = (float)((double)v / 2147483648.0);
        std::memcpy(p, &x, 4);
        return;
    }
    int drop = 32 - 8 * f.sub;
    if (drop > 0) {
        v += (int64_t)1 << (drop - 1);
        if (v > INT32_MAX) v = INT32_MAX;
    }
    uint32_t u = (uint32_t)(int32_t)v >> drop;
    for (int b = 0; b < f.sub; ++b) p[b] = (uint8_t)(u >> (8 * b));
}

// Interleaved `frames` of `inCh` channels -> `outCh` channels in `to`. Extra
// output channels repeat input channel 0 (a mono mic on both ears); surplus
// input channels are dropped.
void convertPcm(const uint8_t* in, int frames, int inCh, const Pcm& from, int outCh,
                const Pcm& to, float gain, std::vector<uint8_t>& out) {
    out.resize((size_t)frames * outCh * to.sub);
    const bool unity = gain >= 0.9999f;
    for (int f = 0; f < frames; ++f) {
        const uint8_t* src = in + (size_t)f * inCh * from.sub;
        uint8_t* dst = out.data() + (size_t)f * outCh * to.sub;
        for (int c = 0; c < outCh; ++c) {
            int sc = c < inCh ? c : 0;
            int64_t v = loadSample(src + (size_t)sc * from.sub, from);
            if (!unity) v = (int64_t)std::llround((double)v * gain);
            storeSample(dst + (size_t)c * to.sub, v, to);
        }
    }
}

// Writes all of `len` to a sink that may take less than asked (JACK's ring)
// or block (ALSA, AAudio). Gives up if the sink errors or `run` drops.
void writeAll(ae::AudioSink& sink, const uint8_t* data, int len,
              const std::atomic<bool>& run) {
    int off = 0;
    int idle = 0;
    while (off < len && run.load(std::memory_order_relaxed)) {
        int n = sink.write(data + off, len - off);
        if (n < 0) return;
        if (n == 0) {
            if (++idle > 2000) return;  // ~4 s with nothing accepted: sink is dead
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        idle = 0;
        off += n;
    }
}

std::string g_lastError;

// One secondary source, opened and ready to configure(). nullptr when that
// backend is not compiled in or refused to open.
std::unique_ptr<ae::AudioSource> makeSource(const Route& r) {
    switch (r.backend) {
#if defined(__ANDROID__)
    case Backend::Phone:
        return std::unique_ptr<ae::AudioSource>(new ae::AAudioSource());
#endif
#if RECORDER_HAVE_JACK
    case Backend::Jack: {
        std::unique_ptr<JackSource> j(new JackSource());
        if (!j->open("audio_recorder_in")) {
            g_lastError = "JACK server is not running";
            return nullptr;
        }
        return std::unique_ptr<ae::AudioSource>(j.release());
    }
#endif
#if RECORDER_HAVE_ALSA
    case Backend::Alsa: {
        std::unique_ptr<AlsaSource> a(new AlsaSource());
        if (!a->open(r.device.empty() ? std::string("default") : r.device)) {
            g_lastError = "ALSA device " + r.device + " is busy or missing";
            return nullptr;
        }
        return std::unique_ptr<ae::AudioSource>(a.release());
    }
#endif
    default:
        g_lastError = std::string(backendName(r.backend)) + " input is not available here";
        return nullptr;
    }
}

std::unique_ptr<ae::AudioSink> makeSink(const Route& r) {
    switch (r.backend) {
#if defined(__ANDROID__)
    case Backend::Phone:
        return std::unique_ptr<ae::AudioSink>(new ae::AAudioSink());
#endif
#if RECORDER_HAVE_JACK
    case Backend::Jack: {
        std::unique_ptr<JackSink> j(new JackSink());
        if (!j->open("audio_recorder_out")) {
            g_lastError = "JACK server is not running";
            return nullptr;
        }
        return std::unique_ptr<ae::AudioSink>(j.release());
    }
#endif
#if RECORDER_HAVE_ALSA
    case Backend::Alsa: {
        std::unique_ptr<AlsaSink> a(new AlsaSink());
        if (!a->open(r.device.empty() ? std::string("default") : r.device)) {
            g_lastError = "ALSA output " + r.device + " is busy or missing";
            return nullptr;
        }
        return std::unique_ptr<ae::AudioSink>(a.release());
    }
#endif
    default:
        g_lastError = std::string(backendName(r.backend)) + " output is not available here";
        return nullptr;
    }
}

struct Session {
    std::mutex mu;
    UsbAudioDriver usb;
    bool usb_open = false;
    int latency = UsbAudioDriver::PROFILE_STABLE;

    std::atomic<bool> rec_run{false};
    std::thread rec_thread;
#if RECORDER_HAVE_FLAC
    std::unique_ptr<ae::FlacEncoder> flac;
#endif
    std::string rec_path;
    int inRate = 0, inCh = 0, inBits = 0, inSub = 0;
    int outRate = 0, outCh = 0, outBits = 0, outSub = 0;
    bool mon_active = false;
    bool mon_mismatch = false;
    std::atomic<int64_t> frames{0};
    PeakMeter meter;
    std::atomic<int64_t> lost_bytes{0};
    std::atomic<int64_t> bad_packets{0};
    int reqRate = 0, reqCh = 0, reqBits = 0;
    bool usb_in = true;           // recording from the USB device
    bool in_float = false;        // source delivers float32; stored as 24-bit
    Pcm src_pcm;                  // what the source hands read()
    int src_ch = 0;
    float mon_volume = 1.f;
    std::unique_ptr<ae::AudioSource> mic;
    std::unique_ptr<ae::AudioSink> mon_sink;   // monitor for non-USB inputs
    Pcm mon_pcm;

    std::atomic<bool> play_run{false};
    std::atomic<bool> play_pause{false};
    std::atomic<bool> play_done{false};
    std::thread play_thread;
    int64_t play_pos_frames = 0;
    int64_t play_total_frames = 0;
    int play_rate = 0;
    int play_bits = 0;
    bool play_usb = false;
    Backend play_out = Backend::Usb;
    float play_volume = 1.f;
    std::unique_ptr<ae::AudioSink> speaker;
    Pcm speaker_pcm;
    std::atomic<int64_t> seek_ms{-1};
};

Session& S() {
    static Session s;
    return s;
}

void applyUsbGain(UsbAudioDriver& usb, float linear) {
    usb.setSoftwareGain(linearToGain(linear));
}

void feedMonitor(Session& s, const uint8_t* data, int bytes) {
    if (!s.mon_active || s.inSub <= 0 || s.inCh <= 0) return;
    int frame = s.inSub * s.inCh;
    if (frame <= 0) return;
    int frames = bytes / frame;
    if (frames <= 0) return;
    std::vector<uint8_t> expanded;
    const uint8_t* src = data;
    int srcSamples = frames * s.inCh;
    if (s.outCh != s.inCh) {
        expandChannels(data, frames, s.inCh, s.outCh, s.inSub, expanded);
        src = expanded.data();
        srcSamples = frames * s.outCh;
    }
    float gain = linearToGain(s.mon_volume);
    if (gain >= 0.9999f && s.outSub == s.inSub) {
        s.usb.write(src, srcSamples * s.inSub);
        return;
    }
    std::vector<int32_t> i32((size_t)srcSamples);
    unpackToInt32(src, srcSamples, s.inSub, i32.data());
    s.usb.writeInt32(i32.data(), srcSamples);
}

// Monitor for a non-USB input: the stored PCM, converted to whatever the
// monitor sink accepted, at the monitor volume.
void feedSinkMonitor(Session& s, const uint8_t* data, int bytes) {
    if (!s.mon_active || !s.mon_sink) return;
    int frame = s.inSub * s.inCh;
    int frames = frame > 0 ? bytes / frame : 0;
    if (frames <= 0) return;
    std::vector<uint8_t> out;
    Pcm stored{s.inSub, false};
    convertPcm(data, frames, s.inCh, stored, s.outCh, s.mon_pcm,
               linearToGain(s.mon_volume), out);
    // Never block the capture thread on the monitor: a full ring drops the
    // rest of this chunk instead of stalling the recording.
    s.mon_sink->write(out.data(), (int)out.size());
}

void recordLoop(Session* s) {
    std::vector<uint8_t> buf(16 * 1024);
    std::vector<uint8_t> conv;
    while (s->rec_run.load(std::memory_order_relaxed)) {
        int n = 0;
        if (!s->usb_in && s->mic) n = s->mic->read(buf.data(), (int)buf.size());
        else n = s->usb.readCapture(buf.data(), (int)buf.size());
        if (s->usb_in) {
            auto cs = s->usb.captureStats();
            s->lost_bytes.store(cs.overrunBytes, std::memory_order_relaxed);
            s->bad_packets.store(cs.badPackets, std::memory_order_relaxed);
        }
        if (n < 0) break;
        if (n == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        const uint8_t* pcm = buf.data();
        if (s->in_float) {
            // JACK hands float32; FLAC stores integers. 24-bit, rounded.
            int srcFrame = 4 * s->src_ch;
            int frames = srcFrame > 0 ? n / srcFrame : 0;
            if (frames <= 0) continue;
            convertPcm(buf.data(), frames, s->src_ch, s->src_pcm, s->inCh,
                       Pcm{s->inSub, false}, 1.f, conv);
            pcm = conv.data();
            n = (int)conv.size();
        }
        int frame = s->inSub * s->inCh;
        if (frame > 0) n = (n / frame) * frame;
        if (n <= 0) continue;
        s->meter.record(peakOf(pcm, n, s->inSub));
#if RECORDER_HAVE_FLAC
        if (s->flac && s->flac->encode(pcm, n))
            s->frames.fetch_add(n / frame, std::memory_order_relaxed);
        else
            break;
#else
        (void)n;
        (void)pcm;
        break;
#endif
        if (s->usb_in) feedMonitor(*s, pcm, n);
        else feedSinkMonitor(*s, pcm, n);
    }
}

bool armUsb(Session& s, int rate, int channels, int bits, bool monitor) {
    s.usb.setLatencyProfile(s.latency);
    s.lost_bytes.store(0);
    s.bad_packets.store(0);
    s.reqRate = rate;
    s.reqCh = channels;
    s.reqBits = bits;
    if (!s.usb.configureCapture(rate, channels, bits)) return false;
    s.inRate = s.usb.getConfiguredCaptureRate();
    s.inCh = s.usb.getConfiguredCaptureChannels();
    s.inBits = s.usb.getConfiguredCaptureBitDepth();
    s.inSub = s.usb.getConfiguredCaptureSubslotSize();
    if (s.inSub <= 0) s.inSub = (s.inBits + 7) / 8;
    s.outRate = s.outCh = s.outBits = s.outSub = 0;
    s.mon_active = false;
    s.mon_mismatch = false;
    if (monitor) {
        int mch = pickMonitorChannels(s.usb.getOutputChannelCounts(), s.inCh);
        if (mch > 0 && s.usb.configure(s.inRate, mch, s.inBits) && s.usb.start()) {
            s.outRate = s.usb.getConfiguredRate();
            s.outCh = s.usb.getConfiguredChannels();
            s.outBits = s.usb.getConfiguredBitDepth();
            s.outSub = s.usb.getConfiguredSubslotSize();
            if (s.outRate != s.inRate) {
                s.usb.stop();
                s.mon_mismatch = true;
                LOGW("monitor rate mismatch %d vs %d", s.outRate, s.inRate);
            } else {
                applyUsbGain(s.usb, s.mon_volume);
                s.mon_active = true;
            }
        } else {
            LOGW("monitor output failed");
        }
    }
    if (!s.usb.startCapture()) return false;
    return true;
}

void disarmUsb(Session& s) {
    s.mon_active = false;
    s.usb.stopCapture();
    s.usb.stop();
}

void releaseMonitorSink(Session& s) {
    if (s.mon_sink) {
        s.mon_sink->stop();
        s.mon_sink.reset();
    }
    s.mon_active = false;
}

// Opens the monitor for a non-USB input. It stays off rather than resampling
// when the sink runs at another rate: the monitor never alters what it plays.
void armSinkMonitor(Session& s, const Route& out) {
    s.outRate = s.outCh = s.outBits = s.outSub = 0;
    s.mon_active = false;
    s.mon_mismatch = false;
    s.mon_sink = makeSink(out);
    if (!s.mon_sink) {
        LOGW("monitor output unavailable");
        return;
    }
    ae::AudioFormat fmt;
    fmt.sampleRate = s.inRate;
    fmt.channels = s.inCh < 2 ? 2 : s.inCh;
    fmt.bitDepth = s.inBits;
    fmt.subslotBytes = s.inSub;
    if (!s.mon_sink->configure(fmt) || !s.mon_sink->start()) {
        LOGW("monitor sink refused %d Hz / %d ch", fmt.sampleRate, fmt.channels);
        releaseMonitorSink(s);
        return;
    }
    ae::AudioFormat g = s.mon_sink->activeFormat();
    if (g.sampleRate != s.inRate) {
        LOGW("monitor rate mismatch %d vs %d", g.sampleRate, s.inRate);
        releaseMonitorSink(s);
        s.mon_mismatch = true;
        return;
    }
    s.outRate = g.sampleRate;
    s.outCh = g.channels > 0 ? g.channels : fmt.channels;
    s.outBits = g.bitDepth;
    s.outSub = g.subslotBytes > 0 ? g.subslotBytes : 4;
    s.mon_pcm = Pcm{s.outSub, g.isFloat};
    s.mon_active = true;
}

bool armSource(Session& s, const Route& in, int rate, int channels, int bits,
               bool monitor, const Route& monitorOut) {
    s.mic = makeSource(in);
    if (!s.mic) return false;
    ae::AudioFormat fmt;
    fmt.sampleRate = rate;
    fmt.channels = channels;
    fmt.bitDepth = in.backend == Backend::Phone ? 16 : bits;
    fmt.subslotBytes = fmt.bitDepth <= 16 ? 2 : (fmt.bitDepth <= 24 ? 3 : 4);
    if (!s.mic->configure(fmt) || !s.mic->start()) {
        if (g_lastError.empty())
            g_lastError = std::string(backendName(in.backend)) + " refused the format";
        s.mic.reset();
        return false;
    }
    ae::AudioFormat g = s.mic->activeFormat();
    s.inRate = g.sampleRate > 0 ? g.sampleRate : rate;
    s.inCh = g.channels > 0 ? g.channels : channels;
    s.src_ch = s.inCh;
    s.in_float = g.isFloat;
    if (g.isFloat) {
        s.src_pcm = Pcm{4, true};
        s.inBits = 24;
        s.inSub = 3;
    } else {
        s.inSub = g.subslotBytes > 0 ? g.subslotBytes : (fmt.bitDepth + 7) / 8;
        s.inBits = g.bitDepth > 0 ? g.bitDepth : s.inSub * 8;
        s.src_pcm = Pcm{s.inSub, false};
    }
    s.outRate = s.outCh = s.outBits = s.outSub = 0;
    s.mon_active = false;
    s.mon_mismatch = false;
    if (monitor) armSinkMonitor(s, monitorOut);
    return true;
}

void releaseSource(Session& s) {
    if (s.mic) {
        s.mic->stop();
        s.mic.reset();
    }
    releaseMonitorSink(s);
    s.in_float = false;
}

void joinRecord(Session& s) {
    s.rec_run.store(false, std::memory_order_relaxed);
    if (!s.usb_in && s.mic) s.mic->stop();
    else s.usb.stopCapture();
    if (s.rec_thread.joinable()) s.rec_thread.join();
    if (!s.usb_in) releaseSource(s);
    else disarmUsb(s);
}

bool openFlac(Session& s, const std::string& path) {
#if RECORDER_HAVE_FLAC
    int fd = ::open(path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) return false;
    s.flac.reset(new ae::FlacEncoder());
    ae::AudioFormat fmt;
    fmt.sampleRate = s.inRate;
    fmt.channels = s.inCh;
    fmt.bitDepth = s.inBits > 0 ? s.inBits : s.inSub * 8;
    fmt.subslotBytes = s.inSub > 0 ? s.inSub : (fmt.bitDepth + 7) / 8;
    if (!s.flac->open(fd, fmt)) {
        s.flac.reset();
        ::close(fd);
        std::remove(path.c_str());
        return false;
    }
    ::close(fd);
    s.rec_path = path;
    return true;
#else
    (void)s;
    (void)path;
    return false;
#endif
}

void sealFlac(Session& s) {
#if RECORDER_HAVE_FLAC
    if (s.flac) {
        s.flac->close();
        s.flac.reset();
    }
#endif
    if (s.frames.load() == 0 && !s.rec_path.empty()) std::remove(s.rec_path.c_str());
    s.rec_path.clear();
}

void scalePcm(uint8_t* data, int bytes, int subslot, float gain) {
    if (gain >= 0.9999f || subslot <= 0) return;
    int samples = bytes / subslot;
    for (int i = 0; i < samples; ++i) {
        uint8_t* p = data + (size_t)i * subslot;
        int32_t v = 0;
        for (int b = 0; b < subslot && b < 4; ++b) v |= (int32_t)p[b] << (8 * b);
        int shift = (4 - subslot) * 8;
        if (subslot < 4) {
            v <<= shift;
            v = (int32_t)((double)v * gain);
            v >>= shift;
        } else {
            v = (int32_t)((double)v * gain);
        }
        for (int b = 0; b < subslot && b < 4; ++b) p[b] = (uint8_t)((v >> (8 * b)) & 0xff);
    }
}

struct PcmSource {
    virtual ~PcmSource() = default;
    virtual int read(uint8_t* out, int max) = 0;
    virtual bool seekMs(int64_t ms) = 0;
    int rate = 0, channels = 0, bits = 0, subslot = 0;
    int64_t totalFrames = 0;
};

struct WavSource : PcmSource {
    WavPcm w;
    int fd = -1;
    int64_t frameOff = 0;
    bool open(int srcfd) {
        fd = ::dup(srcfd);
        if (fd < 0 || !parseWav(fd, w)) return false;
        rate = w.rate;
        channels = w.channels;
        bits = w.bits;
        subslot = w.subslot;
        int fb = subslot * channels;
        totalFrames = fb > 0 ? w.dataBytes / fb : 0;
        return true;
    }
    ~WavSource() override { if (fd >= 0) ::close(fd); }
    int read(uint8_t* out, int max) override {
        int fb = subslot * channels;
        if (fb <= 0) return -1;
        int64_t left = (totalFrames - frameOff) * fb;
        if (left <= 0) return -1;
        if (max > left) max = (int)left;
        max = (max / fb) * fb;
        if (max <= 0) return 0;
        off_t at = (off_t)(w.dataOff + frameOff * fb);
        int n = (int)::pread(fd, out, (size_t)max, at);
        if (n <= 0) return -1;
        n = (n / fb) * fb;
        frameOff += n / fb;
        return n;
    }
    bool seekMs(int64_t ms) override {
        if (rate <= 0) return false;
        int64_t f = ms * rate / 1000;
        if (f < 0) f = 0;
        if (f > totalFrames) f = totalFrames;
        frameOff = f;
        return true;
    }
};

#if RECORDER_HAVE_FLAC
struct FlacSource : PcmSource {
    ae::FlacDecoder dec;
    bool open(int srcfd) {
        if (!dec.open(srcfd, 0, -1)) return false;
        ae::AudioFormat f = dec.format();
        rate = f.sampleRate;
        channels = f.channels;
        bits = f.bitDepth;
        subslot = f.subslotBytes > 0 ? f.subslotBytes : (bits + 7) / 8;
        int64_t ms = dec.durationMs();
        totalFrames = (ms > 0 && rate > 0) ? ms * rate / 1000 : 0;
        return rate > 0 && channels > 0 && subslot > 0;
    }
    int read(uint8_t* out, int max) override { return dec.read(out, max); }
    bool seekMs(int64_t ms) override { return dec.seekMs(ms); }
};
#endif

void playLoop(Session* s, std::unique_ptr<PcmSource> src) {
    std::vector<uint8_t> buf(16 * 1024);
    std::vector<uint8_t> conv;
    int fb = src->subslot * src->channels;
    while (s->play_run.load(std::memory_order_relaxed)) {
        int64_t sk = s->seek_ms.exchange(-1, std::memory_order_relaxed);
        if (sk >= 0 && src->seekMs(sk)) {
            std::lock_guard<std::mutex> lock(s->mu);
            s->play_pos_frames = s->play_rate > 0 ? sk * s->play_rate / 1000 : 0;
        }
        if (s->play_pause.load(std::memory_order_relaxed)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        int n = src->read(buf.data(), (int)buf.size());
        if (n == 0) continue;
        if (n < 0) break;
        if (fb > 0) n = (n / fb) * fb;
        bool usb = false;
        float volume = 1.f;
        ae::AudioSink* speaker = nullptr;
        Pcm outPcm;
        {
            std::lock_guard<std::mutex> lock(s->mu);
            usb = s->play_usb;
            volume = s->play_volume;
            speaker = s->speaker.get();
            outPcm = s->speaker_pcm;
            s->play_pos_frames += fb > 0 ? n / fb : 0;
        }
        if (usb) {
            applyUsbGain(s->usb, volume);
            if (src->subslot == 4)
                s->usb.writeInt32(reinterpret_cast<int32_t*>(buf.data()), n / 4);
            else if (src->subslot == 3)
                s->usb.writeInt24Packed(buf.data(), n);
            else if (src->subslot == 2)
                s->usb.writeInt16(reinterpret_cast<int16_t*>(buf.data()), n / 2);
            else
                s->usb.write(buf.data(), n);
        } else if (speaker) {
            ae::AudioFormat af = speaker->activeFormat();
            int outCh = af.channels > 0 ? af.channels : src->channels;
            if (!outPcm.isFloat && outPcm.sub == src->subslot && outCh == src->channels) {
                scalePcm(buf.data(), n, src->subslot, linearToGain(volume));
                writeAll(*speaker, buf.data(), n, s->play_run);
            } else {
                convertPcm(buf.data(), fb > 0 ? n / fb : 0, src->channels,
                           Pcm{src->subslot, false}, outCh, outPcm,
                           linearToGain(volume), conv);
                writeAll(*speaker, conv.data(), (int)conv.size(), s->play_run);
            }
        }
    }
    s->play_done.store(true, std::memory_order_relaxed);
    s->play_run.store(false, std::memory_order_relaxed);
}

void joinPlay(Session& s) {
    s.play_run.store(false, std::memory_order_relaxed);
    s.play_pause.store(false, std::memory_order_relaxed);
    if (s.play_thread.joinable()) s.play_thread.join();
    if (s.play_usb) s.usb.stop();
    if (s.speaker) {
        s.speaker->stop();
        s.speaker.reset();
    }
    s.play_usb = false;
    s.play_out = Backend::Usb;
}

int finishUsbOpen(Session& s) {
    if (!s.usb.parseDescriptors()) {
        s.usb.close();
        s.usb_open = false;
        return 1;
    }
    if (!s.usb.hasCaptureFormats()) {
        s.usb.close();
        s.usb_open = false;
        return 2;
    }
    s.usb.setLatencyProfile(s.latency);
    s.usb_open = true;
    LOGI("usb open, uac %x", s.usb.getUacVersion());
    return 0;
}

}  // namespace

const char* backendName(Backend b) {
    switch (b) {
    case Backend::Usb: return "USB";
    case Backend::Phone: return "AAudio";
    case Backend::Jack: return "JACK";
    case Backend::Alsa: return "ALSA";
    }
    return "?";
}

std::string lastError() {
    std::lock_guard<std::mutex> lock(S().mu);
    return g_lastError;
}

int openUsb(int fd) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.rec_run.load() || s.play_run.load()) return 1;
    if (!s.usb.open(fd)) {
        s.usb.close();
        s.usb_open = false;
        return 1;
    }
    return finishUsbOpen(s);
}

int openUsbVidPid(int vendor, int product) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.rec_run.load() || s.play_run.load()) return 1;
    if (!s.usb.open((uint16_t)vendor, (uint16_t)product)) {
        s.usb.close();
        s.usb_open = false;
        return 1;
    }
    return finishUsbOpen(s);
}

int openUsbBusAddr(int bus, int address) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.rec_run.load() || s.play_run.load()) return 1;
    if (!s.usb.open((uint8_t)bus, (uint8_t)address)) {
        s.usb.close();
        s.usb_open = false;
        return 1;
    }
    return finishUsbOpen(s);
}

void closeUsb() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    // Only what runs THROUGH the device: unplugging a USB interface must not
    // stop a JACK or ALSA recording that never touched it.
    if (s.usb_in) joinRecord(s);
    if (s.play_usb) joinPlay(s);
    if (s.usb_open) s.usb.close();
    s.usb_open = false;
}

bool usbOpen() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    return s.usb_open;
}

int uacMajor() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    int v = s.usb_open ? s.usb.getUacVersion() : 0;
    return v >= 0x200 ? 2 : (v >= 0x100 ? 1 : 0);
}

void setLatency(int profile) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.latency = profile == 0 ? UsbAudioDriver::PROFILE_LOW_LATENCY
                             : UsbAudioDriver::PROFILE_STABLE;
    if (s.usb_open && !s.rec_run.load() && !s.play_run.load())
        s.usb.setLatencyProfile(s.latency);
}

std::vector<CaptureFormat> captureFormats() {
    std::lock_guard<std::mutex> lock(S().mu);
    std::vector<CaptureFormat> out;
    if (!S().usb_open) return out;
    auto t = S().usb.getCaptureFormatTuples();   // (rate, channels, bits) triples
    for (size_t i = 0; i + 2 < t.size(); i += 3) out.push_back({t[i], t[i + 1], t[i + 2]});
    std::sort(out.begin(), out.end(), [](const CaptureFormat& a, const CaptureFormat& b) {
        if (a.rate != b.rate) return a.rate > b.rate;
        if (a.bits != b.bits) return a.bits > b.bits;
        return a.channels > b.channels;
    });
    return out;
}

CaptureFormat bestCaptureFormat() {
    std::lock_guard<std::mutex> lock(S().mu);
    if (!S().usb_open) return {};
    return bestOf(S().usb.getCaptureFormatTuples());
}

std::vector<int> captureRates() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getCaptureRates() : std::vector<int>{});
}
std::vector<int> captureBits() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getCaptureBitDepths() : std::vector<int>{});
}
std::vector<int> captureChannels() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getCaptureChannelCounts() : std::vector<int>{});
}
std::vector<int> outputRates() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getOutputRates() : std::vector<int>{});
}
std::vector<int> outputBits() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getOutputBitDepths() : std::vector<int>{});
}
std::vector<int> outputChannels() {
    std::lock_guard<std::mutex> lock(S().mu);
    return sortedUnique(S().usb_open ? S().usb.getOutputChannelCounts() : std::vector<int>{});
}

bool startRecord(const std::string& path, int rate, int channels, int bits,
                 bool monitor, float monitorVolume, const Route& in,
                 const Route& monitorOut) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    g_lastError.clear();
    if (s.rec_run.load()) return false;
    joinPlay(s);
    s.frames.store(0);
    s.mon_volume = monitorVolume;
    const bool usb = in.backend == Backend::Usb;
    s.usb_in = usb;
    auto release = [&s, usb]() {
        if (usb) disarmUsb(s);
        else releaseSource(s);
    };
    bool armed = usb ? (s.usb_open && armUsb(s, rate, channels, bits, monitor))
                     : armSource(s, in, rate, channels, bits, monitor, monitorOut);
    if (!armed) {
        release();
        return false;
    }
    if (!openFlac(s, path)) {
        g_lastError = "Could not create the recording file";
        release();
        return false;
    }
    s.rec_run.store(true);
    s.rec_thread = std::thread(recordLoop, &s);

    // Stuck-ADC recovery: some UAC2 devices accept SET_CUR and then send
    // nothing until the alt-setting is armed a second time.
    if (usb) {
        auto waitPacket = [&s]() {
            for (int i = 0; i < 50; ++i) {
                if (s.frames.load() > 0) return true;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return s.frames.load() > 0;
        };
        if (!waitPacket()) {
            LOGW("no capture packet; re-arming once");
            joinRecord(s);
            sealFlac(s);
            s.frames.store(0);
            if (!armUsb(s, rate, channels, bits, monitor) || !openFlac(s, path)) {
                disarmUsb(s);
                return false;
            }
            s.rec_run.store(true);
            s.rec_thread = std::thread(recordLoop, &s);
            if (!waitPacket()) {
                LOGE("capture still silent after retry");
                g_lastError = "The device sent no audio";
                joinRecord(s);
                sealFlac(s);
                return false;
            }
        }
    }
    return true;
}

int64_t stopRecord() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    if (!s.rec_thread.joinable() && !s.rec_run.load()) return s.frames.load();
    joinRecord(s);
    int64_t n = s.frames.load();
    sealFlac(s);
    return n;
}

void setMonitorVolume(float linear01) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.mon_volume = linear01;
    if (s.mon_active && s.usb_in) applyUsbGain(s.usb, linear01);
}

Stats stats() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    Stats st;
    st.inRate = s.inRate;
    st.inCh = s.inCh;
    st.inBits = s.inBits;
    st.inSub = s.inSub;
    st.outRate = s.outRate;
    st.outCh = s.outCh;
    st.outBits = s.outBits;
    st.outSub = s.outSub;
    st.inFloat = s.in_float;
    st.monitorActive = s.mon_active;
    st.monitorMismatch = s.mon_mismatch;
    st.frames = s.frames.load();
    st.peak = s.meter.take();
    st.lostBytes = s.lost_bytes.load();
    st.badPackets = s.bad_packets.load();
    st.reqRate = s.reqRate;
    st.reqCh = s.reqCh;
    st.reqBits = s.reqBits;
    st.formatDiffers = s.usb_in && s.reqRate > 0 &&
                       (s.reqRate != s.inRate || s.reqCh != s.inCh || s.reqBits != s.inBits);
    return st;
}

bool play(int fd, const Route& out, const Route& fallback, float volume) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    g_lastError.clear();
    if (s.rec_run.load()) return false;
    joinPlay(s);

    uint8_t magic[4] = {};
    if (pread(fd, magic, 4, 0) != 4) return false;

    std::unique_ptr<PcmSource> src;
    if (std::memcmp(magic, "RIFF", 4) == 0) {
        std::unique_ptr<WavSource> w(new WavSource());
        if (!w->open(fd)) return false;
        src = std::move(w);
    }
#if RECORDER_HAVE_FLAC
    else if (std::memcmp(magic, "fLaC", 4) == 0) {
        std::unique_ptr<FlacSource> f(new FlacSource());
        if (!f->open(fd)) return false;
        src = std::move(f);
    }
#endif
    else {
        LOGW("playback: not wav/flac");
        g_lastError = "Not a WAV or FLAC file";
        return false;
    }

    s.play_volume = volume;
    s.play_rate = src->rate;
    s.play_bits = src->bits;
    s.play_total_frames = src->totalFrames;
    s.play_pos_frames = 0;
    s.play_done.store(false);
    s.play_pause.store(false);
    s.play_usb = false;
    s.play_out = Backend::Usb;

    if (out.backend == Backend::Usb && s.usb_open) {
        s.usb.setLatencyProfile(s.latency);
        if (s.usb.configure(src->rate, src->channels, src->bits) && s.usb.start()) {
            applyUsbGain(s.usb, volume);
            s.play_usb = true;
        } else {
            LOGW("usb playback configure failed, falling back to %s",
                 backendName(fallback.backend));
        }
    }
    if (!s.play_usb) {
        const Route& r = out.backend == Backend::Usb ? fallback : out;
        s.speaker = makeSink(r);
        if (!s.speaker) {
            LOGE("no playback output");
            return false;
        }
        ae::AudioFormat fmt;
        fmt.sampleRate = src->rate;
        fmt.channels = src->channels < 2 && r.backend != Backend::Phone ? 2 : src->channels;
        fmt.bitDepth = src->bits;
        fmt.subslotBytes = src->subslot;
        if (!s.speaker->configure(fmt) || !s.speaker->start()) {
            s.speaker.reset();
            g_lastError = std::string(backendName(r.backend)) + " refused the format";
            LOGE("speaker playback failed");
            return false;
        }
        ae::AudioFormat g = s.speaker->activeFormat();
        if (g.sampleRate > 0 && g.sampleRate != src->rate) {
            // No resampler on this path, on purpose: playing at another rate
            // would change pitch, and quietly resampling would change samples.
            char b[96];
            std::snprintf(b, sizeof b, "%s runs at %d Hz; this file is %d Hz",
                          backendName(r.backend), g.sampleRate, src->rate);
            g_lastError = b;
            s.speaker->stop();
            s.speaker.reset();
            return false;
        }
        int sub = g.subslotBytes > 0 ? g.subslotBytes : src->subslot;
        s.speaker_pcm = Pcm{sub, g.isFloat};
        s.play_out = r.backend;
    }
    s.play_run.store(true);
    s.play_thread = std::thread(playLoop, &s, std::move(src));
    return true;
}

void pausePlay() {
    Session& s = S();
    s.play_pause.store(true);
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.play_usb) s.usb.setPaused(true);
    else if (s.speaker) s.speaker->pause();
}
void resumePlay() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.play_usb) s.usb.setPaused(false);
    else if (s.speaker) s.speaker->resume();
    s.play_pause.store(false);
}
void stopPlay() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    joinPlay(s);
    s.play_done.store(false);
}
void seekPlay(int64_t positionMs) {
    if (positionMs < 0) positionMs = 0;
    S().seek_ms.store(positionMs, std::memory_order_relaxed);
}
void setPlayVolume(float linear01) {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.play_volume = linear01;
    if (s.play_usb) applyUsbGain(s.usb, linear01);
}

PlayInfo playInfo() {
    Session& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    PlayInfo i;
    i.playing = s.play_run.load() && !s.play_pause.load();
    i.paused = s.play_pause.load() && (s.play_thread.joinable() || s.play_run.load());
    i.done = s.play_done.load() && !s.play_run.load();
    i.usbOut = s.play_usb;
    i.out = s.play_usb ? Backend::Usb : s.play_out;
    i.sourceRate = s.play_rate;
    i.sourceBits = s.play_bits;
    i.positionMs = s.play_rate > 0 ? s.play_pos_frames * 1000 / s.play_rate : 0;
    i.durationMs = s.play_rate > 0 ? s.play_total_frames * 1000 / s.play_rate : 0;
    return i;
}

int64_t probeDurationMs(int fd) {
    uint8_t magic[4] = {};
    if (pread(fd, magic, 4, 0) != 4) return 0;
    if (std::memcmp(magic, "RIFF", 4) == 0) {
        WavPcm w;
        if (!parseWav(fd, w)) return 0;
        int64_t fb = (int64_t)w.subslot * w.channels;
        return (fb > 0 && w.rate > 0) ? w.dataBytes / fb * 1000 / w.rate : 0;
    }
#if RECORDER_HAVE_FLAC
    if (std::memcmp(magic, "fLaC", 4) == 0) {
        ae::FlacDecoder dec;
        if (!dec.open(fd, 0, -1)) return 0;
        int64_t ms = dec.durationMs();
        return ms > 0 ? ms : 0;
    }
#endif
    return 0;
}

}  // namespace rec
