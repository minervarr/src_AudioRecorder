// session_align OUT_DIR file1.flac file2.flac ...
// Writes aligned copies of a multi-interface session (see core/align.hh).
#include "align.hh"

#include <cstdio>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fputs("usage: session_align OUT_DIR file.flac [file.flac ...]\n", stderr);
        return 2;
    }
    std::vector<std::string> in(argv + 2, argv + argc);
    rec::AlignResult r = rec::alignFiles(in, argv[1]);
    if (!r.ok) {
        std::fprintf(stderr, "session_align: %s\n", r.error.c_str());
        return 1;
    }
    for (const auto& f : r.files)
        std::printf("%s\n  -> %s\n     %d Hz / %d-bit / %d ch, +%lld frames of silence, drift %+.2f ppm%s\n",
                    f.in.c_str(), f.out.c_str(), f.rate, f.bits, f.channels, f.padFrames,
                    f.driftPpm, f.bitExact ? "" : "  (this recording DROPPED DATA)");
    std::printf("Worst clock drift between files: %.1f ms per hour. Samples are untouched; "
                "only a start offset was applied.\n", r.worstDriftMsPerHour);
    return 0;
}
