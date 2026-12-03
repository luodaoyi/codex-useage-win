#pragma once

#include <Windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

// The UI and glass share a premultiplied composition surface. Desktop pixels
// stay on the GPU; only the padded region under the widget is copied.
class GlassRenderer {
public:
    static bool SetWindowExcluded(HWND window, bool excluded);
    static bool ExcludeWindow(HWND window) { return SetWindowExcluded(window, true); }
    void SetExtraExcludedWindow(HWND child);
    void SetLiveMode(bool live);
    bool LiveMode() const { return liveMode_; }
    HRESULT CaptureBackdropOnce();
    bool CopyShareScreenshotToClipboard(bool includeBackdropMargin = true);
    bool SaveShareScreenshotPng(const std::wstring& path, bool includeBackdropMargin = true);

    inline static void CompositeSharePixels(const uint8_t* backdropBgra, int backdropStride,
        const uint8_t* widgetPremulBgra, int widgetStride, int widgetW, int widgetH,
        int margin, std::vector<uint8_t>* outBgra) {
        const int width = widgetW + 2 * margin, height = widgetH + 2 * margin;
        outBgra->resize(static_cast<size_t>(width) * height * 4);
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                const auto* bg = backdropBgra + static_cast<size_t>(y) * backdropStride + x * 4;
                auto* dst = outBgra->data() + (static_cast<size_t>(y) * width + x) * 4;
                for (int c = 0; c < 3; ++c) dst[c] = bg[c];
                dst[3] = 255;
                if (x >= margin && x < margin + widgetW && y >= margin && y < margin + widgetH) {
                    const auto* src = widgetPremulBgra
                        + static_cast<size_t>(y - margin) * widgetStride + (x - margin) * 4;
                    for (int c = 0; c < 3; ++c)
                        dst[c] = static_cast<uint8_t>(std::min(255,
                            src[c] + (dst[c] * (255 - src[3]) + 127) / 255));
                }
            }
        }
    }
    HRESULT Ensure(HWND window, int width, int height);
    HRESULT DrawBackdrop(bool frosted, int strength, bool light);
    HRESULT Present();
    void Reset();
    ID2D1DeviceContext* Context() const { return drawing_.Get(); }
    bool HasCapture() const { return hasBackdrop_; }
    HRESULT CaptureStatus() const { return captureStatus_; }

private:
    HRESULT Initialize(HWND window);
    HRESULT Resize(int width, int height);
    HRESULT Capture();
    HRESULT CopyDesktopFrame(IDXGIResource* resource);
    HRESULT ReadSharePixels(bool includeBackdropMargin, std::vector<uint8_t>& pixels,
        UINT& width, UINT& height);
    HWND window_ = nullptr;
    HWND extraExcluded_ = nullptr;
    bool liveMode_ = false;
    HMONITOR monitor_ = nullptr;
    RECT monitorRect_{};
    int width_ = 0, height_ = 0;
    bool hasBackdrop_ = false;
    bool exclusion_ = false;
    HRESULT captureStatus_ = S_OK;
    ULONGLONG retryAt_ = 0;
    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> gpu_;
    Microsoft::WRL::ComPtr<IDXGIOutput1> output_;
    Microsoft::WRL::ComPtr<IDXGIOutputDuplication> capture_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swap_;
    Microsoft::WRL::ComPtr<IDCompositionDevice> composition_;
    Microsoft::WRL::ComPtr<IDCompositionTarget> target_;
    Microsoft::WRL::ComPtr<IDCompositionVisual> visual_;
    Microsoft::WRL::ComPtr<ID2D1DeviceContext> drawing_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap1> canvas_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> view_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backdrop_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> desktop_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> desktopView_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> backdropView_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> backdropTarget_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertex_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixel_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> copy_;
    DXGI_MODE_ROTATION rotation_ = DXGI_MODE_ROTATION_IDENTITY;
    Microsoft::WRL::ComPtr<ID3D11Buffer> parameters_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> sampler_;
};
