#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "session.hh"

// Simultaneous USB capture from several interfaces. Each device gets its own
// libusb driver, its own thread and its own FLAC file(s), written bit-exact at
// the format the caller asked for (normally rec::bestCaptureFormat() of that
// device). Nothing is mixed or resampled.
//
// The streams stay aligned by metadata, not by resampling: every file records
// when capture began on a shared monotonic clock (START_TIME_NS) and a sidecar
// <session>.json records each stream's measured drift against that clock, plus
// any lost data. A mixdown applies those numbers later.
//
// Independent device clocks drift (typically tens of ppm). Only a shared word
// clock removes that; this class measures it, it cannot cancel it.
namespace rec {

// The highest-fidelity real combination in a list of (rate, channels, bits)
// triples as returned by UsbAudioDriver::getCaptureFormatTuples(): top rate,
// then top bit depth, then 2 channels if offered there (else the most channels,
// up to 8). Zeroes for an empty list.
CaptureFormat bestOf(const std::vector<int>& triples);

struct MultiDevice {
    // How to open. Android passes an fd borrowed from UsbDeviceConnection
    // (fd >= 0). Desktop opens by bus/address (fd < 0).
    int fd = -1;
    uint8_t bus = 0, address = 0;

    // Labels written into the file tags.
    std::string label;    // product string
    std::string serial;
    std::string port;     // physical hub path, "1-4.2"

    // Requested format. All three must be a combination the device offers.
    // Leave rate at 0 to take the device's best.
    int rate = 0, channels = 0, bits = 0;
};

// Live numbers for one device, safe to call while recording.
struct MultiStatus {
    std::string label;
    bool running = false;
    int rate = 0, channels = 0, bits = 0;   // what the device actually granted
    bool formatDiffers = false;
    int64_t frames = 0;
    float peak = 0.f;          // peak since the last status() call, 0..1 of full scale
    int64_t lostBytes = 0;     // dropped because the ring was full
    int64_t badPackets = 0;    // iso packets never received
    std::string error;         // empty unless this device failed
};

class MultiSession {
public:
    MultiSession();
    ~MultiSession();
    MultiSession(const MultiSession&) = delete;
    MultiSession& operator=(const MultiSession&) = delete;

    // Opens and arms every device, then starts all capture threads. `dir`
    // receives <session>-<n>-<label>[-chA-B].flac and <session>.json. Returns
    // false if no device could be started; devices that fail individually
    // report an error in status() and the rest keep recording.
    // `sessionName` empty = a timestamp name (session-YYYYMMDD-HHMMSS); a caller that records many
    // short takes passes its own unique name. Existing files of that name are refused, not truncated.
    bool start(const std::string& dir, const std::vector<MultiDevice>& devices,
               const std::string& sessionName = "");

    // Stops every device, writes the sidecar, and returns the files written.
    std::vector<std::string> stop();

    bool running() const;
    std::vector<MultiStatus> status() const;
    std::string sessionId() const;
    std::string sidecarPath() const;

    // The channel label for 1-based channel `ch` of `total`: "Left"/"Right"
    // for a stereo pair, "Mono" for one channel, "Input N" otherwise. USB gives
    // channel 1 as left and channel 2 as right by convention; the device's
    // spatial mask is not read yet, so larger interfaces get numbers.
    static std::string channelLabel(int ch, int total);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rec
