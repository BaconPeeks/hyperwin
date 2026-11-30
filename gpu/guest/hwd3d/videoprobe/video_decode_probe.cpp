#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dxva.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

static const GUID kH264Vld = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
static constexpr UINT kWidth = 320, kHeight = 240, kPadFrames = 12;
static const char *kResultPath = "C:\\HyperWin\\gpu\\probe\\video-ddi-result.txt";

struct Packet {
    std::vector<uint8_t> bitstream;
    DXVA_Slice_H264_Short slice{};
};

template <typename T> static void release(T*& value) { if (value) { value->Release(); value = nullptr; } }

static HRESULT report(const std::string& text, HRESULT result)
{
    HANDLE file = CreateFileA(kResultPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        WriteFile(file, text.data(), (DWORD)text.size(), &wrote, nullptr);
        CloseHandle(file);
    }
    return result;
}

static std::string hr_text(const char *what, HRESULT hr)
{
    std::ostringstream out;
    out << what << "=0x" << std::hex << (uint32_t)hr;
    return out.str();
}

static bool start_code(const std::vector<uint8_t>& data, size_t at, size_t *prefix)
{
    if (at + 3 <= data.size() && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 1) { *prefix = 3; return true; }
    if (at + 4 <= data.size() && data[at] == 0 && data[at + 1] == 0 && data[at + 2] == 0 && data[at + 3] == 1) { *prefix = 4; return true; }
    return false;
}

static bool split_packets(const std::vector<uint8_t>& data, std::vector<Packet> *packets)
{
    size_t start = 0, prefix = 0;
    while (start < data.size() && !start_code(data, start, &prefix)) ++start;
    if (start == data.size()) return false;
    Packet current{};
    while (start < data.size()) {
        const size_t nal_start = start + prefix;
        size_t next = nal_start, next_prefix = 0;
        while (next < data.size() && !start_code(data, next, &next_prefix)) ++next;
        size_t end = next;
        while (end > nal_start && data[end - 1] == 0) --end;
        if (nal_start < end) {
            const uint8_t type = data[nal_start] & 0x1f;
            if (type == 9 && !current.bitstream.empty()) {
                packets->push_back(std::move(current));
                current = Packet{};
            } else if (type == 1 || type == 5) {
                const size_t offset = current.bitstream.size();
                current.bitstream.insert(current.bitstream.end(), data.begin() + start, data.begin() + end);
                current.slice.BSNALunitDataLocation = (UINT)offset;
                current.slice.SliceBytesInBuffer = (UINT)(end - start);
                current.slice.wBadSliceChopping = 0;
            }
        }
        start = next;
        prefix = next_prefix;
    }
    if (!current.bitstream.empty()) packets->push_back(std::move(current));
    return packets->size() == 12 && std::all_of(packets->begin(), packets->end(), [](const Packet& p) { return !p.bitstream.empty(); });
}

static DXVA_PicParams_H264 picture_parameters(UINT frame)
{
    DXVA_PicParams_H264 p{};
    p.wFrameWidthInMbsMinus1 = kWidth / 16 - 1;
    p.wFrameHeightInMbsMinus1 = kHeight / 16 - 1;
    p.CurrPic.Index7Bits = (UCHAR)(frame & 0x7f);
    p.num_ref_frames = 0;
    p.chroma_format_idc = 1;
    p.RefPicFlag = 1;
    p.MbsConsecutiveFlag = 1;
    p.frame_mbs_only_flag = 1;
    p.IntraPicFlag = 1;
    p.CurrFieldOrderCnt[0] = (INT)(frame * 2);
    p.CurrFieldOrderCnt[1] = (INT)(frame * 2 + 1);
    p.pic_init_qs_minus26 = 0;
    p.chroma_qp_index_offset = 0;
    p.second_chroma_qp_index_offset = 0;
    p.pic_init_qp_minus26 = -3;
    p.num_ref_idx_l0_active_minus1 = 0;
    p.num_ref_idx_l1_active_minus1 = 0;
    /* The clip is an all-IDR baseline stream: its SPS uses POC type 2 and each
     * IDR slice resets frame_num to zero. Keep DXVA picture metadata aligned
     * with the slice headers so the generated SPS/PPS describe the bitstream. */
    p.frame_num = 0;
    p.log2_max_frame_num_minus4 = 0;
    p.pic_order_cnt_type = 2;
    p.log2_max_pic_order_cnt_lsb_minus4 = 0;
    p.direct_8x8_inference_flag = 1;
    p.entropy_coding_mode_flag = 0;
    p.pic_order_present_flag = 0;
    p.num_slice_groups_minus1 = 0;
    p.deblocking_filter_control_present_flag = 1;
    return p;
}

static HRESULT set_decoder_buffer(ID3D11VideoContext *video, ID3D11VideoDecoder *decoder,
                                  D3D11_VIDEO_DECODER_BUFFER_TYPE type, const void *data, UINT bytes,
                                  D3D11_VIDEO_DECODER_BUFFER_DESC *desc)
{
    UINT capacity = 0;
    void *buffer = nullptr;
    HRESULT hr = video->GetDecoderBuffer(decoder, type, &capacity, &buffer);
    if (FAILED(hr)) return hr;
    if (!buffer || bytes > capacity) {
        video->ReleaseDecoderBuffer(decoder, type);
        return E_INVALIDARG;
    }
    memcpy(buffer, data, bytes);
    hr = video->ReleaseDecoderBuffer(decoder, type);
    if (FAILED(hr)) return hr;
    *desc = {};
    desc->BufferType = type;
    desc->DataOffset = 0;
    desc->DataSize = bytes;
    return S_OK;
}

static int run(bool decode)
{
    std::ostringstream log;
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    ID3D11VideoDevice *video_device = nullptr;
    ID3D11VideoContext *video_context = nullptr;
    ID3D11VideoDecoder *decoder = nullptr;
    std::vector<ID3D11Texture2D *> decoded_surfaces, staging_surfaces;
    std::vector<ID3D11VideoDecoderOutputView *> views;
    D3D11_VIDEO_DECODER_DESC desc{};
    D3D11_VIDEO_DECODER_CONFIG config{};
    UINT config_count = 0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
        D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
        &device, nullptr, &context);
    if (FAILED(hr)) { report(hr_text("D3D11CreateDevice", hr), hr); return 1; }

    {
        D3D11_TEXTURE2D_DESC rgba_desc{};
        rgba_desc.Width = kWidth; rgba_desc.Height = kHeight; rgba_desc.MipLevels = 1; rgba_desc.ArraySize = 1;
        rgba_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; rgba_desc.SampleDesc.Count = 1;
        rgba_desc.Usage = D3D11_USAGE_STAGING; rgba_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D *rgba_staging = nullptr;
        HRESULT rgba_hr = device->CreateTexture2D(&rgba_desc, nullptr, &rgba_staging);
        if (SUCCEEDED(rgba_hr)) {
            D3D11_MAPPED_SUBRESOURCE rgba_map{};
            rgba_hr = context->Map(rgba_staging, 0, D3D11_MAP_READ, 0, &rgba_map);
            if (SUCCEEDED(rgba_hr)) context->Unmap(rgba_staging, 0);
        }
        log << hr_text("rgbaStagingMap", rgba_hr) << " removed=" << hr_text("reason", device->GetDeviceRemovedReason()) << "\r\n";
        release(rgba_staging);
        if (FAILED(rgba_hr)) { release(context); release(device); report(log.str(), rgba_hr); return 6; }
    }

    IDXGIDevice *dxgi_device = nullptr;
    IDXGIAdapter *adapter = nullptr;
    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device)) &&
        SUCCEEDED(dxgi_device->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&adapter_desc))) {
        char name[256]{};
        WideCharToMultiByte(CP_UTF8, 0, adapter_desc.Description, -1, name, sizeof name, nullptr, nullptr);
        log << "adapter=" << name << "\r\n";
    }
    release(adapter);
    release(dxgi_device);

    hr = device->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&video_device);
    if (FAILED(hr)) { log << hr_text("videoDevice", hr); release(context); release(device); report(log.str(), hr); return 2; }
    hr = context->QueryInterface(__uuidof(ID3D11VideoContext), (void **)&video_context);
    if (FAILED(hr)) { log << hr_text("videoContext", hr); release(video_device); release(context); release(device); report(log.str(), hr); return 3; }

    const UINT profile_count = video_device->GetVideoDecoderProfileCount();
    bool found_profile = false;
    for (UINT i = 0; i < profile_count; ++i) {
        GUID candidate{};
        if (SUCCEEDED(video_device->GetVideoDecoderProfile(i, &candidate)) && !memcmp(&candidate, &kH264Vld, sizeof(GUID))) found_profile = true;
    }
    log << "profileCount=" << profile_count << " h264=" << (found_profile ? "yes" : "no") << "\r\n";
    if (!found_profile || !decode) {
        release(video_context); release(video_device); release(context); release(device);
        report(log.str(), found_profile ? S_OK : DXGI_ERROR_UNSUPPORTED);
        return found_profile || !decode ? 0 : 4;
    }

    BOOL nv12 = FALSE;
    hr = video_device->CheckVideoDecoderFormat(&kH264Vld, DXGI_FORMAT_NV12, &nv12);
    if (FAILED(hr) || !nv12) { log << hr_text("checkNv12", hr) << " supported=" << nv12; goto done; }
    desc = { kH264Vld, kWidth, kHeight, DXGI_FORMAT_NV12 };
    hr = video_device->GetVideoDecoderConfigCount(&desc, &config_count);
    if (FAILED(hr) || !config_count) { log << hr_text("configCount", hr) << " count=" << config_count; goto done; }
    hr = video_device->GetVideoDecoderConfig(&desc, 0, &config);
    if (FAILED(hr)) { log << hr_text("getConfig", hr); goto done; }
    log << "nv12=yes configs=" << config_count << " minSurfaces=" << config.ConfigMinRenderTargetBuffCount << "\r\n";

    {
        std::ifstream clip("C:\\HyperWin\\gpu\\probe\\sample.h264", std::ios::binary);
        std::ifstream reference("C:\\HyperWin\\gpu\\probe\\reference.nv12", std::ios::binary);
        std::vector<uint8_t> encoded((std::istreambuf_iterator<char>(clip)), std::istreambuf_iterator<char>());
        const size_t frame_bytes = (size_t)kWidth * kHeight * 3 / 2;
        std::vector<uint8_t> expected((std::istreambuf_iterator<char>(reference)), std::istreambuf_iterator<char>());
        std::vector<Packet> packets;
        if (!clip || encoded.empty() || expected.size() != frame_bytes * 12 || !split_packets(encoded, &packets)) {
            hr = E_INVALIDARG; log << "inputInvalid encoded=" << encoded.size() << " reference=" << expected.size(); goto done;
        }

        D3D11_TEXTURE2D_DESC td{};
        td.Width = kWidth; td.Height = kHeight; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_DECODER;
        {
            D3D11_TEXTURE2D_DESC map_desc = td;
            map_desc.Usage = D3D11_USAGE_STAGING; map_desc.BindFlags = 0; map_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D *fresh_nv12 = nullptr;
            hr = device->CreateTexture2D(&map_desc, nullptr, &fresh_nv12);
            if (SUCCEEDED(hr)) {
                D3D11_MAPPED_SUBRESOURCE map{};
                hr = context->Map(fresh_nv12, 0, D3D11_MAP_READ, 0, &map);
                if (SUCCEEDED(hr)) context->Unmap(fresh_nv12, 0);
            }
            log << hr_text("nv12StagingMapBeforeDecode", hr) << " removed=" << hr_text("reason", device->GetDeviceRemovedReason()) << "\r\n";
            release(fresh_nv12);
            if (FAILED(hr)) goto done;
        }
        {
            D3D11_TEXTURE2D_DESC single_desc = td;
            single_desc.ArraySize = 1;
            ID3D11Texture2D *single = nullptr;
            const HRESULT single_hr = device->CreateTexture2D(&single_desc, nullptr, &single);
            log << "nv12SingleTexture=" << hr_text("create", single_hr) << "\r\n";
            release(single);
            D3D11_TEXTURE2D_DESC rgba_desc = single_desc;
            rgba_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rgba_desc.BindFlags = 0;
            ID3D11Texture2D *rgba = nullptr;
            const HRESULT rgba_hr = device->CreateTexture2D(&rgba_desc, nullptr, &rgba);
            log << "rgbaTexture=" << hr_text("create", rgba_hr) << "\r\n";
            release(rgba);
        }
        for (UINT i = 0; i < 12 + kPadFrames; ++i) {
            ID3D11Texture2D *surface = nullptr;
            hr = device->CreateTexture2D(&td, nullptr, &surface);
            if (FAILED(hr)) { log << hr_text("createDecodeTexture", hr) << " frame=" << i; goto done; }
            decoded_surfaces.push_back(surface);
            D3D11_VIDEO_DECODER_OUTPUT_VIEW_DESC vd{};
            vd.DecodeProfile = kH264Vld;
            vd.ViewDimension = D3D11_VDOV_DIMENSION_TEXTURE2D;
            vd.Texture2D.ArraySlice = 0;
            ID3D11VideoDecoderOutputView *view = nullptr;
            hr = video_device->CreateVideoDecoderOutputView(surface, &vd, &view);
            if (FAILED(hr)) { log << hr_text("createOutputView", hr) << " slice=" << i; goto done; }
            views.push_back(view);
        }
        hr = video_device->CreateVideoDecoder(&desc, &config, &decoder);
        if (FAILED(hr)) { log << hr_text("createDecoder", hr); goto done; }

        for (UINT frame = 0; frame < 12 + kPadFrames; ++frame) {
            const Packet& packet = packets[std::min<UINT>(frame, 11)];
            const DXVA_PicParams_H264 pic = picture_parameters(frame);
            D3D11_VIDEO_DECODER_BUFFER_DESC buffers[3]{};
            hr = video_context->DecoderBeginFrame(decoder, views[frame], 0, nullptr);
            if (FAILED(hr)) { log << hr_text("beginFrame", hr) << " frame=" << frame; goto done; }
            hr = set_decoder_buffer(video_context, decoder, D3D11_VIDEO_DECODER_BUFFER_PICTURE_PARAMETERS,
                                    &pic, sizeof pic, &buffers[0]);
            if (SUCCEEDED(hr)) hr = set_decoder_buffer(video_context, decoder, D3D11_VIDEO_DECODER_BUFFER_SLICE_CONTROL,
                                    &packet.slice, sizeof packet.slice, &buffers[1]);
            if (SUCCEEDED(hr)) hr = set_decoder_buffer(video_context, decoder, D3D11_VIDEO_DECODER_BUFFER_BITSTREAM,
                                    packet.bitstream.data(), (UINT)packet.bitstream.size(), &buffers[2]);
            if (SUCCEEDED(hr)) hr = video_context->SubmitDecoderBuffers(decoder, 3, buffers);
            const HRESULT end_hr = video_context->DecoderEndFrame(decoder);
            if (SUCCEEDED(hr)) hr = end_hr;
            if (FAILED(hr)) { log << hr_text("submitFrame", hr) << " frame=" << frame; goto done; }
        }
        log << hr_text("deviceAfterDecode", device->GetDeviceRemovedReason()) << "\r\n";
        context->Flush();
        log << hr_text("deviceAfterDecodeFlush", device->GetDeviceRemovedReason()) << "\r\n";

        td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        {
            ID3D11Texture2D *fresh = nullptr;
            hr = device->CreateTexture2D(&td, nullptr, &fresh);
            if (FAILED(hr)) { log << hr_text("createFreshReadback", hr); goto done; }
            D3D11_MAPPED_SUBRESOURCE fresh_map{};
            hr = context->Map(fresh, 0, D3D11_MAP_READ, 0, &fresh_map);
            log << hr_text("mapFreshReadback", hr) << " removed=" << hr_text("reason", device->GetDeviceRemovedReason()) << "\r\n";
            if (SUCCEEDED(hr)) context->Unmap(fresh, 0);
            release(fresh);
            if (FAILED(hr)) goto done;
        }
        for (UINT frame = 0; frame < 12; ++frame) {
            ID3D11Texture2D *surface = nullptr;
            hr = device->CreateTexture2D(&td, nullptr, &surface);
            if (FAILED(hr)) { log << hr_text("createReadback", hr) << " frame=" << frame; goto done; }
            staging_surfaces.push_back(surface);
            context->CopySubresourceRegion(surface, 0, 0, 0, 0, decoded_surfaces[frame], 0, nullptr);
        }
        context->Flush();
        log << hr_text("deviceAfterCopy", device->GetDeviceRemovedReason()) << "\r\n";

        double total_error = 0;
        uint64_t compared = 0;
        uint64_t pixels_over_12 = 0;
        UINT first_y = 0, first_uv = 0;
        for (UINT frame = 0; frame < 12; ++frame) {
            D3D11_MAPPED_SUBRESOURCE map{};
            hr = context->Map(staging_surfaces[frame], 0, D3D11_MAP_READ, 0, &map);
            if (FAILED(hr)) { log << hr_text("mapFrame", hr) << " frame=" << frame << " removed=" << hr_text("reason", device->GetDeviceRemovedReason()); goto done; }
            const uint8_t *actual = static_cast<const uint8_t *>(map.pData);
            const uint8_t *reference_frame = expected.data() + (size_t)frame * frame_bytes;
            if (frame == 0) { first_y = actual[0]; first_uv = actual[(size_t)map.RowPitch * kHeight]; }
            for (UINT y = 0; y < kHeight; ++y) for (UINT x = 0; x < kWidth; ++x) {
                const int diff = abs((int)actual[(size_t)y * map.RowPitch + x] - (int)reference_frame[(size_t)y * kWidth + x]);
                total_error += diff; compared++; pixels_over_12 += diff > 12;
            }
            const uint8_t *actual_uv = actual + (size_t)map.RowPitch * kHeight;
            const uint8_t *reference_uv = reference_frame + (size_t)kWidth * kHeight;
            for (UINT y = 0; y < kHeight / 2; ++y) for (UINT x = 0; x < kWidth; ++x) {
                const int diff = abs((int)actual_uv[(size_t)y * map.RowPitch + x] - (int)reference_uv[(size_t)y * kWidth + x]);
                total_error += diff; compared++; pixels_over_12 += diff > 12;
            }
            context->Unmap(staging_surfaces[frame], 0);
        }
        const double mean_error = compared ? total_error / compared : 255.0;
        const double large_error_percent = compared ? 100.0 * pixels_over_12 / compared : 100.0;
        log << "framesSubmitted=" << (12 + kPadFrames) << " framesCompared=12 separateNv12Surfaces=yes firstY=" << first_y << " firstUV=" << first_uv
            << " meanAbsDiff=" << mean_error << " pixelsDiffOver12Percent=" << large_error_percent
            << " result=" << ((mean_error <= 2.0 && large_error_percent <= 0.1) ? "PASS" : "FAIL");
        hr = (mean_error <= 2.0 && large_error_percent <= 0.1) ? S_OK : E_FAIL;
    }

done:
    if (FAILED(hr)) log << "\r\n" << hr_text("failure", hr);
    for (auto *surface : staging_surfaces) release(surface);
    for (auto *surface : decoded_surfaces) release(surface);
    release(decoder);
    for (auto *view : views) release(view);
    release(video_context); release(video_device); release(context); release(device);
    report(log.str(), hr);
    return SUCCEEDED(hr) ? 0 : 1;
}

int main(int argc, char **argv)
{
    const bool decode = argc > 1 && !strcmp(argv[1], "--decode");
    return run(decode);
}
