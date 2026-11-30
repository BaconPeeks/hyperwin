#include "video_codec.h"

#include <android/api-level.h>
#include <dlfcn.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <new>
#include <string>

/* NDK 29/API 36 declares these types and functions. HyperWin builds against NDK 27/API 34, so load
 * the API 36 enumeration entry points dynamically and report no capability on older Android releases. */
struct AMediaCodecInfo;
struct ACodecVideoCapabilities;
struct VideoRange { int32_t lower, upper; };

namespace {
struct Api {
    void *lib = nullptr;
    media_status_t (*find_next_decoder)(const AMediaFormat *, const AMediaCodecInfo **) = nullptr;
    int32_t (*codec_type)(const AMediaCodecInfo *) = nullptr;
    const char *(*canonical_name)(const AMediaCodecInfo *) = nullptr;
    int32_t (*max_instances)(const AMediaCodecInfo *) = nullptr;
    int32_t (*is_format_supported)(const AMediaCodecInfo *, const AMediaFormat *) = nullptr;
    media_status_t (*video_caps)(const AMediaCodecInfo *, const ACodecVideoCapabilities **) = nullptr;
    media_status_t (*supported_widths)(const ACodecVideoCapabilities *, VideoRange *) = nullptr;
    media_status_t (*supported_heights)(const ACodecVideoCapabilities *, VideoRange *) = nullptr;
};

Api g_api;
std::once_flag g_load_once;

void load_api()
{
    if (android_get_device_api_level() < 36) return;
    g_api.lib = dlopen("libmediandk.so", RTLD_NOW | RTLD_LOCAL);
    if (!g_api.lib) return;
#define LOAD(name, symbol) g_api.name = reinterpret_cast<decltype(g_api.name)>(dlsym(g_api.lib, symbol))
    LOAD(find_next_decoder, "AMediaCodecStore_findNextDecoderForFormat");
    LOAD(codec_type, "AMediaCodecInfo_getMediaCodecInfoType");
    LOAD(canonical_name, "AMediaCodecInfo_getCanonicalName");
    LOAD(max_instances, "AMediaCodecInfo_getMaxSupportedInstances");
    LOAD(is_format_supported, "AMediaCodecInfo_isFormatSupported");
    LOAD(video_caps, "AMediaCodecInfo_getVideoCapabilities");
    LOAD(supported_widths, "ACodecVideoCapabilities_getSupportedWidths");
    LOAD(supported_heights, "ACodecVideoCapabilities_getSupportedHeights");
#undef LOAD
}

bool set_format(AMediaFormat *f, uint32_t width, uint32_t height, int32_t profile)
{
    if (!f) return false;
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "video/avc");
    if (width) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, (int32_t)width);
    if (height) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, (int32_t)height);
    if (profile) AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_PROFILE, profile);
    return true;
}

int32_t android_avc_profile(uint32_t mask)
{
    if (mask == HWD3D_VIDEO_PROFILE_H264_BASELINE) return 1;
    if (mask == HWD3D_VIDEO_PROFILE_H264_MAIN) return 2;
    if (mask == HWD3D_VIDEO_PROFILE_H264_HIGH) return 8;
    return 0;
}

bool hardware_api_ready()
{
    std::call_once(g_load_once, load_api);
    return g_api.lib && g_api.find_next_decoder && g_api.codec_type && g_api.canonical_name &&
           g_api.is_format_supported && g_api.video_caps && g_api.supported_widths && g_api.supported_heights;
}

bool select_hardware_decoder(uint32_t width, uint32_t height, int32_t profile, int32_t color_format, std::string *name)
{
    if (!hardware_api_ready() || !name) return false;
    AMediaFormat *format = AMediaFormat_new();
    if (!set_format(format, width, height, profile)) {
        if (format) AMediaFormat_delete(format);
        return false;
    }
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, color_format);
    const AMediaCodecInfo *info = nullptr;
    bool found = false;
    while (g_api.find_next_decoder(format, &info) == AMEDIA_OK && info) {
        if (g_api.codec_type(info) != 2 || g_api.is_format_supported(info, format) != 1) continue;
        const char *canonical = g_api.canonical_name(info);
        if (!canonical || !canonical[0]) continue;
        *name = canonical;
        found = true;
        break;
    }
    AMediaFormat_delete(format);
    return found;
}

bool add_start_code(std::vector<uint8_t> *dst, const uint8_t *nal, size_t size, uint8_t want_type)
{
    if (!dst || !nal || !size || size > (64u << 10)) return false;
    size_t offset = 0;
    if (size >= 4 && nal[0] == 0 && nal[1] == 0 && nal[2] == 0 && nal[3] == 1) offset = 4;
    else if (size >= 3 && nal[0] == 0 && nal[1] == 0 && nal[2] == 1) offset = 3;
    if (offset >= size || (nal[offset] & 0x1f) != want_type) return false;
    dst->insert(dst->end(), {0, 0, 0, 1});
    dst->insert(dst->end(), nal + offset, nal + size);
    return true;
}

uint32_t profile_mask_from_sps(const uint8_t *nal, size_t size)
{
    if (!nal) return 0;
    size_t offset = 0;
    if (size >= 4 && nal[0] == 0 && nal[1] == 0 && nal[2] == 0 && nal[3] == 1) offset = 4;
    else if (size >= 3 && nal[0] == 0 && nal[1] == 0 && nal[2] == 1) offset = 3;
    if (!nal || size < offset + 2 || (nal[offset] & 0x1f) != 7) return 0;
    switch (nal[offset + 1]) { /* profile_idc; only 8-bit 4:2:0 profiles are advertised */
    case 66: return HWD3D_VIDEO_PROFILE_H264_BASELINE;
    case 77: return HWD3D_VIDEO_PROFILE_H264_MAIN;
    case 100: return HWD3D_VIDEO_PROFILE_H264_HIGH;
    default: return 0;
    }
}

bool start_code_at(const uint8_t *data, size_t size, size_t at, size_t *prefix)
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

bool find_nal(const uint8_t *data, size_t size, uint8_t want_type, std::vector<uint8_t> *nal)
{
    if (!data || !nal) return false;
    size_t prefix = 0, start = 0;
    while (start < size && !start_code_at(data, size, start, &prefix)) start++;
    while (start < size) {
        const size_t nal_start = start + prefix;
        size_t next = nal_start, next_prefix = 0;
        while (next < size && !start_code_at(data, size, next, &next_prefix)) next++;
        size_t end = next;
        while (end > nal_start && data[end - 1] == 0) end--; /* Annex-B trailing_zero_8bits */
        if (end > nal_start && (data[nal_start] & 0x1f) == want_type) {
            nal->assign(data + nal_start, data + end);
            return true;
        }
        start = next;
        prefix = next_prefix;
    }
    return false;
}

bool configure_avc(hwd3d_video_decoder *decoder, const uint8_t *sps, size_t sps_bytes,
                   const uint8_t *pps, size_t pps_bytes);

struct OutputLayout {
    int32_t color_format = 0;
    uint32_t width = 0, height = 0, stride = 0, slice_height = 0;
};

bool read_output_layout(AMediaFormat *format, uint32_t want_width, uint32_t want_height, OutputLayout *layout)
{
    int32_t width = (int32_t)want_width, height = (int32_t)want_height;
    int32_t stride = 0, slice_height = 0, color_format = 0;
    if (!format || !layout || !AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, &color_format)) return false;
    AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &width);
    AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &height);
    AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_STRIDE, &stride);
    AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SLICE_HEIGHT, &slice_height);
    if (width != (int32_t)want_width || height != (int32_t)want_height || width <= 0 || height <= 0 ||
        stride < width || slice_height < height || (width & 1) || (height & 1) || (stride & 1) ||
        (slice_height & 1) || (color_format != 19 && color_format != 21)) return false;
    layout->color_format = color_format;
    layout->width = (uint32_t)width;
    layout->height = (uint32_t)height;
    layout->stride = (uint32_t)stride;
    layout->slice_height = (uint32_t)slice_height;
    return true;
}

bool copy_output_nv12(const uint8_t *src, size_t src_bytes, const AMediaCodecBufferInfo& info,
                      const OutputLayout& layout, hwd3d_video_output *out)
{
    if (!src || !out || info.offset < 0 || info.size < 0 || info.presentationTimeUs < 0 || !layout.width || !layout.height) return false;
    const size_t offset = (size_t)info.offset;
    const size_t stride = layout.stride, slice = layout.slice_height;
    if (stride > std::numeric_limits<size_t>::max() / slice) return false;
    const size_t y_bytes = stride * slice;
    const size_t uv_bytes = y_bytes / 2;
    if (offset > src_bytes || y_bytes > src_bytes - offset || uv_bytes > src_bytes - offset - y_bytes ||
        (size_t)info.size < y_bytes + uv_bytes || (size_t)info.size > src_bytes - offset) return false;
    if ((size_t)layout.width > std::numeric_limits<size_t>::max() / layout.height) return false;
    const size_t y_out = (size_t)layout.width * layout.height;
    if (y_out > std::numeric_limits<size_t>::max() - y_out / 2) return false;
    out->nv12.resize(y_out + y_out / 2);
    const uint8_t *y_src = src + offset;
    uint8_t *y_dst = out->nv12.data();
    for (uint32_t row = 0; row < layout.height; ++row)
        memcpy(y_dst + (size_t)row * layout.width, y_src + (size_t)row * stride, layout.width);

    const uint8_t *uv_src = y_src + y_bytes;
    uint8_t *uv_dst = y_dst + y_out;
    if (layout.color_format == 21) {
        for (uint32_t row = 0; row < layout.height / 2; ++row)
            memcpy(uv_dst + (size_t)row * layout.width, uv_src + (size_t)row * stride, layout.width);
    } else {
        const size_t c_stride = stride / 2;
        const size_t c_bytes = y_bytes / 4;
        const uint8_t *v_src = uv_src + c_bytes;
        if (c_bytes > uv_bytes / 2) return false;
        for (uint32_t row = 0; row < layout.height / 2; ++row) {
            const uint8_t *u = uv_src + (size_t)row * c_stride;
            const uint8_t *v = v_src + (size_t)row * c_stride;
            uint8_t *dst = uv_dst + (size_t)row * layout.width;
            for (uint32_t col = 0; col < layout.width / 2; ++col) {
                dst[col * 2] = u[col];
                dst[col * 2 + 1] = v[col];
            }
        }
    }
    out->width = layout.width;
    out->height = layout.height;
    out->pts = (uint64_t)info.presentationTimeUs;
    return true;
}
} // namespace

struct hwd3d_video_decoder {
    AMediaCodec *codec = nullptr;
    AMediaFormat *output_format = nullptr;
    uint32_t width = 0, height = 0;
    uint32_t profile_mask = 0;
    OutputLayout layout{};
    bool have_layout = false;
};

namespace {
bool configure_avc(hwd3d_video_decoder *decoder, const uint8_t *sps, size_t sps_bytes,
                   const uint8_t *pps, size_t pps_bytes)
{
    if (!decoder || decoder->codec) return false;
    const uint32_t stream_profile = profile_mask_from_sps(sps, sps_bytes);
    if (!stream_profile || !(decoder->profile_mask & stream_profile)) return false;
    const int32_t profile = android_avc_profile(stream_profile);
    std::vector<uint8_t> csd_sps, csd_pps;
    if (!profile || !add_start_code(&csd_sps, sps, sps_bytes, 7) || !add_start_code(&csd_pps, pps, pps_bytes, 8)) return false;

    std::string codec_name;
    int32_t color_format = 21; /* COLOR_FormatYUV420SemiPlanar (NV12) */
    if (!select_hardware_decoder(decoder->width, decoder->height, profile, color_format, &codec_name)) {
        color_format = 19; /* COLOR_FormatYUV420Planar; converted into NV12 below */
        if (!select_hardware_decoder(decoder->width, decoder->height, profile, color_format, &codec_name)) return false;
    }
    AMediaCodec *codec = AMediaCodec_createCodecByName(codec_name.c_str());
    AMediaFormat *format = AMediaFormat_new();
    if (!codec || !format) {
        if (codec) AMediaCodec_delete(codec);
        if (format) AMediaFormat_delete(format);
        return false;
    }
    set_format(format, decoder->width, decoder->height, profile);
    /* DXVA doesn't carry presentation reordering metadata in the decoder-create
     * request. Ask Android's decoder to minimize buffering; otherwise some
     * hardware codecs retain the default 18-frame delay, which starves short
     * clips and adds excessive latency to interactive playback. */
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_LOW_LATENCY, 1);
    AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_COLOR_FORMAT, color_format);
    AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_0, csd_sps.data(), csd_sps.size());
    AMediaFormat_setBuffer(format, AMEDIAFORMAT_KEY_CSD_1, csd_pps.data(), csd_pps.size());
    const media_status_t configured = AMediaCodec_configure(codec, format, nullptr, nullptr, 0);
    const media_status_t started = configured == AMEDIA_OK ? AMediaCodec_start(codec) : configured;
    if (started != AMEDIA_OK) {
        if (configured == AMEDIA_OK) AMediaCodec_stop(codec);
        AMediaCodec_delete(codec);
        AMediaFormat_delete(format);
        return false;
    }
    AMediaFormat_delete(format);
    decoder->codec = codec;
    decoder->output_format = AMediaCodec_getOutputFormat(codec);
    if (decoder->output_format)
        decoder->have_layout = read_output_layout(decoder->output_format, decoder->width, decoder->height, &decoder->layout);
    return true;
}
} // namespace

bool hwd3d_video_query_avc(hwd3d_video_caps *caps, uint32_t width, uint32_t height)
{
    if (!caps) return false;
    *caps = {};
    if (!hardware_api_ready() || !g_api.max_instances)
        return false;

    const uint32_t query_width = width ? width : 1280;
    const uint32_t query_height = height ? height : 720;
    AMediaFormat *filter = AMediaFormat_new();
    if (!set_format(filter, 0, 0, 0)) {
        if (filter) AMediaFormat_delete(filter);
        return false;
    }
    AMediaFormat *probe = AMediaFormat_new();
    if (!probe) {
        AMediaFormat_delete(filter);
        return false;
    }

    const int32_t profiles[] = {1, 2, 8}; /* AVC Baseline, Main, High */
    const uint32_t masks[] = {HWD3D_VIDEO_PROFILE_H264_BASELINE, HWD3D_VIDEO_PROFILE_H264_MAIN,
                              HWD3D_VIDEO_PROFILE_H264_HIGH};
    const AMediaCodecInfo *info = nullptr;
    while (g_api.find_next_decoder(filter, &info) == AMEDIA_OK && info) {
        if (g_api.codec_type(info) != 2) continue; /* AMediaCodecType_HARDWARE_ACCELERATED */
        const ACodecVideoCapabilities *vc = nullptr;
        if (g_api.video_caps(info, &vc) != AMEDIA_OK || !vc) continue;
        VideoRange widths{}, heights{};
        if (g_api.supported_widths(vc, &widths) != AMEDIA_OK ||
            g_api.supported_heights(vc, &heights) != AMEDIA_OK || widths.upper <= 0 || heights.upper <= 0)
            continue;
        if (!width) caps->max_width = caps->max_width > (uint32_t)widths.upper ? caps->max_width : (uint32_t)widths.upper;
        if (!height) caps->max_height = caps->max_height > (uint32_t)heights.upper ? caps->max_height : (uint32_t)heights.upper;
        const int32_t instances = g_api.max_instances(info);
        if (instances > 0 && (!caps->max_instances || (uint32_t)instances > caps->max_instances))
            caps->max_instances = (uint32_t)instances;

        for (size_t i = 0; i < sizeof profiles / sizeof profiles[0]; i++) {
            if (!set_format(probe, query_width, query_height, profiles[i])) continue;
            if (g_api.is_format_supported(info, probe) == 1) caps->profile_mask |= masks[i];
        }
    }
    AMediaFormat_delete(probe);
    AMediaFormat_delete(filter);
    return caps->profile_mask != 0;
}

hwd3d_video_decoder *hwd3d_video_decoder_create_avc(uint32_t width, uint32_t height, uint32_t profile_mask,
                                                     const uint8_t *sps, size_t sps_bytes,
                                                     const uint8_t *pps, size_t pps_bytes)
{
    if ((profile_mask & ~(HWD3D_VIDEO_PROFILE_H264_BASELINE | HWD3D_VIDEO_PROFILE_H264_MAIN |
                          HWD3D_VIDEO_PROFILE_H264_HIGH)) ||
        !width || !height || width > 4096 || height > 4096 || (width & 1) || (height & 1)) return nullptr;
    auto *decoder = new (std::nothrow) hwd3d_video_decoder();
    if (!decoder) return nullptr;
    decoder->width = width;
    decoder->height = height;
    hwd3d_video_caps caps{};
    if (!hwd3d_video_query_avc(&caps, width, height) || !caps.profile_mask ||
        (profile_mask && !(caps.profile_mask & profile_mask))) {
        delete decoder;
        return nullptr;
    }
    decoder->profile_mask = profile_mask ? profile_mask : caps.profile_mask;
    if (sps_bytes || pps_bytes) {
        if (!sps_bytes || !pps_bytes || !configure_avc(decoder, sps, sps_bytes, pps, pps_bytes)) {
            hwd3d_video_decoder_destroy(decoder);
            return nullptr;
        }
    } else {
    }
    return decoder;
}

bool hwd3d_video_decoder_submit(hwd3d_video_decoder *decoder, const uint8_t *annexb, size_t bytes, uint64_t pts,
                                std::vector<hwd3d_video_output> *ready)
{
    if (!decoder || !annexb || !bytes || bytes > HWD3D_VIDEO_MAX_ACCESS_UNIT || !ready ||
        pts > (uint64_t)std::numeric_limits<int64_t>::max()) return false;
    if (!decoder->codec) {
        std::vector<uint8_t> sps, pps;
        if (!find_nal(annexb, bytes, 7, &sps) || !find_nal(annexb, bytes, 8, &pps) ||
            !configure_avc(decoder, sps.data(), sps.size(), pps.data(), pps.size())) return false;
    }
    const ssize_t input_index = AMediaCodec_dequeueInputBuffer(decoder->codec, 20000);
    if (input_index < 0) return false;
    size_t input_bytes = 0;
    uint8_t *input = AMediaCodec_getInputBuffer(decoder->codec, (size_t)input_index, &input_bytes);
    if (!input || bytes > input_bytes) return false;
    memcpy(input, annexb, bytes);
    if (AMediaCodec_queueInputBuffer(decoder->codec, (size_t)input_index, 0, bytes, pts, 0) != AMEDIA_OK) return false;

    bool waited_for_output = false;
    for (;;) {
        AMediaCodecBufferInfo info{};
        /* The decoder runs asynchronously. Polling with timeout=0 on the RPC thread
         * can outrun the codec and leave every D3D target queued until the caller
         * has already submitted the whole stream. Wait briefly for the first frame,
         * then drain any additional frames without adding latency. */
        const int64_t timeout_us = waited_for_output ? 0 : 10000;
        waited_for_output = true;
        const ssize_t output_index = AMediaCodec_dequeueOutputBuffer(decoder->codec, &info, timeout_us);
        if (output_index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            AMediaFormat *format = AMediaCodec_getOutputFormat(decoder->codec);
            if (!format) return false;
            const bool ok = read_output_layout(format, decoder->width, decoder->height, &decoder->layout);
            if (decoder->output_format) AMediaFormat_delete(decoder->output_format);
            decoder->output_format = format;
            decoder->have_layout = ok;
            if (!ok) return false;
            continue;
        }
        if (output_index == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (output_index == AMEDIACODEC_INFO_TRY_AGAIN_LATER) break;
        if (output_index < 0) return false;

        size_t output_bytes = 0;
        uint8_t *output = AMediaCodec_getOutputBuffer(decoder->codec, (size_t)output_index, &output_bytes);
        if (info.size == 0) {
            AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)output_index, false);
            continue;
        }
        if (!output || !decoder->have_layout) {
            AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)output_index, false);
            return false;
        }
        hwd3d_video_output frame{};
        const bool copied = copy_output_nv12(output, output_bytes, info, decoder->layout, &frame);
        AMediaCodec_releaseOutputBuffer(decoder->codec, (size_t)output_index, false);
        if (!copied) return false;
        ready->push_back(std::move(frame));
    }
    return true;
}

bool hwd3d_video_decoder_flush(hwd3d_video_decoder *decoder)
{
    return decoder && (!decoder->codec || AMediaCodec_flush(decoder->codec) == AMEDIA_OK);
}

void hwd3d_video_decoder_destroy(hwd3d_video_decoder *decoder)
{
    if (!decoder) return;
    if (decoder->codec) {
        AMediaCodec_stop(decoder->codec);
        AMediaCodec_delete(decoder->codec);
    }
    if (decoder->output_format) AMediaFormat_delete(decoder->output_format);
    delete decoder;
}
