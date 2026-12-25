#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "multi.hh"
#include "session.hh"

class Host;
#if defined(__ANDROID__)
struct android_app;
#endif

// What the OS owns and the view needs: USB devices, permissions, where a
// finished recording goes, and the non-USB inputs.
//   Android: platform/android/bridge.cc covers the objects the NDK lacks (USB
//            permission and the open connection, the microphone foreground
//            service, MediaStore).
//   Linux:   platform/linux/bridge.cc covers libusb enumeration and hotplug,
//            the JACK and ALSA inputs, and ~/Music/Recordings.
// gui/ includes no JNI, NDK, ALSA or JACK header.
namespace plat {

// A non-USB input. Android has one, the built-in microphone. Linux lists JACK
// when a jackd is running, then each ALSA hw: capture device.
struct Input {
    std::string key;      // profile key, stable across runs ("phone", "jack", "alsa:hw:1,0")
    std::string label;    // what the row says
    std::string detail;   // the honest one-liner under the device title
    rec::Route route;
    std::vector<int> rates, bits, channels;
    bool monitorable = false;   // has an output to monitor through
};

struct UsbDev {
    std::string name;
    std::string label;
    std::string serial;        // iSerialNumber when the device has one
    std::string port;          // physical hub path, stable across replugs
    int vendor = 0;
    int product = 0;
    bool permission = false;
    bool fresh = false;        // attached since the previous snapshot
    bool justGranted = false;  // permission dialog just returned yes
    bool denied = false;
};

struct Recording {
    std::string uri;
    std::string name;
    int64_t durationMs = 0;
    int64_t sizeBytes = 0;
};

void setHost(Host* host);
#if defined(__ANDROID__)
void setApp(android_app* app);
#endif

// Registers the USB receiver and remembers the activity. Call after the
// host's looper is up, so a broadcast can wake it.
void bind();

bool hasRecordAudio();
bool hasNotifications();
void requestMissingPermissions();

// Snapshot of audio-class devices. Clears the one-shot fresh/justGranted bits.
std::vector<UsbDev> usbDevices();
void requestUsbPermission(const std::string& deviceName);

// Opens the device for the session (rec::openUsb / rec::openUsbVidPid).
// Returns 0 ok, 1 could not open, 2 no capture format. On Android it keeps the
// Java UsbDeviceConnection whose fd the engine borrows; closeUsb() drops it.
int attachUsb(const std::string& deviceName);
void closeUsb();
std::string openedUsb();

// Simultaneous recording from several interfaces (rec::MultiSession). Fills
// `out` with how to open `dev` (an fd on Android, bus/address on Linux) and its
// labels. Call closeMulti() after the session stops to release the connections.
bool multiTarget(const UsbDev& dev, rec::MultiDevice& out);
void closeMulti();

std::vector<Input> secondaryInputs();
// Where playback and monitoring go when not to the USB device.
rec::Route fallbackOutput();
std::string fallbackOutputLabel();
// What the device card says when no USB device is plugged in.
std::string plugHint();

std::string cacheDir();

void beginForeground(const std::string& text);
void updateForeground(const std::string& text);
void endForeground();

// Copies a finished recording into Music/Recordings and returns its content Uri.
std::string publishRecording(const std::string& path);
std::vector<Recording> queryRecordings();

// Dup'd fd for a content Uri or file Uri. Caller closes it. -1 on failure.
int openUri(const std::string& uri);

}  // namespace plat
