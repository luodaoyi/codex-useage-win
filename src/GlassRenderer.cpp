#include "GlassRenderer.h"
#include "GlassShader.h"

#include <d3dcompiler.h>
#include <dwmapi.h>
#include <wincodec.h>
#include <cmath>
#include <cstring>
#include <limits>
#include <algorithm>

using Microsoft::WRL::ComPtr;
namespace {
constexpr int kPadding = 64;
struct Parameters {
    float width, height, roiWidth, roiHeight;
    float originX, originY, radius, strength;
    float frosted, light, ready, dpi;
    float screenX, screenY, screenWidth, screenHeight;
    float rotation, padding[3];
};
static_assert(sizeof(Parameters) == 80);

HRESULT EncodeSharePng(const std::vector<uint8_t>& pixels, UINT width, UINT height,
    std::vector<uint8_t>& png) {
    struct Apartment {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        ~Apartment() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } apartment;
    if (FAILED(apartment.hr) && apartment.hr != RPC_E_CHANGED_MODE) return apartment.hr;
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->SetSize(width, height);
    if (FAILED(hr)) return hr;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    hr = frame->SetPixelFormat(&format);
    if (FAILED(hr)) return hr;
    if (format != GUID_WICPixelFormat32bppBGRA) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
    hr = frame->WritePixels(height, width * 4, static_cast<UINT>(pixels.size()),
        const_cast<BYTE*>(pixels.data()));
    if (FAILED(hr)) return hr;
    hr = frame->Commit();
    if (FAILED(hr)) return hr;
    hr = encoder->Commit();
    if (FAILED(hr)) return hr;
    STATSTG stat{};
    hr = stream->Stat(&stat, STATFLAG_NONAME);
    if (FAILED(hr)) return hr;
    if (stat.cbSize.QuadPart > std::numeric_limits<ULONG>::max()) return E_OUTOFMEMORY;
    hr = stream->Seek({}, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    png.resize(static_cast<size_t>(stat.cbSize.QuadPart));
    ULONG read = 0;
    hr = stream->Read(png.data(), static_cast<ULONG>(png.size()), &read);
    if (FAILED(hr)) return hr;
    return read == png.size() ? S_OK : STG_E_READFAULT;
}

HRESULT ReadTexture(ID3D11Device* device, ID3D11DeviceContext* gpu,
    ID3D11Texture2D* texture, const D3D11_BOX& region, std::vector<uint8_t>& pixels) {
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    desc.Width = region.right - region.left;
    desc.Height = region.bottom - region.top;
    desc.MipLevels = desc.ArraySize = 1;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = desc.MiscFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    HRESULT hr = device->CreateTexture2D(&desc, nullptr, &staging);
    if (FAILED(hr)) return hr;
    gpu->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, 0, &region);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    hr = gpu->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) return hr;
    struct Unmap {
        ID3D11DeviceContext* gpu;
        ID3D11Texture2D* texture;
        ~Unmap() { gpu->Unmap(texture, 0); }
    } unmap{gpu, staging.Get()};
    const size_t stride = static_cast<size_t>(desc.Width) * 4;
    pixels.resize(stride * desc.Height);
    for (UINT y = 0; y < desc.Height; ++y)
        std::memcpy(pixels.data() + y * stride,
            static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch, stride);
    return S_OK;
}

}

bool GlassRenderer::SetWindowExcluded(HWND window, bool excluded) {
    // Like Atrium, exclude only from Desktop Duplication when available.
    // WDA is the documented alternative, but also hides the widget in recordings.
    struct Data { DWORD attribute; PVOID value; SIZE_T size; };
    using SetAttribute = BOOL(WINAPI*)(HWND, Data*);
    auto set = reinterpret_cast<SetAttribute>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    BOOL enabled = excluded ? TRUE : FALSE;
    Data data{24, &enabled, sizeof(enabled)}; // WCA_EXCLUDED_FROM_DDA
    if (set && set(window, &data)) return true;
    return SetWindowDisplayAffinity(window, excluded ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE) != FALSE;
}

void GlassRenderer::SetExtraExcludedWindow(HWND child) {
    if (extraExcluded_) SetWindowExcluded(extraExcluded_, false);
    extraExcluded_ = child;
    if (extraExcluded_) SetWindowExcluded(extraExcluded_, liveMode_);
}

void GlassRenderer::SetLiveMode(bool live) {
    liveMode_ = live;
    if (!live) capture_.Reset();
    exclusion_ = window_ && SetWindowExcluded(window_, live);
    if (extraExcluded_) SetWindowExcluded(extraExcluded_, live);
}

void GlassRenderer::Reset() {
    if (window_) SetWindowExcluded(window_, false);
    if (extraExcluded_) SetWindowExcluded(extraExcluded_, false);
    window_ = extraExcluded_ = nullptr;
    exclusion_ = false;
    if (drawing_) drawing_->SetTarget(nullptr);
    canvas_.Reset(); view_.Reset(); backdropView_.Reset(); backdrop_.Reset();
    backdropTarget_.Reset(); desktop_.Reset(); desktopView_.Reset(); copy_.Reset();
    capture_.Reset(); output_.Reset(); drawing_.Reset(); visual_.Reset();
    target_.Reset(); composition_.Reset(); swap_.Reset(); vertex_.Reset();
    pixel_.Reset(); parameters_.Reset(); sampler_.Reset(); gpu_.Reset(); device_.Reset();
    width_ = height_ = 0;
    monitor_ = nullptr;
    hasBackdrop_ = false;
    retryAt_ = 0;
}

HRESULT GlassRenderer::Initialize(HWND window) {
    window_ = window;
    monitor_ = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
    exclusion_ = liveMode_ && SetWindowExcluded(window, true);
    if (liveMode_ && extraExcluded_) SetWindowExcluded(extraExcluded_, true);
    ComPtr<IDXGIFactory1> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IDXGIAdapter1> selected;
    for (UINT a = 0; !output_; ++a) {
        ComPtr<IDXGIAdapter1> adapter;
        hr = factory->EnumAdapters1(a, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr)) return hr;
        for (UINT n = 0; ; ++n) {
            ComPtr<IDXGIOutput> output;
            hr = adapter->EnumOutputs(n, &output);
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            if (FAILED(hr)) return hr;
            DXGI_OUTPUT_DESC desc{};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == monitor_) {
                hr = output.As(&output_);
                if (FAILED(hr)) return hr;
                selected = adapter;
                monitorRect_ = desc.DesktopCoordinates;
                break;
            }
        }
    }
    if (!selected) return DXGI_ERROR_NOT_FOUND;
    hr = D3D11CreateDevice(selected.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &gpu_);
    if (FAILED(hr)) return hr;
    ComPtr<IDXGIDevice> dxgi;
    hr = device_.As(&dxgi);
    if (FAILED(hr)) return hr;
    ComPtr<ID2D1Factory1> d2d;
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d));
    if (FAILED(hr)) return hr;
    ComPtr<ID2D1Device> drawingDevice;
    hr = d2d->CreateDevice(dxgi.Get(), &drawingDevice);
    if (FAILED(hr)) return hr;
    hr = drawingDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &drawing_);
    if (FAILED(hr)) return hr;
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = desc.Height = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    ComPtr<IDXGIFactory2> factory2;
    hr = factory.As(&factory2);
    if (FAILED(hr)) return hr;
    hr = factory2->CreateSwapChainForComposition(device_.Get(), &desc, nullptr, &swap_);
    if (FAILED(hr)) return hr;
    hr = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&composition_));
    if (FAILED(hr)) return hr;
    hr = composition_->CreateTargetForHwnd(window, FALSE, &target_);
    if (FAILED(hr)) return hr;
    hr = composition_->CreateVisual(&visual_);
    if (FAILED(hr)) return hr;
    hr = visual_->SetContent(swap_.Get());
    if (FAILED(hr)) return hr;
    hr = target_->SetRoot(visual_.Get());
    if (FAILED(hr)) return hr;
    hr = composition_->Commit();
    if (FAILED(hr)) return hr;
    ComPtr<ID3DBlob> vs, ps, errors;
    hr = D3DCompile(kGlassShader, sizeof(kGlassShader) - 1, "GlassShader", nullptr, nullptr,
        "VS", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &errors);
    if (FAILED(hr)) return hr;
    hr = D3DCompile(kGlassShader, sizeof(kGlassShader) - 1, "GlassShader", nullptr, nullptr,
        "PS", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &errors);
    if (FAILED(hr)) return hr;
    hr = device_->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &vertex_);
    if (FAILED(hr)) return hr;
    hr = device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &pixel_);
    if (FAILED(hr)) return hr;
    ps.Reset();
    hr = D3DCompile(kGlassShader, sizeof(kGlassShader) - 1, "GlassShader", nullptr, nullptr,
        "CopyPS", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &errors);
    if (FAILED(hr)) return hr;
    hr = device_->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &copy_);
    if (FAILED(hr)) return hr;
    D3D11_BUFFER_DESC cb{};
    cb.ByteWidth = sizeof(Parameters);
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = device_->CreateBuffer(&cb, nullptr, &parameters_);
    if (FAILED(hr)) return hr;
    D3D11_SAMPLER_DESC sample{};
    sample.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sample.AddressU = sample.AddressV = sample.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sample.MaxLOD = D3D11_FLOAT32_MAX;
    return device_->CreateSamplerState(&sample, &sampler_);
}

HRESULT GlassRenderer::Resize(int width, int height) {
    drawing_->SetTarget(nullptr);
    canvas_.Reset(); view_.Reset(); backdropView_.Reset(); backdropTarget_.Reset(); backdrop_.Reset();
    gpu_->OMSetRenderTargets(0, nullptr, nullptr);
    gpu_->Flush();
    HRESULT hr = swap_->ResizeBuffers(2, width, height, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) return hr;
    ComPtr<ID3D11Texture2D> back;
    hr = swap_->GetBuffer(0, IID_PPV_ARGS(&back));
    if (FAILED(hr)) return hr;
    hr = device_->CreateRenderTargetView(back.Get(), nullptr, &view_);
    if (FAILED(hr)) return hr;
    ComPtr<IDXGISurface> surface;
    hr = back.As(&surface);
    if (FAILED(hr)) return hr;
    auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
    hr = drawing_->CreateBitmapFromDxgiSurface(surface.Get(), &props, &canvas_);
    if (FAILED(hr)) return hr;
    drawing_->SetTarget(canvas_.Get());
    D3D11_TEXTURE2D_DESC tex{};
    tex.Width = width + 2 * kPadding;
    tex.Height = height + 2 * kPadding;
    tex.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    tex.ArraySize = 1;
    tex.SampleDesc.Count = 1;
    tex.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    tex.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    hr = device_->CreateTexture2D(&tex, nullptr, &backdrop_);
    if (FAILED(hr)) return hr;
    hr = device_->CreateShaderResourceView(backdrop_.Get(), nullptr, &backdropView_);
    if (FAILED(hr)) return hr;
    D3D11_RENDER_TARGET_VIEW_DESC roi{};
    roi.Format = tex.Format;
    roi.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    hr = device_->CreateRenderTargetView(backdrop_.Get(), &roi, &backdropTarget_);
    if (FAILED(hr)) return hr;
    width_ = width; height_ = height;
    hasBackdrop_ = false;
    return S_OK;
}

HRESULT GlassRenderer::Ensure(HWND window, int width, int height) {
    if (width <= 0 || height <= 0) return E_INVALIDARG;
    if (monitor_ && monitor_ != MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST)) Reset();
    if (!device_) {
        HRESULT hr = Initialize(window);
        if (FAILED(hr)) { Reset(); return hr; }
    }
    if (width != width_ || height != height_) return Resize(width, height);
    return S_OK;
}

HRESULT GlassRenderer::Capture() {
    if (!exclusion_) return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
    if (!capture_) {
        if (GetTickCount64() < retryAt_) return captureStatus_;
        HRESULT hr = output_->DuplicateOutput(device_.Get(), &capture_);
        if (FAILED(hr)) { retryAt_ = GetTickCount64() + 2000; return hr; }
    }
    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> resource;
    HRESULT hr = capture_->AcquireNextFrame(0, &info, &resource);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return S_FALSE;
    if (FAILED(hr)) {
        capture_.Reset(); hasBackdrop_ = false; desktop_.Reset(); desktopView_.Reset();
        retryAt_ = GetTickCount64() + 1000;
        return hr;
    }
    if (!resource || info.LastPresentTime.QuadPart == 0) {
        HRESULT release = capture_->ReleaseFrame();
        return FAILED(release) ? release : S_FALSE;
    }
    hr = CopyDesktopFrame(resource.Get());
    HRESULT release = capture_->ReleaseFrame();
    return FAILED(hr) ? hr : release;
}

HRESULT GlassRenderer::CopyDesktopFrame(IDXGIResource* resource) {
    ComPtr<ID3D11Texture2D> frame;
    HRESULT hr = resource->QueryInterface(IID_PPV_ARGS(&frame));
    if (FAILED(hr)) return hr;
    D3D11_TEXTURE2D_DESC desc{}, previous{};
    frame->GetDesc(&desc);
    if (desktop_) desktop_->GetDesc(&previous);
    if (!desktop_ || desc.Width != previous.Width || desc.Height != previous.Height
        || desc.Format != previous.Format) {
        desktopView_.Reset();
        desktop_.Reset();
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = desc.CPUAccessFlags = 0;
        desc.Usage = D3D11_USAGE_DEFAULT;
        hr = device_->CreateTexture2D(&desc, nullptr, &desktop_);
        if (FAILED(hr)) return hr;
    }
    if (!desktopView_) {
        hr = device_->CreateShaderResourceView(desktop_.Get(), nullptr, &desktopView_);
        if (FAILED(hr)) return hr;
    }
    DXGI_OUTDUPL_DESC captureDesc{};
    capture_->GetDesc(&captureDesc);
    rotation_ = captureDesc.Rotation;
    gpu_->CopyResource(desktop_.Get(), frame.Get());
    return S_OK;
}

HRESULT GlassRenderer::CaptureBackdropOnce() {
    struct Scope {
        GlassRenderer* renderer;
        bool visible;
        ~Scope() {
            if (!renderer->LiveMode()) renderer->capture_.Reset();
            if (visible) {
                SetWindowExcluded(renderer->window_, false);
                if (renderer->extraExcluded_) SetWindowExcluded(renderer->extraExcluded_, false);
            }
        }
    } scope{this, IsWindowVisible(window_) != FALSE};
    if (!device_ || !output_) return E_UNEXPECTED;
    // A failed pulse is retried by DrawBackdrop after the existing backoff.
    retryAt_ = GetTickCount64() + 1000;
    if (!capture_) {
        HRESULT hr = output_->DuplicateOutput(device_.Get(), &capture_);
        if (FAILED(hr)) return hr;
    }
    if (scope.visible) {
        // Drain the queued frame before excluding the windows.
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        HRESULT hr = capture_->AcquireNextFrame(0, &info, &resource);
        if (SUCCEEDED(hr)) {
            HRESULT released = capture_->ReleaseFrame();
            if (FAILED(released)) return released;
        } else if (hr != DXGI_ERROR_WAIT_TIMEOUT) {
            capture_.Reset();
            return hr;
        }
        if (!SetWindowExcluded(window_, true)) return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
        if (extraExcluded_ && !SetWindowExcluded(extraExcluded_, true))
            return HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED);
        hr = DwmFlush();
        if (FAILED(hr)) return hr;
    }
    for (int attempt = 0; attempt < 6; ++attempt) {
        DXGI_OUTDUPL_FRAME_INFO info{};
        ComPtr<IDXGIResource> resource;
        HRESULT hr = capture_->AcquireNextFrame(80, &info, &resource);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            HRESULT flushed = DwmFlush();
            if (FAILED(flushed)) return flushed;
            continue;
        }
        if (FAILED(hr)) {
            capture_.Reset();
            return hr;
        }
        if (!resource || info.LastPresentTime.QuadPart == 0) {
            HRESULT released = capture_->ReleaseFrame();
            if (FAILED(released)) return released;
            HRESULT flushed = DwmFlush();
            if (FAILED(flushed)) return flushed;
            continue;
        }
        hr = CopyDesktopFrame(resource.Get());
        HRESULT released = capture_->ReleaseFrame();
        if (FAILED(hr)) return hr;
        if (FAILED(released)) return released;
        retryAt_ = 0;
        return S_OK;
    }
    if (!scope.visible) retryAt_ = 0;
    return DXGI_ERROR_WAIT_TIMEOUT;
}

HRESULT GlassRenderer::DrawBackdrop(bool frosted, int strength, bool light) {
    if (liveMode_) captureStatus_ = Capture();
    else if (!desktopView_ && GetTickCount64() >= retryAt_) captureStatus_ = CaptureBackdropOnce();
    const float dpi = GetDpiForWindow(window_) / 96.0f;
    POINT position{};
    ClientToScreen(window_, &position);
    Parameters values{static_cast<float>(width_), static_cast<float>(height_),
        static_cast<float>(width_ + 2 * kPadding), static_cast<float>(height_ + 2 * kPadding),
        kPadding, kPadding, std::min(22.0f * dpi, std::min(width_, height_) * 0.5f - 1),
        std::clamp(strength, 0, 100) / 100.0f, frosted ? 1.f : 0.f, light ? 1.f : 0.f,
        desktopView_ ? 1.f : 0.f, dpi,
        static_cast<float>(position.x - monitorRect_.left - kPadding),
        static_cast<float>(position.y - monitorRect_.top - kPadding),
        static_cast<float>(monitorRect_.right - monitorRect_.left),
        static_cast<float>(monitorRect_.bottom - monitorRect_.top), static_cast<float>(rotation_), {}};
    gpu_->UpdateSubresource(parameters_.Get(), 0, nullptr, &values, 0, 0);
    const float clear[4]{};
    gpu_->ClearRenderTargetView(view_.Get(), clear);
    ID3D11RenderTargetView* view = view_.Get();
    gpu_->OMSetRenderTargets(1, &view, nullptr);
    gpu_->OMSetBlendState(nullptr, nullptr, 0xffffffff);
    gpu_->RSSetState(nullptr);
    D3D11_VIEWPORT viewport{0, 0, static_cast<float>(width_), static_cast<float>(height_), 0, 1};
    gpu_->RSSetViewports(1, &viewport);
    gpu_->IASetInputLayout(nullptr);
    gpu_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    gpu_->VSSetShader(vertex_.Get(), nullptr, 0);
    ID3D11Buffer* parameters = parameters_.Get();
    gpu_->PSSetConstantBuffers(0, 1, &parameters);
    ID3D11SamplerState* sampler = sampler_.Get();
    gpu_->PSSetSamplers(0, 1, &sampler);
    ID3D11ShaderResourceView* empty = nullptr;
    if (desktopView_) {
        ID3D11RenderTargetView* roi = backdropTarget_.Get();
        gpu_->OMSetRenderTargets(1, &roi, nullptr);
        viewport.Width = values.roiWidth; viewport.Height = values.roiHeight;
        gpu_->RSSetViewports(1, &viewport);
        gpu_->PSSetShader(copy_.Get(), nullptr, 0);
        ID3D11ShaderResourceView* desktop = desktopView_.Get();
        gpu_->PSSetShaderResources(0, 1, &desktop);
        gpu_->Draw(3, 0);
        gpu_->PSSetShaderResources(0, 1, &empty);
        gpu_->OMSetRenderTargets(0, nullptr, nullptr);
        gpu_->GenerateMips(backdropView_.Get());
        hasBackdrop_ = true;
    }
    gpu_->OMSetRenderTargets(1, &view, nullptr);
    viewport.Width = values.width; viewport.Height = values.height;
    gpu_->RSSetViewports(1, &viewport);
    gpu_->PSSetShader(pixel_.Get(), nullptr, 0);
    ID3D11ShaderResourceView* background = backdropView_.Get();
    gpu_->PSSetShaderResources(0, 1, &background);
    gpu_->Draw(3, 0);
    gpu_->PSSetShaderResources(0, 1, &empty);
    return device_->GetDeviceRemovedReason();
}

HRESULT GlassRenderer::ReadSharePixels(bool includeBackdropMargin,
    std::vector<uint8_t>& pixels, UINT& width, UINT& height) {
    if (!device_ || !gpu_ || !swap_ || width_ <= 0 || height_ <= 0) return E_UNEXPECTED;
    const int margin = includeBackdropMargin && hasBackdrop_ && backdrop_
        ? std::clamp(static_cast<int>(std::lround(24.0f * GetDpiForWindow(window_) / 96.0f)), 16, 64)
        : 0;
    width = width_ + 2 * margin;
    height = height_ + 2 * margin;
    if (static_cast<uint64_t>(width) * height * 4 > std::numeric_limits<UINT>::max()
        || width > static_cast<UINT>(std::numeric_limits<int>::max() / 4))
        return E_OUTOFMEMORY;
    ComPtr<ID3D11Texture2D> widget;
    HRESULT hr = swap_->GetBuffer(0, IID_PPV_ARGS(&widget));
    if (FAILED(hr)) return hr;
    D3D11_BOX region{0, 0, 0, static_cast<UINT>(width_), static_cast<UINT>(height_), 1};
    std::vector<uint8_t> widgetPixels;
    hr = ReadTexture(device_.Get(), gpu_.Get(), widget.Get(), region, widgetPixels);
    if (FAILED(hr)) return hr;
    if (margin) {
        const UINT origin = kPadding - margin;
        region = {origin, origin, 0, origin + width, origin + height, 1};
        std::vector<uint8_t> background;
        hr = ReadTexture(device_.Get(), gpu_.Get(), backdrop_.Get(), region, background);
        if (FAILED(hr)) return hr;
        CompositeSharePixels(background.data(), width * 4, widgetPixels.data(), width_ * 4,
            width_, height_, margin, &pixels);
    } else {
        pixels = std::move(widgetPixels);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const unsigned alpha = pixels[i + 3];
            for (size_t c = 0; c < 3; ++c)
                pixels[i + c] = alpha ? static_cast<uint8_t>(
                    std::min(255u, (pixels[i + c] * 255u + alpha / 2) / alpha)) : 0;
        }
    }
    return S_OK;
}

bool GlassRenderer::CopyShareScreenshotToClipboard(bool includeBackdropMargin) {
    std::vector<uint8_t> pixels, png;
    UINT width = 0, height = 0;
    if (FAILED(ReadSharePixels(includeBackdropMargin, pixels, width, height))
        || FAILED(EncodeSharePng(pixels, width, height, png))) return false;
    const UINT pngFormat = RegisterClipboardFormatW(L"PNG");
    if (!pngFormat) return false;
    struct Memory {
        HGLOBAL handle;
        ~Memory() { if (handle) GlobalFree(handle); }
    } dib{GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPV5HEADER) + pixels.size())},
      encoded{GlobalAlloc(GMEM_MOVEABLE, png.size())};
    if (!dib.handle || !encoded.handle) return false;
    auto* header = static_cast<BITMAPV5HEADER*>(GlobalLock(dib.handle));
    if (!header) return false;
    *header = {};
    header->bV5Size = sizeof(*header);
    header->bV5Width = static_cast<LONG>(width);
    header->bV5Height = -static_cast<LONG>(height);
    header->bV5Planes = 1;
    header->bV5BitCount = 32;
    header->bV5Compression = BI_RGB;
    header->bV5SizeImage = static_cast<DWORD>(pixels.size());
    header->bV5RedMask = 0x00ff0000;
    header->bV5GreenMask = 0x0000ff00;
    header->bV5BlueMask = 0x000000ff;
    header->bV5AlphaMask = 0xff000000;
    header->bV5CSType = LCS_sRGB;
    std::memcpy(header + 1, pixels.data(), pixels.size());
    GlobalUnlock(dib.handle);
    void* bytes = GlobalLock(encoded.handle);
    if (!bytes) return false;
    std::memcpy(bytes, png.data(), png.size());
    GlobalUnlock(encoded.handle);
    if (!window_ || !OpenClipboard(window_)) return false;
    struct Clipboard { ~Clipboard() { CloseClipboard(); } } clipboard;
    if (!EmptyClipboard()) return false;
    if (!SetClipboardData(CF_DIBV5, dib.handle)) return false;
    dib.handle = nullptr;
    if (!SetClipboardData(pngFormat, encoded.handle)) return false;
    encoded.handle = nullptr;
    return true;
}

bool GlassRenderer::SaveShareScreenshotPng(const std::wstring& path, bool includeBackdropMargin) {
    if (path.empty()) return false;
    std::vector<uint8_t> pixels, png;
    UINT width = 0, height = 0;
    if (FAILED(ReadSharePixels(includeBackdropMargin, pixels, width, height))
        || FAILED(EncodeSharePng(pixels, width, height, png))) return false;
    const std::wstring temporary = path + L".tmp." + std::to_wstring(GetCurrentProcessId())
        + L"." + std::to_wstring(GetTickCount64());
    HANDLE file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    size_t offset = 0;
    bool ok = true;
    while (offset < png.size()) {
        DWORD written = 0;
        if (!WriteFile(file, png.data() + offset, static_cast<DWORD>(png.size() - offset),
            &written, nullptr) || !written) {
            ok = false;
            break;
        }
        offset += written;
    }
    if (ok) ok = FlushFileBuffers(file) != FALSE;
    if (!CloseHandle(file)) ok = false;
    if (ok) ok = MoveFileExW(temporary.c_str(), path.c_str(),
        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
    if (!ok) DeleteFileW(temporary.c_str());
    return ok;
}

HRESULT GlassRenderer::Present() {
    return swap_->Present(1, 0);
}
