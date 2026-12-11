#include "castcore/wgc_window_source.h"

#if defined(_WIN32)

#include "castcore/logger.h"
#include "castcore/pixel_convert.h"
#include "castcore/win_time.h"

#include <d3d11.h>
#include <dxgi.h>
#include <inspectable.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <windows.foundation.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>

namespace castcore {

namespace {

using Microsoft::WRL::ComPtr;
namespace Capture = ABI::Windows::Graphics::Capture;
namespace DX = ABI::Windows::Graphics::DirectX;
namespace D3D = ABI::Windows::Graphics::DirectX::Direct3D11;

// WinRT entry points are resolved at run time so the app still starts on a Windows
// build that lacks them; window capture then falls back to the desktop crop.
struct WinRt {
  using RoGetActivationFactoryFn = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
  using WindowsCreateStringFn = HRESULT(WINAPI*)(PCNZWCH, UINT32, HSTRING*);
  using WindowsDeleteStringFn = HRESULT(WINAPI*)(HSTRING);
  using CreateD3DDeviceFn = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);

  RoGetActivationFactoryFn get_factory = nullptr;
  WindowsCreateStringFn create_string = nullptr;
  WindowsDeleteStringFn delete_string = nullptr;
  CreateD3DDeviceFn create_d3d_device = nullptr;

  bool Load() {
    static HMODULE combase = LoadLibraryW(L"combase.dll");
    static HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    if (!combase || !d3d11) return false;
    get_factory = reinterpret_cast<RoGetActivationFactoryFn>(
        GetProcAddress(combase, "RoGetActivationFactory"));
    create_string =
        reinterpret_cast<WindowsCreateStringFn>(GetProcAddress(combase, "WindowsCreateString"));
    delete_string =
        reinterpret_cast<WindowsDeleteStringFn>(GetProcAddress(combase, "WindowsDeleteString"));
    create_d3d_device = reinterpret_cast<CreateD3DDeviceFn>(
        GetProcAddress(d3d11, "CreateDirect3D11DeviceFromDXGIDevice"));
    return get_factory && create_string && delete_string && create_d3d_device;
  }

  // Activation factory for a runtime class, or null.
  template <typename T>
  ComPtr<T> Factory(const wchar_t* runtime_class) const {
    HSTRING name = nullptr;
    if (FAILED(create_string(runtime_class, static_cast<UINT32>(wcslen(runtime_class)), &name)))
      return nullptr;
    ComPtr<T> factory;
    const HRESULT hr =
        get_factory(name, __uuidof(T), reinterpret_cast<void**>(factory.GetAddressOf()));
    delete_string(name);
    return SUCCEEDED(hr) ? factory : nullptr;
  }
};

}  // namespace

struct WgcWindowSource::Impl {
  WinRt winrt;
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<D3D::IDirect3DDevice> winrt_device;
  ComPtr<Capture::IGraphicsCaptureItem> item;
  ComPtr<Capture::IDirect3D11CaptureFramePool> pool;
  ComPtr<Capture::IGraphicsCaptureSession> session;
  ComPtr<ID3D11Texture2D> staging;
  UINT staging_w = 0;
  UINT staging_h = 0;
  ABI::Windows::Graphics::SizeInt32 pool_size{};
  // Content instant of the window, from the capture frame's own SystemRelativeTime
  // (the WGC analogue of DXGI's LastPresentTime). Held so a frame that reports
  // none carries the previous content instant forward instead of the wall clock,
  // which sits ~20 ms ahead of the source timeline and would put that lead into
  // every video timestamp for the whole session.
  std::chrono::steady_clock::time_point present_ts{};
  bool have_present_ts = false;
  int64_t sleep_offset_ns = 0;
  int64_t wgc_baseline_lag_ns = 0;
  bool have_wgc_baseline = false;

  ~Impl() {
    // Closing releases the capture (and the yellow border) promptly instead of
    // whenever the wrappers happen to be destroyed.
    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (session && SUCCEEDED(session.As(&closable))) closable->Close();
    closable.Reset();
    if (pool && SUCCEEDED(pool.As(&closable))) closable->Close();
    session.Reset();
    pool.Reset();
    item.Reset();
    winrt_device.Reset();
    staging.Reset();
    context.Reset();
    device.Reset();
  }
};

WgcWindowSource::WgcWindowSource(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WgcWindowSource::~WgcWindowSource() = default;

std::chrono::steady_clock::time_point ResolveContentInstant(
    int64_t system_relative_100ns, std::chrono::steady_clock::time_point* prev, bool* have_prev) {
  if (system_relative_100ns > 0) {
    *prev = SystemRelativeTimeToSteadyClock(system_relative_100ns);
    *have_prev = true;
    return *prev;
  }
  // No instant on this frame: the window shows the same content as last time, so
  // the previous instant still describes it.
  return *have_prev ? *prev : std::chrono::steady_clock::now();
}

std::unique_ptr<WgcWindowSource> WgcWindowSource::Create(HWND hwnd) {
  if (!hwnd || !IsWindow(hwnd)) return nullptr;
  auto impl = std::make_unique<Impl>();
  if (!impl->winrt.Load()) {
    LOG_INFO << "Windows.Graphics.Capture is not available; window capture will crop the desktop "
                "instead";
    return nullptr;
  }
  // WinRT objects need a multithreaded apartment on every thread that touches them.
  // Keeping the process MTA alive once is safer than pairing CoInitialize and
  // CoUninitialize around the objects: tearing the apartment down while WinRT still
  // has work in flight crashed the process.
  static std::once_flag mta_once;
  std::call_once(mta_once, [] {
    CO_MTA_USAGE_COOKIE cookie = nullptr;
    CoIncrementMTAUsage(&cookie);
  });

  HRESULT hr = D3D11CreateDevice(nullptr,
                                 D3D_DRIVER_TYPE_HARDWARE,
                                 nullptr,
                                 D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 nullptr,
                                 0,
                                 D3D11_SDK_VERSION,
                                 &impl->device,
                                 nullptr,
                                 &impl->context);
  if (FAILED(hr)) {
    LOG_WARN << "WGC: could not create a D3D11 device: hr=0x" << std::hex << hr << std::dec;
    return nullptr;
  }
  ComPtr<IDXGIDevice> dxgi_device;
  ComPtr<IInspectable> inspectable;
  if (FAILED(impl->device.As(&dxgi_device)) ||
      FAILED(impl->winrt.create_d3d_device(dxgi_device.Get(), &inspectable)) ||
      FAILED(inspectable.As(&impl->winrt_device))) {
    LOG_WARN << "WGC: could not wrap the D3D11 device for WinRT";
    return nullptr;
  }

  auto interop = impl->winrt.Factory<IGraphicsCaptureItemInterop>(
      L"Windows.Graphics.Capture.GraphicsCaptureItem");
  if (!interop) return nullptr;
  hr = interop->CreateForWindow(hwnd,
                                __uuidof(Capture::IGraphicsCaptureItem),
                                reinterpret_cast<void**>(impl->item.GetAddressOf()));
  if (FAILED(hr) || !impl->item) {
    LOG_INFO << "WGC: this window cannot be captured directly: hr=0x" << std::hex << hr << std::dec;
    return nullptr;
  }
  if (FAILED(impl->item->get_Size(&impl->pool_size)) || impl->pool_size.Width <= 0 ||
      impl->pool_size.Height <= 0) {
    return nullptr;
  }

  auto statics = impl->winrt.Factory<Capture::IDirect3D11CaptureFramePoolStatics2>(
      L"Windows.Graphics.Capture.Direct3D11CaptureFramePool");
  if (!statics) return nullptr;
  hr = statics->CreateFreeThreaded(impl->winrt_device.Get(),
                                   DX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                                   2,
                                   impl->pool_size,
                                   &impl->pool);
  if (FAILED(hr) || !impl->pool) return nullptr;
  if (FAILED(impl->pool->CreateCaptureSession(impl->item.Get(), &impl->session)) || !impl->session)
    return nullptr;

  // The engine draws the pointer itself (it is a setting), so WGC must not draw a
  // second one. Older builds lack the option; the pointer is then drawn twice.
  ComPtr<Capture::IGraphicsCaptureSession2> session2;
  if (SUCCEEDED(impl->session.As(&session2))) session2->put_IsCursorCaptureEnabled(0);

  if (FAILED(impl->session->StartCapture())) return nullptr;
  // WGC only delivers a frame when the window changes. A window that has just
  // been shown, or that is idle, could otherwise leave the first frame blank until
  // something repaints it, so ask for one repaint now.
  RedrawWindow(
      hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW | RDW_FRAME);
  LOG_INFO << "Capturing window with Windows.Graphics.Capture (" << impl->pool_size.Width << "x"
           << impl->pool_size.Height << ")";
  return std::unique_ptr<WgcWindowSource>(new WgcWindowSource(std::move(impl)));
}

WgcWindowSource::FrameResult WgcWindowSource::TryGetFrame(CapturedVideoFrame* out) {
  Impl& s = *impl_;
  // A hard failure is reported as such instead of being folded into "nothing
  // new": the caller re-sends the last frame on kNoFrame, so a dead pool would
  // leave a frozen picture that looks healthy to the session. Logged here
  // because the caller stops at the first one.
  const auto failed = [](const char* what, HRESULT hr) {
    LOG_WARN << "WGC: " << what << ": hr=0x" << std::hex << hr << std::dec
             << "; window capture cannot continue";
    return FrameResult::kFailed;
  };

  ComPtr<Capture::IDirect3D11CaptureFrame> frame;
  HRESULT hr = s.pool->TryGetNextFrame(&frame);
  if (FAILED(hr)) return failed("frame pool lost", hr);
  if (!frame) return FrameResult::kNoFrame;
  // Several frames may be queued if the caller was slow; only the newest matters.
  // A failure here still leaves the frame already held usable, and the next call
  // reports the pool as lost.
  for (;;) {
    ComPtr<Capture::IDirect3D11CaptureFrame> newer;
    if (FAILED(s.pool->TryGetNextFrame(&newer)) || !newer) break;
    frame = std::move(newer);
  }

  // The frame's own content instant, converted via calibrated WGC interrupt
  // time with S3/S0ix sleep re-calibration so window capture shares one
  // timeline with desktop capture and QPC-stamped audio.
  ABI::Windows::Foundation::TimeSpan system_relative{};
  const int64_t ticks =
      SUCCEEDED(frame->get_SystemRelativeTime(&system_relative)) ? system_relative.Duration : 0;
  std::chrono::steady_clock::time_point content_ts{};
  bool is_synthetic_seed = false;
  if (ticks > 0) {
    auto ts = CalibratedWgcTimeToSteadyClock(ticks) +
              std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                  std::chrono::nanoseconds(s.sleep_offset_ns));
    const auto now = std::chrono::steady_clock::now();
    const int64_t age_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now - ts).count();
    if (!s.have_wgc_baseline) {
      if (age_ns >= -50'000'000LL && age_ns <= 500'000'000LL) {
        s.wgc_baseline_lag_ns = std::clamp<int64_t>(age_ns, 0, 100'000'000LL);
      } else {
        // Sleep occurred before capture started or unbiased interrupt time was
        // unavailable; anchor to a nominal WGC lag baseline.
        constexpr int64_t kDefaultWgcLagNs = 16'000'000LL;
        s.sleep_offset_ns += age_ns - kDefaultWgcLagNs;
        ts = CalibratedWgcTimeToSteadyClock(ticks) +
             std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                 std::chrono::nanoseconds(s.sleep_offset_ns));
        s.wgc_baseline_lag_ns = kDefaultWgcLagNs;
      }
      s.have_wgc_baseline = true;
    } else if (age_ns < -50'000'000LL || age_ns > 500'000'000LL) {
      // S3/S0ix sleep paused QueryUnbiasedInterruptTime while QPC kept ticking;
      // re-anchor sleep_offset_ns to restore the pre-sleep lag baseline.
      s.sleep_offset_ns += age_ns - s.wgc_baseline_lag_ns;
      ts = CalibratedWgcTimeToSteadyClock(ticks) +
           std::chrono::duration_cast<std::chrono::steady_clock::duration>(
               std::chrono::nanoseconds(s.sleep_offset_ns));
    } else if (age_ns >= 0 && age_ns <= 100'000'000LL) {
      s.wgc_baseline_lag_ns += (age_ns - s.wgc_baseline_lag_ns) / 16;
    }
    s.present_ts = ts;
    s.have_present_ts = true;
    content_ts = ts;
  } else if (s.have_present_ts) {
    content_ts = s.present_ts;
  } else {
    content_ts = std::chrono::steady_clock::now();
    is_synthetic_seed = true;
  }

  ABI::Windows::Graphics::SizeInt32 content{};
  hr = frame->get_ContentSize(&content);
  if (FAILED(hr)) return failed("frame has no content size", hr);
  // A window resized down to nothing has no picture to deliver this tick; the
  // pacer legitimately re-sends the last frame until it is big enough again.
  if (content.Width < 2 || content.Height < 2) return FrameResult::kNoFrame;

  ComPtr<D3D::IDirect3DSurface> surface;
  ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
  ComPtr<ID3D11Texture2D> texture;
  hr = frame->get_Surface(&surface);
  if (FAILED(hr)) return failed("frame has no surface", hr);
  hr = surface.As(&access);
  if (FAILED(hr)) return failed("frame surface is not a D3D11 surface", hr);
  hr = access->GetInterface(IID_PPV_ARGS(&texture));
  if (FAILED(hr)) return failed("frame surface has no texture", hr);
  D3D11_TEXTURE2D_DESC desc{};
  texture->GetDesc(&desc);

  if (!s.staging || s.staging_w != desc.Width || s.staging_h != desc.Height) {
    D3D11_TEXTURE2D_DESC staging_desc = desc;
    staging_desc.Usage = D3D11_USAGE_STAGING;
    staging_desc.BindFlags = 0;
    staging_desc.MiscFlags = 0;
    staging_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    s.staging.Reset();
    hr = s.device->CreateTexture2D(&staging_desc, nullptr, &s.staging);
    if (FAILED(hr)) return failed("could not create a staging texture", hr);
    s.staging_w = desc.Width;
    s.staging_h = desc.Height;
  }
  s.context->CopyResource(s.staging.Get(), texture.Get());

  // 4:2:0 needs even dimensions; drop a trailing odd row or column rather than
  // scale. The texture can also be larger than the content (after a shrink).
  const int width = static_cast<int>(std::min<UINT>(content.Width, desc.Width)) & ~1;
  const int height = static_cast<int>(std::min<UINT>(content.Height, desc.Height)) & ~1;
  bool ok = false;
  D3D11_MAPPED_SUBRESOURCE mapped{};
  if (width > 0 && height > 0) {
    const HRESULT map_hr = s.context->Map(s.staging.Get(), 0, D3D11_MAP_READ, 0, &mapped);
    // A failed map (device removed or reset) means there are no pixels at all,
    // which is not the same as "the window has not changed".
    if (FAILED(map_hr)) return failed("could not read the captured frame", map_hr);
    out->width = width;
    out->height = height;
    out->stride = width * 4;
    // The row conversion below overwrites every byte, so only a wrong-sized
    // buffer is reallocated. The caller hands back the pacer's superseded frame,
    // which is already the right size in the steady state; resizing it anyway
    // meant allocating and zero-filling a full BGRA frame per captured frame
    // (8.3 MB at 1080p) only to overwrite all of it.
    const size_t needed = static_cast<size_t>(out->stride) * height;
    if (out->data.size() != needed) out->data.resize(needed);
    out->timestamp = content_ts;
    out->is_synthetic_seed = is_synthetic_seed;
    out->source_lost = false;
    ok = ConvertToBgra8(static_cast<const uint8_t*>(mapped.pData),
                        mapped.RowPitch,
                        SourcePixelFormat::kBgra8,
                        width,
                        height,
                        out->data.data(),
                        static_cast<size_t>(out->stride));
    s.context->Unmap(s.staging.Get(), 0);
  }

  // The window was resized: the pool must be rebuilt at the new size or later
  // frames arrive scaled into the old one. pool_size advances only on success,
  // so a failed recreate is retried on the next frame instead of being latched.
  if (content.Width != s.pool_size.Width || content.Height != s.pool_size.Height) {
    const HRESULT resize_hr = s.pool->Recreate(
        s.winrt_device.Get(), DX::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, content);
    if (SUCCEEDED(resize_hr)) {
      s.pool_size = content;
    } else {
      LOG_WARN << "WGC: frame pool resize failed: hr=0x" << std::hex << resize_hr << std::dec;
    }
  }
  // Unreachable in practice (the destination pitch always matches the width), and
  // a failure here is a bad frame, not a dead capture.
  return ok ? FrameResult::kFrame : FrameResult::kNoFrame;
}

}  // namespace castcore

#endif  // _WIN32
