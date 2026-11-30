#ifndef HYPERWIN_HWD3D_VIDEO_CODEC_H
#define HYPERWIN_HWD3D_VIDEO_CODEC_H

#include <stdint.h>
#include <stddef.h>
#include <vector>
#include <hw_d3d.h>

/* Returns only hardware-accelerated AVC decoder capability. width/height = 0 queries a conservative
 * 720p baseline; otherwise only codecs that accept the requested dimensions are included. */
bool hwd3d_video_query_avc(hwd3d_video_caps *caps, uint32_t width = 0, uint32_t height = 0);

struct hwd3d_video_decoder;

struct hwd3d_video_output {
    uint64_t pts;
    uint32_t width;
    uint32_t height;
    std::vector<uint8_t> nv12;
};

/* The configuration NALs must come from the guest's H.264 stream. This chooses an Android codec that
 * the API classifies as hardware accelerated, configures its raw-buffer output as NV12 when available,
 * and refuses the session if the platform cannot provide a known 8-bit 4:2:0 buffer layout. */
hwd3d_video_decoder *hwd3d_video_decoder_create_avc(uint32_t width, uint32_t height, uint32_t profile_mask,
                                                     const uint8_t *sps, size_t sps_bytes,
                                                     const uint8_t *pps, size_t pps_bytes);
bool hwd3d_video_decoder_submit(hwd3d_video_decoder *decoder, const uint8_t *annexb, size_t bytes, uint64_t pts,
                                std::vector<hwd3d_video_output> *ready);
bool hwd3d_video_decoder_flush(hwd3d_video_decoder *decoder);
void hwd3d_video_decoder_destroy(hwd3d_video_decoder *decoder);

#endif
