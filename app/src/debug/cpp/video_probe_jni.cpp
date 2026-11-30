#include <jni.h>

#include "video_codec.h"

#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <vector>

namespace {
bool start_code(const uint8_t *data, size_t size, size_t at, size_t *prefix)
{
    if (at + 3 <= size && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 1) {
        *prefix = 3;
        return true;
    }
    if (at + 4 <= size && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 0 && data[at + 3] == 1) {
        *prefix = 4;
        return true;
    }
    return false;
}

bool split_access_units(const uint8_t *data, size_t size, std::vector<std::vector<uint8_t>> *units)
{
    if (!data || !size || !units) return false;
    size_t prefix = 0, start = 0;
    while (start < size && !start_code(data, size, start, &prefix)) start++;
    if (start == size) return false;
    size_t unit_start = start;
    while (start < size) {
        const size_t nal_start = start + prefix;
        size_t next = nal_start, next_prefix = 0;
        while (next < size && !start_code(data, size, next, &next_prefix)) next++;
        if (nal_start < next && (data[nal_start] & 0x1f) == 9 && start > unit_start) {
            units->emplace_back(data + unit_start, data + start);
            unit_start = start;
        }
        start = next;
        prefix = next_prefix;
    }
    if (unit_start < size) units->emplace_back(data + unit_start, data + size);
    return !units->empty() && units->size() <= 256;
}

jstring to_java(JNIEnv *env, const std::string& value)
{
    return env->NewStringUTF(value.c_str());
}
} // namespace

extern "C" JNIEXPORT jstring JNICALL
Java_dev_hyperwin_app_DebugSettingsReceiver_nativeDecodeAvc(JNIEnv *env, jclass, jbyteArray stream)
{
    if (!stream) return to_java(env, "invalid input: null Annex-B stream");
    const jsize length = env->GetArrayLength(stream);
    if (length <= 0 || length > (16 << 20)) return to_java(env, "invalid input: byte count outside bounds");
    std::vector<uint8_t> bytes((size_t)length);
    env->GetByteArrayRegion(stream, 0, length, reinterpret_cast<jbyte *>(bytes.data()));
    if (env->ExceptionCheck()) return nullptr;

    std::vector<std::vector<uint8_t>> units;
    if (!split_access_units(bytes.data(), bytes.size(), &units)) return to_java(env, "could not split Annex-B access units");

    hwd3d_video_caps caps{};
    const bool queried = hwd3d_video_query_avc(&caps, 320, 240);
    hwd3d_video_decoder *decoder = hwd3d_video_decoder_create_avc(320, 240,
        HWD3D_VIDEO_PROFILE_H264_BASELINE, nullptr, 0, nullptr, 0);
    if (!decoder) {
        std::ostringstream error;
        error << "native decoder create failed; query=" << queried << " profiles=0x" << std::hex << caps.profile_mask;
        return to_java(env, error.str());
    }

    size_t frames = 0;
    uint64_t output_bytes = 0;
    uint64_t first_pts = UINT64_MAX, last_pts = 0, checksum = 1469598103934665603ull;
    bool ok = true;
    std::string failure;
    std::vector<hwd3d_video_output> ready;
    /* Keep feeding two extra identical frames past this short clip so the codec's advertised
     * three-frame output delay can retire every original timestamp, as it does during playback. */
    for (size_t i = 0; i < units.size() + 3; ++i) {
        ready.clear();
        const auto& unit = units[std::min(i, units.size() - 1)];
        if (!hwd3d_video_decoder_submit(decoder, unit.data(), unit.size(), i * 33333u, &ready)) {
            ok = false;
            failure = "native submit failed at access unit " + std::to_string(i);
            break;
        }
        for (const auto& frame : ready) {
            if (frame.width != 320 || frame.height != 240 || frame.nv12.size() != 320u * 240u * 3u / 2u) {
                ok = false;
                failure = "native decoder returned invalid frame layout";
                break;
            }
            frames++;
            output_bytes += frame.nv12.size();
            first_pts = std::min(first_pts, frame.pts);
            last_pts = std::max(last_pts, frame.pts);
            for (uint8_t value : frame.nv12) checksum = (checksum ^ value) * 1099511628211ull;
        }
        if (!ok) break;
    }
    hwd3d_video_decoder_destroy(decoder);

    std::ostringstream result;
    result << "query=" << queried << " profiles=0x" << std::hex << caps.profile_mask << std::dec
           << " accessUnits=" << units.size() << " paddedInputs=" << units.size() + 3 << " frames=" << frames << " bytes=" << output_bytes
           << " firstPts=" << (first_pts == UINT64_MAX ? -1ll : (int64_t)first_pts)
           << " lastPts=" << last_pts << " checksum=" << std::hex << checksum << std::dec
           << " result=" << (ok && frames ? "PASS" : "FAIL");
    if (!failure.empty()) result << " reason=" << failure;
    return to_java(env, result.str());
}
