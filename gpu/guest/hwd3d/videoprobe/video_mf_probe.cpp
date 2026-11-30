#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

template <typename T> static void release(T*& value) { if (value) { value->Release(); value = nullptr; } }

static int fail(const char *step, HRESULT hr)
{
    std::printf("%s=0x%08lx\r\n", step, (unsigned long)hr);
    return 1;
}

static HRESULT compile_shader(const char *source, const char *entry, const char *target, ID3DBlob **out)
{
    ID3DBlob *errors = nullptr;
    HRESULT hr = D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, entry, target,
                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errors);
    if (FAILED(hr) && errors && errors->GetBufferPointer())
        std::printf("shader %s: %.*s\r\n", entry, (int)errors->GetBufferSize(),
                    (const char *)errors->GetBufferPointer());
    release(errors);
    return hr;
}

static LRESULT CALLBACK playback_window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_CLOSE) { DestroyWindow(hwnd); return 0; }
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

int main(int argc, char **argv)
{
    constexpr wchar_t kClip[] = L"C:\\HyperWin\\gpu\\probe\\hyperwin_video_probe.mp4";
    const bool playback = argc > 1 && strcmp(argv[1], "--playback") == 0;
    if (playback) {
        if (!freopen("C:\\HyperWin\\gpu\\probe\\video-mf-playback-result.txt", "w", stdout))
            return fail("OpenPlaybackResult", E_FAIL);
        setvbuf(stdout, nullptr, _IONBF, 0);
    }
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) return fail("MFStartup", hr);

    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    ID3D11VideoDevice *video_device = nullptr;
    IMFDXGIDeviceManager *manager = nullptr;
    IMFAttributes *attributes = nullptr;
    IMFMediaType *output_type = nullptr;
    IMFMediaType *current_type = nullptr;
    IMFSourceReader *reader = nullptr;
    ID3D11Texture2D *sample_texture = nullptr, *shader_target = nullptr, *shader_readback = nullptr;
    ID3D11ShaderResourceView *plane_srvs[2]{};
    ID3D11RenderTargetView *shader_rtv = nullptr;
    ID3D11VertexShader *sample_vs = nullptr;
    ID3D11PixelShader *sample_ps = nullptr, *playback_ps = nullptr;
    IDXGISwapChain *swapchain = nullptr;
    ID3D11RenderTargetView *swap_rtv = nullptr;
    HWND playback_window = nullptr;
    UINT reset_token = 0;
    GUID subtype{};
    UINT32 width = 0, height = 0;
    UINT frames = 0, dxgi_frames = 0;
    UINT playback_frames = 0;
    ULONGLONG playback_start_ms = 0;
    LONGLONG first_pts = -1, last_pts = -1;
    UINT first_y = 0, first_uv = 0;
    uint64_t compared = 0, bytes_over_12 = 0, frame_bytes = 0;
    double total_error = 0;
    uint32_t nv12_plane_srvs = 0;
    uint32_t shader_sample_max_diff = 0;
    uint64_t shader_sample_diff_count = 0, shader_sample_pixels = 0;
    bool monotonic = true;
    D3D_FEATURE_LEVEL feature_level{};
    DWORD flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const char *stage = "D3D11CreateDevice";
    std::vector<uint8_t> reference;

    if (playback) {
        WNDCLASSW wc{};
        wc.lpfnWndProc = playback_window_proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"HyperWinVideoPlaybackProbe";
        RegisterClassW(&wc);
        RECT window_rect{0, 0, 640, 480};
        AdjustWindowRect(&window_rect, WS_OVERLAPPEDWINDOW, FALSE);
        playback_window = CreateWindowExW(0, wc.lpszClassName, L"HyperWin H.264 hardware playback probe",
            WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, window_rect.right - window_rect.left,
            window_rect.bottom - window_rect.top, nullptr, nullptr, wc.hInstance, nullptr);
        if (!playback_window) { MFShutdown(); return fail("CreatePlaybackWindow", HRESULT_FROM_WIN32(GetLastError())); }
        std::printf("playback window created; starting Media Foundation D3D11 decode\r\n");
    }
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0,
                           D3D11_SDK_VERSION, &device, &feature_level, &context);
    if (FAILED(hr)) { release(context); release(device); MFShutdown(); return fail("D3D11CreateDevice", hr); }
    stage = "QueryVideoDevice";
    hr = device->QueryInterface(__uuidof(ID3D11VideoDevice), (void **)&video_device);
    if (FAILED(hr)) { release(context); release(device); MFShutdown(); return fail("QueryVideoDevice", hr); }
    stage = "MFCreateDXGIDeviceManager";
    hr = MFCreateDXGIDeviceManager(&reset_token, &manager);
    if (FAILED(hr)) goto done;
    stage = "ResetDevice";
    hr = manager->ResetDevice(device, reset_token);
    if (FAILED(hr)) goto done;
    stage = "MFCreateAttributes";
    hr = MFCreateAttributes(&attributes, 2);
    if (FAILED(hr)) goto done;
    stage = "SetD3DManagerAttribute";
    hr = attributes->SetUnknown(MF_SOURCE_READER_D3D_MANAGER, manager);
    if (FAILED(hr)) goto done;
    stage = "EnableHardwareTransforms";
    hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    if (FAILED(hr)) goto done;
    stage = "CreateSourceReader";
    hr = MFCreateSourceReaderFromURL(kClip, attributes, &reader);
    if (FAILED(hr)) goto done;
    stage = "MFCreateOutputType";
    hr = MFCreateMediaType(&output_type);
    if (FAILED(hr)) goto done;
    stage = "SetOutputMajorType";
    hr = output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    if (SUCCEEDED(hr)) hr = output_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
    stage = "SetCurrentMediaType";
    if (SUCCEEDED(hr)) hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, output_type);
    if (FAILED(hr)) goto done;
    stage = "GetCurrentMediaType";
    hr = reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, &current_type);
    if (FAILED(hr)) goto done;

    current_type->GetGUID(MF_MT_SUBTYPE, &subtype);
    MFGetAttributeSize(current_type, MF_MT_FRAME_SIZE, &width, &height);
    if (subtype != MFVideoFormat_NV12 || !width || !height || width > 8192 || height > 8192 ||
        ((width | height) & 1)) { hr = E_INVALIDARG; goto done; }
    if (playback) {
        IDXGIDevice *dxgi_device = nullptr;
        IDXGIAdapter *adapter = nullptr;
        IDXGIFactory *factory = nullptr;
        stage = "GetPlaybackDxgiDevice";
        hr = device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_device);
        if (SUCCEEDED(hr)) hr = dxgi_device->GetAdapter(&adapter);
        if (SUCCEEDED(hr)) hr = adapter->GetParent(__uuidof(IDXGIFactory), (void **)&factory);
        if (SUCCEEDED(hr)) {
            DXGI_SWAP_CHAIN_DESC sd{};
            sd.BufferDesc.Width = width * 2;
            sd.BufferDesc.Height = height * 2;
            sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = 2;
            sd.OutputWindow = playback_window;
            sd.Windowed = TRUE;
            sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
            stage = "CreatePlaybackSwapchain";
            hr = factory->CreateSwapChain(device, &sd, &swapchain);
        }
        if (SUCCEEDED(hr) && swapchain) {
            ID3D11Texture2D *backbuffer = nullptr;
            hr = swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&backbuffer);
            if (SUCCEEDED(hr)) hr = device->CreateRenderTargetView(backbuffer, nullptr, &swap_rtv);
            release(backbuffer);
        }
        release(factory); release(adapter); release(dxgi_device);
        if (FAILED(hr) || !swapchain || !swap_rtv) goto done;
    }
    {
        D3D11_TEXTURE2D_DESC sample_desc{};
        sample_desc.Width = width;
        sample_desc.Height = height;
        sample_desc.MipLevels = 1;
        sample_desc.ArraySize = 1;
        sample_desc.Format = DXGI_FORMAT_NV12;
        sample_desc.SampleDesc.Count = 1;
        sample_desc.Usage = D3D11_USAGE_DEFAULT;
        sample_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        HRESULT sample_hr = device->CreateTexture2D(&sample_desc, nullptr, &sample_texture);
        if (SUCCEEDED(sample_hr) && sample_texture) {
            const DXGI_FORMAT plane_formats[] = {DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R8G8_UNORM};
            for (UINT plane = 0; plane < 2; ++plane) {
                D3D11_SHADER_RESOURCE_VIEW_DESC view_desc{};
                view_desc.Format = plane_formats[plane];
                view_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                view_desc.Texture2D.MostDetailedMip = 0;
                view_desc.Texture2D.MipLevels = 1;
                sample_hr = device->CreateShaderResourceView(sample_texture, &view_desc, &plane_srvs[plane]);
                if (SUCCEEDED(sample_hr) && plane_srvs[plane]) nv12_plane_srvs |= 1u << plane;
            }
        }
        if (nv12_plane_srvs != 3) { hr = E_FAIL; stage = "CreateNv12PlaneSrvs"; goto done; }
    }
    {
        D3D11_TEXTURE2D_DESC target_desc{};
        target_desc.Width = width;
        target_desc.Height = height;
        target_desc.MipLevels = 1;
        target_desc.ArraySize = 1;
        target_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        target_desc.SampleDesc.Count = 1;
        target_desc.Usage = D3D11_USAGE_DEFAULT;
        target_desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        stage = "CreateShaderTarget";
        hr = device->CreateTexture2D(&target_desc, nullptr, &shader_target);
        if (FAILED(hr) || !shader_target) goto done;
        stage = "CreateShaderTargetRtv";
        hr = device->CreateRenderTargetView(shader_target, nullptr, &shader_rtv);
        if (FAILED(hr) || !shader_rtv) goto done;
        D3D11_TEXTURE2D_DESC readback_desc = target_desc;
        readback_desc.Usage = D3D11_USAGE_STAGING;
        readback_desc.BindFlags = 0;
        readback_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        stage = "CreateShaderReadback";
        hr = device->CreateTexture2D(&readback_desc, nullptr, &shader_readback);
        if (FAILED(hr) || !shader_readback) goto done;

        static const char shader[] =
            "Texture2D<float> YPlane : register(t0);"
            "Texture2D<float2> UVPlane : register(t1);"
            "struct VOut { float4 position : SV_Position; };"
            "VOut VSMain(uint id : SV_VertexID) {"
            " float2 p = float2((id << 1) & 2, id & 2);"
            " VOut o; o.position = float4(p * float2(2, -2) + float2(-1, 1), 0, 1); return o; }"
            "float4 PSMain(VOut i) : SV_Target {"
            " int2 xy = int2(i.position.xy);"
            " float y = YPlane.Load(int3(xy, 0));"
            " float2 uv = UVPlane.Load(int3(xy / 2, 0));"
            " return float4(y, uv, 1); }"
            "float4 PSPlayback(VOut i) : SV_Target {"
            " int2 xy = int2(i.position.xy * 0.5);"
            " float y = (YPlane.Load(int3(xy, 0)) * 255.0 - 16.0) / 219.0;"
            " float2 c = (UVPlane.Load(int3(xy / 2, 0)) * 255.0 - 128.0) / 224.0;"
            " float3 rgb = float3(y + 1.596027*c.y, y - 0.391762*c.x - 0.812968*c.y, y + 2.017232*c.x);"
            " return float4(saturate(rgb), 1); }";
        ID3DBlob *vs = nullptr, *ps = nullptr;
        stage = "CompileSampleVertexShader";
        hr = compile_shader(shader, "VSMain", "vs_4_0", &vs);
        if (SUCCEEDED(hr)) {
            stage = "CompileSamplePixelShader";
            hr = compile_shader(shader, "PSMain", "ps_4_0", &ps);
        }
        if (SUCCEEDED(hr)) {
            stage = "CreateSampleVertexShader";
            hr = device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &sample_vs);
        }
        if (SUCCEEDED(hr)) {
            stage = "CreateSamplePixelShader";
            hr = device->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &sample_ps);
        }
        if (SUCCEEDED(hr) && playback) {
            ID3DBlob *playback_blob = nullptr;
            stage = "CompilePlaybackPixelShader";
            hr = compile_shader(shader, "PSPlayback", "ps_4_0", &playback_blob);
            if (SUCCEEDED(hr)) {
                stage = "CreatePlaybackPixelShader";
                hr = device->CreatePixelShader(playback_blob->GetBufferPointer(), playback_blob->GetBufferSize(), nullptr, &playback_ps);
            }
            release(playback_blob);
        }
        release(vs);
        release(ps);
        if (FAILED(hr)) goto done;
        if (playback) { ShowWindow(playback_window, SW_SHOW); UpdateWindow(playback_window); }
    }
    {
        std::ifstream ref("C:\\HyperWin\\gpu\\probe\\reference.nv12", std::ios::binary);
        frame_bytes = uint64_t(width) * height * 3 / 2;
        if (!ref.is_open()) {
            hr = E_INVALIDARG;
            stage = "OpenReference";
            goto done;
        }
        reference.assign(std::istreambuf_iterator<char>(ref), std::istreambuf_iterator<char>());
        if (frame_bytes > SIZE_MAX / 12 || reference.size() != frame_bytes * 12) {
            hr = E_INVALIDARG;
            stage = "LoadReference";
            goto done;
        }
    }

    for (UINT read = 0; read < 600; ++read) {
        DWORD stream = 0, sample_flags = 0;
        LONGLONG pts = 0;
        IMFSample *sample = nullptr;
        stage = "ReadSample";
        hr = reader->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &stream, &sample_flags, &pts, &sample);
        if (FAILED(hr)) { release(sample); goto done; }
        if (sample_flags & MF_SOURCE_READERF_ERROR) { release(sample); hr = E_FAIL; goto done; }
        if (sample) {
            if (frames >= 12) { release(sample); break; }
            if (first_pts < 0) first_pts = pts;
            if (playback && !playback_start_ms) playback_start_ms = GetTickCount64();
            if (last_pts >= 0 && pts < last_pts) monotonic = false;
            last_pts = pts;
            IMFMediaBuffer *buffer = nullptr;
            stage = "ConvertToContiguousBuffer";
            hr = sample->ConvertToContiguousBuffer(&buffer);
            if (FAILED(hr) || !buffer) { release(buffer); release(sample); goto done; }
            IMFDXGIBuffer *dxgi_buffer = nullptr;
            stage = "QueryIMFDXGIBuffer";
            hr = buffer->QueryInterface(__uuidof(IMFDXGIBuffer), (void **)&dxgi_buffer);
            if (FAILED(hr) || !dxgi_buffer) { release(dxgi_buffer); release(buffer); release(sample); goto done; }
            ID3D11Texture2D *texture = nullptr;
            stage = "GetDecodedTexture";
            hr = dxgi_buffer->GetResource(__uuidof(ID3D11Texture2D), (void **)&texture);
            UINT subresource = 0;
            if (SUCCEEDED(hr)) hr = dxgi_buffer->GetSubresourceIndex(&subresource);
            if (FAILED(hr) || !texture) {
                release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            if (desc.Format != DXGI_FORMAT_NV12 || desc.Width != width || desc.Height != height ||
                desc.MipLevels != 1 || desc.ArraySize < 2 || subresource >= desc.ArraySize) {
                hr = E_INVALIDARG; stage = "ValidateDecodedTexture";
                release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            stage = "CopyDecodedSliceToShaderTexture";
            context->CopySubresourceRegion(sample_texture, 0, 0, 0, 0, texture, subresource, nullptr);
            D3D11_TEXTURE2D_DESC staging_desc = desc;
            staging_desc.ArraySize = 1;
            staging_desc.Usage = D3D11_USAGE_STAGING;
            staging_desc.BindFlags = 0;
            staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            staging_desc.MiscFlags = 0;
            ID3D11Texture2D *staging = nullptr;
            stage = "CreateReadbackTexture";
            hr = device->CreateTexture2D(&staging_desc, nullptr, &staging);
            if (FAILED(hr) || !staging) {
                release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            stage = "CopyShaderTextureToStaging";
            context->CopyResource(staging, sample_texture);
            context->Flush();
            D3D11_MAPPED_SUBRESOURCE map{};
            stage = "MapDecodedReadback";
            hr = context->Map(staging, 0, D3D11_MAP_READ, 0, &map);
            if (FAILED(hr)) {
                release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            const uint8_t *actual = static_cast<const uint8_t*>(map.pData);
            const uint8_t *expected = reference.data() + size_t(frames) * frame_bytes;
            if (map.RowPitch < width) {
                context->Unmap(staging, 0);
                hr = E_FAIL; stage = "ValidateReadbackPitch";
                release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            if (frames == 0) { first_y = actual[0]; first_uv = actual[size_t(map.RowPitch) * height]; }
            double frame_error = 0;
            uint64_t frame_compared = 0, frame_bytes_over_12 = 0;
            UINT frame_max_diff = 0;
            for (UINT row = 0; row < height + height / 2; ++row) {
                const uint8_t *actual_row = actual + size_t(row) * map.RowPitch;
                const uint8_t *expected_row = expected + size_t(row) * width;
                for (UINT col = 0; col < width; ++col) {
                    const int diff = abs(int(actual_row[col]) - int(expected_row[col]));
                    total_error += diff;
                    compared++;
                    bytes_over_12 += diff > 12;
                    frame_error += diff;
                    frame_compared++;
                    frame_bytes_over_12 += diff > 12;
                    if ((UINT)diff > frame_max_diff) frame_max_diff = (UINT)diff;
                }
            }
            context->Unmap(staging, 0);
            context->OMSetRenderTargets(1, &shader_rtv, nullptr);
            D3D11_VIEWPORT viewport{0.0f, 0.0f, (float)width, (float)height, 0.0f, 1.0f};
            context->RSSetViewports(1, &viewport);
            context->IASetInputLayout(nullptr);
            context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            context->VSSetShader(sample_vs, nullptr, 0);
            context->PSSetShader(sample_ps, nullptr, 0);
            context->PSSetShaderResources(0, 2, plane_srvs);
            context->Draw(3, 0);
            ID3D11ShaderResourceView *null_srvs[2]{};
            context->PSSetShaderResources(0, 2, null_srvs);
            ID3D11RenderTargetView *null_rtv = nullptr;
            context->OMSetRenderTargets(1, &null_rtv, nullptr);
            context->CopyResource(shader_readback, shader_target);
            context->Flush();
            D3D11_MAPPED_SUBRESOURCE shader_map{};
            stage = "MapShaderSampleReadback";
            hr = context->Map(shader_readback, 0, D3D11_MAP_READ, 0, &shader_map);
            if (FAILED(hr)) {
                release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            const uint8_t *shader_pixels = static_cast<const uint8_t*>(shader_map.pData);
            const uint8_t *expected_uv = expected + size_t(width) * height;
            if (shader_map.RowPitch < width * 4) {
                context->Unmap(shader_readback, 0);
                hr = E_FAIL; stage = "ValidateShaderSamplePitch";
                release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
            }
            for (UINT row = 0; row < height; ++row) {
                const uint8_t *out = shader_pixels + size_t(row) * shader_map.RowPitch;
                for (UINT col = 0; col < width; ++col) {
                    const size_t uv_at = size_t(row / 2) * width + (col & ~1u);
                    const uint8_t want[4] = {expected[size_t(row) * width + col], expected_uv[uv_at],
                                             expected_uv[uv_at + 1], 255};
                    for (UINT ch = 0; ch < 4; ++ch) {
                        const uint32_t diff = (uint32_t)abs(int(out[size_t(col) * 4 + ch]) - int(want[ch]));
                        if (diff) shader_sample_diff_count++;
                        if (diff > shader_sample_max_diff) shader_sample_max_diff = diff;
                    }
                    shader_sample_pixels++;
                }
            }
            context->Unmap(shader_readback, 0);
            // The staging maps above wait for the copy and shader draw to finish. Release the
            // decoder's array slot before pacing Present so MF can recycle its output pool.
            release(staging);
            release(texture);
            release(dxgi_buffer);
            release(buffer);
            release(sample);
            if (playback) {
                // Media Foundation timestamps use 100-ns units; convert to milliseconds.
                const ULONGLONG due = playback_start_ms + (ULONGLONG)((pts - first_pts) / 10000);
                while (GetTickCount64() < due) {
                    MSG message;
                    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&message);
                        DispatchMessageW(&message);
                    }
                    Sleep(1);
                }
                context->OMSetRenderTargets(1, &swap_rtv, nullptr);
                D3D11_VIEWPORT playback_viewport{0.0f, 0.0f, (float)(width * 2), (float)(height * 2), 0.0f, 1.0f};
                context->RSSetViewports(1, &playback_viewport);
                context->VSSetShader(sample_vs, nullptr, 0);
                context->PSSetShader(playback_ps, nullptr, 0);
                context->PSSetShaderResources(0, 2, plane_srvs);
                context->Draw(3, 0);
                context->PSSetShaderResources(0, 2, null_srvs);
                context->OMSetRenderTargets(1, &null_rtv, nullptr);
                stage = "PresentPlaybackFrame";
                hr = swapchain->Present(1, 0);
                if (FAILED(hr)) {
                    release(staging); release(texture); release(dxgi_buffer); release(buffer); release(sample); goto done;
                }
                playback_frames++;
                std::printf("presented frame=%u pts=%lld\r\n", frames, (long long)pts);
            }
            std::printf("frame=%u subresource=%u meanAbsDiff=%.4f maxDiff=%u bytesDiffOver12Percent=%.4f\r\n",
                        frames, subresource, frame_compared ? frame_error / frame_compared : 255.0,
                        frame_max_diff, frame_compared ? 100.0 * frame_bytes_over_12 / frame_compared : 100.0);
            dxgi_frames++;
            frames++;
        }
        if (sample_flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
    }
    {
    const double mean_error = compared ? total_error / compared : 255.0;
    const double over_12_percent = compared ? 100.0 * bytes_over_12 / compared : 100.0;
    const bool passed = frames == 12 && dxgi_frames == frames && (!playback || playback_frames == frames) &&
                        compared == reference.size() && monotonic && mean_error <= 2.0 && over_12_percent <= 0.1 &&
                        shader_sample_pixels == uint64_t(width) * height * frames && shader_sample_max_diff <= 1;
    std::printf("adapter=HyperWin D3D11 featureLevel=0x%x format=NV12 size=%ux%u nv12PlaneSrvs=0x%x frames=%u dxgiTextures=%u playback=%s presented=%u firstPts=%lld lastPts=%lld monotonic=%s firstY=%u firstUV=%u meanAbsDiff=%.4f bytesDiffOver12Percent=%.4f shaderSamplePixels=%llu shaderSampleByteDiffs=%llu shaderSampleMaxDiff=%u result=%s\r\n",
                (unsigned)feature_level, width, height, nv12_plane_srvs, frames, dxgi_frames, playback ? "yes" : "no", playback_frames, (long long)first_pts,
                (long long)last_pts, monotonic ? "yes" : "no", first_y, first_uv, mean_error, over_12_percent,
                (unsigned long long)shader_sample_pixels, (unsigned long long)shader_sample_diff_count, shader_sample_max_diff,
                passed ? "PASS" : "FAIL");
    if (playback) {
        const ULONGLONG hold_until = GetTickCount64() + 2000;
        while (GetTickCount64() < hold_until) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            Sleep(10);
        }
    }
    hr = passed ? S_OK : E_FAIL;
    }

done:
    if (FAILED(hr)) fail(stage, hr);
    release(sample_ps);
    release(playback_ps);
    release(sample_vs);
    release(shader_readback);
    release(shader_rtv);
    release(shader_target);
    release(plane_srvs[0]);
    release(plane_srvs[1]);
    release(sample_texture);
    release(swap_rtv);
    release(swapchain);
    if (playback_window) DestroyWindow(playback_window);
    release(reader);
    release(current_type);
    release(output_type);
    release(attributes);
    release(manager);
    release(video_device);
    release(context);
    release(device);
    MFShutdown();
    return FAILED(hr) ? 1 : 0;
}
