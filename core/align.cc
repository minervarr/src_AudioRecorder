#include "align.hh"

#include "core/audio_format.h"
#include "flac_encoder.h"

#include <FLAC/metadata.h>
#include <FLAC/stream_decoder.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace rec {
namespace {

std::vector<std::pair<std::string, std::string>> allTags(const std::string& path) {
    std::vector<std::pair<std::string, std::string>> out;
    FLAC__StreamMetadata* vc = nullptr;
    if (!FLAC__metadata_get_tags(path.c_str(), &vc) || !vc) return out;
    for (unsigned i = 0; i < vc->data.vorbis_comment.num_comments; ++i) {
        const auto& e = vc->data.vorbis_comment.comments[i];
        std::string kv((const char*)e.entry, e.length);
        auto eq = kv.find('=');
        if (eq != std::string::npos) out.push_back({kv.substr(0, eq), kv.substr(eq + 1)});
    }
    FLAC__metadata_object_delete(vc);
    return out;
}

std::string tagOf(const std::vector<std::pair<std::string, std::string>>& tags, const char* name) {
    for (const auto& kv : tags)
        if (kv.first == name) return kv.second;
    return {};
}

struct Source {
    std::string path;
    int rate = 0, bits = 0, channels = 0;
    long long startNs = 0;
    double driftPpm = 0.0;
    bool bitExact = true;
};

struct Pump {
    ae::FlacEncoder* enc = nullptr;
    int bits = 0, sub = 0;
    bool failed = false;
    std::vector<uint8_t> bytes;
};

FLAC__StreamDecoderWriteStatus onWrite(const FLAC__StreamDecoder*, const FLAC__Frame* f,
                                       const FLAC__int32* const buf[], void* user) {
    auto* p = static_cast<Pump*>(user);
    const unsigned ch = f->header.channels;
    p->bytes.resize((size_t)f->header.blocksize * ch * p->sub);
    size_t o = 0;
    for (unsigned i = 0; i < f->header.blocksize; ++i)
        for (unsigned c = 0; c < ch; ++c) {
            // Back to left-aligned in the subslot, the layout the encoder takes.
            uint32_t wire = (uint32_t)buf[c][i] << (p->sub * 8 - p->bits);
            for (int b = 0; b < p->sub; ++b) p->bytes[o++] = (uint8_t)(wire >> (8 * b));
        }
    if (!p->enc->encode(p->bytes.data(), (int)p->bytes.size())) {
        p->failed = true;
        return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
    }
    return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
}
void onMeta(const FLAC__StreamDecoder*, const FLAC__StreamMetadata*, void*) {}
void onError(const FLAC__StreamDecoder*, FLAC__StreamDecoderErrorStatus, void*) {}

bool readInfo(const std::string& path, Source& s, std::string& err) {
    FLAC__StreamMetadata si;
    if (!FLAC__metadata_get_streaminfo(path.c_str(), &si)) {
        err = path + ": not a FLAC file";
        return false;
    }
    s.path = path;
    s.rate = (int)si.data.stream_info.sample_rate;
    s.bits = (int)si.data.stream_info.bits_per_sample;
    s.channels = (int)si.data.stream_info.channels;
    auto tags = allTags(path);
    std::string st = tagOf(tags, "START_TIME_NS");
    if (st.empty()) {
        err = path + ": no START_TIME_NS tag (not recorded by Audio Recorder, or the session was cut off)";
        return false;
    }
    s.startNs = std::atoll(st.c_str());
    s.driftPpm = std::atof(tagOf(tags, "DRIFT_PPM").c_str());
    s.bitExact = tagOf(tags, "BIT_EXACT") != "no";
    return true;
}

bool writeCopy(const Source& s, long long pad, const std::string& outPath, std::string& err) {
    const int sub = s.bits <= 16 ? 2 : (s.bits <= 24 ? 3 : 4);
    int fd = ::open(outPath.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (fd < 0) { err = "cannot create " + outPath; return false; }
    ae::FlacEncoder enc;
    auto tags = allTags(s.path);
    tags.push_back({"ALIGNED_PAD_FRAMES", std::to_string(pad)});
    tags.push_back({"ALIGNED_FROM", s.path});
    enc.setTags(std::move(tags));
    ae::AudioFormat fmt;
    fmt.sampleRate = s.rate;
    fmt.channels = s.channels;
    fmt.bitDepth = s.bits;
    fmt.subslotBytes = sub;
    bool ok = enc.open(fd, fmt);
    ::close(fd);
    if (!ok) { err = "cannot start the encoder for " + outPath; return false; }

    std::vector<uint8_t> zeros((size_t)4096 * s.channels * sub, 0);
    for (long long left = pad; left > 0 && ok;) {
        long long n = std::min<long long>(left, 4096);
        ok = enc.encode(zeros.data(), (int)(n * s.channels * sub));
        left -= n;
    }
    Pump pump;
    pump.enc = &enc;
    pump.bits = s.bits;
    pump.sub = sub;
    FLAC__StreamDecoder* dec = FLAC__stream_decoder_new();
    if (ok && FLAC__stream_decoder_init_file(dec, s.path.c_str(), onWrite, onMeta, onError,
                                             &pump) == FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        ok = FLAC__stream_decoder_process_until_end_of_stream(dec) && !pump.failed;
    } else {
        ok = false;
    }
    FLAC__stream_decoder_delete(dec);
    enc.close();
    if (!ok) err = "failed while copying " + s.path;
    return ok;
}

}  // namespace

AlignResult alignFiles(const std::vector<std::string>& inputs, const std::string& outDir) {
    AlignResult r;
    std::vector<Source> srcs;
    for (const auto& in : inputs) {
        Source s;
        if (!readInfo(in, s, r.error)) return r;
        srcs.push_back(std::move(s));
    }
    if (srcs.empty()) { r.error = "no input files"; return r; }

    long long earliest = srcs[0].startNs;
    double minPpm = srcs[0].driftPpm, maxPpm = srcs[0].driftPpm;
    for (const auto& s : srcs) {
        earliest = std::min(earliest, s.startNs);
        minPpm = std::min(minPpm, s.driftPpm);
        maxPpm = std::max(maxPpm, s.driftPpm);
    }
    r.worstDriftMsPerHour = (maxPpm - minPpm) * 1e-6 * 3600.0 * 1000.0;

    for (const auto& s : srcs) {
        // A file that started later gets silence for the time the others were
        // already running, counted in ITS OWN sample rate.
        const double lateSec = (double)(s.startNs - earliest) * 1e-9;
        const long long pad = std::llround(lateSec * (double)s.rate);
        const auto slash = s.path.find_last_of('/');
        const std::string name = slash == std::string::npos ? s.path : s.path.substr(slash + 1);
        const std::string out = outDir + "/aligned-" + name;
        if (!writeCopy(s, pad, out, r.error)) return r;
        AlignResult::File f;
        f.in = s.path;
        f.out = out;
        f.rate = s.rate;
        f.bits = s.bits;
        f.channels = s.channels;
        f.padFrames = pad;
        f.driftPpm = s.driftPpm;
        f.bitExact = s.bitExact;
        r.files.push_back(std::move(f));
    }
    r.ok = true;
    return r;
}

}  // namespace rec
