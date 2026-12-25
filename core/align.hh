#pragma once

#include <string>
#include <vector>

// Offline alignment of a multi-device session. The recorder writes each
// interface bit-exact at its own rate and stamps every file with START_TIME_NS
// on a shared monotonic clock. This reads those stamps and writes COPIES with
// leading silence added, so that every copy starts at the same instant and the
// set plays in sync from the same play position in any player or DAW. Samples
// are never changed, resampled or dithered; the originals are not touched.
//
// What it does not do: cancel clock drift. Each file's DRIFT_PPM tag says how
// far its clock ran from the host clock, and the report states the resulting
// misalignment per hour between the pair that differs most. Cancelling that
// needs resampling, which would no longer be bit-exact, so it is left to the
// listener's DAW if wanted.
namespace rec {

struct AlignResult {
    bool ok = false;
    std::string error;
    struct File {
        std::string in, out;
        int rate = 0, bits = 0, channels = 0;
        long long padFrames = 0;     // silence added at the front
        double driftPpm = 0.0;
        bool bitExact = true;        // the recording lost no data
    };
    std::vector<File> files;
    // Largest difference in drift between two files, as milliseconds of
    // misalignment accumulated per hour of recording.
    double worstDriftMsPerHour = 0.0;
};

AlignResult alignFiles(const std::vector<std::string>& inputs, const std::string& outDir);

}  // namespace rec
