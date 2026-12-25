#pragma once

#include <cstdint>
#include <string>
#include <vector>

// One process-wide audio session. Recording writes a FLAC file the platform
// layer then publishes (MediaStore on Android, ~/Music/Recordings on Linux).
// Playback accepts WAV and FLAC. The session outlives the view.
//
// Backends, in the order the app prefers them (the same order as Matrix
// Player): USB direct through libusb, bit-perfect, first; then the platform's
// secondary paths. On Android that is AAudio. On Linux it is JACK2, a client
// of the user's jackd that is never pipewire-jack, and then ALSA hw:, which
// goes to the hardware with no sound server.
namespace rec {

enum class Backend : int {
    Usb = 0,
    Phone = 1,  // AAudio (Android)
    Jack = 2,   // JACK2 (Linux, RECORDER_HAVE_JACK)
    Alsa = 3,   // ALSA hw: device (Linux, RECORDER_HAVE_ALSA)
};

// Where audio comes from or goes to when it is not the opened USB device.
// `device` is the ALSA id ("hw:1,0", "default") and is empty for the others.
struct Route {
    Backend backend = Backend::Usb;
    std::string device;
};

struct Stats {
    int inRate = 0, inCh = 0, inBits = 0, inSub = 0;
    int outRate = 0, outCh = 0, outBits = 0, outSub = 0;
    bool inFloat = false;        // source delivered float32 (JACK), stored as 24-bit
    bool monitorActive = false;
    bool monitorMismatch = false;
    int64_t frames = 0;
    float peak = 0.f;   // peak since the last stats() call, 0..1 of full scale
    // Loss accounting for the current or last USB recording. The file is
    // bit-exact only when both are zero. Non-USB sources report 0.
    int64_t lostBytes = 0;     // dropped because the capture ring was full
    int64_t badPackets = 0;    // iso packets the host never received
    // The device granted something other than what was asked for.
    bool formatDiffers = false;
    int reqRate = 0, reqCh = 0, reqBits = 0;
};

// One real (rate, channels, bit depth) combination a capture device offers.
struct CaptureFormat {
    int rate = 0, channels = 0, bits = 0;
};

struct PlayInfo {
    bool playing = false;
    bool paused = false;
    bool done = false;
    bool usbOut = false;
    Backend out = Backend::Usb;
    int64_t positionMs = 0;
    int64_t durationMs = 0;
    int sourceRate = 0;
    int sourceBits = 0;
};

// 0 ok, 1 could not open, 2 device has no capture format.
// Android: `fd` is borrowed from the Java UsbDeviceConnection.
int openUsb(int fd);
// Desktop: libusb opens the device itself by VID:PID.
int openUsbVidPid(int vendor, int product);
// Desktop: one specific device, from UsbAudioDeviceInfo.bus/address. Works
// with several identical interfaces plugged in, unlike VID:PID.
int openUsbBusAddr(int bus, int address);
void closeUsb();
bool usbOpen();
int uacMajor();
void setLatency(int profile);   // 0 low, 1 stable

// Every combination the opened device offers, highest first: rate, then bit
// depth, then channel count.
std::vector<CaptureFormat> captureFormats();
// The highest-fidelity real combination: top rate, then top bit depth, then 2
// channels if offered at that point (else the most channels, up to 8, which is
// FLAC's limit). Zeroes when no device is open.
CaptureFormat bestCaptureFormat();
std::vector<int> captureRates();
std::vector<int> captureBits();
std::vector<int> captureChannels();
std::vector<int> outputRates();
std::vector<int> outputBits();
std::vector<int> outputChannels();

// `in.backend == Usb` records from the opened USB device and monitors via its
// own output. Any other route records from that backend, and monitors (when
// asked) through `monitorOut`.
bool startRecord(const std::string& path, int rate, int channels, int bits,
                 bool monitor, float monitorVolume, const Route& in,
                 const Route& monitorOut);
// Joins the capture thread and returns frames written. 0 means discard the file.
int64_t stopRecord();
void setMonitorVolume(float linear01);
Stats stats();

// `fd` is dup'd. Returns false if the file is neither WAV nor FLAC.
// `out.backend == Usb` plays to the opened USB device and falls back to
// `fallback` when it cannot.
bool play(int fd, const Route& out, const Route& fallback, float volume);
void pausePlay();
void resumePlay();
void stopPlay();
void seekPlay(int64_t positionMs);
void setPlayVolume(float linear01);
PlayInfo playInfo();

// Reads a WAV or FLAC header for the listing: duration in ms, or 0.
int64_t probeDurationMs(int fd);

const char* backendName(Backend b);

// Why the last startRecord()/play() refused, in words for the screen. Empty
// when there is nothing more specific than "could not start".
std::string lastError();

}  // namespace rec
